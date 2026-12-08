use std::num::{NonZeroIsize, NonZeroU32};
use std::panic::{self, AssertUnwindSafe};
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};

use flume::{Receiver, RecvTimeoutError, SendTimeoutError, Sender, TryRecvError, TrySendError};
use raw_window_handle::{
    AndroidDisplayHandle, AndroidNdkWindowHandle, AppKitDisplayHandle, AppKitWindowHandle,
    RawDisplayHandle, RawWindowHandle, UiKitDisplayHandle, UiKitWindowHandle, WaylandDisplayHandle,
    WaylandWindowHandle, Win32WindowHandle, WindowsDisplayHandle, XcbDisplayHandle,
    XcbWindowHandle,
};
use vello::kurbo::{Affine, BezPath, Cap, Ellipse, Join, Rect, Shape, Stroke};
use vello::peniko::{
    BlendMode, Blob, Color, ColorStop, Compose, Extend, Fill, Gradient, ImageAlphaType, ImageBrush,
    ImageData, ImageFormat, ImageQuality, ImageSampler, Mix,
};
use vello::wgpu;
use vello::{AaConfig, AaSupport, RenderParams, Renderer as VelloRenderer};
use vello::{RendererOptions, Scene};

#[cxx::bridge(namespace = "OpenOrienteering::render::vello_ffi")]
mod ffi {
    #[derive(Clone, Copy, Default)]
    struct SurfaceState {
        sequence: u64,
        phase: u8,
        platform: u8,
        window: u64,
        display: u64,
        width: u32,
        height: u32,
    }

    /// `render::FillRule` (render_ir.h); cxx asserts the values match.
    #[namespace = "OpenOrienteering::render"]
    #[derive(Debug)]
    #[repr(u8)]
    enum FillRule {
        OddEven,
        Winding,
    }

    /// `render::BlendMode` (render_ir.h); cxx asserts the values match.
    #[namespace = "OpenOrienteering::render"]
    #[derive(Debug)]
    #[repr(u8)]
    enum BlendMode {
        SourceOver,
        Multiply,
    }

    // The RenderIR value types themselves cross the bridge, so paths pass as
    // slices of the C++ IR's own elements without conversion.
    #[namespace = "OpenOrienteering::render"]
    unsafe extern "C++" {
        include!("render/render_ir.h");
        type FillRule;
        type BlendMode;
        type Transform = crate::render_ir::Transform;
        type Rect = crate::render_ir::Rect;
        type Color = crate::render_ir::Color;
        type PathElement = crate::render_ir::PathElement;
    }

    #[derive(Clone, Copy, Default)]
    struct Stroke {
        width: f64,
        cap: u8,
        join: u8,
        miter_limit: f64,
    }

    #[derive(Clone, Copy, Default)]
    struct LinePatternStyle {
        color: Color,
        angle: f64,
        spacing: f64,
        offset: f64,
        line_width: f64,
    }

    #[derive(Clone, Copy, Default)]
    struct FrameHeader {
        frame_id: u64,
        revision: u64,
        surface_sequence: u64,
        width: u32,
        height: u32,
        world_to_surface: Transform,
        background: Color,
    }

    #[derive(Clone, Copy, Default)]
    struct FrameResult {
        frame_id: u64,
        revision: u64,
        surface_sequence: u64,
        status: u8,
        scene_count: u32,
    }

    extern "Rust" {
        type SceneBuilder;
        type RetainedScene;
        type RetainedImage;
        type FrameBuilder;
        type Renderer;

        fn begin_scene(revision: u64, world_bounds: Rect, scale_hint: f64) -> Box<SceneBuilder>;
        fn scene_push_transform(scene: &mut SceneBuilder, transform: Transform);
        fn scene_pop_transform(scene: &mut SceneBuilder);
        fn scene_push_clip(scene: &mut SceneBuilder, fill_rule: FillRule, path: &[PathElement]);
        fn scene_pop_clip(scene: &mut SceneBuilder);
        fn scene_push_layer(scene: &mut SceneBuilder, opacity: f64, blend: BlendMode);
        fn scene_pop_layer(scene: &mut SceneBuilder);
        fn scene_fill_path(
            scene: &mut SceneBuilder,
            fill_rule: FillRule,
            path: &[PathElement],
            color: Color,
        );
        fn scene_stroke_path(
            scene: &mut SceneBuilder,
            path: &[PathElement],
            color: Color,
            stroke: Stroke,
            dashes: &[f64],
            dash_offset: f64,
        );
        fn scene_fill_ellipse(scene: &mut SceneBuilder, bounds: Rect, color: Color);
        fn scene_stroke_ellipse(
            scene: &mut SceneBuilder,
            bounds: Rect,
            color: Color,
            stroke: Stroke,
        );
        fn new_retained_image(
            image_bytes: &[u8],
            width: u32,
            height: u32,
            stride: u32,
            alpha_type: u8,
        ) -> Result<Box<RetainedImage>>;
        fn scene_draw_image(
            scene: &mut SceneBuilder,
            image: &RetainedImage,
            source: Rect,
            image_to_scene: Transform,
            opacity: f64,
        ) -> Result<()>;
        fn scene_draw_line_pattern(
            scene: &mut SceneBuilder,
            fill_rule: FillRule,
            outline: &[PathElement],
            style: LinePatternStyle,
        );
        fn finish_scene(scene: Box<SceneBuilder>) -> Box<RetainedScene>;
        fn retained_scene_revision(scene: &RetainedScene) -> u64;
        fn retained_scene_command_count(scene: &RetainedScene) -> u64;

        fn new_frame(header: FrameHeader) -> Box<FrameBuilder>;
        fn frame_add_pass(
            frame: &mut FrameBuilder,
            scene: &RetainedScene,
            blend: BlendMode,
            opacity: f64,
            isolated: bool,
            transform: Transform,
        );

        fn set_pipeline_cache_dir(dir: &str);
        fn new_renderer() -> Box<Renderer>;
        fn renderer_set_surface(renderer: &Renderer, state: SurfaceState) -> bool;
        fn renderer_submit(renderer: &Renderer, frame: Box<FrameBuilder>) -> bool;
        fn renderer_render_offscreen(
            renderer: &Renderer,
            frame: Box<FrameBuilder>,
            out: &mut [u8],
        ) -> Result<()>;
        fn renderer_try_take_result(renderer: &Renderer) -> FrameResult;
        fn renderer_last_error(renderer: &Renderer) -> String;
        fn inject_frame_failures(count: u32);
        fn inject_surface_target_failures(count: u32);
        fn inject_surface_configure_failures(count: u32);
    }
}

/// Rust mirrors of the RenderIR value types in render/render_ir.h, bound to
/// the C++ types through cxx (`ExternType`, trivial: C++ asserts that each is
/// trivially movable and destructible). cxx does not compare field layouts,
/// so both sides assert sizes and offsets.
mod render_ir {
    use cxx::{ExternType, kind::Trivial, type_id};
    use std::mem::offset_of;

    #[repr(C)]
    #[derive(Clone, Copy, Debug, Default, PartialEq)]
    pub struct Point {
        pub x: f64,
        pub y: f64,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Debug, Default, PartialEq)]
    pub struct Rect {
        pub x: f64,
        pub y: f64,
        pub width: f64,
        pub height: f64,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Debug, Default, PartialEq)]
    pub struct Transform {
        pub m11: f64,
        pub m12: f64,
        pub m21: f64,
        pub m22: f64,
        pub dx: f64,
        pub dy: f64,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
    pub struct Color {
        pub red: u16,
        pub green: u16,
        pub blue: u16,
        pub alpha: u16,
    }

    /// `render::PathElement`. The verb stays a plain byte (`PathVerb`
    /// values below), so no bit pattern from C++ is invalid in Rust.
    #[repr(C)]
    #[derive(Clone, Copy, Debug, Default, PartialEq)]
    pub struct PathElement {
        pub verb: u8,
        pub points: [Point; 3],
    }

    pub const VERB_MOVE_TO: u8 = 0;
    pub const VERB_LINE_TO: u8 = 1;
    pub const VERB_CUBIC_TO: u8 = 2;
    pub const VERB_CLOSE: u8 = 3;

    const _: () = assert!(size_of::<Point>() == 16 && offset_of!(Point, y) == 8);
    const _: () = assert!(size_of::<Rect>() == 32 && offset_of!(Rect, height) == 24);
    const _: () = assert!(size_of::<Transform>() == 48 && offset_of!(Transform, dy) == 40);
    const _: () = assert!(size_of::<Color>() == 8 && offset_of!(Color, alpha) == 6);
    const _: () = assert!(
        size_of::<PathElement>() == 56
            && offset_of!(PathElement, verb) == 0
            && offset_of!(PathElement, points) == 8
    );

    unsafe impl ExternType for Rect {
        type Id = type_id!("OpenOrienteering::render::Rect");
        type Kind = Trivial;
    }

    unsafe impl ExternType for Transform {
        type Id = type_id!("OpenOrienteering::render::Transform");
        type Kind = Trivial;
    }

    unsafe impl ExternType for Color {
        type Id = type_id!("OpenOrienteering::render::Color");
        type Kind = Trivial;
    }

    unsafe impl ExternType for PathElement {
        type Id = type_id!("OpenOrienteering::render::PathElement");
        type Kind = Trivial;
    }
}

/// Upper bound for one offscreen render's GPU work. wgpu 29's Metal backend
/// never completed a wait on a faulted command buffer (wgpu#9328, fixed in
/// 30), so an unbounded wait could hang; this limit is generous for exports.
const OFFSCREEN_GPU_TIMEOUT: std::time::Duration = std::time::Duration::from_secs(60);

const SURFACE_UNAVAILABLE: u8 = 0;
const SURFACE_EXPOSED: u8 = 2;

const PLATFORM_APPKIT: u8 = 1;
const PLATFORM_WIN32: u8 = 2;
const PLATFORM_ANDROID_NDK: u8 = 3;
const PLATFORM_WAYLAND: u8 = 4;
const PLATFORM_XCB: u8 = 5;
const PLATFORM_UIKIT: u8 = 6;

const FRAME_NONE: u8 = 0;
const FRAME_PRESENTED: u8 = 1;
const FRAME_TARGET_UNAVAILABLE: u8 = 2;
const FRAME_DROPPED_STALE: u8 = 3;
const FRAME_SURFACE_LOST: u8 = 4;
const FRAME_ERROR: u8 = 5;

/// One bump-safe recording unit: a vello scene plus the scale-independent
/// tallies from which its GPU bump load at any display scale is estimated.
struct SubScene {
    scene: Scene,
    load: LoadTally,
}

pub struct SceneBuilder {
    scenes: Vec<SubScene>,
    scene: Scene,
    load: LoadTally,
    scale_hint: f64,
    revision: u64,
    command_count: u64,
    transforms: Vec<Affine>,
    world_bounds: Rect,
}

pub struct RetainedScene {
    scenes: Arc<Vec<SubScene>>,
    revision: u64,
    command_count: u64,
}

pub struct RetainedImage {
    image: ImageData,
}

pub struct FrameBuilder {
    header: ffi::FrameHeader,
    passes: Vec<FramePass>,
}

struct FramePass {
    scenes: Arc<Vec<SubScene>>,
    blend: ffi::BlendMode,
    opacity: f32,
    isolated: bool,
    transform: Affine,
}

/// The caller's output buffer for one offscreen render. The caller blocks
/// until the render thread answers the request, and the render thread only
/// touches the buffer while handling it, so the borrow outlives every use.
struct OffscreenOutput {
    data: *mut u8,
    len: usize,
}

// SAFETY: see the type documentation; the buffer is used by one thread at a
// time.
unsafe impl Send for OffscreenOutput {}

impl OffscreenOutput {
    /// SAFETY: only while the request owning this output is being handled.
    unsafe fn as_mut_slice(&mut self) -> &mut [u8] {
        unsafe { std::slice::from_raw_parts_mut(self.data, self.len) }
    }
}

struct OffscreenRequest {
    frame: Box<FrameBuilder>,
    output: OffscreenOutput,
    response: Sender<Result<(), String>>,
}

fn finite_transform(value: ffi::Transform) -> Option<Affine> {
    let values = [
        value.m11, value.m12, value.m21, value.m22, value.dx, value.dy,
    ];
    values
        .iter()
        .all(|component| component.is_finite())
        .then(|| Affine::new(values))
}

fn rect(value: ffi::Rect) -> Option<Rect> {
    if !value.x.is_finite()
        || !value.y.is_finite()
        || !value.width.is_finite()
        || !value.height.is_finite()
        || value.width <= 0.0
        || value.height <= 0.0
    {
        return None;
    }
    Some(Rect::new(
        value.x,
        value.y,
        value.x + value.width,
        value.y + value.height,
    ))
}

fn path(elements: &[ffi::PathElement]) -> Option<BezPath> {
    let mut path = BezPath::new();
    for element in elements {
        if !element
            .points
            .iter()
            .all(|point| point.x.is_finite() && point.y.is_finite())
        {
            return None;
        }
        let [p1, p2, p3] = element.points.map(|point| (point.x, point.y));
        match element.verb {
            render_ir::VERB_MOVE_TO => path.move_to(p1),
            render_ir::VERB_LINE_TO => path.line_to(p1),
            render_ir::VERB_CUBIC_TO => path.curve_to(p1, p2, p3),
            render_ir::VERB_CLOSE => path.close_path(),
            _ => return None,
        }
    }
    Some(path)
}

fn fill_rule(value: ffi::FillRule) -> Fill {
    if value == ffi::FillRule::OddEven {
        Fill::EvenOdd
    } else {
        Fill::NonZero
    }
}

fn blend_mode(value: ffi::BlendMode) -> BlendMode {
    if value == ffi::BlendMode::Multiply {
        BlendMode::new(Mix::Multiply, Compose::SrcOver)
    } else {
        BlendMode::new(Mix::Normal, Compose::SrcOver)
    }
}

fn color(value: ffi::Color, opacity: f32) -> Color {
    let channel = |component: u16| ((u32::from(component) * 255 + 32767) / 65535) as u8;
    let alpha = (f32::from(value.alpha) * opacity.clamp(0.0, 1.0) / 257.0)
        .round()
        .clamp(0.0, 255.0) as u8;
    Color::from_rgba8(
        channel(value.red),
        channel(value.green),
        channel(value.blue),
        alpha,
    )
}

fn stroke(value: ffi::Stroke) -> Option<Stroke> {
    if !value.width.is_finite()
        || value.width <= 0.0
        || !value.miter_limit.is_finite()
        || value.miter_limit <= 0.0
    {
        return None;
    }
    let mut stroke = Stroke::new(value.width);
    stroke.start_cap = match value.cap {
        1 => Cap::Round,
        2 => Cap::Square,
        _ => Cap::Butt,
    };
    stroke.end_cap = stroke.start_cap;
    stroke.join = match value.join {
        0 => Join::Bevel,
        2 => Join::Round,
        _ => Join::Miter,
    };
    stroke.miter_limit = value.miter_limit;
    Some(stroke)
}

/// Upper bound on how much an affine map stretches lengths: the spectral
/// norm of its linear part (exact for shear and non-uniform scale, unlike
/// the largest row norm).
fn affine_scale(transform: Affine) -> f64 {
    let scale = transform.spectral_norm();
    if scale.is_finite() && scale > 0.0 {
        scale
    } else {
        1.0
    }
}

/// Zoom-scalable estimate of the GPU bump work recorded content needs.
///
/// vello flattens curves and counts line-to-tile crossings on the GPU, so
/// both grow with the display scale even though the encoding stays fixed.
/// (vello's own `bump_estimate` feature is unusable here: its `LineTo`
/// crossing estimate measures from the subpath's first point instead of the
/// previous point, which inflates long polylines quadratically.) The tallies
/// are kept in scene units: `lines` counts flattened lines from straight
/// geometry, joins, caps and dash pieces; `curve_subdivisions` scales with
/// the square root of the display scale (Wang-style curve flattening); and
/// `flat_units` is the Manhattan length of drawn geometry, from which tile
/// crossings follow as at most `d / 16 + 2` per line of device Manhattan
/// length `d`.
///
/// The `tiles` buffer receives one entry per 16×16 pixel tile of every draw
/// object's bounding box, clamped to the render target. `bbox_area`,
/// `bbox_span` (summed width plus height) and `draws` tally those boxes in
/// scene units, clamped to the recorded world bounds; at display scale `s` a
/// box of `w × h` covers about `(w·s/16 + 1)·(h·s/16 + 1)` tiles, and never
/// more than the whole target.
#[derive(Clone, Copy, Default)]
struct LoadTally {
    lines: f64,
    curve_subdivisions: f64,
    flat_units: f64,
    bbox_area: f64,
    bbox_span: f64,
    draws: f64,
}

/// Estimated bump-buffer element use of content at one display scale.
#[derive(Clone, Copy, Default)]
struct BumpUse {
    lines: u64,
    crossings: u64,
    tiles: u64,
}

impl LoadTally {
    fn add(&mut self, other: LoadTally) {
        self.lines += other.lines;
        self.curve_subdivisions += other.curve_subdivisions;
        self.flat_units += other.flat_units;
        self.bbox_area += other.bbox_area;
        self.bbox_span += other.bbox_span;
        self.draws += other.draws;
    }

    /// Counts one draw object whose bounding box in scene units is `bounds`.
    fn add_draw(&mut self, bounds: Rect) {
        let (width, height) = (bounds.width().max(0.0), bounds.height().max(0.0));
        if width.is_finite() && height.is_finite() {
            self.bbox_area += width * height;
            self.bbox_span += width + height;
        }
        self.draws += 1.0;
    }

    /// The load at display scale `scale`; with `target_tiles`, each draw's
    /// tile count is capped at the target's.
    fn estimate(&self, scale: f64, target_tiles: Option<u64>) -> BumpUse {
        let scale = if scale.is_finite() && scale > 0.0 {
            scale
        } else {
            1.0
        };
        let lines = self.lines + self.curve_subdivisions * scale.sqrt();
        let crossings = 2.0 * lines + self.flat_units * scale * 0.0625;
        let mut tiles =
            self.bbox_area * scale * scale / 256.0 + self.bbox_span * scale / 16.0 + self.draws;
        if let Some(target_tiles) = target_tiles {
            tiles = tiles.min(self.draws * target_tiles as f64);
        }
        BumpUse {
            lines: lines.min(u64::MAX as f64) as u64,
            crossings: crossings.min(u64::MAX as f64) as u64,
            tiles: tiles.min(u64::MAX as f64) as u64,
        }
    }
}

