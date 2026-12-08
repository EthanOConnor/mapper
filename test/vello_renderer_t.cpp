/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#include "vello_renderer_t.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <optional>
#include <vector>

#include <QtTest>
#include <QDir>
#include <QElapsedTimer>
#include <QImage>
#include <QPainter>
#include <QTransform>
#include <QVBoxLayout>

#include "global.h"
#include "test_config.h"
#include "core/map.h"
#include "presentation/vello_canvas.h"
#include "render/frame_pipeline.h"
#include "render/overlay_scene.h"
#include "render/qpainter_frame_renderer.h"
#include "render/qt_render_bridge.h"
#include "render/render_ir.h"
#include "render/vello_renderer.h"
#include "tools/point_handles.h"

using namespace OpenOrienteering;

namespace {

render::PathPtr rectangle(double left, double top, double right, double bottom)
{
	render::PathBuilder path(render::FillRule::Winding);
	path.moveTo({ left, top });
	path.lineTo({ right, top });
	path.lineTo({ right, bottom });
	path.lineTo({ left, bottom });
	path.close();
	return path.finish();
}

render::FramePacketPtr completeOperationFrame(render::FrameId id)
{
	render::RenderIRBuilder builder(42, { 0, 0, 128, 128 });
	auto const full = rectangle(0, 0, 128, 128);
	auto const clip = rectangle(16, 16, 80, 80);
	builder.fillPath(full, render::fromQColor(Qt::white));
	builder.pushTransform({ 1, 0, 0, 1, 4, 4 });
	builder.fillEllipse({ 4, 4, 12, 12 }, render::fromQColor(Qt::red));
	builder.popTransform();
	builder.pushClip(clip);
	builder.pushLayer(0.5);
	builder.fillPath(full, render::fromQColor(Qt::blue));
	builder.strokePath(full, render::fromQColor(Qt::black),
	                   { .width = 2, .cap = render::LineCap::Round,
	                     .join = render::LineJoin::Round, .miter_limit = 4 });
	builder.strokeEllipse({ 30, 30, 20, 20 }, render::fromQColor(Qt::yellow),
	                      { .width = 2, .cap = render::LineCap::Flat,
	                        .join = render::LineJoin::Miter, .miter_limit = 4 });
	builder.popLayer();
	builder.popClip();
	auto pixels = std::make_shared<const std::vector<std::uint8_t>>(
		std::vector<std::uint8_t> { 0, 255, 0, 255 }
	);
	auto image = std::make_shared<const render::ImageData>(
		render::ImageData { 1, 1, 4, pixels, {} });
	builder.drawImage(image, { 96, 8, 16, 16 });
	builder.drawLinePattern(rectangle(88, 40, 120, 72), render::fromQColor(Qt::magenta),
	                        0, 4, 0, 1);

	auto frame = std::make_shared<render::FramePacket>();
	frame->id = id;
	frame->revision = 42;
	frame->view = { 128, 128, 1, {} };
	frame->vector_passes.push_back({ builder.finish() });
	return frame;
}

QString example(const QString& name)
{
	auto const test_dir = QDir(QString::fromUtf8(MAPPER_TEST_SOURCE_DIR));
	return QDir(test_dir.absoluteFilePath(QStringLiteral("../examples"))).absoluteFilePath(name);
}

render::FramePacketPtr mapFrame(Map& map, QSize viewport,
	                            double device_pixel_ratio = 1,
	                            double rotation_degrees = 0,
	                            bool simulate_overprinting = false)
{
	auto const snapshot = map.publishRenderSnapshot();
	if (!snapshot)
		return {};
	auto const extent = map.calculateExtent(true).toAlignedRect().adjusted(-1, -1, 1, 1);
	auto const scale = std::min(
		(viewport.width() - 40.0) / extent.width(),
		(viewport.height() - 40.0) / extent.height()
	);
	QTransform transform;
	transform.translate(viewport.width() / 2.0, viewport.height() / 2.0);
	transform.rotate(rotation_degrees);
	transform.scale(scale, scale);
	transform.translate(-extent.center().x(), -extent.center().y());
	render::FramePlanner planner;
	return planner.plan(*snapshot, {
		{
			std::uint32_t(viewport.width()),
			std::uint32_t(viewport.height()),
			device_pixel_ratio,
			render::fromQTransform(transform),
		},
		{
			render::fromQRectF(extent),
			scale,
			RenderConfig::Screen | RenderConfig::HelperSymbols,
			1,
		},
		simulate_overprinting,
	});
}

QImage referenceImage(const render::FramePacket& frame,
                      QColor background = Qt::white)
{
	auto const width = qCeil(frame.view.width * frame.view.device_pixel_ratio);
	auto const height = qCeil(frame.view.height * frame.view.device_pixel_ratio);
	QImage image(width, height, QImage::Format_ARGB32_Premultiplied);
	image.setDevicePixelRatio(frame.view.device_pixel_ratio);
	image.fill(background);
	QPainter painter(&image);
	painter.setRenderHint(QPainter::Antialiasing, true);
	auto const completion = render::QPainterFrameRenderer().render(painter, frame);
	Q_ASSERT(completion.status == render::FrameStatus::Presented);
	painter.end();
	return image;
}

QImage imageFromVello(const render::VelloImage& rendered)
{
	QImage image(
		rendered.rgba8.data(), int(rendered.width), int(rendered.height),
		int(rendered.width * 4), QImage::Format_RGBA8888
	);
	return image.copy();
}

struct ImageDifference
{
	double mean_channel_delta = 0;
	int high_delta_pixels = 0;
};

ImageDifference compareImages(const QImage& actual, const QImage& expected)
{
	Q_ASSERT(actual.size() == expected.size());
	auto total_delta = std::uint64_t(0);
	auto high_delta_pixels = 0;
	for (auto y = 0; y < actual.height(); ++y)
	{
		for (auto x = 0; x < actual.width(); ++x)
		{
			auto const left = actual.pixelColor(x, y);
			auto const right = expected.pixelColor(x, y);
			auto const delta = std::abs(left.red() - right.red())
			                 + std::abs(left.green() - right.green())
			                 + std::abs(left.blue() - right.blue())
			                 + std::abs(left.alpha() - right.alpha());
			total_delta += std::uint64_t(delta);
			high_delta_pixels += delta > 160;
		}
	}
	return {
		double(total_delta) / double(actual.width() * actual.height() * 4),
		high_delta_pixels,
	};
}

std::optional<render::VelloFrameResult> waitForPresentedResult(
	presentation::VelloCanvas& canvas, render::FrameId frame_id,
	std::chrono::milliseconds timeout = std::chrono::seconds(20))
{
	QElapsedTimer elapsed;
	elapsed.start();
	render::FrameId latest_seen = 0;
	std::size_t result_count = 0;
	std::size_t dropped_count = 0;
	while (elapsed.elapsed() < timeout.count())
	{
		QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
		while (auto result = canvas.takeResult())
		{
			latest_seen = std::max(latest_seen, result->completion.frame_id);
			++result_count;
			dropped_count += result->completion.status == render::FrameStatus::DroppedStale;
			if (result->completion.frame_id == frame_id
			    && result->surface_sequence == canvas.surfaceState().sequence
			    && result->completion.status == render::FrameStatus::Presented)
				return result;
		}
		QTest::qWait(5);
	}
	qWarning() << "Timed out awaiting terminal Vello frame" << frame_id
	           << "after" << result_count << "results; latest id" << latest_seen
	           << "dropped" << dropped_count << "renderer error" << canvas.lastError();
	return {};
}

render::Color color8(int red, int green, int blue, int alpha = 255)
{
	return {
		std::uint16_t(red * 257), std::uint16_t(green * 257),
		std::uint16_t(blue * 257), std::uint16_t(alpha * 257),
	};
}

/**
 * An overprint-shaped frame on a colored background: an isolated multiply
 * pass first (so the background is cleared rather than carried by a batch),
 * a half-opacity source-over pass, a second isolated multiply pass, and a
 * plain source-over pass last. With \a repeats above one, the two middle
 * passes repeat their large fill often enough that recording splits them
 * into several sub-scenes, which composite as groups of several batches.
 */
render::FramePacketPtr groupCompositionFrame(render::FrameId id, int repeats)
{
	render::Rect const bounds { 0, 0, 512, 512 };
	render::RenderIRBuilder first(id * 10 + 1, bounds);
	first.fillPath(rectangle(0, 0, 128, 512), color8(128, 255, 64));

	render::RenderIRBuilder second(id * 10 + 2, bounds);
	auto const red_area = rectangle(128, 0, 512, 512);
	for (auto i = 0; i < repeats; ++i)
		second.fillPath(red_area, color8(255, 0, 0));
	second.fillPath(rectangle(384, 0, 512, 256), color8(0, 255, 0));

	render::RenderIRBuilder third(id * 10 + 3, bounds);
	auto const tint_area = rectangle(0, 256, 512, 512);
	for (auto i = 0; i < repeats; ++i)
		third.fillPath(tint_area, color8(255, 128, 255));
	third.fillPath(rectangle(0, 384, 64, 512), color8(128, 128, 128));

	render::RenderIRBuilder last(id * 10 + 4, bounds);
	last.fillPath(rectangle(448, 448, 512, 512), color8(255, 255, 0));
	last.fillPath(rectangle(448, 0, 512, 64), color8(255, 255, 0, 128));

	auto frame = std::make_shared<render::FramePacket>();
	frame->id = id;
	frame->revision = id * 10 + 4;
	frame->view = { 512, 512, 1, {} };
	frame->vector_passes.push_back({ first.finish(), render::BlendMode::Multiply, 1, true });
	frame->vector_passes.push_back({ second.finish(), render::BlendMode::SourceOver, 0.5 });
	frame->vector_passes.push_back({ third.finish(), render::BlendMode::Multiply, 1, true });
	frame->vector_passes.push_back({ last.finish() });
	return frame;
}

/**
 * One plain pass: an image, a large fill repeated often enough that
 * recording splits the pass into several batches (the middle ones without
 * any image), and the same image again on top of the fill.
 */
render::FramePacketPtr interleavedImageFrame(render::FrameId id, int repeats)
{
	render::Rect const bounds { 0, 0, 512, 512 };
	render::RenderIRBuilder builder(id * 10 + 1, bounds);
	auto pixels = std::make_shared<const std::vector<std::uint8_t>>(
		std::vector<std::uint8_t> { 0, 255, 0, 255 }
	);
	auto const image = std::make_shared<const render::ImageData>(
		render::ImageData { 1, 1, 4, pixels, {} });
	builder.fillPath(rectangle(0, 0, 512, 512), render::fromQColor(Qt::white));
	builder.drawImage(image, { 0, 0, 64, 64 });
	auto const red_area = rectangle(64, 0, 512, 512);
	for (auto i = 0; i < repeats; ++i)
		builder.fillPath(red_area, color8(255, 0, 0));
	builder.drawImage(image, { 448, 448, 64, 64 });

	auto frame = std::make_shared<render::FramePacket>();
	frame->id = id;
	frame->revision = id * 10 + 1;
	frame->view = { 512, 512, 1, {} };
	frame->vector_passes.push_back({ builder.finish() });
	return frame;
}

}  // namespace

