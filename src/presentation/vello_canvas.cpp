/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#include "presentation/vello_canvas.h"

#include <algorithm>
#include <chrono>
#include <utility>

#include <QtGlobal>
#include <QCoreApplication>
#include <QEnterEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QNativeGestureEvent>
#include <QStandardPaths>
#include <QTabletEvent>
#include <QTouchEvent>
#include <QVBoxLayout>
#include <QWheelEvent>

namespace OpenOrienteering::presentation {

QEvent::Type VelloCanvas::touchGestureHandoffEventType() noexcept
{
	static const auto type =
	    static_cast<QEvent::Type>(QEvent::registerEventType());
	return type;
}

VelloCanvas::VelloCanvas(QWidget* parent)
 : QWidget(parent)
 , surface_(new NativeSurfaceWindow())
 , container_(QWidget::createWindowContainer(surface_, this))
 , renderer_(std::make_unique<render::VelloRenderer>())
{
	setObjectName(QStringLiteral("mapVelloCanvas"));
	// GPU devices are created when the surface is first exposed, after this.
	render::VelloRenderer::setPipelineCacheDirectory(
		QStandardPaths::writableLocation(QStandardPaths::CacheLocation).toStdString());
	setFocusPolicy(Qt::NoFocus);
	setAttribute(Qt::WA_TransparentForMouseEvents);
	container_->setFocusPolicy(Qt::NoFocus);
	container_->setAttribute(Qt::WA_TransparentForMouseEvents);
	auto* layout = new QVBoxLayout(this);
	layout->setContentsMargins(0, 0, 0, 0);
	layout->setSpacing(0);
	layout->addWidget(container_);
	completion_timer_.setInterval(8);
	connect(&completion_timer_, &QTimer::timeout, this, &VelloCanvas::pollResults);
	retry_timer_.setSingleShot(true);
	retry_timer_.setInterval(100);
	// Target creation may fail while a newly exposed platform surface is still
	// settling. Re-publish the lifecycle state so the renderer prepares that
	// native target again; merely resubmitting the frame cannot recover it.
	connect(&retry_timer_, &QTimer::timeout, surface_, &NativeSurfaceWindow::refreshState);
	// After a failed frame the renderer has discarded its GPU device;
	// re-publishing the lifecycle state prepares a new one.
	recovery_timer_.setSingleShot(true);
	connect(&recovery_timer_, &QTimer::timeout, surface_, &NativeSurfaceWindow::refreshState);

	surface_->setStateHandler([this](auto const& state) {
		const auto geometry_changed =
		    state.physical_width != surface_state_.physical_width
		    || state.physical_height != surface_state_.physical_height
		    || state.device_pixel_ratio != surface_state_.device_pixel_ratio;
		surface_state_ = state;
		if (!renderer_->setSurface(state))
			qFatal("Vello lifecycle queue rejected an ordered native surface state");
		if (state.phase == SurfacePhase::Exposed)
			submitCurrentFrame();
		else
			retry_timer_.stop();
		if (geometry_changed && surface_geometry_changed_handler_)
			surface_geometry_changed_handler_();
	});
	surface_->setInputHandler([this](QEvent* event) { return forwardInputEvent(event); });
}

void VelloCanvas::setSurfaceGeometryChangedHandler(std::function<void()> handler)
{
	surface_geometry_changed_handler_ = std::move(handler);
}

void VelloCanvas::setRenderFailureHandler(std::function<void(const QString&)> handler)
{
	render_failure_handler_ = std::move(handler);
}

void VelloCanvas::handleFrameFailure()
{
	completion_timer_.stop();
	retry_timer_.stop();
	++consecutive_failures_;
	auto const error = renderer_->lastError();
	if (consecutive_failures_ <= max_recovery_attempts)
	{
		qWarning("VelloCanvas: frame failed, recreating the GPU renderer (attempt %d of %d): %s",
		         consecutive_failures_, max_recovery_attempts, error.c_str());
		recovery_timer_.start(100 * (1 << (consecutive_failures_ - 1)));
		return;
	}
	recovery_timer_.stop();
	if (render_failed_)
		return;
	render_failed_ = true;
	last_recovery_generation_ = frame_generation_;
	qWarning("VelloCanvas: GPU rendering failed %d times in a row: %s",
	         consecutive_failures_, error.c_str());
	if (render_failure_handler_)
		render_failure_handler_(QString::fromStdString(error));
}

VelloCanvas::~VelloCanvas()
{
	completion_timer_.stop();
	retry_timer_.stop();
	recovery_timer_.stop();
	surface_->setStateHandler({});
	surface_->setInputHandler({});
	renderer_.reset();
}

void VelloCanvas::setFrame(render::FramePacketPtr frame, render::Color background)
{
	++frame_generation_;
	frame_ = std::move(frame);
	content_frame_ = frame_;
	background_ = background;
	awaited_revision_ = frame_ ? frame_->revision : 0;
	awaited_since_ = std::chrono::steady_clock::now();
	stale_warning_issued_ = false;
	submitCurrentFrame();
}

void VelloCanvas::setCameraFrame(render::FramePacketPtr frame)
{
	++frame_generation_;
	frame_ = std::move(frame);
	if (!frame_ || surface_state_.phase != SurfacePhase::Exposed)
		return;
	if (!renderer_->submitCamera(
		frame_->id, frame_->view, surface_state_, background_))
	{
		qFatal("Vello latest-camera channel rejected a valid frame");
	}
	completion_timer_.start();
}

std::optional<render::VelloFrameResult> VelloCanvas::takeResult()
{
	pollResults();
	if (results_.empty())
		return {};
	auto result = std::move(results_.front());
	results_.pop_front();
	return result;
}

const std::optional<render::VelloFrameResult>& VelloCanvas::lastResult() const noexcept
{
	return last_result_;
}

const render::FramePacketPtr& VelloCanvas::currentFrame() const noexcept
{
	return frame_;
}

std::string VelloCanvas::lastError() const
{
	return renderer_->lastError();
}

const NativeSurfaceState& VelloCanvas::surfaceState() const noexcept
{
	return surface_state_;
}

std::size_t VelloCanvas::encodedSceneCount() const noexcept
{
	return renderer_->encodedSceneCount();
}

bool VelloCanvas::contentPending() const noexcept
{
	return renderer_->contentPending();
}

void VelloCanvas::setPresentationCursor(const QCursor& cursor)
{
	setCursor(cursor);
	container_->setCursor(cursor);
	surface_->setCursor(cursor);
}

QCursor VelloCanvas::presentationCursor() const
{
	return surface_->cursor();
}

bool VelloCanvas::forwardInputEvent(QEvent* event)
{
	auto* target = parentWidget();
	if (!target || !target->isVisible())
		return false;

	auto const target_origin = QPointF(mapTo(target, QPoint(0, 0)));
	auto const container_origin = QPointF(container_->pos());
	auto const map_to_target = [&](const QPointF& surface_position) {
		return target_origin + container_origin + surface_position;
	};
	auto const deliver = [&](QEvent& forwarded) {
		QCoreApplication::sendEvent(target, &forwarded);
		event->setAccepted(forwarded.isAccepted());
		return true;
	};

	switch (event->type())
	{
	case QEvent::KeyPress:
	case QEvent::KeyRelease:
	{
		auto const* key = static_cast<QKeyEvent*>(event);
		QKeyEvent forwarded(
			key->type(), key->key(), key->modifiers(), key->nativeScanCode(),
			key->nativeVirtualKey(), key->nativeModifiers(), key->text(),
			key->isAutoRepeat(), quint16(key->count()), key->device()
		);
		forwarded.setTimestamp(key->timestamp());
		return deliver(forwarded);
	}

	case QEvent::MouseButtonPress:
	case QEvent::MouseButtonRelease:
	case QEvent::MouseButtonDblClick:
	case QEvent::MouseMove:
	{
		auto const* mouse = static_cast<QMouseEvent*>(event);
		auto const local_position = map_to_target(mouse->position());
		if (event->type() == QEvent::MouseButtonPress
		    && (target->focusPolicy() & Qt::ClickFocus) == Qt::ClickFocus)
			target->setFocus(Qt::MouseFocusReason);
		QMouseEvent forwarded(
			mouse->type(), local_position, local_position, mouse->globalPosition(),
			mouse->button(), mouse->buttons(), mouse->modifiers(), mouse->source(),
			mouse->pointingDevice()
		);
		forwarded.setTimestamp(mouse->timestamp());
		return deliver(forwarded);
	}

	case QEvent::Wheel:
	{
		auto const* wheel = static_cast<QWheelEvent*>(event);
		QWheelEvent forwarded(
			map_to_target(wheel->position()), wheel->globalPosition(),
			wheel->pixelDelta(), wheel->angleDelta(), wheel->buttons(),
			wheel->modifiers(), wheel->phase(), wheel->inverted(), wheel->source(),
			wheel->pointingDevice()
		);
		forwarded.setTimestamp(wheel->timestamp());
		return deliver(forwarded);
	}

	case QEvent::NativeGesture:
	{
		auto const* gesture = static_cast<QNativeGestureEvent*>(event);
		auto const local_position = map_to_target(gesture->position());
		QNativeGestureEvent forwarded(
			gesture->gestureType(), gesture->pointingDevice(), gesture->fingerCount(),
			local_position, local_position, gesture->globalPosition(), gesture->value(),
			gesture->delta()
		);
		forwarded.setTimestamp(gesture->timestamp());
		return deliver(forwarded);
	}

	case QEvent::TabletPress:
	case QEvent::TabletMove:
	case QEvent::TabletRelease:
	{
		auto const* tablet = static_cast<QTabletEvent*>(event);
		QTabletEvent forwarded(
			tablet->type(), tablet->pointingDevice(),
			map_to_target(tablet->position()), tablet->globalPosition(),
			tablet->pressure(), float(tablet->xTilt()), float(tablet->yTilt()),
			float(tablet->tangentialPressure()), tablet->rotation(), float(tablet->z()),
			tablet->modifiers(), tablet->button(), tablet->buttons()
		);
		forwarded.setTimestamp(tablet->timestamp());
		return deliver(forwarded);
	}

	case QEvent::Enter:
	{
		auto const* enter = static_cast<QEnterEvent*>(event);
		auto const local_position = map_to_target(enter->position());
		QEnterEvent forwarded(
			local_position, local_position, enter->globalPosition(),
			enter->pointingDevice()
		);
		forwarded.setTimestamp(enter->timestamp());
		return deliver(forwarded);
	}

	case QEvent::Leave:
	{
		QEvent forwarded(QEvent::Leave);
		return deliver(forwarded);
	}

	case QEvent::TouchBegin:
	case QEvent::TouchUpdate:
	case QEvent::TouchEnd:
	case QEvent::TouchCancel:
	{
		auto const* touch = static_cast<QTouchEvent*>(event);
		auto const& points = touch->points();
		auto const has_point = !points.isEmpty();
		if (has_point)
		{
			single_touch_position_ = map_to_target(points.front().position());
			single_touch_global_position_ = points.front().globalPosition();
		}

		auto deliver_mouse = [&](QEvent::Type type, Qt::MouseButton button,
		                         Qt::MouseButtons buttons) {
			QMouseEvent forwarded(
				type, single_touch_position_, single_touch_position_,
				single_touch_global_position_, button, buttons,
				touch->modifiers(), Qt::MouseEventSynthesizedByQt,
				touch->pointingDevice()
			);
			forwarded.setTimestamp(touch->timestamp());
			QCoreApplication::sendEvent(target, &forwarded);
		};

		// Preserve the original event before synthesizing any mouse transition.
		// In particular, a second finger or TouchCancel must let MapWidget
		// cancel the selected tool before the synthetic release arrives.
		QCoreApplication::sendEvent(target, event);

		// A second finger or OS cancellation transfers input authority away
		// from the selected tool. Qt may retarget the raw touch update before
		// MapWidget sees it, so send an explicit cancellation contract first.
		if ((points.size() >= 2 || event->type() == QEvent::TouchCancel)
		    && forwarding_single_touch_)
		{
			QEvent handoff(touchGestureHandoffEventType());
			QCoreApplication::sendEvent(target, &handoff);
			deliver_mouse(
				QEvent::MouseButtonRelease, Qt::LeftButton, Qt::NoButton);
			forwarding_single_touch_ = false;
		}

		if (points.size() == 1)
		{
			switch (event->type())
			{
			case QEvent::TouchBegin:
				forwarding_single_touch_ = true;
				deliver_mouse(
					QEvent::MouseButtonPress, Qt::LeftButton, Qt::LeftButton);
				break;
			case QEvent::TouchUpdate:
				if (forwarding_single_touch_)
					deliver_mouse(
						QEvent::MouseMove, Qt::NoButton, Qt::LeftButton);
				break;
			case QEvent::TouchEnd:
				if (forwarding_single_touch_)
					deliver_mouse(
						QEvent::MouseButtonRelease, Qt::LeftButton, Qt::NoButton);
				forwarding_single_touch_ = false;
				break;
			case QEvent::TouchCancel:
				break;
			default:
				break;
			}
		}
		if (event->type() == QEvent::TouchCancel)
		{
			if (forwarding_single_touch_)
				deliver_mouse(
					QEvent::MouseButtonRelease, Qt::LeftButton, Qt::NoButton);
			forwarding_single_touch_ = false;
		}

		event->accept();
		return true;
	}

	default:
		return false;
	}
}

void VelloCanvas::submitCurrentFrame()
{
	if (!frame_ || surface_state_.phase != SurfacePhase::Exposed)
		return;
	auto const accepted = frame_ != content_frame_
	                    ? renderer_->submitCamera(
	                          frame_->id, frame_->view, surface_state_, background_)
	                    : renderer_->submit(frame_, surface_state_, background_);
	if (!accepted)
		qFatal("Vello latest-wins frame channel rejected a valid frame");
	completion_timer_.start();
}

void VelloCanvas::pollResults()
{
	checkContentStaleness();
	while (auto result = renderer_->takeResult())
	{
		last_result_ = *result;
		if (results_.size() == 64)
			results_.pop_front();
		results_.push_back(*result);
		if (result->completion.status == render::FrameStatus::Presented)
		{
			last_presented_revision_ = std::max(last_presented_revision_, result->revision);
			consecutive_failures_ = 0;
			render_failed_ = false;
		}
		if (!frame_ || result->completion.frame_id < frame_->id)
			continue;
		switch (result->completion.status)
		{
		case render::FrameStatus::Presented:
			if (renderer_->contentPending())
				return;
			completion_timer_.stop();
			retry_timer_.stop();
			return;
		case render::FrameStatus::TargetUnavailable:
			completion_timer_.stop();
			if (render_failed_)
			{
				// After giving up, each new frame (an edit, a pan, a resize)
				// gets one attempt to recreate the GPU device.
				if (frame_generation_ != last_recovery_generation_)
				{
					last_recovery_generation_ = frame_generation_;
					retry_timer_.start();
				}
				return;
			}
			if (consecutive_failures_ > 0)
			{
				// Recreating the GPU device after a failure did not work: count
				// it toward the bounded recovery instead of retrying forever.
				handleFrameFailure();
				return;
			}
			if (surface_state_.phase == SurfacePhase::Exposed)
				retry_timer_.start();
			return;
		case render::FrameStatus::SurfaceLost:
			completion_timer_.stop();
			retry_timer_.stop();
			surface_->refreshState();
			return;
		case render::FrameStatus::Failed:
			handleFrameFailure();
			return;
		case render::FrameStatus::DroppedStale:
			break;
		}
	}
}

void VelloCanvas::checkContentStaleness()
{
	// A camera frame legitimately re-presents the previous content generation
	// while a newer one is still encoding, so staleness is only reported when
	// several seconds of active polling pass with the newest submitted
	// content either still encoding (a wedged encode also stalls
	// same-revision re-requests, such as zoom changes) or completed but never
	// presented. Revision comparison is monotonic per document; after a
	// reload resets revisions that check merely stays silent until they
	// catch up again.
	if (stale_warning_issued_ || awaited_revision_ == 0)
		return;
	auto const encode_stalled = renderer_->contentPending();
	auto const presentation_stalled = last_presented_revision_ < awaited_revision_;
	if (!encode_stalled && !presentation_stalled)
		return;
	auto const elapsed = std::chrono::steady_clock::now() - awaited_since_;
	if (elapsed < std::chrono::seconds(3))
		return;
	stale_warning_issued_ = true;
	auto const error = renderer_->lastError();
	qWarning("VelloCanvas: content revision %llu was submitted %lld ms ago but %s; "
	         "the canvas may be showing stale content%s%s",
	         static_cast<unsigned long long>(awaited_revision_),
	         static_cast<long long>(
	             std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()),
	         encode_stalled ? "its encode has not completed"
	                        : "a newer revision has not been presented",
	         error.empty() ? "" : "; last renderer error: ",
	         error.c_str());
}

}  // namespace OpenOrienteering::presentation