/// Per-path geometry totals in scene units (the recording transform is
/// already applied via `scale`).
#[derive(Clone, Copy, Default)]
struct PathMeasure {
    lines: f64,
    curve_subdivisions: f64,
    flat_units: f64,
}

impl PathMeasure {
    fn line(&mut self, from: (f64, f64), to: (f64, f64), scale: f64) {
        let d = ((to.0 - from.0).abs() + (to.1 - from.1).abs()) * scale;
        if d.is_finite() {
            self.lines += 1.0;
            self.flat_units += d;
        }
    }

    fn curve(&mut self, control_manhattan: f64, scale: f64) {
        let d = control_manhattan * scale;
        if d.is_finite() {
            self.curve_subdivisions += 2.0 * d.max(0.0).sqrt();
            self.flat_units += d;
        }
    }
}

fn measure_path(elements: &[ffi::PathElement], scale: f64) -> PathMeasure {
    let mut measure = PathMeasure::default();
    let mut first = (0.0, 0.0);
    let mut last = (0.0, 0.0);
    let mut open = false;
    for element in elements {
        let [p1, p2, p3] = element.points.map(|point| (point.x, point.y));
        match element.verb {
            render_ir::VERB_MOVE_TO => {
                if open {
                    measure.line(last, first, scale);
                }
                first = p1;
                last = first;
                open = false;
            }
            render_ir::VERB_LINE_TO => {
                measure.line(last, p1, scale);
                last = p1;
                open = true;
            }
            render_ir::VERB_CUBIC_TO => {
                let control = (p1.0 - last.0).abs()
                    + (p1.1 - last.1).abs()
                    + (p2.0 - p1.0).abs()
                    + (p2.1 - p1.1).abs()
                    + (p3.0 - p2.0).abs()
                    + (p3.1 - p2.1).abs();
                measure.curve(control, scale);
                last = p3;
                open = true;
            }
            render_ir::VERB_CLOSE => {
                measure.line(last, first, scale);
                last = first;
                open = false;
            }
            _ => {}
        }
    }
    if open {
        // Fills close open subpaths implicitly.
        measure.line(last, first, scale);
    }
    measure
}

impl SceneBuilder {
    fn transform(&self) -> Affine {
        self.transforms.last().copied().unwrap_or(Affine::IDENTITY)
    }

    fn viewport(&self) -> Rect {
        self.world_bounds
    }

    /// The measurement scale for the current recording transform.
    fn measure_scale(&self) -> f64 {
        affine_scale(self.transform())
    }

    /// Tallies one draw object with local bounds `bounds` under the current
    /// recording transform, as far as it lies within the world bounds.
    fn add_draw(&mut self, bounds: Rect) {
        let scene_bounds = self.transform().transform_rect_bbox(bounds);
        self.load
            .add_draw(scene_bounds.intersect(self.world_bounds));
    }

    /// Seals the current sub-scene once it reaches the bump-safe encoding
    /// budget — by encoded segment count, or by estimated bump-buffer load
    /// at the scale this scene was recorded for (flattened lines and tile
    /// crossings grow with zoom, so high-zoom recordings must split much
    /// finer than the encoded segment count alone suggests). The record
    /// share is far below the compose-time budget to leave headroom for the
    /// device pixel ratio, for transient camera zoom beyond the recorded
    /// scale, and for estimate error. Splitting is only sound between
    /// top-level draws: an open clip or blend group must stay within one
    /// sub-scene.
    fn split_before_append(&mut self) {
        // Vello counts every open clip and blend layer (push_layer and
        // push_clip_layer both encode a begin-clip).
        if self.scene.encoding().n_open_clips != 0 {
            return;
        }
        let seal = u64::from(self.scene.encoding().n_path_segments) >= batch_segment_budget() || {
            let capacities = BumpCapacities::size_independent();
            let bump = self.load.estimate(self.scale_hint, None);
            bump.lines >= capacities.lines / 8
                || bump.crossings >= capacities.segments / 8
                || bump.tiles >= capacities.tiles / 8
        };
        if seal {
            self.scenes.push(SubScene {
                scene: std::mem::replace(&mut self.scene, Scene::new()),
                load: std::mem::take(&mut self.load),
            });
        }
    }
}

fn begin_scene(revision: u64, world_bounds: ffi::Rect, scale_hint: f64) -> Box<SceneBuilder> {
    Box::new(SceneBuilder {
        scenes: Vec::new(),
        scene: Scene::new(),
        load: LoadTally::default(),
        scale_hint: if scale_hint.is_finite() && scale_hint > 0.0 {
            scale_hint
        } else {
            1.0
        },
        revision,
        command_count: 0,
        transforms: vec![Affine::IDENTITY],
        world_bounds: rect(world_bounds).unwrap_or(Rect::new(-1.0e9, -1.0e9, 1.0e9, 1.0e9)),
    })
}

fn scene_push_transform(scene: &mut SceneBuilder, transform: ffi::Transform) {
    scene.command_count += 1;
    if let Some(transform) = finite_transform(transform) {
        scene.transforms.push(scene.transform() * transform);
    } else {
        scene.transforms.push(scene.transform());
    }
}

fn scene_pop_transform(scene: &mut SceneBuilder) {
    scene.command_count += 1;
    if scene.transforms.len() > 1 {
        scene.transforms.pop();
    }
}

fn scene_push_clip(scene: &mut SceneBuilder, rule: ffi::FillRule, elements: &[ffi::PathElement]) {
    scene.command_count += 1;
    scene.split_before_append();
    if let Some(path) = path(elements) {
        let measure = measure_path(elements, scene.measure_scale());
        scene.load.add(LoadTally {
            lines: measure.lines,
            curve_subdivisions: measure.curve_subdivisions,
            flat_units: measure.flat_units,
            ..LoadTally::default()
        });
        scene.add_draw(path.bounding_box());
        scene
            .scene
            .push_clip_layer(fill_rule(rule), scene.transform(), &path);
    } else {
        scene.load.add_draw(Rect::ZERO);
        let empty = BezPath::new();
        scene
            .scene
            .push_clip_layer(Fill::NonZero, Affine::IDENTITY, &empty);
    }
}

fn scene_pop_clip(scene: &mut SceneBuilder) {
    scene.command_count += 1;
    scene.scene.pop_layer();
}

fn scene_push_layer(scene: &mut SceneBuilder, opacity: f64, blend: ffi::BlendMode) {
    scene.command_count += 1;
    scene.split_before_append();
    scene.load.add(LoadTally {
        lines: 4.0,
        ..LoadTally::default()
    });
    let clip = scene.viewport();
    scene.load.add_draw(clip);
    scene.scene.push_layer(
        Fill::NonZero,
        blend_mode(blend),
        opacity.clamp(0.0, 1.0) as f32,
        Affine::IDENTITY,
        &clip,
    );
}

fn scene_pop_layer(scene: &mut SceneBuilder) {
    scene.command_count += 1;
    scene.scene.pop_layer();
}

fn scene_fill_path(
    scene: &mut SceneBuilder,
    rule: ffi::FillRule,
    elements: &[ffi::PathElement],
    brush: ffi::Color,
) {
    scene.command_count += 1;
    scene.split_before_append();
    if let Some(path) = path(elements) {
        let measure = measure_path(elements, scene.measure_scale());
        scene.load.add(LoadTally {
            lines: measure.lines,
            curve_subdivisions: measure.curve_subdivisions,
            flat_units: measure.flat_units,
            ..LoadTally::default()
        });
        scene.add_draw(path.bounding_box());
        scene.scene.fill(
            fill_rule(rule),
            scene.transform(),
            color(brush, 1.0),
            None,
            &path,
        );
    }
}

fn scene_stroke_path(
    scene: &mut SceneBuilder,
    elements: &[ffi::PathElement],
    brush: ffi::Color,
    style: ffi::Stroke,
    dashes: &[f64],
    dash_offset: f64,
) {
    scene.command_count += 1;
    scene.split_before_append();
    let valid_dashes =
        dash_offset.is_finite() && dashes.iter().all(|value| value.is_finite() && *value > 0.0);
    if let (Some(path), Some(mut stroke)) = (path(elements), stroke(style))
        && valid_dashes
    {
        let scale = scene.measure_scale();
        let measure = measure_path(elements, scale);
        let width = style.width * scale;
        // Both offset sides plus join and cap fans; dashing splits the
        // stroke into capped pieces whose count follows the pattern period
        // in path units.
        let dash_period: f64 = dashes.iter().sum();
        let dash_pieces = if dash_period > 0.0 && scale > 0.0 {
            measure.flat_units / (dash_period * scale)
        } else {
            0.0
        };
        scene.load.add(LoadTally {
            lines: 4.0 * measure.lines + 4.0 * dash_pieces,
            curve_subdivisions: 2.0 * measure.curve_subdivisions,
            flat_units: 2.0 * measure.flat_units
                + (3.0 * measure.lines + 2.0 * dash_pieces) * width,
            ..LoadTally::default()
        });
        // Miter joins reach out to half the width times the miter limit.
        let reach = 0.5
            * style.width
            * if stroke.join == Join::Miter {
                stroke.miter_limit.max(std::f64::consts::SQRT_2)
            } else {
                std::f64::consts::SQRT_2
            };
        scene.add_draw(path.bounding_box().inflate(reach, reach));
        stroke.dash_pattern.extend_from_slice(dashes);
        stroke.dash_offset = dash_offset;
        scene
            .scene
            .stroke(&stroke, scene.transform(), color(brush, 1.0), None, &path);
    }
}

fn scene_fill_ellipse(scene: &mut SceneBuilder, bounds: ffi::Rect, brush: ffi::Color) {
    scene.command_count += 1;
    scene.split_before_append();
    if let Some(bounds) = rect(bounds) {
        let perimeter = 2.0 * (bounds.width() + bounds.height()) * scene.measure_scale();
        scene.load.add(LoadTally {
            lines: 4.0,
            curve_subdivisions: 4.0 * perimeter.max(0.0).sqrt(),
            flat_units: perimeter,
            ..LoadTally::default()
        });
        scene.add_draw(bounds);
        scene.scene.fill(
            Fill::NonZero,
            scene.transform(),
            color(brush, 1.0),
            None,
            &Ellipse::from_rect(bounds),
        );
    }
}

fn scene_stroke_ellipse(
    scene: &mut SceneBuilder,
    bounds: ffi::Rect,
    brush: ffi::Color,
    style: ffi::Stroke,
) {
    scene.command_count += 1;
    scene.split_before_append();
    if let (Some(bounds), Some(stroke)) = (rect(bounds), stroke(style)) {
        let scale = scene.measure_scale();
        let perimeter = 2.0 * (bounds.width() + bounds.height()) * scale;
        scene.load.add(LoadTally {
            lines: 8.0,
            curve_subdivisions: 8.0 * perimeter.max(0.0).sqrt(),
            flat_units: 2.0 * perimeter + 4.0 * style.width * scale,
            ..LoadTally::default()
        });
        scene.add_draw(bounds.inflate(0.5 * style.width, 0.5 * style.width));
        scene.scene.stroke(
            &stroke,
            scene.transform(),
            color(brush, 1.0),
            None,
            &Ellipse::from_rect(bounds),
        );
    }
}

fn new_retained_image(
    image_bytes: &[u8],
    width: u32,
    height: u32,
    stride: u32,
    alpha_type: u8,
) -> Result<Box<RetainedImage>, String> {
    let invalid = || format!("Vello rejected a {width}x{height} image with {stride} bytes per row");
    let row_bytes = width.checked_mul(4).ok_or_else(invalid)?;
    let required = usize::try_from(stride)
        .ok()
        .and_then(|stride| stride.checked_mul(usize::try_from(height).ok()?))
        .ok_or_else(invalid)?;
    if width == 0 || height == 0 || stride < row_bytes || required > image_bytes.len() {
        return Err(invalid());
    }

    let tight_length = usize::try_from(row_bytes)
        .ok()
        .and_then(|row| row.checked_mul(usize::try_from(height).ok()?))
        .ok_or_else(invalid)?;
    let mut pixels = Vec::with_capacity(tight_length);
    let stride = stride as usize;
    let row_bytes = row_bytes as usize;
    for row in 0..height as usize {
        let start = row * stride;
        pixels.extend_from_slice(&image_bytes[start..start + row_bytes]);
    }

    Ok(Box::new(RetainedImage {
        image: ImageData {
            data: Blob::from(pixels),
            format: ImageFormat::Rgba8,
            alpha_type: if alpha_type == 1 {
                ImageAlphaType::AlphaPremultiplied
            } else {
                ImageAlphaType::Alpha
            },
            width,
            height,
        },
    }))
}

fn scene_draw_image(
    scene: &mut SceneBuilder,
    retained: &RetainedImage,
    source: ffi::Rect,
    image_to_scene: ffi::Transform,
    opacity: f64,
) -> Result<(), String> {
    scene.command_count += 1;
    scene.split_before_append();
    let source = rect(source).ok_or("Vello rejected an image source rectangle")?;
    let image_to_scene =
        finite_transform(image_to_scene).ok_or("Vello rejected a non-finite image transform")?;
    if !opacity.is_finite() {
        return Err("Vello rejected a non-finite image opacity".to_owned());
    }
    let image = retained.image.clone();
    let width = image.width;
    let height = image.height;
    let source = Rect::new(
        source.x0.max(0.0),
        source.y0.max(0.0),
        source.x1.min(f64::from(width)),
        source.y1.min(f64::from(height)),
    );
    if source.width() <= 0.0 || source.height() <= 0.0 {
        return Err("Vello rejected an image source rectangle outside the image".to_owned());
    }
    let image_scale = affine_scale(scene.transform() * image_to_scene);
    scene.load.add(LoadTally {
        lines: 4.0,
        curve_subdivisions: 0.0,
        flat_units: 2.0 * (source.width() + source.height()) * image_scale,
        ..LoadTally::default()
    });
    scene.add_draw(image_to_scene.transform_rect_bbox(source));
    let brush = ImageBrush {
        image,
        sampler: ImageSampler {
            x_extend: Extend::Pad,
            y_extend: Extend::Pad,
            quality: ImageQuality::Medium,
            alpha: opacity.clamp(0.0, 1.0) as f32,
        },
    };
    scene.scene.fill(
        Fill::NonZero,
        scene.transform() * image_to_scene,
        &brush,
        None,
        &source,
    );
    Ok(())
}

fn scene_draw_line_pattern(
    scene: &mut SceneBuilder,
    rule: ffi::FillRule,
    outline: &[ffi::PathElement],
    style: ffi::LinePatternStyle,
) {
    scene.command_count += 1;
    scene.split_before_append();
    let Some(path) = path(outline) else {
        return;
    };
    if !style.angle.is_finite()
        || !style.spacing.is_finite()
        || !style.offset.is_finite()
        || !style.line_width.is_finite()
        || style.spacing <= 0.0
        || style.line_width <= 0.0
    {
        return;
    }
    let measure = measure_path(outline, scene.measure_scale());
    scene.load.add(LoadTally {
        lines: measure.lines,
        curve_subdivisions: measure.curve_subdivisions,
        flat_units: measure.flat_units,
        ..LoadTally::default()
    });
    scene.add_draw(path.bounding_box());
    if style.line_width >= style.spacing {
        scene.scene.fill(
            fill_rule(rule),
            scene.transform(),
            color(style.color, 1.0),
            None,
            &path,
        );
        return;
    }

    let coverage = (style.line_width / style.spacing).clamp(0.0, 1.0) as f32;
    let solid = color(style.color, 1.0);
    let clear = color(
        ffi::Color {
            alpha: 0,
            ..style.color
        },
        1.0,
    );
    let half = coverage * 0.5;
    let stops: [ColorStop; 6] = [
        (0.0, solid).into(),
        (half, solid).into(),
        (half, clear).into(),
        (1.0 - half, clear).into(),
        (1.0 - half, solid).into(),
        (1.0, solid).into(),
    ];
    let gradient = Gradient::new_linear((0.0, 0.0), (style.spacing, 0.0))
        .with_extend(Extend::Repeat)
        .with_stops(stops);
    let (sin_angle, cos_angle) = style.angle.sin_cos();
    let pattern_transform = Affine::new([
        sin_angle,
        cos_angle,
        cos_angle,
        -sin_angle,
        sin_angle * style.offset,
        cos_angle * style.offset,
    ]);
    scene.scene.fill(
        fill_rule(rule),
        scene.transform(),
        &gradient,
        Some(pattern_transform),
        &path,
    );
}

fn finish_scene(scene: Box<SceneBuilder>) -> Box<RetainedScene> {
    let mut scenes = scene.scenes;
    scenes.push(SubScene {
        scene: scene.scene,
        load: scene.load,
    });
    Box::new(RetainedScene {
        scenes: Arc::new(scenes),
        revision: scene.revision,
        command_count: scene.command_count,
    })
}

fn retained_scene_revision(scene: &RetainedScene) -> u64 {
    scene.revision
}

fn retained_scene_command_count(scene: &RetainedScene) -> u64 {
    scene.command_count
}

fn new_frame(header: ffi::FrameHeader) -> Box<FrameBuilder> {
    Box::new(FrameBuilder {
        header,
        passes: Vec::new(),
    })
}

fn frame_add_pass(
    frame: &mut FrameBuilder,
    scene: &RetainedScene,
    blend: ffi::BlendMode,
    opacity: f64,
    isolated: bool,
    transform: ffi::Transform,
) {
    let Some(transform) = finite_transform(transform) else {
        return;
    };
    if !opacity.is_finite() || opacity <= 0.0 {
        return;
    }
    frame.passes.push(FramePass {
        scenes: Arc::clone(&scene.scenes),
        blend,
        opacity: opacity.clamp(0.0, 1.0) as f32,
        isolated,
        transform,
    });
}

struct PreparedSurface {
    instance: wgpu::Instance,
    surface: wgpu::Surface<'static>,
}

struct SurfaceUpdate {
    state: ffi::SurfaceState,
    prepared: Option<Result<PreparedSurface, String>>,
}

enum Control {
    SetSurface(SurfaceUpdate),
    Shutdown,
}

struct RenderTexture {
    _texture: wgpu::Texture,
    view: wgpu::TextureView,
    /// `view` bound for compositing (GroupCompositor::bind_content).
    content: wgpu::BindGroup,
    width: u32,
    height: u32,
}