void VelloRendererTest::initTestCase()
{
	Q_INIT_RESOURCE(resources);
	doStaticInitializations();
}

void VelloRendererTest::typedEncoderRetainsImmutableScenes()
{
	auto const first = completeOperationFrame(1);
	QVERIFY(first);
	presentation::NativeSurfaceState surface;
	surface.sequence = 1;
	surface.phase = presentation::SurfacePhase::Exposed;
	surface.native.window = 1;
	surface.physical_width = 128;
	surface.physical_height = 128;

	render::VelloRenderer renderer;
	QVERIFY(renderer.setSurface(surface));
	QVERIFY(renderer.submit(first, surface));
	QTRY_COMPARE_WITH_TIMEOUT(renderer.encodedSceneCount(), std::size_t(1), 2000);
	QTRY_COMPARE_WITH_TIMEOUT(renderer.cachedSceneCount(), std::size_t(1), 2000);

	auto second = std::make_shared<render::FramePacket>(*first);
	second->id = 2;
	second->view.world_to_viewport.dx = 3;
	QVERIFY(renderer.submit(second, surface));
	QTRY_VERIFY_WITH_TIMEOUT(!renderer.contentPending(), 2000);
	QCOMPARE(renderer.encodedSceneCount(), std::size_t(1));
	QCOMPARE(renderer.cachedSceneCount(), std::size_t(1));
}

