/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#include "presentation/native_surface.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include <QGuiApplication>
#include <QHideEvent>
#include <QPlatformSurfaceEvent>
#include <QResizeEvent>
#include <QShowEvent>

#if defined(Q_OS_ANDROID)
#include <android/native_window_jni.h>

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QJniEnvironment>
#include <QJniObject>
#include <QTimer>
#include <QVariant>
#endif

namespace OpenOrienteering::presentation {

namespace {

template<typename T>
std::uintptr_t opaquePointer(T* pointer)
{
	return reinterpret_cast<std::uintptr_t>(pointer);
}

bool appIsSuspended(Qt::ApplicationState state)
{
	return state == Qt::ApplicationHidden || state == Qt::ApplicationSuspended;
}

bool sameSurfaceState(const NativeSurfaceState& first, const NativeSurfaceState& second)
{
	return first.phase == second.phase
	       && first.native.platform == second.native.platform
	       && first.native.window == second.native.window
	       && first.native.display == second.native.display
	       && first.physical_width == second.physical_width
	       && first.physical_height == second.physical_height
	       && first.device_pixel_ratio == second.device_pixel_ratio;
}

#if defined(Q_OS_ANDROID)
ANativeWindow* acquireAndroidNativeWindow(QWindow& window)
{
	auto const qt_window = QJniObject(reinterpret_cast<jobject>(window.winId()));
	if (!qt_window.isValid())
		return nullptr;
	auto future = QNativeInterface::QAndroidApplication::runOnAndroidMainThread(
		[qt_window]() -> QVariant {
			auto surface = QJniObject::callStaticObjectMethod(
				"org/openorienteering/mapper/MapperActivity",
				"nativeSurfaceForQtWindow",
				"(Ljava/lang/Object;)Landroid/view/Surface;",
				qt_window.object<jobject>()
			);
			return QVariant::fromValue(surface);
		},
		QDeadlineTimer(250)
	);
	future.waitForFinished();
	if (!future.isFinished() || future.isCanceled())
		return nullptr;
	auto const surface = future.result().value<QJniObject>();
	if (!surface.isValid())
		return nullptr;
	QJniEnvironment environment;
	return ANativeWindow_fromSurface(environment.jniEnv(), surface.object<jobject>());
}
#endif

NativeSurfaceDescriptor describeNativeSurface(QWindow& window)
{
	NativeSurfaceDescriptor descriptor;
	auto const platform = QGuiApplication::platformName().toLower();
	descriptor.window = static_cast<std::uintptr_t>(window.winId());

#if defined(Q_OS_IOS)
	if (platform == QLatin1String("ios"))
		descriptor.platform = NativePlatform::UiKit;
#elif defined(Q_OS_MACOS)
	if (platform == QLatin1String("cocoa"))
		descriptor.platform = NativePlatform::AppKit;
#elif defined(Q_OS_WIN)
	if (platform == QLatin1String("windows"))
		descriptor.platform = NativePlatform::Win32;
#elif defined(Q_OS_ANDROID)
	// Android's WId is a Java window object rather than an ANativeWindow.
	// NativeSurfaceWindow owns the public-JNI bridge and publishes that handle.
	descriptor.window = 0;
#else
#if QT_CONFIG(wayland)
	if (platform.contains(QLatin1String("wayland")))
	{
		descriptor.platform = NativePlatform::Wayland;
		if (auto* native = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>())
			descriptor.display = opaquePointer(native->display());
		return descriptor;
	}
#endif
#if QT_CONFIG(xcb)
	if (platform == QLatin1String("xcb"))
	{
		descriptor.platform = NativePlatform::Xcb;
		if (auto* native = qGuiApp->nativeInterface<QNativeInterface::QX11Application>())
			descriptor.display = opaquePointer(native->connection());
	}
#endif
#endif

	return descriptor;
}

}  // namespace

NativeSurfaceWindow::NativeSurfaceWindow(QWindow* parent)
 : QWindow(parent)
 , suspended_(appIsSuspended(QGuiApplication::applicationState()))
{
#if defined(Q_OS_IOS) || defined(Q_OS_MACOS)
	setSurfaceType(QSurface::MetalSurface);
#elif defined(Q_OS_WIN)
	setSurfaceType(QSurface::Direct3DSurface);
#else
	setSurfaceType(QSurface::VulkanSurface);
#endif
	setFlag(Qt::WindowDoesNotAcceptFocus, true);
	connect(qGuiApp, &QGuiApplication::applicationStateChanged, this,
	        [this](Qt::ApplicationState application_state) {
		        suspended_ = appIsSuspended(application_state);
		        publishState();
	        });
	connect(this, &QWindow::screenChanged, this, [this] { publishState(); });
}

NativeSurfaceWindow::~NativeSurfaceWindow()
{
	qWarning("DIAG ~NativeSurfaceWindow %p handle %p visible %d", static_cast<void*>(this), static_cast<void*>(handle()), int(isVisible()));
	if (platform_surface_available_)
	{
		platform_surface_available_ = false;
		publishState();
	}
	state_handler_ = {};
	input_handler_ = {};
#if defined(Q_OS_ANDROID)
	if (handle())
	{
		// Qt only hides the Java view of a destroyed child window, so remove
		// the SurfaceView installed for it. Don't wait: the renderer has
		// already let go of this surface.
		auto const qt_window = QJniObject(reinterpret_cast<jobject>(winId()));
		qWarning("DIAG ~NativeSurfaceWindow posting release, qt_window valid %d", int(qt_window.isValid()));
		if (qt_window.isValid())
		{
			QNativeInterface::QAndroidApplication::runOnAndroidMainThread([qt_window]() {
				QJniObject::callStaticMethod<void>(
					"org/openorienteering/mapper/MapperActivity",
					"releaseNativeSurfaceForQtWindow",
					"(Ljava/lang/Object;)V",
					qt_window.object<jobject>());
			});
		}
	}
	retireAndroidNativeWindow();
	for (auto* window : retired_android_native_windows_)
		ANativeWindow_release(static_cast<ANativeWindow*>(window));
	retired_android_native_windows_.clear();
#endif
}

void NativeSurfaceWindow::setStateHandler(StateHandler handler)
{
	state_handler_ = std::move(handler);
	if (state_handler_)
		publishState();
}

void NativeSurfaceWindow::setInputHandler(InputHandler handler)
{
	input_handler_ = std::move(handler);
}

const NativeSurfaceState& NativeSurfaceWindow::surfaceState() const noexcept
{
	return state_;
}

void NativeSurfaceWindow::refreshState()
{
#if defined(Q_OS_ANDROID)
	refreshAndroidNativeWindow(true);
#endif
	publishState(true);
}

#if defined(Q_OS_ANDROID)
void NativeSurfaceWindow::refreshAndroidNativeWindow(bool retire_if_missing)
{
	auto* acquired = acquireAndroidNativeWindow(*this);
	if (acquired == android_native_window_)
	{
		if (acquired)
			ANativeWindow_release(acquired);
		return;
	}
	if (!acquired && !retire_if_missing)
		return;
	retireAndroidNativeWindow();
	android_native_window_ = acquired;
}

void NativeSurfaceWindow::retireAndroidNativeWindow()
{
	if (!android_native_window_)
		return;
	retired_android_native_windows_.push_back(android_native_window_);
	android_native_window_ = nullptr;
}

void NativeSurfaceWindow::scheduleAndroidSurfaceRefresh()
{
	if (android_refresh_pending_ || !isVisible())
		return;
	android_refresh_pending_ = true;
	QTimer::singleShot(50, this, [this] {
		android_refresh_pending_ = false;
		refreshState();
	});
}
#endif

bool NativeSurfaceWindow::event(QEvent* event)
{
	if (event->type() == QEvent::PlatformSurface)
	{
		auto* surface_event = static_cast<QPlatformSurfaceEvent*>(event);
		if (surface_event->surfaceEventType() == QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed)
		{
			platform_surface_available_ = false;
#if defined(Q_OS_ANDROID)
			retireAndroidNativeWindow();
#endif
			publishState();
		}
		else if (surface_event->surfaceEventType() == QPlatformSurfaceEvent::SurfaceCreated)
		{
			platform_surface_available_ = true;
			publishState();
		}
	}
	else if (event->type() == QEvent::DevicePixelRatioChange)
	{
		publishState();
	}
	if (input_handler_ && input_handler_(event))
		return true;
	return QWindow::event(event);
}

void NativeSurfaceWindow::exposeEvent(QExposeEvent* event)
{
	QWindow::exposeEvent(event);
	publishState();
}

void NativeSurfaceWindow::resizeEvent(QResizeEvent* event)
{
	QWindow::resizeEvent(event);
	publishState();
}

void NativeSurfaceWindow::showEvent(QShowEvent* event)
{
	QWindow::showEvent(event);
	publishState();
}

void NativeSurfaceWindow::hideEvent(QHideEvent* event)
{
	qWarning("DIAG NativeSurfaceWindow::hideEvent %p", static_cast<void*>(this));
	QWindow::hideEvent(event);
	publishState();
}

void NativeSurfaceWindow::publishState(bool force)
{
	NativeSurfaceState next;
	auto const device_pixel_ratio = std::max(1.0, double(devicePixelRatio()));
	next.device_pixel_ratio = device_pixel_ratio;
	next.physical_width = std::uint32_t(std::ceil(std::max(0, width()) * device_pixel_ratio));
	next.physical_height = std::uint32_t(std::ceil(std::max(0, height()) * device_pixel_ratio));

	if (!platform_surface_available_)
	{
		next.phase = SurfacePhase::Unavailable;
	}
	else
	{
#if defined(Q_OS_ANDROID)
		if (!android_native_window_)
			refreshAndroidNativeWindow(false);
		if (android_native_window_)
		{
			next.native.platform = NativePlatform::AndroidNdk;
			next.native.window = reinterpret_cast<std::uintptr_t>(android_native_window_);
		}
#else
		next.native = describeNativeSurface(*this);
#endif
		if (suspended_)
			next.phase = SurfacePhase::Suspended;
		else if (isExposed() && next.native.window != 0
		         && next.physical_width > 0 && next.physical_height > 0)
			next.phase = SurfacePhase::Exposed;
		else
			next.phase = SurfacePhase::Hidden;
#if defined(Q_OS_ANDROID)
		if (isExposed() && !android_native_window_)
			scheduleAndroidSurfaceRefresh();
#endif
	}
	if (!force && state_.sequence != 0 && sameSurfaceState(next, state_))
		return;

	// Handle acquisition can synchronously create a platform surface and thus
	// re-enter this function. Allocate the sequence only after that work so
	// observers always see increasing lifecycle order.
	if (next_sequence_ == std::numeric_limits<std::uint64_t>::max())
		qFatal("Native surface lifecycle sequence space exhausted");
	next.sequence = next_sequence_++;
	state_ = next;
	if (qEnvironmentVariableIsSet("MAPPER_SURFACE_TRACE"))
	{
		qWarning("NativeSurfaceWindow: seq %llu phase %d exposed %d visible %d size %ux%u window %p",
		         static_cast<unsigned long long>(state_.sequence), int(state_.phase),
		         int(isExposed()), int(isVisible()),
		         state_.physical_width, state_.physical_height,
		         reinterpret_cast<void*>(state_.native.window));
	}
	if (state_handler_)
		state_handler_(state_);
}

}  // namespace OpenOrienteering::presentation