/// GPU faults which wgpu reports out of band: errors outside an error scope
/// (validation, out of memory) and device loss, e.g. after a Windows driver
/// reset (TDR), sleep/resume or a GPU switch. Without a handler, wgpu panics
/// on such errors. A recorded fault makes the render thread discard the
/// device so that the next frame recreates it.
#[derive(Default)]
struct GpuFault {
    failed: AtomicBool,
    message: Mutex<String>,
}

impl GpuFault {
    fn record(&self, message: String) {
        if let Ok(mut current) = self.message.lock()
            && current.is_empty()
        {
            *current = message;
        }
        self.failed.store(true, Ordering::SeqCst);
    }

    fn take(&self) -> Option<String> {
        if !self.failed.swap(false, Ordering::SeqCst) {
            return None;
        }
        Some(
            self.message
                .lock()
                .map(|mut message| std::mem::take(&mut *message))
                .unwrap_or_default(),
        )
    }
}

fn install_fault_handlers(device: &wgpu::Device) -> Arc<GpuFault> {
    let fault = Arc::new(GpuFault::default());
    let on_error = Arc::clone(&fault);
    device.on_uncaptured_error(Arc::new(move |error| {
        on_error.record(format!("wgpu error: {error}"));
    }));
    let on_lost = Arc::clone(&fault);
    device.set_device_lost_callback(move |reason, message| {
        on_lost.record(format!("wgpu device lost ({reason:?}): {message}"));
    });
    fault
}

/// The directory for persisted GPU pipeline caches, set once by the
/// presentation layer (Qt's cache location). Without it, no cache is used.
static PIPELINE_CACHE_DIR: Mutex<Option<std::path::PathBuf>> = Mutex::new(None);

fn set_pipeline_cache_dir(dir: &str) {
    if let Ok(mut current) = PIPELINE_CACHE_DIR.lock() {
        *current = (!dir.is_empty()).then(|| std::path::PathBuf::from(dir));
    }
}

fn pipeline_cache_dir() -> Option<std::path::PathBuf> {
    PIPELINE_CACHE_DIR.lock().ok()?.clone()
}

/// A wgpu pipeline cache persisted across runs (`Features::PIPELINE_CACHE`,
/// Vulkan only; Android drivers in particular leave caching to the app).
///
/// The blob is loaded from `<cache dir>/<wgpu pipeline_cache_key>` and
/// written back atomically after the first successful frame and when the
/// target is dropped, unless the device faulted.
struct PipelineCacheFile {
    cache: wgpu::PipelineCache,
    path: std::path::PathBuf,
    saved: bool,
    faulted: bool,
}

impl PipelineCacheFile {
    fn open(adapter_info: &wgpu::AdapterInfo, device: &wgpu::Device) -> Option<Self> {
        if !device.features().contains(wgpu::Features::PIPELINE_CACHE) {
            return None;
        }
        let path = pipeline_cache_dir()?.join(wgpu::util::pipeline_cache_key(adapter_info)?);
        let data = std::fs::read(&path).ok();
        // SAFETY: the data was written by `save` from `get_data` for an
        // adapter with the same `pipeline_cache_key`, the workflow wgpu
        // documents; wgpu validates the blob's header and, with `fallback`,
        // starts an empty cache instead of failing on a mismatch.
        let cache = unsafe {
            device.create_pipeline_cache(&wgpu::PipelineCacheDescriptor {
                label: Some("Mapper Vello pipeline cache"),
                data: data.as_deref(),
                fallback: true,
            })
        };
        Some(Self {
            cache,
            path,
            saved: false,
            faulted: false,
        })
    }

    fn after_frame(&mut self, succeeded: bool, faulted: bool) {
        if faulted && !self.faulted && !self.saved {
            // The device faulted before its first good frame: the loaded blob
            // may be the cause, so don't hand it to the next device.
            let _ = std::fs::remove_file(&self.path);
        }
        self.faulted |= faulted;
        if succeeded && !self.saved && !self.faulted {
            self.saved = true;
            self.save();
        }
    }

    /// Writes the cache to a temporary file and renames it over the old
    /// one, so a reader never sees a partial blob.
    fn save(&self) {
        let Some(data) = self.cache.get_data() else {
            return;
        };
        let Some(dir) = self.path.parent() else {
            return;
        };
        // Unique per write: each window's renderer, and its offscreen device,
        // may save the same adapter's cache at the same time.
        static WRITES: AtomicU64 = AtomicU64::new(0);
        let temporary = self.path.with_extension(format!(
            "tmp{}-{}",
            std::process::id(),
            WRITES.fetch_add(1, Ordering::Relaxed)
        ));
        let written = std::fs::create_dir_all(dir)
            .and_then(|()| std::fs::write(&temporary, &data))
            .and_then(|()| std::fs::rename(&temporary, &self.path));
        if written.is_err() {
            let _ = std::fs::remove_file(&temporary);
        }
    }
}

impl Drop for PipelineCacheFile {
    fn drop(&mut self) {
        if !self.faulted {
            self.save();
        }
    }
}

/// Test hook: the number of upcoming on-screen frames to fail as if the GPU
/// had faulted. Cf. inject_frame_failures().
static INJECTED_FRAME_FAILURES: AtomicU32 = AtomicU32::new(0);

fn inject_frame_failures(count: u32) {
    INJECTED_FRAME_FAILURES.store(count, Ordering::SeqCst);
}

/// Test hook: the number of upcoming surface target creations to fail, as if
/// no GPU device could be created after a fault.
static INJECTED_TARGET_FAILURES: AtomicU32 = AtomicU32::new(0);

fn inject_surface_target_failures(count: u32) {
    INJECTED_TARGET_FAILURES.store(count, Ordering::SeqCst);
}

/// Test hook: the number of upcoming surface configurations to fail, as on a
/// locked desktop.
static INJECTED_CONFIGURE_FAILURES: AtomicU32 = AtomicU32::new(0);

fn inject_surface_configure_failures(count: u32) {
    INJECTED_CONFIGURE_FAILURES.store(count, Ordering::SeqCst);
}

/// Configures the surface, reporting a refused configuration instead of
/// leaving it to the device's uncaptured-error handler.
fn configure_surface(
    surface: &wgpu::Surface<'static>,
    device: &wgpu::Device,
    config: &wgpu::SurfaceConfiguration,
) -> bool {
    if INJECTED_CONFIGURE_FAILURES
        .try_update(Ordering::SeqCst, Ordering::SeqCst, |count| {
            count.checked_sub(1)
        })
        .is_ok()
    {
        return false;
    }
    let scope = device.push_error_scope(wgpu::ErrorFilter::Validation);
    surface.configure(device, config);
    pollster::block_on(scope.pop()).is_none()
}

fn take_injected_failure() -> bool {
    INJECTED_FRAME_FAILURES
        .try_update(Ordering::SeqCst, Ordering::SeqCst, |count| {
            count.checked_sub(1)
        })
        .is_ok()
}

struct SurfaceTarget {
    _instance: wgpu::Instance,
    surface: wgpu::Surface<'static>,
    device: wgpu::Device,
    fault: Arc<GpuFault>,
    queue: wgpu::Queue,
    renderer: VelloRenderer,
    compositor: GroupCompositor,
    timer: Option<GpuTimer>,
    pipeline_cache: Option<PipelineCacheFile>,
    config: wgpu::SurfaceConfiguration,
    /// Whether the last surface configuration succeeded. A window on a locked
    /// desktop, or one being minimized, can refuse it for a while; such a
    /// surface must not be asked for a texture (wgpu panics on that).
    configured: bool,
    render_texture: Option<RenderTexture>,
    platform: u8,
    window: u64,
    display: u64,
}

struct OffscreenTarget {
    _instance: wgpu::Instance,
    device: wgpu::Device,
    fault: Arc<GpuFault>,
    queue: wgpu::Queue,
    renderer: VelloRenderer,
    compositor: GroupCompositor,
    timer: Option<GpuTimer>,
    pipeline_cache: Option<PipelineCacheFile>,
    resources: Option<OffscreenResources>,
}

const GROUP_COMPOSITE_SHADER: &str = "\
@group(0) @binding(0) var content: texture_2d<f32>;
@group(0) @binding(1) var<uniform> opacity: vec4<f32>;

@vertex
fn vs_main(@builtin(vertex_index) index: u32) -> @builtin(position) vec4<f32> {
    let x = f32(i32(index & 1u) * 4 - 1);
    let y = f32(i32(index >> 1u) * 4 - 1);
    return vec4<f32>(x, y, 0.0, 1.0);
}

@fragment
fn fs_copy(@builtin(position) position: vec4<f32>) -> @location(0) vec4<f32> {
    return textureLoad(content, vec2<i32>(position.xy), 0);
}

@fragment
fn fs_main(@builtin(position) position: vec4<f32>) -> @location(0) vec4<f32> {
    return textureLoad(content, vec2<i32>(position.xy), 0) * opacity.x;
}
";

struct GroupTexture {
    _texture: wgpu::Texture,
    view: wgpu::TextureView,
    bind_group: wgpu::BindGroup,
    width: u32,
    height: u32,
}

/// Composites vello output onto the frame, and applies a split pass's blend
/// mode and opacity while compositing its accumulated intermediate texture
/// onto the frame.
///
/// vello's fine stage stores straight (unpremultiplied) alpha. A batch
/// carrying the frame background replaces the frame pixels; any other batch
/// blends with straight-alpha source factors, onto the frame or into a group
/// texture, where the result accumulates as premultiplied color. Every pass
/// samples its source with `textureLoad` at the target pixel (sources and
/// targets have the same size), and the first pass onto a target clears it
/// in its load operation instead of in a separate pass.
///
/// A pass recorded as a single sub-scene applies blend and opacity in a
/// vello layer. Once recording splits a pass, that layer cannot span the
/// resulting submissions, so the group's content accumulates source-over in
/// an intermediate texture and this compositor applies the pass blend and
/// opacity in the fixed-function blend units instead.
///
/// Source-over composites with premultiplied-alpha blending after the
/// fragment shader scales the sample by the group opacity. Multiply follows
/// the isolated-group formula `Co = Cs·Cb + Cs·(1−αb) + Cb·(1−αs)` in two
/// fixed-function passes over the same source: the first contributes
/// `Cs·Cb + Cb·(1−αs)` while leaving the backdrop alpha in place, and the
/// second adds `Cs·(1−αb)` and resolves the union alpha
/// `αs + αb − αs·αb`.
struct GroupCompositor {
    format: wgpu::TextureFormat,
    layout: wgpu::BindGroupLayout,
    replace: wgpu::RenderPipeline,
    accumulate: wgpu::RenderPipeline,
    source_over: wgpu::RenderPipeline,
    multiply_backdrop: wgpu::RenderPipeline,
    multiply_source: wgpu::RenderPipeline,
    opacity: wgpu::Buffer,
    target: Option<GroupTexture>,
}

impl GroupCompositor {
    fn new(
        device: &wgpu::Device,
        format: wgpu::TextureFormat,
        cache: Option<&wgpu::PipelineCache>,
    ) -> Self {
        let shader = device.create_shader_module(wgpu::ShaderModuleDescriptor {
            label: Some("Mapper Vello group composite"),
            source: wgpu::ShaderSource::Wgsl(GROUP_COMPOSITE_SHADER.into()),
        });
        let layout = device.create_bind_group_layout(&wgpu::BindGroupLayoutDescriptor {
            label: Some("Mapper Vello group composite"),
            entries: &[
                wgpu::BindGroupLayoutEntry {
                    binding: 0,
                    visibility: wgpu::ShaderStages::FRAGMENT,
                    ty: wgpu::BindingType::Texture {
                        sample_type: wgpu::TextureSampleType::Float { filterable: false },
                        view_dimension: wgpu::TextureViewDimension::D2,
                        multisampled: false,
                    },
                    count: None,
                },
                wgpu::BindGroupLayoutEntry {
                    binding: 1,
                    visibility: wgpu::ShaderStages::FRAGMENT,
                    ty: wgpu::BindingType::Buffer {
                        ty: wgpu::BufferBindingType::Uniform,
                        has_dynamic_offset: false,
                        min_binding_size: wgpu::BufferSize::new(16),
                    },
                    count: None,
                },
            ],
        });
        let pipeline_layout = device.create_pipeline_layout(&wgpu::PipelineLayoutDescriptor {
            label: Some("Mapper Vello group composite"),
            bind_group_layouts: &[Some(&layout)],
            immediate_size: 0,
        });
        let pipeline =
            |label: &'static str, fragment_entry: &'static str, blend: Option<wgpu::BlendState>| {
                device.create_render_pipeline(&wgpu::RenderPipelineDescriptor {
                    label: Some(label),
                    layout: Some(&pipeline_layout),
                    vertex: wgpu::VertexState {
                        module: &shader,
                        entry_point: Some("vs_main"),
                        compilation_options: wgpu::PipelineCompilationOptions::default(),
                        buffers: &[],
                    },
                    primitive: wgpu::PrimitiveState::default(),
                    depth_stencil: None,
                    multisample: wgpu::MultisampleState::default(),
                    fragment: Some(wgpu::FragmentState {
                        module: &shader,
                        entry_point: Some(fragment_entry),
                        compilation_options: wgpu::PipelineCompilationOptions::default(),
                        targets: &[Some(wgpu::ColorTargetState {
                            format,
                            blend,
                            write_mask: wgpu::ColorWrites::ALL,
                        })],
                    }),
                    multiview_mask: None,
                    cache,
                })
            };
        let replace = pipeline("Mapper Vello batch replace", "fs_copy", None);
        let accumulate = pipeline(
            "Mapper Vello batch accumulate",
            "fs_copy",
            Some(wgpu::BlendState::ALPHA_BLENDING),
        );
        let source_over = pipeline(
            "Mapper Vello group source-over",
            "fs_main",
            Some(wgpu::BlendState::PREMULTIPLIED_ALPHA_BLENDING),
        );
        let backdrop_blend = wgpu::BlendComponent {
            src_factor: wgpu::BlendFactor::Dst,
            dst_factor: wgpu::BlendFactor::OneMinusSrcAlpha,
            operation: wgpu::BlendOperation::Add,
        };
        let multiply_backdrop = pipeline(
            "Mapper Vello group multiply backdrop",
            "fs_main",
            Some(wgpu::BlendState {
                color: backdrop_blend,
                alpha: backdrop_blend,
            }),
        );
        let source_blend = wgpu::BlendComponent {
            src_factor: wgpu::BlendFactor::OneMinusDstAlpha,
            dst_factor: wgpu::BlendFactor::One,
            operation: wgpu::BlendOperation::Add,
        };
        let multiply_source = pipeline(
            "Mapper Vello group multiply source",
            "fs_main",
            Some(wgpu::BlendState {
                color: source_blend,
                alpha: source_blend,
            }),
        );
        let opacity = device.create_buffer(&wgpu::BufferDescriptor {
            label: Some("Mapper Vello group opacity"),
            size: 16,
            usage: wgpu::BufferUsages::UNIFORM | wgpu::BufferUsages::COPY_DST,
            mapped_at_creation: false,
        });
        Self {
            format,
            layout,
            replace,
            accumulate,
            source_over,
            multiply_backdrop,
            multiply_source,
            opacity,
            target: None,
        }
    }

    fn target_view(&mut self, device: &wgpu::Device, width: u32, height: u32) -> wgpu::TextureView {
        let recreate = self
            .target
            .as_ref()
            .is_none_or(|target| target.width != width || target.height != height);
        if recreate {
            let texture = device.create_texture(&wgpu::TextureDescriptor {
                label: Some("Mapper Vello group target"),
                size: wgpu::Extent3d {
                    width,
                    height,
                    depth_or_array_layers: 1,
                },
                mip_level_count: 1,
                sample_count: 1,
                dimension: wgpu::TextureDimension::D2,
                format: self.format,
                usage: wgpu::TextureUsages::RENDER_ATTACHMENT
                    | wgpu::TextureUsages::TEXTURE_BINDING,
                view_formats: &[],
                texture_binding_view_dimension: None,
            });
            let view = texture.create_view(&wgpu::TextureViewDescriptor::default());
            let bind_group = self.bind_content(device, &view);
            self.target = Some(GroupTexture {
                _texture: texture,
                view,
                bind_group,
                width,
                height,
            });
        }
        self.target
            .as_ref()
            .expect("group target exists")
            .view
            .clone()
    }

    /// Binds a same-size source texture (vello output or a group texture)
    /// for compositing.
    fn bind_content(&self, device: &wgpu::Device, view: &wgpu::TextureView) -> wgpu::BindGroup {
        device.create_bind_group(&wgpu::BindGroupDescriptor {
            label: Some("Mapper Vello composite source"),
            layout: &self.layout,
            entries: &[
                wgpu::BindGroupEntry {
                    binding: 0,
                    resource: wgpu::BindingResource::TextureView(view),
                },
                wgpu::BindGroupEntry {
                    binding: 1,
                    resource: self.opacity.as_entire_binding(),
                },
            ],
        })
    }

    /// Composites a vello batch (`content`, straight alpha) onto `output`:
    /// replacing its pixels when the batch carries the frame background,
    /// blending source-over otherwise.
    #[allow(clippy::too_many_arguments)]
    fn composite_batch(
        &self,
        device: &wgpu::Device,
        queue: &wgpu::Queue,
        content: &wgpu::BindGroup,
        output: &wgpu::TextureView,
        load: wgpu::LoadOp<wgpu::Color>,
        replace: bool,
        timestamp_writes: Option<wgpu::RenderPassTimestampWrites<'_>>,
    ) {
        let pipeline = if replace {
            &self.replace
        } else {
            &self.accumulate
        };
        self.draw(
            device,
            queue,
            "Mapper Vello batch composite",
            output,
            load,
            content,
            &[pipeline],
            timestamp_writes,
        );
    }

    /// Composites the group texture onto `output` with the pass blend mode
    /// and opacity.
    #[allow(clippy::too_many_arguments)]
    fn composite(
        &self,
        device: &wgpu::Device,
        queue: &wgpu::Queue,
        output: &wgpu::TextureView,
        load: wgpu::LoadOp<wgpu::Color>,
        blend: ffi::BlendMode,
        opacity: f32,
        timestamp_writes: Option<wgpu::RenderPassTimestampWrites<'_>>,
    ) {
        let target = self.target.as_ref().expect("group target exists");
        let mut opacity_data = [0u8; 16];
        opacity_data[..4].copy_from_slice(&opacity.clamp(0.0, 1.0).to_le_bytes());
        queue.write_buffer(&self.opacity, 0, &opacity_data);
        let pipelines: &[&wgpu::RenderPipeline] = if blend == ffi::BlendMode::Multiply {
            &[&self.multiply_backdrop, &self.multiply_source]
        } else {
            &[&self.source_over]
        };
        self.draw(
            device,
            queue,
            "Mapper Vello group composite",
            output,
            load,
            &target.bind_group,
            pipelines,
            timestamp_writes,
        );
    }