void VelloRendererTest::contentEncodingIsAsynchronous()
{
	auto pixels = std::make_shared<std::vector<std::uint8_t>>();
	auto invalid_image = std::make_shared<const render::ImageData>(render::ImageData {
		2, 2, 8, std::move(pixels), {}
	});
	render::RenderIRBuilder builder(91, { 0, 0, 32, 32 });
	builder.drawImage(std::move(invalid_image), { 0, 0, 32, 32 });
	auto frame = std::make_shared<render::FramePacket>();
	frame->id = 91;
	frame->revision = 91;
	frame->view = { 32, 32, 1, {} };
	frame->vector_passes.push_back({ builder.finish() });

	presentation::NativeSurfaceState surface;
	surface.sequence = 1;
	surface.phase = presentation::SurfacePhase::Exposed;
	surface.native.window = 1;
	surface.physical_width = 32;
	surface.physical_height = 32;

	render::VelloRenderer renderer;
	QVERIFY(renderer.setSurface(surface));
	// Invalid immutable pixels fail in the staging thread. submit() itself must
	// remain a non-blocking mailbox operation and therefore succeeds here.
	QVERIFY(renderer.submit(frame, surface));
	std::optional<render::VelloFrameResult> result;
	QElapsedTimer elapsed;
	elapsed.start();
	while (!result && elapsed.elapsed() < 2000)
	{
		result = renderer.takeResult();
		QTest::qWait(5);
	}
	QVERIFY2(result, renderer.lastError().c_str());
	QCOMPARE(result->completion.frame_id, frame->id);
	QCOMPARE(result->completion.status, render::FrameStatus::Failed);
	QVERIFY(QString::fromStdString(renderer.lastError()).contains(
		QStringLiteral("invalid immutable image")));
	QVERIFY(!renderer.contentPending());
}

void VelloRendererTest::invalidImageReportsVelloReason()
{
	// Non-empty pixels whose row stride is too short for the width pass the
	// C++ checks; Vello rejects them through a rust::Error with its reason.
	auto pixels = std::make_shared<const std::vector<std::uint8_t>>(16, std::uint8_t(255));
	auto image = std::make_shared<const render::ImageData>(render::ImageData {
		2, 2, 4, std::move(pixels), {}
	});
	render::RenderIRBuilder builder(92, { 0, 0, 32, 32 });
	builder.drawImage(std::move(image), { 0, 0, 32, 32 });
	auto frame = std::make_shared<render::FramePacket>();
	frame->id = 92;
	frame->revision = 92;
	frame->view = { 32, 32, 1, {} };
	frame->vector_passes.push_back({ builder.finish() });

	render::VelloRenderer renderer;
	QVERIFY_THROWS_EXCEPTION(std::exception, renderer.renderOffscreen(frame));

	presentation::NativeSurfaceState surface;
	surface.sequence = 1;
	surface.phase = presentation::SurfacePhase::Exposed;
	surface.native.window = 1;
	surface.physical_width = 32;
	surface.physical_height = 32;
	QVERIFY(renderer.setSurface(surface));
	QVERIFY(renderer.submit(frame, surface));
	std::optional<render::VelloFrameResult> result;
	QElapsedTimer elapsed;
	elapsed.start();
	while (!result && elapsed.elapsed() < 2000)
	{
		result = renderer.takeResult();
		QTest::qWait(5);
	}
	QVERIFY2(result, renderer.lastError().c_str());
	QCOMPARE(result->completion.status, render::FrameStatus::Failed);
	QVERIFY2(QString::fromStdString(renderer.lastError()).contains(
		QStringLiteral("Vello rejected a 2x2 image")), renderer.lastError().c_str());
}

void VelloRendererTest::offscreenOutputIsTightlyPacked()
{
	// 33 pixels make 132 bytes per row, which wgpu pads to 256 for the copy:
	// the output must carry exactly the unpadded rows.
	render::RenderIRBuilder builder(93, { 0, 0, 33, 5 });
	builder.fillPath(rectangle(0, 0, 33, 5), render::fromQColor(Qt::white));
	builder.fillPath(rectangle(32, 0, 33, 5), render::fromQColor(Qt::red));
	auto frame = std::make_shared<render::FramePacket>();
	frame->id = 93;
	frame->revision = 93;
	frame->view = { 33, 5, 1, {} };
	frame->vector_passes.push_back({ builder.finish() });

	render::VelloRenderer renderer;
	auto const rendered = renderer.renderOffscreen(frame);
	QVERIFY2(rendered, renderer.lastError().c_str());
	QCOMPARE(rendered->rgba8.size(), std::size_t(33 * 5 * 4));
	auto const image = imageFromVello(*rendered);
	for (auto y = 0; y < 5; ++y)
	{
		QCOMPARE(image.pixelColor(0, y), QColor(Qt::white));
		QCOMPARE(image.pixelColor(31, y), QColor(Qt::white));
		QCOMPARE(image.pixelColor(32, y), QColor(Qt::red));
	}
	QVERIFY(renderer.lastError().empty());
}

void VelloRendererTest::missingNativeTargetIsRetriable()
{
	auto const frame = completeOperationFrame(3);
	QVERIFY(frame);
	presentation::NativeSurfaceState surface;
	surface.sequence = 1;
	surface.phase = presentation::SurfacePhase::Exposed;
	surface.native.window = 1;
	surface.physical_width = 128;
	surface.physical_height = 128;

	render::VelloRenderer renderer;
	QVERIFY(renderer.setSurface(surface));
	QVERIFY(renderer.submit(frame, surface));
	std::optional<render::VelloFrameResult> result;
	QElapsedTimer elapsed;
	elapsed.start();
	while (!result && elapsed.elapsed() < 5000)
	{
		result = renderer.takeResult();
		QTest::qWait(5);
	}
	QVERIFY2(result, renderer.lastError().c_str());
	QCOMPARE(result->completion.frame_id, frame->id);
	QCOMPARE(result->completion.status, render::FrameStatus::TargetUnavailable);
	QVERIFY(!renderer.lastError().empty());
}

