/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#ifndef OPENORIENTEERING_VELLO_CANVAS_H
#define OPENORIENTEERING_VELLO_CANVAS_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <QCursor>
#include <QEvent>
#include <QPointF>
#include <QWidget>
#include <QString>
#include <QTimer>

#include "presentation/native_surface.h"
#include "render/vello_renderer.h"

namespace OpenOrienteering::presentation {

/**
 * QWidget host for the render-only native Vello surface.
 *
 * It owns no Map or MapView. Native-surface events are forwarded once to the
 * parent QWidget, which remains the input authority and owns all interaction,
 * frame planning, and revision selection.
 */
class VelloCanvas : public QWidget
{
public:
	explicit VelloCanvas(QWidget* parent = nullptr);
	~VelloCanvas() override;

	void setFrame(
		render::FramePacketPtr frame,
		render::Color background = { 65535, 65535, 65535, 65535 }
	);
	/** Updates only the camera over the most recently completed content generation. */
	void setCameraFrame(render::FramePacketPtr frame);
	std::optional<render::VelloFrameResult> takeResult();
	const std::optional<render::VelloFrameResult>& lastResult() const noexcept;
	const render::FramePacketPtr& currentFrame() const noexcept;
	std::string lastError() const;
	const NativeSurfaceState& surfaceState() const noexcept;
	std::size_t encodedSceneCount() const noexcept;
	/** Diagnostic: whether a submitted content generation is still encoding. */
	bool contentPending() const noexcept;
	void setPresentationCursor(const QCursor& cursor);
	QCursor presentationCursor() const;
	static QEvent::Type touchGestureHandoffEventType() noexcept;
	/** Re-plan after the asynchronous native surface resize catches up. */
	void setSurfaceGeometryChangedHandler(std::function<void()> handler);
	/**
	 * Called once when the GPU renderer keeps failing after recovery attempts.
	 *
	 * A failed frame (e.g. after a GPU driver reset, sleep/resume or a GPU
	 * switch) discards the GPU device, and the canvas recreates it a few times
	 * with increasing delays. If that does not help, the handler is told the
	 * renderer's error. Afterwards, each new frame (e.g. after an edit, a pan
	 * or a resize) makes one more attempt, and rendering resumes by itself
	 * when one succeeds.
	 */
	void setRenderFailureHandler(std::function<void(const QString&)> handler);
	/** Number of recovery attempts before the failure handler is called. */
	static constexpr int max_recovery_attempts = 3;
	/** Whether the renderer gave up after repeated failures. */
	bool renderFailed() const noexcept { return render_failed_; }

private:
	bool forwardInputEvent(QEvent* event);
	void submitCurrentFrame();
	void pollResults();
	void checkContentStaleness();
	void handleFrameFailure();

	NativeSurfaceWindow* surface_ = nullptr;
	QWidget* container_ = nullptr;
	std::unique_ptr<render::VelloRenderer> renderer_;
	render::FramePacketPtr frame_;
	render::FramePacketPtr content_frame_;
	render::Color background_ { 65535, 65535, 65535, 65535 };
	NativeSurfaceState surface_state_;
	std::function<void()> surface_geometry_changed_handler_;
	QTimer completion_timer_;
	QTimer retry_timer_;
	QTimer recovery_timer_;
	std::function<void(const QString&)> render_failure_handler_;
	int consecutive_failures_ = 0;
	std::uint64_t frame_generation_ = 0;  ///< Counts setFrame() and setCameraFrame() calls
	std::uint64_t last_recovery_generation_ = 0;
	bool render_failed_ = false;
	std::deque<render::VelloFrameResult> results_;
	std::optional<render::VelloFrameResult> last_result_;
	render::Revision awaited_revision_ = 0;
	render::Revision last_presented_revision_ = 0;
	std::chrono::steady_clock::time_point awaited_since_;
	bool stale_warning_issued_ = false;
	bool forwarding_single_touch_ = false;
	QPointF single_touch_position_;
	QPointF single_touch_global_position_;
};

}  // namespace OpenOrienteering::presentation

#endif