    /// Submits one render pass over `output` drawing `content` once per
    /// pipeline.
    #[allow(clippy::too_many_arguments)]
    fn draw(
        &self,
        device: &wgpu::Device,
        queue: &wgpu::Queue,
        label: &'static str,
        output: &wgpu::TextureView,
        load: wgpu::LoadOp<wgpu::Color>,
        content: &wgpu::BindGroup,
        pipelines: &[&wgpu::RenderPipeline],
        timestamp_writes: Option<wgpu::RenderPassTimestampWrites<'_>>,
    ) {
        let mut encoder =
            device.create_command_encoder(&wgpu::CommandEncoderDescriptor { label: Some(label) });
        {
            let mut pass = encoder.begin_render_pass(&wgpu::RenderPassDescriptor {
                label: Some(label),
                color_attachments: &[Some(wgpu::RenderPassColorAttachment {
                    view: output,
                    depth_slice: None,
                    resolve_target: None,
                    ops: wgpu::Operations {
                        load,
                        store: wgpu::StoreOp::Store,
                    },
                })],
                depth_stencil_attachment: None,
                timestamp_writes,
                occlusion_query_set: None,
                multiview_mask: None,
            });
            pass.set_bind_group(0, content, &[]);
            for pipeline in pipelines {
                pass.set_pipeline(pipeline);
                pass.draw(0..3, 0..1);
            }
        }
        queue.submit(Some(encoder.finish()));
    }
}

struct OffscreenResources {
    texture: wgpu::Texture,
    view: wgpu::TextureView,
    _render_texture: wgpu::Texture,
    render_view: wgpu::TextureView,
    render_content: wgpu::BindGroup,
    buffer: wgpu::Buffer,
    width: u32,
    height: u32,
    unpadded_bytes_per_row: u32,
    padded_bytes_per_row: u32,
}

pub struct Renderer {
    control_tx: Sender<Control>,
    frame_tx: Sender<Box<FrameBuilder>>,
    frame_replace_rx: Receiver<Box<FrameBuilder>>,
    offscreen_tx: Sender<OffscreenRequest>,
    /// Lets a caller drop its own queued request once the render thread is
    /// gone; queued messages outlive the thread's receiver.
    offscreen_drain_rx: Receiver<OffscreenRequest>,
    /// False once the render thread has exited, including by unwinding. From
    /// then on nothing writes into an offscreen caller's buffer.
    alive: Arc<AtomicBool>,
    result_rx: Receiver<ffi::FrameResult>,
    last_error: Arc<Mutex<String>>,
    prepared_descriptor: Arc<Mutex<Option<(u8, u64, u64)>>>,
    thread: Mutex<Option<thread::JoinHandle<()>>>,
}

fn raw_handle(value: u64) -> Option<std::ptr::NonNull<std::ffi::c_void>> {
    std::ptr::NonNull::new(value as *mut std::ffi::c_void)
}

fn surface_handles(
    state: ffi::SurfaceState,
) -> Result<(Option<RawDisplayHandle>, RawWindowHandle), String> {
    match state.platform {
        PLATFORM_APPKIT => {
            let view = raw_handle(state.window).ok_or("AppKit surface has no NSView")?;
            Ok((
                Some(AppKitDisplayHandle::new().into()),
                AppKitWindowHandle::new(view).into(),
            ))
        }
        PLATFORM_WIN32 => {
            let hwnd =
                NonZeroIsize::new(state.window as isize).ok_or("Win32 surface has no HWND")?;
            Ok((
                Some(WindowsDisplayHandle::new().into()),
                Win32WindowHandle::new(hwnd).into(),
            ))
        }
        PLATFORM_ANDROID_NDK => {
            let window = raw_handle(state.window).ok_or("Android surface has no ANativeWindow")?;
            Ok((
                Some(AndroidDisplayHandle::new().into()),
                AndroidNdkWindowHandle::new(window).into(),
            ))
        }
        PLATFORM_UIKIT => {
            let view = raw_handle(state.window).ok_or("UIKit surface has no UIView")?;
            Ok((
                Some(UiKitDisplayHandle::new().into()),
                UiKitWindowHandle::new(view).into(),
            ))
        }
        PLATFORM_WAYLAND => {
            let display = raw_handle(state.display).ok_or("Wayland surface has no wl_display")?;
            let surface = raw_handle(state.window).ok_or("Wayland surface has no wl_surface")?;
            Ok((
                Some(WaylandDisplayHandle::new(display).into()),
                WaylandWindowHandle::new(surface).into(),
            ))
        }
        PLATFORM_XCB => {
            let connection = raw_handle(state.display);
            let window =
                NonZeroU32::new(state.window as u32).ok_or("XCB surface has no xcb_window_t")?;
            Ok((
                Some(XcbDisplayHandle::new(connection, 0).into()),
                XcbWindowHandle::new(window).into(),
            ))
        }
        _ => Err("unsupported Qt native surface platform".to_owned()),
    }
}

fn platform_backends(platform: u8) -> wgpu::Backends {
    match platform {
        PLATFORM_APPKIT | PLATFORM_UIKIT => wgpu::Backends::METAL,
        PLATFORM_WIN32 => wgpu::Backends::DX12,
        PLATFORM_ANDROID_NDK | PLATFORM_WAYLAND | PLATFORM_XCB => wgpu::Backends::VULKAN,
        _ => wgpu::Backends::PRIMARY,
    }
}

fn instance_descriptor(platform_defaults: wgpu::Backends) -> wgpu::InstanceDescriptor {
    let mut descriptor = wgpu::InstanceDescriptor::new_without_display_handle_from_env();
    descriptor.backends &= platform_defaults;
    descriptor
}

async fn request_adapter<'a>(
    instance: &wgpu::Instance,
    compatible_surface: Option<&'a wgpu::Surface<'a>>,
) -> Result<wgpu::Adapter, wgpu::RequestAdapterError> {
    if std::env::var_os("WGPU_ADAPTER_NAME").is_some() {
        return wgpu::util::initialize_adapter_from_env(instance, compatible_surface).await;
    }

    instance
        .request_adapter(&wgpu::RequestAdapterOptions {
            power_preference: wgpu::PowerPreference::HighPerformance,
            force_fallback_adapter: false,
            compatible_surface,
            apply_limit_buckets: false,
        })
        .await
}

fn device_descriptor(adapter: &wgpu::Adapter) -> wgpu::DeviceDescriptor<'static> {
    let adapter_limits = adapter.limits();
    let mut required_limits = wgpu::Limits::default();
    required_limits.max_inter_stage_shader_variables = required_limits
        .max_inter_stage_shader_variables
        .min(adapter_limits.max_inter_stage_shader_variables);
    // Pass timestamps only: TIMESTAMP_QUERY_INSIDE_ENCODERS is unavailable
    // on Apple GPUs, and the default device requests no optional feature.
    let mut required_features = wgpu::Features::empty();
    if gpu_timing_requested() && adapter.features().contains(wgpu::Features::TIMESTAMP_QUERY) {
        required_features |= wgpu::Features::TIMESTAMP_QUERY;
    }
    if pipeline_cache_dir().is_some() && adapter.features().contains(wgpu::Features::PIPELINE_CACHE)
    {
        required_features |= wgpu::Features::PIPELINE_CACHE;
    }
    // Offscreen readback can then copy tightly packed rows (wgpu 31).
    if adapter
        .features()
        .contains(wgpu::Features::UNRESTRICTED_BYTES_PER_ROW)
    {
        required_features |= wgpu::Features::UNRESTRICTED_BYTES_PER_ROW;
    }
    wgpu::DeviceDescriptor {
        label: Some("Mapper Vello device"),
        required_features,
        required_limits,
        experimental_features: wgpu::ExperimentalFeatures::disabled(),
        memory_hints: wgpu::MemoryHints::Performance,
        trace: wgpu::Trace::Off,
        default_queue: wgpu::QueueDescriptor { label: None },
    }
}

fn presentation_format(formats: &[wgpu::TextureFormat]) -> Option<wgpu::TextureFormat> {
    formats.iter().copied().find(|format| {
        matches!(
            format,
            wgpu::TextureFormat::Rgba8Unorm | wgpu::TextureFormat::Bgra8Unorm
        )
    })
}

fn prepare_surface(state: ffi::SurfaceState) -> Result<PreparedSurface, String> {
    if state.phase != SURFACE_EXPOSED || state.width == 0 || state.height == 0 {
        return Err("surface is not exposed at a nonzero size".to_owned());
    }
    let (raw_display_handle, raw_window_handle) = surface_handles(state)?;
    let instance = wgpu::Instance::new(instance_descriptor(platform_backends(state.platform)));
    let surface = unsafe {
        instance
            .create_surface_unsafe(wgpu::SurfaceTargetUnsafe::RawHandle {
                raw_display_handle,
                raw_window_handle,
            })
            .map_err(|error| format!("wgpu surface creation failed: {error}"))?
    };
    Ok(PreparedSurface { instance, surface })
}

fn create_surface_target(
    state: ffi::SurfaceState,
    prepared: PreparedSurface,
) -> Result<SurfaceTarget, String> {
    let PreparedSurface { instance, surface } = prepared;
    let adapter = pollster::block_on(request_adapter(&instance, Some(&surface)))
        .map_err(|error| format!("no compatible wgpu adapter: {error}"))?;
    let adapter_info = adapter.get_info();
    let (device, queue) = pollster::block_on(adapter.request_device(&device_descriptor(&adapter)))
        .map_err(|error| {
            format!(
                "wgpu device creation failed on {} ({:?}, {:?}): {error}",
                adapter_info.name, adapter_info.backend, adapter_info.device_type
            )
        })?;
    let fault = install_fault_handlers(&device);
    let pipeline_cache = PipelineCacheFile::open(&adapter_info, &device);
    let capabilities = surface.get_capabilities(&adapter);
    let format = presentation_format(&capabilities.formats)
        .ok_or("wgpu surface has no supported non-sRGB 8-bit presentation format")?;
    let mut config = surface
        .get_default_config(&adapter, state.width, state.height)
        .ok_or("wgpu surface has no supported default configuration")?;
    config.usage = wgpu::TextureUsages::RENDER_ATTACHMENT;
    config.format = format;
    if capabilities
        .present_modes
        .contains(&wgpu::PresentMode::Fifo)
    {
        config.present_mode = wgpu::PresentMode::Fifo;
    }
    config.alpha_mode = capabilities
        .alpha_modes
        .iter()
        .copied()
        .find(|mode| *mode == wgpu::CompositeAlphaMode::Opaque)
        .unwrap_or(wgpu::CompositeAlphaMode::Auto);
    config.desired_maximum_frame_latency = 2;
    let configured = configure_surface(&surface, &device, &config);
    let renderer = VelloRenderer::new(
        &device,
        RendererOptions {
            antialiasing_support: AaSupport::area_only(),
            pipeline_cache: pipeline_cache.as_ref().map(|file| file.cache.clone()),
            ..RendererOptions::default()
        },
    )
    .map_err(|error| format!("Vello renderer creation failed: {error}"))?;
    let compositor = GroupCompositor::new(
        &device,
        config.format,
        pipeline_cache.as_ref().map(|file| &file.cache),
    );
    let timer = GpuTimer::new(&device, &queue, "surface", Duration::from_secs(1));
    Ok(SurfaceTarget {
        _instance: instance,
        surface,
        device,
        fault,
        queue,
        renderer,
        compositor,
        timer,
        pipeline_cache,
        config,
        configured,
        render_texture: None,
        platform: state.platform,
        window: state.window,
        display: state.display,
    })
}

fn create_offscreen_target() -> Result<OffscreenTarget, String> {
    let instance = wgpu::Instance::new(instance_descriptor(wgpu::Backends::PRIMARY));
    let adapter = pollster::block_on(request_adapter(&instance, None))
        .map_err(|error| format!("no headless wgpu adapter: {error}"))?;
    let adapter_info = adapter.get_info();
    let (device, queue) = pollster::block_on(adapter.request_device(&device_descriptor(&adapter)))
        .map_err(|error| {
            format!(
                "headless wgpu device creation failed on {} ({:?}, {:?}): {error}",
                adapter_info.name, adapter_info.backend, adapter_info.device_type
            )
        })?;
    let fault = install_fault_handlers(&device);
    let pipeline_cache = PipelineCacheFile::open(&adapter_info, &device);
    let renderer = VelloRenderer::new(
        &device,
        RendererOptions {
            antialiasing_support: AaSupport::area_only(),
            pipeline_cache: pipeline_cache.as_ref().map(|file| file.cache.clone()),
            ..RendererOptions::default()
        },
    )
    .map_err(|error| format!("headless Vello renderer creation failed: {error}"))?;
    let compositor = GroupCompositor::new(
        &device,
        wgpu::TextureFormat::Rgba8Unorm,
        pipeline_cache.as_ref().map(|file| &file.cache),
    );
    let timer = GpuTimer::new(&device, &queue, "offscreen", Duration::ZERO);
    Ok(OffscreenTarget {
        _instance: instance,
        device,
        fault,
        queue,
        renderer,
        compositor,
        timer,
        pipeline_cache,
        resources: None,
    })
}

impl SurfaceTarget {
    fn matches(&self, state: ffi::SurfaceState) -> bool {
        self.platform == state.platform
            && self.window == state.window
            && self.display == state.display
    }

    fn resize(&mut self, width: u32, height: u32) {
        let width = width.max(1);
        let height = height.max(1);
        if self.configured && self.config.width == width && self.config.height == height {
            return;
        }
        if self.config.width != width || self.config.height != height {
            self.render_texture = None;
        }
        self.config.width = width;
        self.config.height = height;
        self.configure();
    }

    fn configure(&mut self) -> bool {
        self.configured = configure_surface(&self.surface, &self.device, &self.config);
        self.configured
    }

    fn render_texture(&mut self, width: u32, height: u32) -> &RenderTexture {
        let recreate = self
            .render_texture
            .as_ref()
            .map(|texture| texture.width != width || texture.height != height)
            .unwrap_or(true);
        if recreate {
            let texture = self.device.create_texture(&wgpu::TextureDescriptor {
                label: Some("Mapper Vello frame target"),
                size: wgpu::Extent3d {
                    width,
                    height,
                    depth_or_array_layers: 1,
                },
                mip_level_count: 1,
                sample_count: 1,
                dimension: wgpu::TextureDimension::D2,
                format: wgpu::TextureFormat::Rgba8Unorm,
                usage: wgpu::TextureUsages::STORAGE_BINDING | wgpu::TextureUsages::TEXTURE_BINDING,
                view_formats: &[],
                texture_binding_view_dimension: None,
            });
            let view = texture.create_view(&wgpu::TextureViewDescriptor::default());
            let content = self.compositor.bind_content(&self.device, &view);
            self.render_texture = Some(RenderTexture {
                _texture: texture,
                view,
                content,
                width,
                height,
            });
        }
        self.render_texture.as_ref().expect("frame target exists")
    }
}

fn publish_result(
    tx: &Sender<ffi::FrameResult>,
    replace_rx: &Receiver<ffi::FrameResult>,
    result: ffi::FrameResult,
) {
    match tx.try_send(result) {
        Ok(()) => {}
        Err(TrySendError::Full(result)) => {
            let _ = replace_rx.try_recv();
            let _ = tx.try_send(result);
        }
        Err(TrySendError::Disconnected(_)) => {}
    }
}

fn set_error(last_error: &Mutex<String>, message: impl Into<String>) {
    if let Ok(mut error) = last_error.lock() {
        *error = message.into();
    }
}

fn frame_result(frame: &FrameBuilder, status: u8) -> ffi::FrameResult {
    ffi::FrameResult {
        frame_id: frame.header.frame_id,
        revision: frame.header.revision,
        surface_sequence: frame.header.surface_sequence,
        status,
        scene_count: frame.passes.len().min(u32::MAX as usize) as u32,
    }
}

/// vello 0.9 sizes several GPU bump buffers with fixed capacities that were
/// "hand picked to accommodate the vello test scenes" (vello_encoding
/// config.rs). A whole-basemap frame overflows them, and the overflow is
/// silent: the affected stages bail and the output stays blank while the
/// render still reports success. Recording splits every retained scene into
/// sub-scenes below this encoded segment count, and rendering combines them
/// into batches bounded by it, so no single vello submission approaches
/// those capacities. Batches render over a transparent base and are
/// composited onto the target with straight-alpha source-over blending
/// (vello stores unpremultiplied output), which is exactly how the passes
/// would combine inside one scene.
const BATCH_ENCODED_SEGMENT_BUDGET: u64 = 250_000;

/// The active budget: the compiled default, or the `MAPPER_VELLO_SEGMENT_BUDGET`
/// environment override for diagnosing suspected bump overflows and for
/// forcing the split machinery onto small scenes in tests.
fn batch_segment_budget() -> u64 {
    use std::sync::OnceLock;
    static BUDGET: OnceLock<u64> = OnceLock::new();
    *BUDGET.get_or_init(|| {
        std::env::var("MAPPER_VELLO_SEGMENT_BUDGET")
            .ok()
            .and_then(|value| value.parse().ok())
            .filter(|value| *value > 0)
            .unwrap_or(BATCH_ENCODED_SEGMENT_BUDGET)
    })
}

/// One bump-safe unit of frame rendering.
///
/// A `Batch` is submitted to vello directly and composited onto the frame
/// with source-over. A `Group` is one pass which must composite against the
/// whole accumulated frame: every pass with a non-source-over blend mode
/// (inside a batch it would only see that batch's content as its backdrop),
/// and every pass whose recording was split across several sub-scenes while
/// its opacity must apply to the content as a whole. The group's batches
/// accumulate in an intermediate texture first, and the pass blend and
/// opacity apply when that texture is composited onto the frame.
enum RenderStep {
    Batch(Box<Scene>),
    Group {
        batches: Vec<Scene>,
        blend: ffi::BlendMode,
        opacity: f32,
    },
}