void VelloRendererTest::offscreenGpuMatchesReference()
{
	auto const frame = completeOperationFrame(7);
	QVERIFY(frame);
	render::VelloRenderer renderer;
	auto const rendered = renderer.renderOffscreen(frame);
	QVERIFY2(rendered, renderer.lastError().c_str());
	QCOMPARE(rendered->width, std::uint32_t(128));
	QCOMPARE(rendered->height, std::uint32_t(128));
	auto const actual = imageFromVello(*rendered);
	auto const expected = referenceImage(*frame);

	QCOMPARE(actual.pixelColor(2, 2), QColor(Qt::white));
	QVERIFY(actual.pixelColor(10, 10).red() > 180);
	QVERIFY(actual.pixelColor(104, 16).green() > 180);
	QVERIFY(actual.pixelColor(100, 48) != QColor(Qt::white));

	auto const difference = compareImages(actual, expected);
	qInfo() << "Vello/QPainter mean channel delta" << difference.mean_channel_delta
	        << "high-delta pixels" << difference.high_delta_pixels;
	QVERIFY(difference.mean_channel_delta < 3);
	QVERIFY(difference.high_delta_pixels < actual.width() * actual.height() / 50);
}

void VelloRendererTest::irValueTypesCrossTheBridgeIntact()
{
	// Fill rules, a sheared transform, distinct color channels and a
	// multiply pass each expose a mismatch between the IR types and their
	// Rust-side reading (swapped enum values, transform or channel order).
	auto ring = [](double left, render::FillRule rule) {
		render::PathBuilder path(rule);
		for (auto inset : { 8.0, 20.0 })
		{
			path.moveTo({ left + inset, inset });
			path.lineTo({ left + 64 - inset, inset });
			path.lineTo({ left + 64 - inset, 64 - inset });
			path.lineTo({ left + inset, 64 - inset });
			path.close();
		}
		return path.finish();
	};
	auto const orange = render::Color { 51400, 12850, 2570, 65535 };  // (200, 50, 10)
	render::RenderIRBuilder base(47, { 0, 0, 192, 64 });
	base.fillPath(ring(0, render::FillRule::OddEven), orange);
	base.fillPath(ring(64, render::FillRule::Winding), orange);
	base.pushTransform({ 1, 0, 0.5, 1, 0, 0 });
	render::PathBuilder bar(render::FillRule::Winding);
	bar.moveTo({ 136, 8 });
	bar.lineTo({ 144, 8 });
	bar.cubicTo({ 144, 24 }, { 144, 40 }, { 144, 56 });
	bar.lineTo({ 136, 56 });
	bar.close();
	base.fillPath(bar.finish(), render::fromQColor(Qt::black));
	base.popTransform();

	render::RenderIRBuilder tint(48, { 0, 0, 192, 64 });
	tint.fillPath(rectangle(0, 28, 192, 36), render::Color { 32896, 65535, 32896, 65535 });

	auto frame = std::make_shared<render::FramePacket>();
	frame->id = 12;
	frame->revision = 48;
	frame->view = { 192, 64, 1, {} };
	frame->vector_passes.push_back({ base.finish() });
	frame->vector_passes.push_back({ tint.finish(), render::BlendMode::Multiply });

	render::VelloRenderer renderer;
	auto const rendered = renderer.renderOffscreen(frame);
	QVERIFY2(rendered, renderer.lastError().c_str());
	auto const actual = imageFromVello(*rendered);
	auto const expected = referenceImage(*frame);

	// Even-odd leaves the inner square open; winding fills it.
	QCOMPARE(actual.pixelColor(32, 24), QColor(Qt::white));
	QCOMPARE(actual.pixelColor(12, 16), QColor(200, 50, 10));
	QCOMPARE(actual.pixelColor(96, 24), QColor(200, 50, 10));
	// The shear (x' = x + 0.5 y) moves the bar's bottom right by 28 px.
	QVERIFY(actual.pixelColor(140 + 4, 12).lightness() < 30);
	QVERIFY(actual.pixelColor(140 + 26, 52).lightness() < 30);
	QCOMPARE(actual.pixelColor(140, 52), QColor(Qt::white));
	// Multiply by (128, 255, 128): white becomes the tint, orange darkens.
	auto const tinted_white = actual.pixelColor(32, 32);
	QVERIFY(std::abs(tinted_white.red() - 128) <= 2 && tinted_white.green() >= 254
	        && std::abs(tinted_white.blue() - 128) <= 2);
	auto const tinted_orange = actual.pixelColor(96, 32);
	QVERIFY(std::abs(tinted_orange.red() - 100) <= 2 && std::abs(tinted_orange.green() - 50) <= 1
	        && std::abs(tinted_orange.blue() - 5) <= 2);

	auto const difference = compareImages(actual, expected);
	qInfo() << "IR value types Vello/QPainter mean channel delta" << difference.mean_channel_delta
	        << "high-delta pixels" << difference.high_delta_pixels;
	QVERIFY(difference.mean_channel_delta < 1.5);
	QVERIFY(difference.high_delta_pixels < actual.width() + actual.height());
}