/// Words of vello's per-tile command list (`ptcl`) reserved up front for
/// every target tile (`PTCL_INITIAL_ALLOC` in vello_shaders
/// shader/shared/ptcl.wgsl); only the remainder of the buffer serves the
/// tiles whose commands overflow that reservation.
const PTCL_INITIAL_ALLOC: u64 = 64;

/// Estimated ptcl words per tile a draw object covers: a fill command takes
/// four words, a color two, and clips and spill jumps add more.
const PTCL_WORDS_PER_DRAW_TILE: u64 = 6;

/// vello's bump-buffer capacities for one render target, read from vello's
/// own render configuration (`BufferSizes::new`, "hand picked to accommodate
/// the vello test scenes") instead of copies.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct BumpCapacities {
    lines: u64,
    segments: u64,
    tiles: u64,
    /// The number of 16×16 pixel tiles of the target.
    target_tiles: u64,
    /// The ptcl words left for overflowing tiles after the per-tile
    /// reservation; zero when the target alone exhausts the buffer.
    ptcl_dynamic: u64,
}

impl BumpCapacities {
    fn for_target(width: u32, height: u32) -> Self {
        use vello::low_level::vello_encoding::{Layout, RenderConfig};
        let config = RenderConfig::new(
            &Layout::default(),
            width.max(1),
            height.max(1),
            &Color::TRANSPARENT,
        );
        let sizes = &config.buffer_sizes;
        let target_tiles =
            u64::from(config.gpu.width_in_tiles) * u64::from(config.gpu.height_in_tiles);
        Self {
            lines: u64::from(sizes.lines.len()),
            segments: u64::from(sizes.segments.len()),
            tiles: u64::from(sizes.tiles.len()),
            target_tiles,
            ptcl_dynamic: u64::from(sizes.ptcl.len())
                .saturating_sub(target_tiles.saturating_mul(PTCL_INITIAL_ALLOC)),
        }
    }

    /// The capacities which do not depend on the target size, for
    /// record-time splitting.
    fn size_independent() -> Self {
        use std::sync::OnceLock;
        static CAPACITIES: OnceLock<BumpCapacities> = OnceLock::new();
        *CAPACITIES.get_or_init(|| Self::for_target(1, 1))
    }

    /// The ptcl budget for content. A target whose per-tile reservation
    /// alone exhausts the buffer cannot be helped by smaller batches, so
    /// the term is dropped (with a warning) rather than splitting every
    /// sub-scene into its own submission.
    fn ptcl_budget(&self) -> u64 {
        if self.ptcl_dynamic == 0 {
            u64::MAX
        } else {
            self.ptcl_dynamic
        }
    }
}

fn warn_oversized_target(width: u32, height: u32) {
    static WARNED: AtomicBool = AtomicBool::new(false);
    if !WARNED.swap(true, Ordering::Relaxed) {
        eprintln!(
            "Mapper Vello: a {width}x{height} render target needs more per-tile command \
             space than vello allocates; its render may be silently incomplete"
        );
    }
}

/// Bump-buffer load of one prospective vello submission.
///
/// The encoded segment count is transform-independent, but the flattened
/// line count and especially the line-to-tile-crossing count grow with the
/// display scale: zooming far into a map overflows the fixed capacities even
/// though the encoded segment count per submission stays modest.
#[derive(Clone, Copy, Default)]
struct BatchLoad {
    encoded_segments: u64,
    lines: u64,
    crossings: u64,
    tiles: u64,
    ptcl: u64,
}

impl BatchLoad {
    fn of(sub_scene: &SubScene, transform: Affine, capacities: &BumpCapacities) -> Self {
        let bump = sub_scene
            .load
            .estimate(affine_scale(transform), Some(capacities.target_tiles));
        Self {
            encoded_segments: u64::from(sub_scene.scene.encoding().n_path_segments),
            lines: bump.lines,
            crossings: bump.crossings,
            tiles: bump.tiles,
            ptcl: bump.tiles.saturating_mul(PTCL_WORDS_PER_DRAW_TILE),
        }
    }

    /// Adds a compose-time layer covering the whole target.
    fn add_viewport_layer(&mut self, capacities: &BumpCapacities) {
        self.tiles = self.tiles.saturating_add(capacities.target_tiles);
        self.ptcl = self.ptcl.saturating_add(
            capacities
                .target_tiles
                .saturating_mul(PTCL_WORDS_PER_DRAW_TILE),
        );
    }

    fn add(&mut self, other: Self) {
        self.encoded_segments = self.encoded_segments.saturating_add(other.encoded_segments);
        self.lines = self.lines.saturating_add(other.lines);
        self.crossings = self.crossings.saturating_add(other.crossings);
        self.tiles = self.tiles.saturating_add(other.tiles);
        self.ptcl = self.ptcl.saturating_add(other.ptcl);
    }

    /// Whether adding `other` would push one submission beyond the safe
    /// share of any bump buffer.
    fn saturated_by(&self, other: Self, capacities: &BumpCapacities) -> bool {
        self.encoded_segments.saturating_add(other.encoded_segments) > batch_segment_budget()
            || self.lines.saturating_add(other.lines) > capacities.lines / 2
            || self.crossings.saturating_add(other.crossings) > capacities.segments / 2
            || self.tiles.saturating_add(other.tiles) > capacities.tiles / 2
            || self.ptcl.saturating_add(other.ptcl) > capacities.ptcl_budget() / 2
    }

    /// Whether this load alone risks the silent overflow. Only an
    /// indivisible unit — a single draw or one clip/blend group — reaches
    /// this despite the record-time split.
    fn over_capacity(&self, capacities: &BumpCapacities) -> bool {
        self.encoded_segments > 2 * batch_segment_budget()
            || self.lines > capacities.lines
            || self.crossings > capacities.segments
            || self.tiles > capacities.tiles
            || self.ptcl > capacities.ptcl_budget()
    }
}

fn warn_over_capacity_scene(load: BatchLoad) {
    use std::sync::atomic::{AtomicU64, Ordering};
    static MAX_WARNED: AtomicU64 = AtomicU64::new(0);
    let worst = load
        .encoded_segments
        .max(load.lines)
        .max(load.crossings)
        .max(load.tiles);
    if worst > MAX_WARNED.fetch_max(worst, Ordering::Relaxed) {
        eprintln!(
            "Mapper Vello: an indivisible scene unit ({} encoded path segments, \
             estimated {} lines, {} tile crossings and {} bounding-box tiles at the \
             current zoom) exceeds a fixed GPU bump capacity; its render may be \
             silently incomplete",
            load.encoded_segments, load.lines, load.crossings, load.tiles,
        );
    }
}

fn compose_steps(frame: &FrameBuilder) -> Result<Vec<RenderStep>, &'static str> {
    finite_transform(frame.header.world_to_surface).ok_or("frame camera is not finite")?;
    let capacities = BumpCapacities::for_target(frame.header.width, frame.header.height);
    if capacities.ptcl_dynamic == 0 {
        warn_oversized_target(frame.header.width, frame.header.height);
    }
    let viewport = Rect::new(
        0.0,
        0.0,
        f64::from(frame.header.width),
        f64::from(frame.header.height),
    );
    let mut steps = Vec::new();
    let mut scene = Scene::new();
    let mut batch_load = BatchLoad::default();
    let mut batch_appends: usize = 0;
    for pass in &frame.passes {
        // A non-source-over blend reads its backdrop, which must be the
        // whole accumulated frame — inside a batch it would only see the
        // content of that batch. Opacity applies to the pass content as a
        // whole, so it stays inline only while the content is one scene.
        let composited = pass.blend != ffi::BlendMode::SourceOver
            || (pass.opacity < 1.0 && pass.scenes.len() > 1);
        if composited {
            if batch_appends > 0 {
                steps.push(RenderStep::Batch(Box::new(std::mem::replace(
                    &mut scene,
                    Scene::new(),
                ))));
                batch_load = BatchLoad::default();
                batch_appends = 0;
            }
            let mut batches = Vec::new();
            let mut group_scene = Scene::new();
            let mut group_load = BatchLoad::default();
            let mut group_appends: usize = 0;
            for sub_scene in pass.scenes.iter() {
                let load = BatchLoad::of(sub_scene, pass.transform, &capacities);
                if load.over_capacity(&capacities) {
                    warn_over_capacity_scene(load);
                }
                if group_appends > 0 && group_load.saturated_by(load, &capacities) {
                    batches.push(std::mem::replace(&mut group_scene, Scene::new()));
                    group_load = BatchLoad::default();
                    group_appends = 0;
                }
                group_scene.append(&sub_scene.scene, Some(pass.transform));
                group_load.add(load);
                group_appends += 1;
            }
            if group_appends > 0 || batches.is_empty() {
                batches.push(group_scene);
            }
            steps.push(RenderStep::Group {
                batches,
                blend: pass.blend,
                opacity: pass.opacity,
            });
            continue;
        }
        // Isolation without blend or opacity composites as plain source-over,
        // so sub-scenes of such a pass may flatten into shared batches.
        let wrap = pass.isolated || pass.opacity < 1.0;
        for sub_scene in pass.scenes.iter() {
            let mut load = BatchLoad::of(sub_scene, pass.transform, &capacities);
            if wrap {
                load.add_viewport_layer(&capacities);
            }
            if load.over_capacity(&capacities) {
                warn_over_capacity_scene(load);
            }
            if batch_appends > 0 && batch_load.saturated_by(load, &capacities) {
                steps.push(RenderStep::Batch(Box::new(std::mem::replace(
                    &mut scene,
                    Scene::new(),
                ))));
                batch_load = BatchLoad::default();
                batch_appends = 0;
            }
            if wrap {
                scene.push_layer(
                    Fill::NonZero,
                    blend_mode(pass.blend),
                    pass.opacity,
                    Affine::IDENTITY,
                    &viewport,
                );
            }
            scene.append(&sub_scene.scene, Some(pass.transform));
            if wrap {
                scene.pop_layer();
            }
            batch_load.add(load);
            batch_appends += 1;
        }
    }
    if batch_appends > 0 || steps.is_empty() {
        steps.push(RenderStep::Batch(Box::new(scene)));
    }
    Ok(steps)
}

fn acquire_surface_texture(target: &mut SurfaceTarget) -> Result<wgpu::SurfaceTexture, u8> {
    use wgpu::CurrentSurfaceTexture as Current;
    // An unconfigured surface is temporarily unavailable (e.g. a locked
    // desktop), not a fault: retry later rather than recreating the device.
    if !target.configured && !target.configure() {
        return Err(FRAME_TARGET_UNAVAILABLE);
    }
    match target.surface.get_current_texture() {
        Current::Success(texture) | Current::Suboptimal(texture) => Ok(texture),
        Current::Outdated => {
            if !target.configure() {
                return Err(FRAME_TARGET_UNAVAILABLE);
            }
            match target.surface.get_current_texture() {
                Current::Success(texture) | Current::Suboptimal(texture) => Ok(texture),
                Current::Lost | Current::Outdated | Current::Validation => Err(FRAME_SURFACE_LOST),
                Current::Timeout | Current::Occluded => Err(FRAME_TARGET_UNAVAILABLE),
            }
        }
        Current::Lost | Current::Validation => Err(FRAME_SURFACE_LOST),
        Current::Timeout | Current::Occluded => Err(FRAME_TARGET_UNAVAILABLE),
    }
}

fn clear_color(value: ffi::Color) -> wgpu::Color {
    wgpu::Color {
        r: f64::from(value.red) / 65535.0,
        g: f64::from(value.green) / 65535.0,
        b: f64::from(value.blue) / 65535.0,
        a: f64::from(value.alpha) / 65535.0,
    }
}

/// Whether `MAPPER_GPU_TIMING` asks for GPU timestamp logging. Read once;
/// without it, devices request no timestamp feature and no timer exists.
fn gpu_timing_requested() -> bool {
    use std::sync::OnceLock;
    static REQUESTED: OnceLock<bool> = OnceLock::new();
    *REQUESTED.get_or_init(|| {
        std::env::var_os("MAPPER_GPU_TIMING").is_some_and(|value| !value.is_empty() && value != "0")
    })
}

/// What the GPU did between one timestamp and the previous one.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum TimingSpan {
    /// The first timestamp of a frame.
    Start,
    /// A vello `render_to_texture` submission (including any GPU idle time
    /// while the CPU encoded it).
    Vello,
    /// Nothing recorded: gaps between our own passes.
    Gap,
    /// A background or group clear pass.
    Clear,
    /// Compositing a vello batch or a group onto its destination.
    Composite,
}

/// Per-frame GPU time per span kind, from resolved timestamps.
#[derive(Clone, Debug, Default, PartialEq)]
struct TimingSummary {
    total_ms: f64,
    vello_ms: Vec<f64>,
    clear_ms: f64,
    composite_ms: f64,
    gap_ms: f64,
    /// Timestamps earlier than their predecessor; their spans count as zero.
    non_monotonic: usize,
}

/// Splits resolved timestamp ticks into spans: `spans[i]` names the work
/// between timestamp `i - 1` and timestamp `i`.
fn summarize_timestamps(spans: &[TimingSpan], ticks: &[u64], period_ns: f64) -> TimingSummary {
    let count = spans.len().min(ticks.len());
    let mut summary = TimingSummary::default();
    let to_ms = |ticks: u64| ticks as f64 * period_ns / 1.0e6;
    for index in 1..count {
        let (from, to) = (ticks[index - 1], ticks[index]);
        if to < from {
            summary.non_monotonic += 1;
        }
        let delta = to_ms(to.saturating_sub(from));
        match spans[index] {
            TimingSpan::Vello => summary.vello_ms.push(delta),
            TimingSpan::Clear => summary.clear_ms += delta,
            TimingSpan::Composite => summary.composite_ms += delta,
            TimingSpan::Gap | TimingSpan::Start => summary.gap_ms += delta,
        }
    }
    if count >= 2 {
        summary.total_ms = to_ms(ticks[count - 1].saturating_sub(ticks[0]));
    }
    summary
}

/// Batching shape of one frame, logged with its GPU time.
#[derive(Clone, Copy, Debug, Default)]
struct FrameShape {
    width: u32,
    height: u32,
    sub_scenes: usize,
    batches: usize,
    groups: usize,
    group_batches: usize,
}

impl FrameShape {
    fn of(frame: &FrameBuilder, steps: &[RenderStep], width: u32, height: u32) -> Self {
        let mut shape = Self {
            width,
            height,
            sub_scenes: frame.passes.iter().map(|pass| pass.scenes.len()).sum(),
            ..Self::default()
        };
        for step in steps {
            match step {
                RenderStep::Batch(_) => shape.batches += 1,
                RenderStep::Group { batches, .. } => {
                    shape.groups += 1;
                    shape.group_batches += batches.len();
                }
            }
        }
        shape
    }

    /// An upper bound on the timestamps one frame of this shape writes: a
    /// start marker, then two per pass (a background clear for a frame
    /// without steps; per batch one composite; per group one accumulation
    /// per batch and the composite).
    fn timestamp_count(&self) -> u32 {
        let passes = 1 + self.batches + self.groups + self.group_batches;
        u32::try_from(1 + 2 * passes).unwrap_or(u32::MAX)
    }
}

struct TimingSample {
    spans: Vec<TimingSpan>,
    shape: FrameShape,
    vello_cpu: Duration,
    mapped: Arc<Mutex<Option<Result<(), wgpu::BufferAsyncError>>>>,
}

struct TimingQueries {
    set: wgpu::QuerySet,
    resolve: wgpu::Buffer,
    readback: wgpu::Buffer,
    capacity: u32,
}

/// Debug-only GPU timing (`MAPPER_GPU_TIMING`): on-screen at most one frame
/// per second, offscreen every frame, writes pass timestamps around vello
/// submissions and our composite passes; the resolved result is read back
/// without blocking a later frame and logged as one line.
///
/// Only `Features::TIMESTAMP_QUERY` is used (pass boundaries), which Apple
/// GPUs support. A vello submission's own compute passes are not ours, so
/// its time is the span between the end of the preceding timestamped pass
/// (or the frame's start marker) and the start of the composite pass that
/// reads its output; the log line also gives the CPU time of
/// `render_to_texture` so that GPU idle time can be told apart.
struct GpuTimer {
    target: &'static str,
    interval: Duration,
    period_ns: f64,
    marker: TimingMarker,
    queries: Option<TimingQueries>,
    active: bool,
    spans: Vec<TimingSpan>,
    vello_pending: bool,
    vello_cpu: Duration,
    shape: FrameShape,
    pending: Option<TimingSample>,
    last_sample: Option<Instant>,
}

/// A 1x1 render target and a pipeline drawing one triangle into it. Metal
/// writes no timestamps for a pass without work (an empty compute pass
/// reads back as zero), so the frame start marker is a pass with a draw.
struct TimingMarker {
    _texture: wgpu::Texture,
    view: wgpu::TextureView,
    pipeline: wgpu::RenderPipeline,
}

const TIMING_MARKER_SHADER: &str = "\
@vertex
fn vs_main(@builtin(vertex_index) index: u32) -> @builtin(position) vec4<f32> {
    let x = f32(i32(index & 1u) * 4 - 1);
    let y = f32(i32(index >> 1u) * 4 - 1);
    return vec4<f32>(x, y, 0.0, 1.0);
}

@fragment
fn fs_main() -> @location(0) vec4<f32> {
    return vec4<f32>(0.0);
}
";

impl TimingMarker {
    fn new(device: &wgpu::Device) -> Self {
        let format = wgpu::TextureFormat::Rgba8Unorm;
        let texture = device.create_texture(&wgpu::TextureDescriptor {
            label: Some("Mapper Vello GPU timing marker"),
            size: wgpu::Extent3d {
                width: 1,
                height: 1,
                depth_or_array_layers: 1,
            },
            mip_level_count: 1,
            sample_count: 1,
            dimension: wgpu::TextureDimension::D2,
            format,
            usage: wgpu::TextureUsages::RENDER_ATTACHMENT,
            view_formats: &[],
            texture_binding_view_dimension: None,
        });
        let view = texture.create_view(&wgpu::TextureViewDescriptor::default());
        let shader = device.create_shader_module(wgpu::ShaderModuleDescriptor {
            label: Some("Mapper Vello GPU timing marker"),
            source: wgpu::ShaderSource::Wgsl(TIMING_MARKER_SHADER.into()),
        });
        let pipeline = device.create_render_pipeline(&wgpu::RenderPipelineDescriptor {
            label: Some("Mapper Vello GPU timing marker"),
            layout: None,
            vertex: wgpu::VertexState {
                module: &shader,
                entry_point: Some("vs_main"),
                compilation_options: wgpu::PipelineCompilationOptions::default(),
                buffers: &[],
            },
            primitive: wgpu::PrimitiveState::default(),
            depth_stencil: None,
            multisample: wgpu::MultisampleState::default(),
            fragment: Some(wgpu::FragmentState {
                module: &shader,
                entry_point: Some("fs_main"),
                compilation_options: wgpu::PipelineCompilationOptions::default(),
                targets: &[Some(wgpu::ColorTargetState {
                    format,
                    blend: None,
                    write_mask: wgpu::ColorWrites::ALL,
                })],
            }),
            multiview_mask: None,
            cache: None,
        });
        Self {
            _texture: texture,
            view,
            pipeline,
        }
    }
}

impl GpuTimer {
    fn new(
        device: &wgpu::Device,
        queue: &wgpu::Queue,
        target: &'static str,
        interval: Duration,
    ) -> Option<Self> {
        if !gpu_timing_requested() {
            return None;
        }
        if !device.features().contains(wgpu::Features::TIMESTAMP_QUERY) {
            eprintln!(
                "Mapper Vello: MAPPER_GPU_TIMING is set, but the {target} GPU has no timestamp queries"
            );
            return None;
        }
        let period_ns = f64::from(queue.get_timestamp_period());
        if !(period_ns.is_finite() && period_ns > 0.0) {
            return None;
        }
        Some(Self {
            target,
            interval,
            period_ns,
            marker: TimingMarker::new(device),
            queries: None,
            active: false,
            spans: Vec::new(),
            vello_pending: false,
            vello_cpu: Duration::ZERO,
            shape: FrameShape::default(),
            pending: None,
            last_sample: None,
        })
    }

    /// Logs a completed sample and decides whether this frame is sampled.
    fn begin_frame(
        &mut self,
        device: &wgpu::Device,
        queue: &wgpu::Queue,
        frame: &FrameBuilder,
        steps: &[RenderStep],
        width: u32,
        height: u32,
    ) {
        self.collect(device);
        self.active = false;
        if self.pending.is_some()
            || self
                .last_sample
                .is_some_and(|last| last.elapsed() < self.interval)
        {
            return;
        }
        let shape = FrameShape::of(frame, steps, width, height);
        let needed = shape.timestamp_count().min(wgpu::QUERY_SET_MAX_QUERIES);
        if self
            .queries
            .as_ref()
            .is_none_or(|queries| queries.capacity < needed)
        {
            let capacity = needed.next_power_of_two().min(wgpu::QUERY_SET_MAX_QUERIES);
            let bytes = u64::from(capacity) * u64::from(wgpu::QUERY_SIZE);
            self.queries = Some(TimingQueries {
                set: device.create_query_set(&wgpu::QuerySetDescriptor {
                    label: Some("Mapper Vello GPU timing"),
                    ty: wgpu::QueryType::Timestamp,
                    count: capacity,
                }),
                resolve: device.create_buffer(&wgpu::BufferDescriptor {
                    label: Some("Mapper Vello GPU timing resolve"),
                    size: bytes,
                    usage: wgpu::BufferUsages::QUERY_RESOLVE | wgpu::BufferUsages::COPY_SRC,
                    mapped_at_creation: false,
                }),
                readback: device.create_buffer(&wgpu::BufferDescriptor {
                    label: Some("Mapper Vello GPU timing readback"),
                    size: bytes,
                    usage: wgpu::BufferUsages::COPY_DST | wgpu::BufferUsages::MAP_READ,
                    mapped_at_creation: false,
                }),
                capacity,
            });
        }
        self.active = true;
        self.last_sample = Some(Instant::now());
        self.spans.clear();
        self.vello_pending = false;
        self.vello_cpu = Duration::ZERO;
        self.shape = shape;
        let mut encoder = device.create_command_encoder(&wgpu::CommandEncoderDescriptor {
            label: Some("Mapper Vello GPU timing start"),
        });
        self.marker(&mut encoder, TimingSpan::Start);
        queue.submit(Some(encoder.finish()));
    }

    fn has_room(&self, count: usize) -> bool {
        self.active
            && self
                .queries
                .as_ref()
                .is_some_and(|queries| self.spans.len() + count <= queries.capacity as usize)
    }

    /// The span closed by a pass or marker starting now.
    fn leading_span(&mut self) -> TimingSpan {
        if std::mem::take(&mut self.vello_pending) {
            TimingSpan::Vello
        } else {
            TimingSpan::Gap
        }
    }

    /// Begin and end timestamps for one of our render passes doing `span`.
    fn pass_writes(&mut self, span: TimingSpan) -> Option<wgpu::RenderPassTimestampWrites<'_>> {
        if !self.has_room(2) {
            return None;
        }
        let begin = self.spans.len() as u32;
        let leading = self.leading_span();
        self.spans.push(leading);
        self.spans.push(span);
        Some(wgpu::RenderPassTimestampWrites {
            query_set: &self.queries.as_ref()?.set,
            beginning_of_pass_write_index: Some(begin),
            end_of_pass_write_index: Some(begin + 1),
        })
    }

    /// Writes one timestamp closing `span` from the marker pass.
    fn marker(&mut self, encoder: &mut wgpu::CommandEncoder, span: TimingSpan) {
        if !self.has_room(1) {
            return;
        }
        let Some(queries) = self.queries.as_ref() else {
            return;
        };
        let index = self.spans.len() as u32;
        {
            let mut pass = encoder.begin_render_pass(&wgpu::RenderPassDescriptor {
                label: Some("Mapper Vello GPU timing marker"),
                color_attachments: &[Some(wgpu::RenderPassColorAttachment {
                    view: &self.marker.view,
                    depth_slice: None,
                    resolve_target: None,
                    ops: wgpu::Operations {
                        load: wgpu::LoadOp::Clear(wgpu::Color::TRANSPARENT),
                        store: wgpu::StoreOp::Discard,
                    },
                })],
                depth_stencil_attachment: None,
                timestamp_writes: Some(wgpu::RenderPassTimestampWrites {
                    query_set: &queries.set,
                    beginning_of_pass_write_index: None,
                    end_of_pass_write_index: Some(index),
                }),
                occlusion_query_set: None,
                multiview_mask: None,
            });
            pass.set_pipeline(&self.marker.pipeline);
            pass.draw(0..3, 0..1);
        }
        self.spans.push(span);
    }

    fn note_vello(&mut self, cpu: Duration) {
        if self.active {
            self.vello_pending = true;
            self.vello_cpu += cpu;
        }
    }

    /// Resolves this frame's timestamps and starts their readback.
    fn finish(&mut self, device: &wgpu::Device, queue: &wgpu::Queue) {
        if !std::mem::take(&mut self.active) {
            return;
        }
        let Some(queries) = self.queries.as_ref() else {
            return;
        };
        let count = self.spans.len() as u32;
        if count < 2 {
            return;
        }
        let bytes = u64::from(count) * u64::from(wgpu::QUERY_SIZE);
        let mut encoder = device.create_command_encoder(&wgpu::CommandEncoderDescriptor {
            label: Some("Mapper Vello GPU timing resolve"),
        });
        encoder.resolve_query_set(&queries.set, 0..count, &queries.resolve, 0);
        encoder.copy_buffer_to_buffer(&queries.resolve, 0, &queries.readback, 0, bytes);
        queue.submit(Some(encoder.finish()));
        let mapped = Arc::new(Mutex::new(None));
        let on_mapped = Arc::clone(&mapped);
        queries
            .readback
            .slice(..bytes)
            .map_async(wgpu::MapMode::Read, move |result| {
                if let Ok(mut slot) = on_mapped.lock() {
                    *slot = Some(result);
                }
            });
        self.pending = Some(TimingSample {
            spans: std::mem::take(&mut self.spans),
            shape: self.shape,
            vello_cpu: self.vello_cpu,
            mapped,
        });
    }

    /// Logs the pending sample once its readback has completed.
    fn collect(&mut self, device: &wgpu::Device) {
        if self.pending.is_none() {
            return;
        }
        let _ = device.poll(wgpu::PollType::Poll);
        let Some(result) = self
            .pending
            .as_ref()
            .and_then(|sample| sample.mapped.lock().ok()?.take())
        else {
            return;
        };
        let Some(sample) = self.pending.take() else {
            return;
        };
        let Some(queries) = self.queries.as_ref() else {
            return;
        };
        if result.is_err() {
            return;
        }
        let bytes = sample.spans.len() as u64 * u64::from(wgpu::QUERY_SIZE);
        let ticks: Vec<u64> = match queries.readback.slice(..bytes).get_mapped_range() {
            Ok(view) => view
                .chunks_exact(8)
                .map(|chunk| u64::from_le_bytes(chunk.try_into().unwrap_or([0; 8])))
                .collect(),
            Err(_) => Vec::new(),
        };
        queries.readback.unmap();
        if ticks.len() < sample.spans.len() {
            return;
        }
        let summary = summarize_timestamps(&sample.spans, &ticks, self.period_ns);
        let shape = sample.shape;
        let vello_total: f64 = summary.vello_ms.iter().sum();
        let vello_max = summary.vello_ms.iter().copied().fold(0.0, f64::max);
        let per_submit = summary
            .vello_ms
            .iter()
            .take(16)
            .map(|ms| format!("{ms:.2}"))
            .collect::<Vec<_>>()
            .join(" ");
        eprintln!(
            "Mapper Vello GPU timing ({} {}x{}): frame {:.2} ms; vello {:.2} ms in {} submits \
             (max {:.2}; [{}{}]), CPU encode {:.2} ms; composite {:.2} ms; clear {:.2} ms; \
             other {:.2} ms; {} batches, {} groups of {} batches, {} sub-scenes, \
             segment budget {}{}",
            self.target,
            shape.width,
            shape.height,
            summary.total_ms,
            vello_total,
            summary.vello_ms.len(),
            vello_max,
            per_submit,
            if summary.vello_ms.len() > 16 {
                " ..."
            } else {
                ""
            },
            sample.vello_cpu.as_secs_f64() * 1000.0,
            summary.composite_ms,
            summary.clear_ms,
            summary.gap_ms,
            shape.batches,
            shape.groups,
            shape.group_batches,
            shape.sub_scenes,
            batch_segment_budget(),
            if summary.non_monotonic > 0 {
                format!("; {} non-monotonic timestamps", summary.non_monotonic)
            } else {
                String::new()
            },
        );
    }
}

struct StepContext<'a> {
    device: &'a wgpu::Device,
    queue: &'a wgpu::Queue,
    renderer: &'a mut VelloRenderer,
    compositor: &'a mut GroupCompositor,
    timer: Option<&'a mut GpuTimer>,
    render_view: &'a wgpu::TextureView,
    /// `render_view` bound for compositing.
    render_content: &'a wgpu::BindGroup,
    output_view: &'a wgpu::TextureView,
    width: u32,
    height: u32,
}

fn render_steps(
    ctx: &mut StepContext,
    frame: &FrameBuilder,
    steps: &[RenderStep],
) -> Result<(), vello::Error> {
    let background = frame.header.background;
    if let Some(timer) = ctx.timer.as_deref_mut() {
        timer.begin_frame(ctx.device, ctx.queue, frame, steps, ctx.width, ctx.height);
    }
    // The first pass onto the frame clears it to the background in its load
    // operation. A leading plain batch also lays down the background as its
    // vello base color, compositing its content at full precision as one
    // submission, and replaces the frame pixels. Otherwise — the first step
    // is a blended group — the group composites onto the cleared background.
    let first_batch_carries_background = matches!(steps.first(), Some(RenderStep::Batch(_)));
    let mut frame_clear = Some(wgpu::LoadOp::Clear(clear_color(background)));

    let params = RenderParams {
        base_color: Color::TRANSPARENT,
        width: ctx.width,
        height: ctx.height,
        antialiasing_method: AaConfig::Area,
    };
    for (index, step) in steps.iter().enumerate() {
        match step {
            RenderStep::Batch(scene) => {
                let carries_background = index == 0 && first_batch_carries_background;
                let batch_params = RenderParams {
                    base_color: if carries_background {
                        color(background, 1.0)
                    } else {
                        Color::TRANSPARENT
                    },
                    ..params
                };
                let started = ctx.timer.is_some().then(Instant::now);
                ctx.renderer.render_to_texture(
                    ctx.device,
                    ctx.queue,
                    scene,
                    ctx.render_view,
                    &batch_params,
                )?;
                if let (Some(timer), Some(started)) = (ctx.timer.as_deref_mut(), started) {
                    timer.note_vello(started.elapsed());
                }
                ctx.compositor.composite_batch(
                    ctx.device,
                    ctx.queue,
                    ctx.render_content,
                    ctx.output_view,
                    frame_clear.take().unwrap_or(wgpu::LoadOp::Load),
                    carries_background,
                    ctx.timer
                        .as_deref_mut()
                        .and_then(|timer| timer.pass_writes(TimingSpan::Composite)),
                );
            }
            RenderStep::Group {
                batches,
                blend,
                opacity,
            } => {
                // The group texture accumulates the pass content as
                // premultiplied color over transparent: the first batch
                // clears it.
                let group_view = ctx
                    .compositor
                    .target_view(ctx.device, ctx.width, ctx.height);
                for (batch_index, scene) in batches.iter().enumerate() {
                    let started = ctx.timer.is_some().then(Instant::now);
                    ctx.renderer.render_to_texture(
                        ctx.device,
                        ctx.queue,
                        scene,
                        ctx.render_view,
                        &params,
                    )?;
                    if let (Some(timer), Some(started)) = (ctx.timer.as_deref_mut(), started) {
                        timer.note_vello(started.elapsed());
                    }
                    ctx.compositor.composite_batch(
                        ctx.device,
                        ctx.queue,
                        ctx.render_content,
                        &group_view,
                        if batch_index == 0 {
                            wgpu::LoadOp::Clear(wgpu::Color::TRANSPARENT)
                        } else {
                            wgpu::LoadOp::Load
                        },
                        false,
                        ctx.timer
                            .as_deref_mut()
                            .and_then(|timer| timer.pass_writes(TimingSpan::Composite)),
                    );
                }
                ctx.compositor.composite(
                    ctx.device,
                    ctx.queue,
                    ctx.output_view,
                    frame_clear.take().unwrap_or(wgpu::LoadOp::Load),
                    *blend,
                    *opacity,
                    ctx.timer
                        .as_deref_mut()
                        .and_then(|timer| timer.pass_writes(TimingSpan::Composite)),
                );
            }
        }
    }
    // A frame without steps still shows its background.
    if let Some(load) = frame_clear {
        let mut encoder = ctx
            .device
            .create_command_encoder(&wgpu::CommandEncoderDescriptor {
                label: Some("Mapper Vello background"),
            });
        encoder.begin_render_pass(&wgpu::RenderPassDescriptor {
            label: Some("Mapper Vello background"),
            color_attachments: &[Some(wgpu::RenderPassColorAttachment {
                view: ctx.output_view,
                depth_slice: None,
                resolve_target: None,
                ops: wgpu::Operations {
                    load,
                    store: wgpu::StoreOp::Store,
                },
            })],
            depth_stencil_attachment: None,
            timestamp_writes: ctx
                .timer
                .as_deref_mut()
                .and_then(|timer| timer.pass_writes(TimingSpan::Clear)),
            occlusion_query_set: None,
            multiview_mask: None,
        });
        ctx.queue.submit(Some(encoder.finish()));
    }
    if let Some(timer) = ctx.timer.as_deref_mut() {
        timer.finish(ctx.device, ctx.queue);
    }
    Ok(())
}

fn render_frame(target: &mut SurfaceTarget, frame: &FrameBuilder) -> Result<(), u8> {
    let width = frame.header.width.max(1);
    let height = frame.header.height.max(1);
    target.resize(width, height);
    let output = acquire_surface_texture(target)?;
    let output_view = output
        .texture
        .create_view(&wgpu::TextureViewDescriptor::default());
    let steps = compose_steps(frame).map_err(|_| FRAME_ERROR)?;
    let (render_view, render_content) = {
        let render = target.render_texture(width, height);
        (render.view.clone(), render.content.clone())
    };
    let mut ctx = StepContext {
        device: &target.device,
        queue: &target.queue,
        renderer: &mut target.renderer,
        compositor: &mut target.compositor,
        timer: target.timer.as_mut(),
        render_view: &render_view,
        render_content: &render_content,
        output_view: &output_view,
        width,
        height,
    };
    render_steps(&mut ctx, frame, &steps).map_err(|_| FRAME_ERROR)?;
    target.queue.present(output);
    Ok(())
}