void VelloRendererTest::groupCompositionIsExactAcrossBatches()
{
	// Pins every compositing path in pixels: the background clear before a
	// leading group, group accumulation over several batches, multiply and
	// opacity group composites, and a later plain batch blending onto the
	// frame. The split frame must also match the frame whose passes are
	// recorded as single scenes (vello layers instead of groups).
	auto const background = color8(40, 80, 160);
	render::VelloRenderer renderer;
	auto const split = renderer.renderOffscreen(groupCompositionFrame(14, 2000), background);
	QVERIFY2(split, renderer.lastError().c_str());
	auto const whole = renderer.renderOffscreen(groupCompositionFrame(15, 1), background);
	QVERIFY2(whole, renderer.lastError().c_str());

	struct Expected
	{
		QPoint at;
		double red, green, blue;
	};
	auto const bg = std::array<double, 3> { 40, 80, 160 };
	auto const first = std::array<double, 3> { bg[0] * 128 / 255, bg[1], bg[2] * 64 / 255 };
	auto const half_red = std::array<double, 3> { (255 + bg[0]) / 2, bg[1] / 2, bg[2] / 2 };
	auto const half_green = std::array<double, 3> { bg[0] / 2, (255 + bg[1]) / 2, bg[2] / 2 };
	auto const alpha = 128.0 / 255;
	Expected const expected[] = {
		{ { 64, 128 }, first[0], first[1], first[2] },
		{ { 256, 128 }, half_red[0], half_red[1], half_red[2] },
		{ { 416, 128 }, half_green[0], half_green[1], half_green[2] },
		{ { 96, 320 }, first[0], first[1] * 128 / 255, first[2] },
		{ { 32, 448 }, first[0] * 128 / 255, first[1] * 128 / 255, first[2] * 128 / 255 },
		{ { 256, 320 }, half_red[0], half_red[1] * 128 / 255, half_red[2] },
		{ { 480, 480 }, 255, 255, 0 },
		{ { 480, 32 }, 255 * alpha + half_green[0] * (1 - alpha),
		               255 * alpha + half_green[1] * (1 - alpha), half_green[2] * (1 - alpha) },
	};
	for (auto const* rendered : { &*split, &*whole })
	{
		auto const image = imageFromVello(*rendered);
		for (auto const& sample : expected)
		{
			auto const actual = image.pixelColor(sample.at);
			auto const close = std::abs(actual.red() - sample.red) <= 2
			                   && std::abs(actual.green() - sample.green) <= 2
			                   && std::abs(actual.blue() - sample.blue) <= 2
			                   && actual.alpha() == 255;
			QVERIFY2(close, qPrintable(QStringLiteral("(%1, %2) is (%3, %4, %5, %6), expected (%7, %8, %9)")
				.arg(sample.at.x()).arg(sample.at.y())
				.arg(actual.red()).arg(actual.green()).arg(actual.blue()).arg(actual.alpha())
				.arg(sample.red, 0, 'f', 1).arg(sample.green, 0, 'f', 1).arg(sample.blue, 0, 'f', 1)));
		}
	}

	auto const difference = compareImages(imageFromVello(*split), imageFromVello(*whole));
	qInfo() << "Split/whole group composition mean channel delta" << difference.mean_channel_delta
	        << "high-delta pixels" << difference.high_delta_pixels;
	QVERIFY(difference.mean_channel_delta < 0.5);
	QCOMPARE(difference.high_delta_pixels, 0);
}

void VelloRendererTest::imagesSurviveAnImagelessBatch()
{
	// vello 0.12.1 fixed images turning transparent in a render that follows
	// one without images. Batch splitting produces exactly that sequence, so
	// the image after the image-less batches must still be opaque, and the
	// split frame must match the frame recorded as one scene.
	render::VelloRenderer renderer;
	auto const split = renderer.renderOffscreen(interleavedImageFrame(16, 2000), color8(0, 0, 0));
	QVERIFY2(split, renderer.lastError().c_str());
	auto const whole = renderer.renderOffscreen(interleavedImageFrame(17, 1), color8(0, 0, 0));
	QVERIFY2(whole, renderer.lastError().c_str());

	for (auto const* rendered : { &*split, &*whole })
	{
		auto const image = imageFromVello(*rendered);
		QCOMPARE(image.pixelColor(32, 32), QColor(Qt::green));
		QCOMPARE(image.pixelColor(256, 256), QColor(Qt::red));
		QCOMPARE(image.pixelColor(480, 480), QColor(Qt::green));
	}
	auto const difference = compareImages(imageFromVello(*split), imageFromVello(*whole));
	QCOMPARE(difference.high_delta_pixels, 0);
}

void VelloRendererTest::cubicBezierRemainsCurvedOnGpu()
{
	// Map geometry is retained in millimetres and enlarged by the view transform.
	// Exercise that split explicitly; flattening before the pass transform would
	// turn a small-world-coordinate cubic into a visibly faceted polyline.
	constexpr auto world_scale = 0.001;
	render::RenderIRBuilder builder(45, { 0, 0, 64 * world_scale, 64 * world_scale });
	render::PathBuilder curve;
	curve.moveTo({ 8 * world_scale, 56 * world_scale });
	curve.cubicTo(
		{ 8 * world_scale, 8 * world_scale },
		{ 56 * world_scale, 8 * world_scale },
		{ 56 * world_scale, 56 * world_scale }
	);
	builder.strokePath(
		curve.finish(), render::fromQColor(Qt::black),
		{ .width = 2 * world_scale, .cap = render::LineCap::Flat,
		  .join = render::LineJoin::Round, .miter_limit = 4 }
	);

	auto frame = std::make_shared<render::FramePacket>();
	frame->id = 10;
	frame->revision = 45;
	frame->view = { 64, 64, 1, { 1 / world_scale, 0, 0, 1 / world_scale, 0, 0 } };
	frame->vector_passes.push_back({ builder.finish() });

	render::VelloRenderer renderer;
	auto const rendered = renderer.renderOffscreen(frame);
	QVERIFY2(rendered, renderer.lastError().c_str());
	auto const actual = imageFromVello(*rendered);
	auto const expected = referenceImage(*frame);

	// A cubic reaches the center around y=20. Treating its control points as
	// polyline vertices instead would draw a horizontal segment around y=8.
	QVERIFY(actual.pixelColor(32, 20).lightness() < 80);
	QVERIFY(actual.pixelColor(32, 8).lightness() > 220);
	auto const difference = compareImages(actual, expected);
	QVERIFY(difference.mean_channel_delta < 1.5);
}

void VelloRendererTest::affineImageSourceCropMatchesReference()
{
	constexpr auto width = std::uint32_t(6);
	constexpr auto height = std::uint32_t(6);
	auto pixels = std::make_shared<std::vector<std::uint8_t>>(
		std::size_t(width * height * 4), std::uint8_t(0)
	);
	for (auto y = std::uint32_t(0); y < height; ++y)
	{
		for (auto x = std::uint32_t(0); x < width; ++x)
		{
			auto const offset = std::size_t((y * width + x) * 4);
			(*pixels)[offset + 0] = 255;
			(*pixels)[offset + 1] = 0;
			(*pixels)[offset + 2] = 255;
			(*pixels)[offset + 3] = 255;
			if (x >= 1 && x < 5 && y >= 1 && y < 5)
			{
				(*pixels)[offset + 0] = std::uint8_t(20 + x * 15);
				(*pixels)[offset + 1] = std::uint8_t(160 + y * 12);
				(*pixels)[offset + 2] = 35;
				(*pixels)[offset + 3] = std::uint8_t(80 + x * 20);
			}
		}
	}
	auto image = std::make_shared<const render::ImageData>(render::ImageData {
		width, height, width * 4, std::move(pixels), {}
	});

	render::RenderIRBuilder builder(44, { 0, 0, 64, 64 });
	builder.drawImage(
		std::move(image),
		{ 1, 1, 4, 4 },
		{ 4, 1, -1, 4, 20, 10 }
	);
	auto frame = std::make_shared<render::FramePacket>();
	frame->id = 9;
	frame->revision = 44;
	frame->view = { 64, 64, 1, {} };
	frame->vector_passes.push_back({ builder.finish() });

	render::VelloRenderer renderer;
	auto const transparent = render::Color { 0, 0, 0, 0 };
	auto const rendered = renderer.renderOffscreen(frame, transparent);
	QVERIFY2(rendered, renderer.lastError().c_str());
	auto const actual = imageFromVello(*rendered);
	auto const expected = referenceImage(*frame, Qt::transparent);

	QCOMPARE(actual.pixelColor(8, 8), QColor(Qt::transparent));
	QCOMPARE(expected.pixelColor(8, 8), QColor(Qt::transparent));
	QVERIFY(actual.pixelColor(29, 25).green() > 100);
	QVERIFY(actual.pixelColor(29, 25).alpha() > 50);

	auto const difference = compareImages(actual, expected);
	qInfo() << "Affine cropped image Vello/QPainter mean channel delta"
	        << difference.mean_channel_delta
	        << "high-delta pixels" << difference.high_delta_pixels;
	QVERIFY(difference.mean_channel_delta < 3.2);
	QVERIFY(difference.high_delta_pixels
	        < 2 * (actual.width() + actual.height()));
}