/// Renders `frame` and writes its tightly packed RGBA8 rows into `output`,
/// which must hold exactly `width * height * 4` bytes.
fn render_offscreen(
    target: &mut OffscreenTarget,
    frame: &FrameBuilder,
    output: &mut [u8],
) -> Result<(), String> {
    let width = frame.header.width.max(1);
    let height = frame.header.height.max(1);
    let output_size = usize::try_from(width)
        .ok()
        .and_then(|width| width.checked_mul(usize::try_from(height).ok()?))
        .and_then(|pixels| pixels.checked_mul(4))
        .ok_or("offscreen output byte count overflow")?;
    if output.len() != output_size {
        return Err(format!(
            "offscreen output holds {} bytes instead of {output_size}",
            output.len()
        ));
    }
    let steps = compose_steps(frame).map_err(str::to_owned)?;
    let recreate = target
        .resources
        .as_ref()
        .is_none_or(|resources| resources.width != width || resources.height != height);
    if recreate {
        let unpadded_bytes_per_row = width
            .checked_mul(4)
            .ok_or("offscreen row byte count overflow")?;
        let alignment = if target
            .device
            .features()
            .contains(wgpu::Features::UNRESTRICTED_BYTES_PER_ROW)
        {
            4
        } else {
            wgpu::COPY_BYTES_PER_ROW_ALIGNMENT
        };
        let padded_bytes_per_row = unpadded_bytes_per_row.div_ceil(alignment) * alignment;
        let buffer_size = u64::from(padded_bytes_per_row)
            .checked_mul(u64::from(height))
            .ok_or("offscreen readback byte count overflow")?;
        let texture = target.device.create_texture(&wgpu::TextureDescriptor {
            label: Some("Mapper Vello offscreen target"),
            size: wgpu::Extent3d {
                width,
                height,
                depth_or_array_layers: 1,
            },
            mip_level_count: 1,
            sample_count: 1,
            dimension: wgpu::TextureDimension::D2,
            format: wgpu::TextureFormat::Rgba8Unorm,
            usage: wgpu::TextureUsages::RENDER_ATTACHMENT | wgpu::TextureUsages::COPY_SRC,
            view_formats: &[],
            texture_binding_view_dimension: None,
        });
        let view = texture.create_view(&wgpu::TextureViewDescriptor::default());
        let render_texture = target.device.create_texture(&wgpu::TextureDescriptor {
            label: Some("Mapper Vello offscreen frame target"),
            size: wgpu::Extent3d {
                width,
                height,
                depth_or_array_layers: 1,
            },
            mip_level_count: 1,
            sample_count: 1,
            dimension: wgpu::TextureDimension::D2,
            format: wgpu::TextureFormat::Rgba8Unorm,
            usage: wgpu::TextureUsages::STORAGE_BINDING | wgpu::TextureUsages::TEXTURE_BINDING,
            view_formats: &[],
            texture_binding_view_dimension: None,
        });
        let render_view = render_texture.create_view(&wgpu::TextureViewDescriptor::default());
        let render_content = target.compositor.bind_content(&target.device, &render_view);
        let buffer = target.device.create_buffer(&wgpu::BufferDescriptor {
            label: Some("Mapper Vello offscreen readback"),
            size: buffer_size,
            usage: wgpu::BufferUsages::COPY_DST | wgpu::BufferUsages::MAP_READ,
            mapped_at_creation: false,
        });
        target.resources = Some(OffscreenResources {
            texture,
            view,
            _render_texture: render_texture,
            render_view,
            render_content,
            buffer,
            width,
            height,
            unpadded_bytes_per_row,
            padded_bytes_per_row,
        });
    }
    let (render_view, render_content, output_view) = {
        let resources = target
            .resources
            .as_ref()
            .expect("offscreen resources exist");
        (
            resources.render_view.clone(),
            resources.render_content.clone(),
            resources.view.clone(),
        )
    };
    let mut ctx = StepContext {
        device: &target.device,
        queue: &target.queue,
        renderer: &mut target.renderer,
        compositor: &mut target.compositor,
        timer: target.timer.as_mut(),
        render_view: &render_view,
        render_content: &render_content,
        output_view: &output_view,
        width,
        height,
    };
    render_steps(&mut ctx, frame, &steps)
        .map_err(|error| format!("Vello offscreen render failed: {error}"))?;
    let resources = target
        .resources
        .as_ref()
        .expect("offscreen resources exist");
    let mut encoder = target
        .device
        .create_command_encoder(&wgpu::CommandEncoderDescriptor {
            label: Some("Mapper Vello offscreen readback"),
        });
    encoder.copy_texture_to_buffer(
        wgpu::TexelCopyTextureInfo {
            texture: &resources.texture,
            mip_level: 0,
            origin: wgpu::Origin3d::ZERO,
            aspect: wgpu::TextureAspect::All,
        },
        wgpu::TexelCopyBufferInfo {
            buffer: &resources.buffer,
            layout: wgpu::TexelCopyBufferLayout {
                offset: 0,
                bytes_per_row: Some(resources.padded_bytes_per_row),
                rows_per_image: Some(height),
            },
        },
        wgpu::Extent3d {
            width,
            height,
            depth_or_array_layers: 1,
        },
    );
    // None means the readback never reached the driver; don't wait for it.
    let submission = target
        .queue
        .submit(Some(encoder.finish()))
        .ok_or("offscreen readback was not submitted")?;

    let slice = resources.buffer.slice(..);
    let (mapped_tx, mapped_rx) = std::sync::mpsc::sync_channel(1);
    slice.map_async(wgpu::MapMode::Read, move |result| {
        let _ = mapped_tx.send(result);
    });
    // Bounded: a faulted command buffer must not hang an export forever.
    target
        .device
        .poll(wgpu::PollType::Wait {
            submission_index: Some(submission),
            timeout: Some(OFFSCREEN_GPU_TIMEOUT),
        })
        .map_err(|error| format!("offscreen GPU wait failed: {error}"))?;
    mapped_rx
        .recv()
        .map_err(|_| "offscreen readback callback disconnected".to_owned())?
        .map_err(|error| format!("offscreen readback mapping failed: {error}"))?;
    let mapped = slice
        .get_mapped_range()
        .map_err(|error| format!("offscreen readback range failed: {error}"))?;
    let row_bytes = resources.unpadded_bytes_per_row as usize;
    if resources.padded_bytes_per_row == resources.unpadded_bytes_per_row {
        output.copy_from_slice(&mapped[..output.len()]);
    } else {
        for (source, destination) in mapped
            .chunks_exact(resources.padded_bytes_per_row as usize)
            .zip(output.chunks_exact_mut(row_bytes))
        {
            destination.copy_from_slice(&source[..row_bytes]);
        }
    }
    // A mapped view blocks unmap; drop it before unmapping (wgpu 31).
    drop(mapped);
    resources.buffer.unmap();
    // The readback wait above also completed this frame's timing sample.
    if let Some(timer) = target.timer.as_mut() {
        timer.collect(&target.device);
    }
    Ok(())
}

/// Renders one offscreen request on the render thread, recreating the
/// headless device for the next request after any failure.
fn handle_offscreen(offscreen_target: &mut Option<OffscreenTarget>, mut request: OffscreenRequest) {
    let mut result = panic::catch_unwind(AssertUnwindSafe(|| {
        if offscreen_target.is_none() {
            *offscreen_target = Some(create_offscreen_target()?);
        }
        let target = offscreen_target.as_mut().expect("offscreen target exists");
        // SAFETY: the caller blocks until this request is answered below.
        let output = unsafe { request.output.as_mut_slice() };
        render_offscreen(target, &request.frame, output)
    }))
    .unwrap_or_else(|_| Err("Vello panicked while rendering offscreen".to_owned()));
    if let Some(fault) = offscreen_target
        .as_ref()
        .and_then(|target| target.fault.take())
    {
        result = Err(fault);
    }
    if let Some(cache) = offscreen_target
        .as_mut()
        .and_then(|target| target.pipeline_cache.as_mut())
    {
        cache.after_frame(result.is_ok(), result.is_err());
    }
    if result.is_err() {
        // Recreate the headless device on the next request.
        *offscreen_target = None;
    }
    let _ = request.response.send(result);
}

enum RenderEvent {
    Control(Result<Control, flume::RecvError>),
    Frame(Result<Box<FrameBuilder>, flume::RecvError>),
    Offscreen(Result<OffscreenRequest, flume::RecvError>),
}

fn apply_surface_state(
    update: SurfaceUpdate,
    current: &mut ffi::SurfaceState,
    target: &mut Option<SurfaceTarget>,
    last_error: &Mutex<String>,
    prepared_descriptor: &Mutex<Option<(u8, u64, u64)>>,
) {
    let state = update.state;
    if state.sequence <= current.sequence {
        return;
    }
    *current = state;
    if state.phase == SURFACE_UNAVAILABLE {
        *target = None;
        return;
    }
    if state.phase != SURFACE_EXPOSED || state.width == 0 || state.height == 0 {
        return;
    }
    if let Some(existing) = target.as_mut().filter(|existing| existing.matches(state)) {
        existing.resize(state.width, state.height);
        return;
    }
    let Some(prepared) = update.prepared else {
        *target = None;
        set_error(
            last_error,
            "native surface was not prepared on the Qt platform thread",
        );
        if let Ok(mut descriptor) = prepared_descriptor.lock() {
            *descriptor = None;
        }
        return;
    };
    let injected_failure = INJECTED_TARGET_FAILURES
        .try_update(Ordering::SeqCst, Ordering::SeqCst, |count| {
            count.checked_sub(1)
        })
        .is_ok();
    let created = if injected_failure {
        Err("injected GPU device creation failure".to_owned())
    } else {
        prepared.and_then(|prepared| create_surface_target(state, prepared))
    };
    match created {
        Ok(created) => {
            *target = Some(created);
            set_error(last_error, "");
        }
        Err(error) => {
            *target = None;
            set_error(last_error, error);
            if let Ok(mut descriptor) = prepared_descriptor.lock() {
                *descriptor = None;
            }
        }
    }
}

fn process_frame(
    frame: Box<FrameBuilder>,
    current: ffi::SurfaceState,
    target: &mut Option<SurfaceTarget>,
    result_tx: &Sender<ffi::FrameResult>,
    result_replace_rx: &Receiver<ffi::FrameResult>,
    last_error: &Mutex<String>,
    prepared_descriptor: &Mutex<Option<(u8, u64, u64)>>,
) {
    if frame.header.surface_sequence != current.sequence {
        publish_result(
            result_tx,
            result_replace_rx,
            frame_result(&frame, FRAME_DROPPED_STALE),
        );
        return;
    }
    if current.phase != SURFACE_EXPOSED || current.width == 0 || current.height == 0 {
        publish_result(
            result_tx,
            result_replace_rx,
            frame_result(&frame, FRAME_TARGET_UNAVAILABLE),
        );
        return;
    }
    if target
        .as_ref()
        .is_none_or(|target| !target.matches(current))
    {
        set_error(
            last_error,
            "Vello frame arrived without a prepared native surface target",
        );
        if let Ok(mut descriptor) = prepared_descriptor.lock() {
            *descriptor = None;
        }
        publish_result(
            result_tx,
            result_replace_rx,
            // No presentation target is available for this otherwise valid
            // lifecycle state. This is distinct from losing an established
            // wgpu surface: callers may retain the current lifecycle and
            // retry without manufacturing resize/expose transitions.
            frame_result(&frame, FRAME_TARGET_UNAVAILABLE),
        );
        return;
    }

    let target_ref = target.as_mut().expect("surface target was created");
    let mut error = None;
    let mut status = if take_injected_failure() {
        error = Some("injected GPU fault".to_owned());
        FRAME_ERROR
    } else {
        // A panic in wgpu or vello must not end the render thread: the frame
        // fails, and the device is recreated for the next one.
        match panic::catch_unwind(AssertUnwindSafe(|| render_frame(target_ref, &frame))) {
            Ok(Ok(())) => FRAME_PRESENTED,
            Ok(Err(status)) => status,
            Err(_) => {
                error = Some("Vello panicked while rendering the frame".to_owned());
                FRAME_ERROR
            }
        }
    };
    if let Some(fault) = target_ref.fault.take() {
        error = Some(fault);
        status = FRAME_ERROR;
    }
    if let Some(cache) = target_ref.pipeline_cache.as_mut() {
        cache.after_frame(status == FRAME_PRESENTED, status == FRAME_ERROR);
    }
    if status == FRAME_ERROR || status == FRAME_SURFACE_LOST {
        // After an error, the device may be lost or out of memory. Discard it
        // with all GPU resources; the next prepared surface recreates them.
        *target = None;
        if let Ok(mut descriptor) = prepared_descriptor.lock() {
            *descriptor = None;
        }
    }
    if status == FRAME_ERROR {
        set_error(
            last_error,
            error.unwrap_or_else(|| "Vello failed to render the submitted frame".to_owned()),
        );
    }
    publish_result(result_tx, result_replace_rx, frame_result(&frame, status));
}

fn render_thread(
    control_rx: Receiver<Control>,
    frame_rx: Receiver<Box<FrameBuilder>>,
    offscreen_rx: Receiver<OffscreenRequest>,
    result_tx: Sender<ffi::FrameResult>,
    result_replace_rx: Receiver<ffi::FrameResult>,
    last_error: Arc<Mutex<String>>,
    prepared_descriptor: Arc<Mutex<Option<(u8, u64, u64)>>>,
    alive: Arc<AtomicBool>,
) {
    /// Declared first, so it drops last: every request this thread took has
    /// been answered or dropped by then.
    struct ExitFlag(Arc<AtomicBool>);
    impl Drop for ExitFlag {
        fn drop(&mut self) {
            self.0.store(false, Ordering::Release);
        }
    }
    let _exit_flag = ExitFlag(alive);
    let mut current = ffi::SurfaceState::default();
    let mut target = None;
    let mut offscreen_target = None;
    loop {
        while let Ok(control) = control_rx.try_recv() {
            match control {
                Control::SetSurface(update) => {
                    apply_surface_state(
                        update,
                        &mut current,
                        &mut target,
                        &last_error,
                        &prepared_descriptor,
                    );
                }
                Control::Shutdown => return,
            }
        }
        match frame_rx.try_recv() {
            Ok(frame) => {
                process_frame(
                    frame,
                    current,
                    &mut target,
                    &result_tx,
                    &result_replace_rx,
                    &last_error,
                    &prepared_descriptor,
                );
                continue;
            }
            Err(TryRecvError::Disconnected) => return,
            Err(TryRecvError::Empty) => {}
        }

        if let Ok(request) = offscreen_rx.try_recv() {
            handle_offscreen(&mut offscreen_target, request);
            continue;
        }

        let event = flume::Selector::new()
            .recv(&control_rx, RenderEvent::Control)
            .recv(&frame_rx, RenderEvent::Frame)
            .recv(&offscreen_rx, RenderEvent::Offscreen)
            .wait();
        match event {
            RenderEvent::Control(Ok(Control::SetSurface(update))) => {
                apply_surface_state(
                    update,
                    &mut current,
                    &mut target,
                    &last_error,
                    &prepared_descriptor,
                );
            }
            RenderEvent::Control(Ok(Control::Shutdown))
            | RenderEvent::Control(Err(_))
            | RenderEvent::Frame(Err(_))
            | RenderEvent::Offscreen(Err(_)) => return,
            RenderEvent::Frame(Ok(frame)) => process_frame(
                frame,
                current,
                &mut target,
                &result_tx,
                &result_replace_rx,
                &last_error,
                &prepared_descriptor,
            ),
            RenderEvent::Offscreen(Ok(request)) => handle_offscreen(&mut offscreen_target, request),
        }
    }
}

fn new_renderer() -> Box<Renderer> {
    let (control_tx, control_rx) = flume::bounded(32);
    let (frame_tx, frame_rx) = flume::bounded(1);
    let frame_replace_rx = frame_rx.clone();
    let (offscreen_tx, offscreen_rx) = flume::bounded(1);
    let offscreen_drain_rx = offscreen_rx.clone();
    let alive = Arc::new(AtomicBool::new(true));
    let thread_alive = Arc::clone(&alive);
    let (result_tx, result_rx) = flume::bounded(64);
    let result_replace_rx = result_rx.clone();
    let last_error = Arc::new(Mutex::new(String::new()));
    let thread_error = Arc::clone(&last_error);
    let prepared_descriptor = Arc::new(Mutex::new(None));
    let thread_prepared_descriptor = Arc::clone(&prepared_descriptor);
    let thread = thread::Builder::new()
        .name("mapper-vello".to_owned())
        .spawn(move || {
            render_thread(
                control_rx,
                frame_rx,
                offscreen_rx,
                result_tx,
                result_replace_rx,
                thread_error,
                thread_prepared_descriptor,
                thread_alive,
            );
        })
        .ok();
    if thread.is_none() {
        alive.store(false, Ordering::Release);
        set_error(&last_error, "failed to start the Vello render thread");
    }
    Box::new(Renderer {
        control_tx,
        frame_tx,
        frame_replace_rx,
        offscreen_tx,
        offscreen_drain_rx,
        alive,
        result_rx,
        last_error,
        prepared_descriptor,
        thread: Mutex::new(thread),
    })
}

fn renderer_set_surface(renderer: &Renderer, state: ffi::SurfaceState) -> bool {
    let descriptor = (state.platform, state.window, state.display);
    let current_descriptor = renderer
        .prepared_descriptor
        .lock()
        .ok()
        .and_then(|descriptor| *descriptor);
    let should_prepare = state.phase == SURFACE_EXPOSED
        && state.width > 0
        && state.height > 0
        && current_descriptor != Some(descriptor);
    let prepared = should_prepare.then(|| prepare_surface(state));
    let prepared_successfully = prepared.as_ref().is_some_and(Result::is_ok);
    match renderer
        .control_tx
        .try_send(Control::SetSurface(SurfaceUpdate { state, prepared }))
    {
        Ok(()) => {
            if let Ok(mut current) = renderer.prepared_descriptor.lock() {
                if state.phase == SURFACE_UNAVAILABLE {
                    *current = None;
                } else if prepared_successfully {
                    *current = Some(descriptor);
                }
            }
            true
        }
        Err(TrySendError::Full(_)) => {
            set_error(
                &renderer.last_error,
                "Vello lifecycle queue exhausted before the render thread drained it",
            );
            false
        }
        Err(TrySendError::Disconnected(_)) => {
            set_error(&renderer.last_error, "Vello render thread is not running");
            false
        }
    }
}

fn submit_latest_frame(
    frame_tx: &Sender<Box<FrameBuilder>>,
    frame_replace_rx: &Receiver<Box<FrameBuilder>>,
    frame: Box<FrameBuilder>,
) -> bool {
    match frame_tx.try_send(frame) {
        Ok(()) => true,
        Err(TrySendError::Full(frame)) => {
            let _ = frame_replace_rx.try_recv();
            frame_tx.try_send(frame).is_ok()
        }
        Err(TrySendError::Disconnected(_)) => false,
    }
}

fn renderer_submit(renderer: &Renderer, frame: Box<FrameBuilder>) -> bool {
    // The renderer's own receiver keeps the frame channel connected, so a
    // dead thread shows only in this flag.
    let accepted = renderer.alive.load(Ordering::Acquire)
        && submit_latest_frame(&renderer.frame_tx, &renderer.frame_replace_rx, frame);
    if !accepted {
        set_error(&renderer.last_error, "Vello render thread is not running");
    }
    accepted
}