void VelloRendererTest::premultipliedImageMatchesReference()
{
	constexpr auto width = std::uint32_t(4);
	constexpr auto height = std::uint32_t(4);
	auto pixels = std::make_shared<std::vector<std::uint8_t>>(
		std::size_t(width * height * 4));
	for (auto index = std::size_t(0); index < pixels->size(); index += 4)
	{
		(*pixels)[index + 0] = 96;
		(*pixels)[index + 1] = 32;
		(*pixels)[index + 2] = 16;
		(*pixels)[index + 3] = 128;
	}
	auto image = std::make_shared<const render::ImageData>(render::ImageData {
		width, height, width * 4, std::move(pixels), {},
		render::ImageAlphaType::Premultiplied,
	});
	render::RenderIRBuilder builder(46, { 0, 0, 32, 32 });
	builder.drawImage(std::move(image), { 8, 8, 16, 16 });
	auto frame = std::make_shared<render::FramePacket>();
	frame->id = 11;
	frame->revision = 46;
	frame->view = { 32, 32, 1, {} };
	frame->vector_passes.push_back({ builder.finish() });

	render::VelloRenderer renderer;
	auto const rendered = renderer.renderOffscreen(frame);
	QVERIFY2(rendered, renderer.lastError().c_str());
	auto const actual = imageFromVello(*rendered);
	auto const expected = referenceImage(*frame);
	auto const difference = compareImages(actual, expected);
	QVERIFY(difference.mean_channel_delta < 1.5);
	QVERIFY(difference.high_delta_pixels < actual.width() + actual.height());
}

void VelloRendererTest::miterLimitOneMatchesReference()
{
	render::RenderIRBuilder builder(43, { 0, 0, 64, 64 });
	builder.fillPath(rectangle(0, 0, 64, 64), render::fromQColor(Qt::white));
	render::PathBuilder corner;
	corner.moveTo({ 12, 48 });
	corner.lineTo({ 32, 48 });
	corner.lineTo({ 32, 16 });
	builder.strokePath(
		corner.finish(), render::fromQColor(Qt::black),
		{
			.width = 12,
			.cap = render::LineCap::Flat,
			.join = render::LineJoin::Miter,
			.miter_limit = 1,
		}
	);

	auto frame = std::make_shared<render::FramePacket>();
	frame->id = 8;
	frame->revision = 43;
	frame->view = { 64, 64, 1, {} };
	frame->vector_passes.push_back({ builder.finish() });

	render::VelloRenderer renderer;
	auto const rendered = renderer.renderOffscreen(frame);
	QVERIFY2(rendered, renderer.lastError().c_str());
	auto const actual = imageFromVello(*rendered);
	auto const expected = referenceImage(*frame);

	// This pixel is inside QPen's 90-degree miter but outside a bevel fallback.
	QVERIFY(expected.pixelColor(35, 52).lightness() < 30);
	QVERIFY(actual.pixelColor(35, 52).lightness() < 30);
}

void VelloRendererTest::selectionHandleGlyphsSurviveHighDpi()
{
	render::OverlaySceneBuilder builder;
	builder.begin(43, { 0, 0, 64, 64 });
	PointHandles handles;
	handles.setScaleFactor(2);
	handles.drawCurveHandleLine(
		&builder, { 16, 32 }, { 48, 32 },
		PointHandles::NormalHandle, PointHandles::NormalHandleState
	);
	handles.draw(
		&builder, { 16, 32 },
		PointHandles::NormalHandle, PointHandles::NormalHandleState
	);
	handles.draw(
		&builder, { 48, 32 },
		PointHandles::CurveHandle, PointHandles::NormalHandleState
	);

	render::FrameRequest request;
	request.view = { 64, 64, 2, {} };
	request.above_map.push_back({
		builder.finish(), render::BlendMode::SourceOver, 1, false,
		render::VectorPass::Space::Viewport,
	});
	render::FramePlanner planner;
	auto const frame = planner.plan(request);
	render::VelloRenderer renderer;
	auto const rendered = renderer.renderOffscreen(frame, render::fromQColor(Qt::black));
	QVERIFY2(rendered, renderer.lastError().c_str());
	auto const image = imageFromVello(*rendered);

	auto is_blue = [&image](int x, int y) {
		auto const color = image.pixelColor(2 * x, 2 * y);
		return color.blue() > 200 && color.red() < 80 && color.green() < 80;
	};
	QVERIFY(image.pixelColor(32, 64).lightness() < 30);
	QVERIFY(is_blue(16, 38));
	QVERIFY(image.pixelColor(32, 73).lightness() > 220);
	QVERIFY(is_blue(32, 32));
	QVERIFY(image.pixelColor(96, 64).lightness() < 30);
	QVERIFY(is_blue(48, 38));
	QVERIFY(image.pixelColor(96, 73).lightness() > 220);
}

void VelloRendererTest::mapCorpusMatchesReference()
{
	struct Scenario
	{
		QString file;
		double device_pixel_ratio;
		double rotation_degrees;
		bool overprinting;
	};
	auto const scenarios = std::vector<Scenario> {
		{ example(QStringLiteral("complete map.omap")), 1, 0, false },
		{ example(QStringLiteral("complete map.omap")), 2, 17, false },
		{ example(QStringLiteral("overprinting.omap")), 1, 0, true },
		{ example(QStringLiteral("overprinting.omap")), 2, -11, true },
		{
			QDir(QString::fromUtf8(MAPPER_TEST_SOURCE_DIR)).absoluteFilePath(
				QStringLiteral("data/symbols/line-symbol-border-variants.omap")
			),
			1.5,
			23,
			false,
		},
	};

	render::VelloRenderer renderer;
	for (auto const& scenario : scenarios)
	{
		Map map;
		QVERIFY2(map.loadFrom(scenario.file), qPrintable(scenario.file));
		auto const frame = mapFrame(
			map, { 512, 384 }, scenario.device_pixel_ratio,
			scenario.rotation_degrees, scenario.overprinting
		);
		QVERIFY(frame);
		auto const rendered = renderer.renderOffscreen(frame);
		QVERIFY2(rendered, renderer.lastError().c_str());
		auto const actual = imageFromVello(*rendered);
		auto const expected = referenceImage(*frame);
		QCOMPARE(actual.size(), expected.size());
		auto const difference = compareImages(actual, expected);
		qInfo() << scenario.file
		        << "DPR" << scenario.device_pixel_ratio
		        << "rotation" << scenario.rotation_degrees
		        << "overprint" << scenario.overprinting
		        << "mean delta" << difference.mean_channel_delta
		        << "high-delta pixels" << difference.high_delta_pixels;
		QVERIFY2(
			difference.mean_channel_delta < 3,
			qPrintable(QStringLiteral("Mean channel delta %1 for %2")
			           .arg(difference.mean_channel_delta).arg(scenario.file))
		);
		QVERIFY2(
			difference.high_delta_pixels < actual.width() * actual.height() / 50,
			qPrintable(QStringLiteral("%1 high-delta pixels for %2")
			           .arg(difference.high_delta_pixels).arg(scenario.file))
		);
	}
}

void VelloRendererTest::nativeSurfaceLifecyclePresentsCurrentFrame()
{
	if (qEnvironmentVariableIsSet("MAPPER_TEST_SKIP_ONSCREEN"))
		QSKIP("Needs a visible on-screen window (MAPPER_TEST_SKIP_ONSCREEN is set: the display is locked or absent)");
	Map map;
	QVERIFY(map.loadFrom(example(QStringLiteral("complete map.omap"))));
	QWidget host;
	host.setWindowFlag(Qt::WindowStaysOnTopHint);
	auto* layout = new QVBoxLayout(&host);
	layout->setContentsMargins(0, 0, 0, 0);
	presentation::VelloCanvas canvas;
	layout->addWidget(&canvas);
	host.resize(640, 480);
	host.show();
	QVERIFY(QTest::qWaitForWindowExposed(&host, 15000));
	host.raise();
	host.activateWindow();
	QTRY_COMPARE(canvas.surfaceState().phase, presentation::SurfacePhase::Exposed);
	QCOMPARE(canvas.surfaceState().device_pixel_ratio, canvas.devicePixelRatioF());
	QCOMPARE(
		canvas.surfaceState().physical_width,
		std::uint32_t(qCeil(canvas.width() * canvas.surfaceState().device_pixel_ratio))
	);
	QCOMPARE(
		canvas.surfaceState().physical_height,
		std::uint32_t(qCeil(canvas.height() * canvas.surfaceState().device_pixel_ratio))
	);
	QTest::qWait(250);
	auto const first = mapFrame(map, canvas.size());
	QVERIFY(first);
	canvas.setFrame(first);
	auto const first_result = waitForPresentedResult(canvas, first->id);
	QVERIFY2(first_result, canvas.lastError().c_str());
	QCOMPARE(first_result->completion.status, render::FrameStatus::Presented);
	QCOMPARE(first_result->revision, first->revision);
	QCOMPARE(first_result->surface_sequence, canvas.surfaceState().sequence);
	QCOMPARE(first_result->scene_count, std::uint32_t(first->vector_passes.size()));
	QCOMPARE(canvas.encodedSceneCount(), first->vector_passes.size());

	host.hide();
	QTRY_COMPARE(canvas.surfaceState().phase, presentation::SurfacePhase::Hidden);
	host.show();
	QVERIFY(QTest::qWaitForWindowExposed(&host, 15000));
	QTRY_COMPARE(canvas.surfaceState().phase, presentation::SurfacePhase::Exposed);
	auto const resumed = waitForPresentedResult(canvas, first->id);
	QVERIFY2(resumed, canvas.lastError().c_str());
	QCOMPARE(resumed->completion.status, render::FrameStatus::Presented);
	QCOMPARE(resumed->surface_sequence, canvas.surfaceState().sequence);
}