fn renderer_render_offscreen(
    renderer: &Renderer,
    frame: Box<FrameBuilder>,
    out: &mut [u8],
) -> Result<(), String> {
    let (response_tx, response_rx) = flume::bounded(1);
    let request = OffscreenRequest {
        frame,
        output: OffscreenOutput {
            data: out.as_mut_ptr(),
            len: out.len(),
        },
        response: response_tx,
    };
    // Block until the render thread answers or drops the request: it holds
    // a pointer into `out`. If the thread dies with the request still queued,
    // drop the request here; a dead thread can no longer write into `out`.
    const POLL: Duration = Duration::from_millis(100);
    let not_running = || Err("Vello render thread is not running".to_owned());
    let mut request = Some(request);
    let mut sent = false;
    while let Some(pending) = request.take() {
        if !renderer.alive.load(Ordering::Acquire) {
            break;
        }
        match renderer.offscreen_tx.send_timeout(pending, POLL) {
            Ok(()) => sent = true,
            Err(SendTimeoutError::Timeout(pending)) => request = Some(pending),
            Err(SendTimeoutError::Disconnected(_)) => break,
        }
    }
    let result = if !sent {
        not_running()
    } else {
        loop {
            match response_rx.recv_timeout(POLL) {
                Ok(result) => break result,
                Err(RecvTimeoutError::Disconnected) => {
                    break Err(
                        "Vello render thread stopped before offscreen rendering completed"
                            .to_owned(),
                    );
                }
                Err(RecvTimeoutError::Timeout) => {
                    if !renderer.alive.load(Ordering::Acquire) {
                        renderer.offscreen_drain_rx.try_iter().for_each(drop);
                    }
                }
            }
        }
    };
    set_error(
        &renderer.last_error,
        result.as_ref().err().cloned().unwrap_or_default(),
    );
    result
}

fn renderer_try_take_result(renderer: &Renderer) -> ffi::FrameResult {
    renderer.result_rx.try_recv().unwrap_or(ffi::FrameResult {
        status: FRAME_NONE,
        ..ffi::FrameResult::default()
    })
}

fn renderer_last_error(renderer: &Renderer) -> String {
    renderer
        .last_error
        .lock()
        .map(|error| error.clone())
        .unwrap_or_else(|_| "Vello renderer error state was poisoned".to_owned())
}

impl Drop for Renderer {
    fn drop(&mut self) {
        let _ = self.control_tx.send(Control::Shutdown);
        if let Ok(mut thread) = self.thread.lock()
            && let Some(thread) = thread.take()
        {
            let _ = thread.join();
        }
    }
}

#[cfg(test)]
mod tests {

    #[test]
    fn uncaptured_gpu_errors_are_recorded_instead_of_panicking() {
        let Ok(target) = create_offscreen_target() else {
            eprintln!("no headless GPU adapter; skipping");
            return;
        };
        // MAP_READ together with MAP_WRITE is invalid: without the handler,
        // wgpu panics on this error.
        let _buffer = target.device.create_buffer(&wgpu::BufferDescriptor {
            label: None,
            size: 4,
            usage: wgpu::BufferUsages::MAP_READ | wgpu::BufferUsages::MAP_WRITE,
            mapped_at_creation: false,
        });
        let fault = target
            .fault
            .take()
            .expect("the validation error is recorded");
        assert!(fault.contains("wgpu error"), "{fault}");
        assert!(target.fault.take().is_none());
    }

    #[test]
    fn pipeline_cache_needs_a_directory_and_the_feature() {
        let dir = std::env::temp_dir().join(format!("mapper-vello-cache-{}", std::process::id()));
        set_pipeline_cache_dir(dir.to_str().unwrap());
        assert_eq!(pipeline_cache_dir(), Some(dir.clone()));
        if let Ok(target) = create_offscreen_target() {
            // Only Vulkan devices offer pipeline caches.
            assert_eq!(
                target.pipeline_cache.is_some(),
                target
                    .device
                    .features()
                    .contains(wgpu::Features::PIPELINE_CACHE)
            );
            if let Some(cache) = target.pipeline_cache.as_ref() {
                assert!(cache.path.starts_with(&dir));
            }
        }
        set_pipeline_cache_dir("");
        assert_eq!(pipeline_cache_dir(), None);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn injected_frame_failures_are_counted_down() {
        inject_frame_failures(2);
        assert!(take_injected_failure());
        assert!(take_injected_failure());
        assert!(!take_injected_failure());
    }

    use super::*;

    fn frame(id: u64) -> Box<FrameBuilder> {
        new_frame(ffi::FrameHeader {
            frame_id: id,
            revision: 1,
            width: 1,
            height: 1,
            ..ffi::FrameHeader::default()
        })
    }

    fn path_element(verb: u8, x: f64, y: f64) -> ffi::PathElement {
        ffi::PathElement {
            verb,
            points: [
                render_ir::Point { x, y },
                render_ir::Point::default(),
                render_ir::Point::default(),
            ],
        }
    }

    fn zigzag_path(lines: usize) -> Vec<ffi::PathElement> {
        let mut elements = vec![ffi::PathElement {
            verb: 0,
            ..ffi::PathElement::default()
        }];
        for index in 0..lines {
            elements.push(path_element(1, index as f64, (index % 2) as f64));
        }
        elements
    }

    /// Records `fills` fill commands of `lines_each` segments at the top
    /// level of a fresh scene and returns the retained result.
    fn recorded_fills_at(fills: usize, lines_each: usize, scale_hint: f64) -> Box<RetainedScene> {
        let mut builder = begin_scene(1, ffi::Rect::default(), scale_hint);
        let path = zigzag_path(lines_each);
        for _ in 0..fills {
            scene_fill_path(
                &mut builder,
                ffi::FillRule::Winding,
                &path,
                ffi::Color::default(),
            );
        }
        finish_scene(builder)
    }

    fn recorded_fills(fills: usize, lines_each: usize) -> Box<RetainedScene> {
        recorded_fills_at(fills, lines_each, 1.0)
    }

    #[test]
    fn recording_splits_over_budget_scenes_at_top_level() {
        let budget = usize::try_from(BATCH_ENCODED_SEGMENT_BUDGET).unwrap();
        let lines_each = 10_000;
        let fills = 2 * budget / lines_each + 2;
        let retained = recorded_fills(fills, lines_each);
        assert!(
            retained.scenes.len() >= 2,
            "{} sub-scenes",
            retained.scenes.len()
        );
        assert_eq!(retained.command_count, fills as u64);
        for sub_scene in retained.scenes.iter() {
            let segments = u64::from(sub_scene.scene.encoding().n_path_segments);
            assert!(
                segments <= BATCH_ENCODED_SEGMENT_BUDGET + 2 * lines_each as u64,
                "sub-scene encodes {segments} segments"
            );
        }
    }

    #[test]
    fn recording_never_splits_inside_clip_groups() {
        let budget = usize::try_from(BATCH_ENCODED_SEGMENT_BUDGET).unwrap();
        let lines_each = 10_000;
        let fills = budget / lines_each + 2;
        let mut builder = begin_scene(1, ffi::Rect::default(), 1.0);
        let path = zigzag_path(lines_each);
        scene_push_clip(&mut builder, ffi::FillRule::Winding, &path);
        for _ in 0..fills {
            scene_fill_path(
                &mut builder,
                ffi::FillRule::Winding,
                &path,
                ffi::Color::default(),
            );
        }
        scene_pop_clip(&mut builder);
        let retained = finish_scene(builder);
        assert_eq!(retained.scenes.len(), 1);
    }

    #[test]
    fn split_blended_pass_becomes_a_composited_group() {
        let budget = usize::try_from(BATCH_ENCODED_SEGMENT_BUDGET).unwrap();
        let lines_each = 10_000;
        let fills = 2 * budget / lines_each + 2;
        let split = recorded_fills(fills, lines_each);
        assert!(split.scenes.len() >= 2);
        let small = recorded_fills(1, 8);

        let mut builder = frame(1);
        frame_add_pass(
            &mut builder,
            &small,
            ffi::BlendMode::SourceOver,
            1.0,
            false,
            ffi::Transform {
                m11: 1.0,
                m22: 1.0,
                ..ffi::Transform::default()
            },
        );
        frame_add_pass(
            &mut builder,
            &split,
            ffi::BlendMode::Multiply,
            1.0,
            true,
            ffi::Transform {
                m11: 1.0,
                m22: 1.0,
                ..ffi::Transform::default()
            },
        );
        let steps = compose_steps(&builder).unwrap();
        assert_eq!(steps.len(), 2);
        assert!(matches!(steps[0], RenderStep::Batch(_)));
        match &steps[1] {
            RenderStep::Group {
                batches,
                blend,
                opacity,
            } => {
                assert!(
                    batches.len() >= 2 && batches.len() <= split.scenes.len(),
                    "{} batches for {} sub-scenes",
                    batches.len(),
                    split.scenes.len()
                );
                assert_eq!(*blend, ffi::BlendMode::Multiply);
                assert_eq!(*opacity, 1.0);
            }
            RenderStep::Batch(_) => panic!("split blended pass was not grouped"),
        }
    }

    #[test]
    fn split_plain_pass_flattens_into_bounded_batches() {
        let budget = usize::try_from(BATCH_ENCODED_SEGMENT_BUDGET).unwrap();
        let lines_each = 10_000;
        let fills = 2 * budget / lines_each + 2;
        let split = recorded_fills(fills, lines_each);
        assert!(split.scenes.len() >= 2);

        let mut builder = frame(1);
        frame_add_pass(
            &mut builder,
            &split,
            ffi::BlendMode::SourceOver,
            1.0,
            false,
            ffi::Transform {
                m11: 1.0,
                m22: 1.0,
                ..ffi::Transform::default()
            },
        );
        let steps = compose_steps(&builder).unwrap();
        assert!(
            steps.len() >= 2 && steps.len() <= split.scenes.len(),
            "{} steps for {} sub-scenes",
            steps.len(),
            split.scenes.len()
        );
        for step in &steps {
            match step {
                RenderStep::Batch(scene) => {
                    let segments = u64::from(scene.encoding().n_path_segments);
                    assert!(
                        segments <= BATCH_ENCODED_SEGMENT_BUDGET + 2 * lines_each as u64,
                        "batch encodes {segments} segments"
                    );
                }
                RenderStep::Group { .. } => panic!("plain pass must not need compositing"),
            }
        }
    }

    #[test]
    fn high_scale_hint_splits_recording_finer() {
        let coarse = recorded_fills_at(60, 1_000, 1.0);
        let fine = recorded_fills_at(60, 1_000, 1_000.0);
        assert_eq!(coarse.scenes.len(), 1);
        assert!(
            fine.scenes.len() > coarse.scenes.len(),
            "hint 1000 produced {} sub-scenes",
            fine.scenes.len()
        );
    }

    #[test]
    fn high_zoom_transform_shrinks_batches() {
        let split = recorded_fills_at(60, 1_000, 1_000.0);
        assert!(split.scenes.len() >= 2);
        let compose_at = |scale: f64| {
            let mut builder = frame(1);
            frame_add_pass(
                &mut builder,
                &split,
                ffi::BlendMode::SourceOver,
                1.0,
                false,
                ffi::Transform {
                    m11: scale,
                    m22: scale,
                    ..ffi::Transform::default()
                },
            );
            compose_steps(&builder).unwrap().len()
        };
        assert!(
            compose_at(1_000.0) > compose_at(1.0),
            "batches: {} at 1000x vs {} at 1x",
            compose_at(1_000.0),
            compose_at(1.0)
        );
    }

    #[test]
    fn bump_capacities_come_from_vello() {
        let screen = BumpCapacities::for_target(3840, 2160);
        assert_eq!(screen.lines, 1 << 21);
        assert_eq!(screen.segments, 1 << 21);
        assert_eq!(screen.tiles, 1 << 21);
        assert_eq!(screen.target_tiles, 240 * 135);
        assert_eq!(
            screen.ptcl_dynamic,
            (1 << 23) - 240 * 135 * PTCL_INITIAL_ALLOC
        );
        assert_eq!(screen.ptcl_budget(), screen.ptcl_dynamic);

        let huge = BumpCapacities::for_target(8192, 8192);
        assert_eq!(huge.target_tiles, 512 * 512);
        assert_eq!(huge.ptcl_dynamic, 0);
        assert_eq!(huge.ptcl_budget(), u64::MAX);

        let any = BumpCapacities::size_independent();
        assert_eq!(
            (any.lines, any.segments, any.tiles),
            (1 << 21, 1 << 21, 1 << 21)
        );
        assert_eq!(BumpCapacities::for_target(0, 0).target_tiles, 1);
    }

    #[test]
    fn tile_estimate_scales_and_caps_per_draw() {
        let mut tally = LoadTally::default();
        tally.add_draw(Rect::new(0.0, 0.0, 160.0, 160.0));
        // (160/16 + 1)² = 121 tiles at scale 1.
        assert_eq!(tally.estimate(1.0, None).tiles, 121);
        assert_eq!(tally.estimate(2.0, None).tiles, 400 + 40 + 1);
        // Zoomed far in, the box covers at most the whole target.
        assert_eq!(tally.estimate(100.0, Some(32_400)).tiles, 32_400);
        tally.add_draw(Rect::ZERO);
        assert_eq!(tally.estimate(1.0, None).tiles, 122);
    }

    fn square_path(size: f64) -> Vec<ffi::PathElement> {
        let point = path_element;
        vec![
            point(0, 0.0, 0.0),
            point(1, size, 0.0),
            point(1, size, size),
            point(1, 0.0, size),
            point(3, 0.0, 0.0),
        ]
    }

    /// Records `fills` full-world squares of 1000 scene units: few path
    /// segments, but about 4000 bounding-box tiles each at scale 1.
    fn recorded_large_fills(fills: usize) -> Box<RetainedScene> {
        let bounds = ffi::Rect {
            x: 0.0,
            y: 0.0,
            width: 1000.0,
            height: 1000.0,
        };
        let mut builder = begin_scene(1, bounds, 1.0);
        let path = square_path(1000.0);
        for _ in 0..fills {
            scene_fill_path(
                &mut builder,
                ffi::FillRule::Winding,
                &path,
                ffi::Color::default(),
            );
        }
        finish_scene(builder)
    }

    #[test]
    fn bounding_box_tiles_split_recording() {
        assert_eq!(recorded_large_fills(50).scenes.len(), 1);
        let split = recorded_large_fills(200);
        assert!(split.scenes.len() >= 3, "{} sub-scenes", split.scenes.len());
    }

    #[test]
    fn target_size_bounds_batches() {
        let split = recorded_large_fills(300);
        assert!(split.scenes.len() >= 4, "{} sub-scenes", split.scenes.len());
        let compose_on = |width: u32, height: u32| {
            let mut builder = new_frame(ffi::FrameHeader {
                frame_id: 1,
                revision: 1,
                width,
                height,
                ..ffi::FrameHeader::default()
            });
            frame_add_pass(
                &mut builder,
                &split,
                ffi::BlendMode::SourceOver,
                1.0,
                false,
                ffi::Transform {
                    m11: 1.0,
                    m22: 1.0,
                    ..ffi::Transform::default()
                },
            );
            compose_steps(&builder).unwrap().len()
        };
        // On a one-tile target every draw covers one tile; on a 4K target
        // the boxes' tiles and their command lists need several batches.
        assert_eq!(compose_on(1, 1), 1);
        assert!(
            compose_on(3840, 2160) >= 2,
            "{} steps",
            compose_on(3840, 2160)
        );
    }

    #[test]
    fn timestamps_split_into_spans() {
        use TimingSpan::*;
        let spans = [Start, Vello, Composite, Gap, Clear, Vello, Composite];
        // 2 ns per tick.
        let ticks = [100, 1_100, 1_200, 1_250, 1_300, 3_300, 3_400];
        let summary = summarize_timestamps(&spans, &ticks, 2.0);
        assert_eq!(summary.vello_ms, vec![0.002, 0.004]);
        assert!((summary.composite_ms - 0.0004).abs() < 1e-12);
        assert!((summary.clear_ms - 0.0001).abs() < 1e-12);
        assert!((summary.gap_ms - 0.0001).abs() < 1e-12);
        assert!((summary.total_ms - 0.0066).abs() < 1e-12);
        assert_eq!(summary.non_monotonic, 0);
    }

    #[test]
    fn non_monotonic_timestamps_count_as_zero() {
        use TimingSpan::*;
        let summary = summarize_timestamps(&[Start, Vello, Composite], &[10, 5, 20], 1.0e6);
        assert_eq!(summary.non_monotonic, 1);
        assert_eq!(summary.vello_ms, vec![0.0]);
        assert_eq!(summary.composite_ms, 15.0);
        assert_eq!(summary.total_ms, 10.0);
        assert_eq!(
            summarize_timestamps(&[Start], &[7], 1.0),
            TimingSummary::default()
        );
    }

    #[test]
    fn timestamp_capacity_covers_every_pass() {
        let shape = FrameShape {
            batches: 3,
            groups: 2,
            group_batches: 5,
            ..FrameShape::default()
        };
        // Start marker, a background clear, 3 batch composites, 5 group
        // accumulations and 2 group composites: 11 passes.
        assert_eq!(shape.timestamp_count(), 1 + 2 * 11);
    }

    #[test]
    fn bounded_frame_channel_keeps_latest() {
        let (frame_tx, frame_rx) = flume::bounded(1);
        let frame_replace_rx = frame_rx.clone();

        for id in 1..=129 {
            assert!(submit_latest_frame(&frame_tx, &frame_replace_rx, frame(id),));
        }

        assert_eq!(frame_rx.recv().unwrap().header.frame_id, 129);
    }

    #[test]
    fn presentation_avoids_a_second_srgb_encoding() {
        let formats = [
            wgpu::TextureFormat::Bgra8UnormSrgb,
            wgpu::TextureFormat::Rgba16Float,
            wgpu::TextureFormat::Bgra8Unorm,
            wgpu::TextureFormat::Rgba8Unorm,
        ];

        assert_eq!(
            presentation_format(&formats),
            Some(wgpu::TextureFormat::Bgra8Unorm)
        );
        assert_eq!(
            presentation_format(&[wgpu::TextureFormat::Rgba8UnormSrgb]),
            None
        );
    }

    #[test]
    fn missing_native_target_is_retriable_without_surface_churn() {
        let (result_tx, result_rx) = flume::bounded(2);
        let result_replace_rx = result_rx.clone();
        let last_error = Mutex::new(String::new());
        let prepared_descriptor = Mutex::new(Some((PLATFORM_XCB, 1, 2)));
        let mut submitted = frame(7);
        submitted.header.surface_sequence = 11;

        process_frame(
            submitted,
            ffi::SurfaceState {
                sequence: 11,
                phase: SURFACE_EXPOSED,
                width: 1,
                height: 1,
                ..ffi::SurfaceState::default()
            },
            &mut None,
            &result_tx,
            &result_replace_rx,
            &last_error,
            &prepared_descriptor,
        );

        assert_eq!(result_rx.recv().unwrap().status, FRAME_TARGET_UNAVAILABLE);
        assert_eq!(*prepared_descriptor.lock().unwrap(), None);
    }
}