void VelloRendererTest::gpuFaultsRecoverWithoutAborting()
{
	if (qEnvironmentVariableIsSet("MAPPER_TEST_SKIP_ONSCREEN"))
		QSKIP("Needs a visible on-screen window (MAPPER_TEST_SKIP_ONSCREEN is set: the display is locked or absent)");
	Map map;
	QVERIFY(map.loadFrom(example(QStringLiteral("complete map.omap"))));
	QWidget host;
	host.setWindowFlag(Qt::WindowStaysOnTopHint);
	auto* layout = new QVBoxLayout(&host);
	layout->setContentsMargins(0, 0, 0, 0);
	presentation::VelloCanvas canvas;
	int failure_reports = 0;
	QString reported_error;
	canvas.setRenderFailureHandler([&](const QString& error) {
		++failure_reports;
		reported_error = error;
	});
	layout->addWidget(&canvas);
	host.resize(640, 480);
	host.show();
	QVERIFY(QTest::qWaitForWindowExposed(&host, 15000));
	QTRY_COMPARE(canvas.surfaceState().phase, presentation::SurfacePhase::Exposed);
	QTest::qWait(250);

	auto const first = mapFrame(map, canvas.size());
	QVERIFY(first);
	canvas.setFrame(first);
	QVERIFY2(waitForPresentedResult(canvas, first->id), canvas.lastError().c_str());

	// A single fault, e.g. a GPU driver reset: the canvas discards the device,
	// recreates it, and presents the same frame without bothering the user.
	render::VelloRenderer::injectFrameFailuresForTesting(1);
	auto const second = mapFrame(map, canvas.size());
	canvas.setFrame(second);
	QVERIFY2(waitForPresentedResult(canvas, second->id), canvas.lastError().c_str());
	QCOMPARE(failure_reports, 0);
	QVERIFY(!canvas.renderFailed());

	// Persistent faults: after the bounded recovery attempts, the user is told
	// once, and the application keeps running.
	render::VelloRenderer::injectFrameFailuresForTesting(presentation::VelloCanvas::max_recovery_attempts + 1);
	auto const third = mapFrame(map, canvas.size());
	canvas.setFrame(third);
	QElapsedTimer elapsed;
	elapsed.start();
	while (failure_reports == 0 && elapsed.elapsed() < 10000)
	{
		canvas.takeResult();
		QTest::qWait(10);
	}
	QCOMPARE(failure_reports, 1);
	QVERIFY(canvas.renderFailed());
	QVERIFY(reported_error.contains(QLatin1String("injected")));
	QTest::qWait(1000);
	while (canvas.takeResult()) {}
	QCOMPARE(failure_reports, 1);

	// Once the GPU works again, the next frame presents and clears the state.
	auto const fourth = mapFrame(map, canvas.size());
	canvas.setFrame(fourth);
	QVERIFY2(waitForPresentedResult(canvas, fourth->id), canvas.lastError().c_str());
	QVERIFY(!canvas.renderFailed());

	// A fault after which no new GPU device can be created must also end in
	// one report, not in an endless retry loop.
	render::VelloRenderer::injectFrameFailuresForTesting(1);
	render::VelloRenderer::injectSurfaceTargetFailuresForTesting(1000);
	auto const fifth = mapFrame(map, canvas.size());
	canvas.setFrame(fifth);
	elapsed.restart();
	while (failure_reports == 1 && elapsed.elapsed() < 10000)
	{
		canvas.takeResult();
		QTest::qWait(10);
	}
	QCOMPARE(failure_reports, 2);
	QVERIFY(canvas.renderFailed());
	render::VelloRenderer::injectSurfaceTargetFailuresForTesting(0);
	render::VelloRenderer::injectFrameFailuresForTesting(0);

	// A surface which refuses its configuration for a while, as on a locked
	// desktop, is not a fault: frames wait, then present, and nobody is told.
	auto const sixth = mapFrame(map, canvas.size());
	canvas.setFrame(sixth);
	QVERIFY2(waitForPresentedResult(canvas, sixth->id), canvas.lastError().c_str());
	auto const reports_before = failure_reports;
	render::VelloRenderer::injectSurfaceConfigureFailuresForTesting(5);
	host.resize(host.width() + 16, host.height());  // forces a reconfiguration
	auto const seventh = mapFrame(map, canvas.size());
	canvas.setFrame(seventh);
	QVERIFY2(waitForPresentedResult(canvas, seventh->id), canvas.lastError().c_str());
	QCOMPARE(failure_reports, reports_before);
	QVERIFY(!canvas.renderFailed());
	render::VelloRenderer::injectSurfaceConfigureFailuresForTesting(0);
}

void VelloRendererTest::nativeSurfacePresentsConsecutiveFrames()
{
	// Every new frame must reach Presented on a native surface, not only the
	// first one after the surface appears. This guards the swap-chain
	// acquire/present path (wgpu 30 moved present() to Queue::present()),
	// which offscreen rendering and single-frame checks never exercise.
	if (qEnvironmentVariableIsSet("MAPPER_TEST_SKIP_ONSCREEN"))
		QSKIP("Needs a visible on-screen window (MAPPER_TEST_SKIP_ONSCREEN is set: the display is locked or absent)");
	Map map;
	QVERIFY(map.loadFrom(example(QStringLiteral("complete map.omap"))));
	auto const snapshot = map.publishRenderSnapshot();
	QVERIFY(snapshot);
	QWidget host;
	host.setWindowFlag(Qt::WindowStaysOnTopHint);
	auto* layout = new QVBoxLayout(&host);
	layout->setContentsMargins(0, 0, 0, 0);
	presentation::VelloCanvas canvas;
	layout->addWidget(&canvas);
	host.resize(640, 480);
	host.show();
	QVERIFY(QTest::qWaitForWindowExposed(&host, 15000));
	host.raise();
	host.activateWindow();
	QTRY_COMPARE(canvas.surfaceState().phase, presentation::SurfacePhase::Exposed);
	QTest::qWait(250);

	auto const viewport = canvas.size();
	auto const extent = map.calculateExtent(true).toAlignedRect().adjusted(-1, -1, 1, 1);
	auto const fit = std::min(
		(viewport.width() - 40.0) / extent.width(),
		(viewport.height() - 40.0) / extent.height()
	);
	// One planner, so frame ids are distinct and increasing.
	render::FramePlanner planner;
	render::FrameId previous_id = 0;
	for (auto const zoom : {1.0, 1.5, 2.0, 3.0, 4.5, 1.0})
	{
		auto const scale = fit * zoom;
		QTransform transform;
		transform.translate(viewport.width() / 2.0, viewport.height() / 2.0);
		transform.scale(scale, scale);
		transform.translate(-extent.center().x(), -extent.center().y());
		auto const visible = QRectF(extent.center().x() - viewport.width() / (2 * scale),
		                            extent.center().y() - viewport.height() / (2 * scale),
		                            viewport.width() / scale, viewport.height() / scale);
		auto const frame = planner.plan(*snapshot, {
			{
				std::uint32_t(viewport.width()),
				std::uint32_t(viewport.height()),
				1,
				render::fromQTransform(transform),
			},
			{
				render::fromQRectF(visible),
				scale,
				RenderConfig::Screen | RenderConfig::HelperSymbols,
				1,
			},
			false,
		});
		QVERIFY(frame);
		QVERIFY(frame->id > previous_id);
		previous_id = frame->id;
		canvas.setFrame(frame);
		auto const result = waitForPresentedResult(canvas, frame->id);
		QVERIFY2(result, qPrintable(QStringLiteral("frame %1 at zoom %2 was not presented: %3")
		                            .arg(frame->id).arg(zoom)
		                            .arg(QString::fromStdString(canvas.lastError()))));
		QCOMPARE(result->completion.status, render::FrameStatus::Presented);
		QCOMPARE(result->surface_sequence, canvas.surfaceState().sequence);
	}
}

QTEST_MAIN(VelloRendererTest)
