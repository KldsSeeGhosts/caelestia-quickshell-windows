#include "appbar_exclusion.hpp"

#include <cmath>
#include <optional>
#include <utility>

#include <shellapi.h>

#include <qmetaobject.h>
#include <qlogging.h>
#include <qloggingcategory.h>
#include <qscreen.h>

#include "util.hpp"

namespace qs::windows {

namespace {
Q_LOGGING_CATEGORY(logAppBarExclusion, "quickshell.windows.appbar", QtWarningMsg);

constexpr auto EXCLUSION_CLASS = L"QuickshellAppBarExclusion";
constexpr int RETRY_MS = 1000;

std::optional<UINT> appbarEdge(Qt::Edge edge) {
	switch (edge) {
	case Qt::LeftEdge: return ABE_LEFT;
	case Qt::RightEdge: return ABE_RIGHT;
	case Qt::TopEdge: return ABE_TOP;
	case Qt::BottomEdge: return ABE_BOTTOM;
	default: return std::nullopt;
	}
}

ATOM registerExclusionClass() {
	static const ATOM atom = [] {
		WNDCLASSW cls {};
		cls.lpfnWndProc = &AppBarExclusion::windowProc;
		cls.hInstance = GetModuleHandleW(nullptr);
		cls.lpszClassName = EXCLUSION_CLASS;
		return RegisterClassW(&cls);
	}();
	return atom;
}

#ifdef QS_TEST
AppBarExclusion::MonitorProvider& monitorProviderStorage() {
	static AppBarExclusion::MonitorProvider provider;
	return provider;
}

AppBarExclusion::ExplorerProvider& explorerProviderStorage() {
	static AppBarExclusion::ExplorerProvider provider;
	return provider;
}
#endif

AppBarOwner explorerOwner() {
#ifdef QS_TEST
	if (const auto& provider = explorerProviderStorage()) return provider();
#endif
	return currentAppBarOwner();
}
} // namespace

AppBarExclusion::AppBarExclusion(QObject* parent): QObject(parent) {
	this->mExplorerOwner = explorerOwner();
	this->mRetryTimer.setSingleShot(true);
	QObject::connect(&this->mRetryTimer, &QTimer::timeout, this, [this] { this->updateReservation(); });
	this->createWindow();
	this->updateReservation();
}

AppBarExclusion::~AppBarExclusion() {
	this->removeReservation();
	this->destroyWindow();
}

void AppBarExclusion::setScreen(QuickshellScreenInfo* screen) {
	if (screen == this->mScreenInfo) return;

	if (this->mScreenInfo) QObject::disconnect(this->mScreenInfo, nullptr, this, nullptr);
	if (this->mScreen) QObject::disconnect(this->mScreen, nullptr, this, nullptr);

	this->mScreenInfo = screen;
	this->mScreen = screen == nullptr ? nullptr : screen->screen;

	if (screen != nullptr) {
		QObject::connect(screen, &QObject::destroyed, this, &AppBarExclusion::onScreenObjectDestroyed);
	}

	if (this->mScreen != nullptr) {
		QObject::connect(this->mScreen, &QObject::destroyed, this, &AppBarExclusion::onScreenDestroyed);
		QObject::connect(this->mScreen, &QScreen::geometryChanged, this, &AppBarExclusion::onScreenChanged);
		QObject::connect(
		    this->mScreen,
		    &QScreen::logicalDotsPerInchChanged,
		    this,
		    &AppBarExclusion::onScreenDpiChanged
		);
		QObject::connect(
		    this->mScreen,
		    &QScreen::physicalDotsPerInchChanged,
		    this,
		    &AppBarExclusion::onScreenDpiChanged
		);
	}

	this->updateReservation();
	emit this->screenChanged();
}

void AppBarExclusion::setEdge(Qt::Edge edge) {
	if (edge == this->mEdge) return;
	this->mEdge = edge;
	this->updateReservation();
	emit this->edgeChanged();
}

void AppBarExclusion::setExclusiveZone(qint32 exclusiveZone) {
	if (exclusiveZone == this->mExclusiveZone) return;
	this->mExclusiveZone = exclusiveZone;
	this->updateReservation();
	emit this->exclusiveZoneChanged();
}

void AppBarExclusion::setEnabled(bool enabled) {
	if (enabled == this->mEnabled) return;
	this->mEnabled = enabled;
	this->updateReservation();
	emit this->enabledChanged();
}

void AppBarExclusion::onScreenChanged() {
	this->mAppBar.invalidatePosition();
	this->updateReservation();
}

void AppBarExclusion::onScreenDpiChanged() {
	this->mAppBar.invalidatePosition();
	this->updateReservation();
}

void AppBarExclusion::onScreenDestroyed() {
	this->mScreen = nullptr;
	this->removeReservation();
}

void AppBarExclusion::onScreenObjectDestroyed() {
	if (this->mScreen) QObject::disconnect(this->mScreen, nullptr, this, nullptr);
	this->mScreenInfo = nullptr;
	this->mScreen = nullptr;
	this->removeReservation();
}

#ifdef QS_TEST
void AppBarExclusion::setMonitorProviderForTesting(MonitorProvider provider) {
	monitorProviderStorage() = std::move(provider);
}

void AppBarExclusion::setExplorerProviderForTesting(ExplorerProvider provider) {
	explorerProviderStorage() = std::move(provider);
}
#endif

AppBarExclusion::MonitorSnapshot AppBarExclusion::monitorSnapshot() const {
	MonitorSnapshot snapshot;
	auto* screen = this->mScreen.data();
	if (screen == nullptr) return snapshot;

#ifdef QS_TEST
	if (const auto& provider = monitorProviderStorage()) return provider(screen);
#endif

	snapshot.monitor = monitorForScreen(screen);
	if (snapshot.monitor == nullptr) return snapshot;
	const auto rects = monitorRects(snapshot.monitor);
	if (!rects.valid) return snapshot;

	snapshot.geometry = rects.monitor;
	snapshot.devicePixelRatio = screen->devicePixelRatio();
	snapshot.valid = true;
	return snapshot;
}

void AppBarExclusion::createWindow() {
	if (this->mHwnd != nullptr) return;
	if (registerExclusionClass() == 0) {
		qCWarning(logAppBarExclusion) << "Registering the AppBar exclusion window class failed";
		return;
	}

	this->mHwnd = CreateWindowExW(
	    WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
	    EXCLUSION_CLASS,
	    L"",
	    WS_POPUP,
	    0,
	    0,
	    1,
	    1,
	    nullptr,
	    nullptr,
	    GetModuleHandleW(nullptr),
	    this
	);

	if (this->mHwnd == nullptr) {
		qCWarning(logAppBarExclusion) << "Creating the AppBar exclusion message window failed";
		return;
	}

	SetWindowPos(
	    this->mHwnd,
	    HWND_TOPMOST,
	    0,
	    0,
	    1,
	    1,
	    SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS
	);
}

void AppBarExclusion::destroyWindow() {
	if (this->mHwnd == nullptr) return;
	auto* hwnd = this->mHwnd;
	this->mHwnd = nullptr;
	SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
	DestroyWindow(hwnd);
}

bool AppBarExclusion::wantsReservation() const {
	return this->mEnabled && this->mExclusiveZone > 0 && appbarEdge(this->mEdge).has_value()
	    && this->mScreen != nullptr && this->mHwnd != nullptr;
}

void AppBarExclusion::removeReservation() {
	this->mRetryTimer.stop();
	this->mAppBar.remove();
	if (this->mAppBar.removePending()) this->mRetryTimer.start(RETRY_MS);
}

void AppBarExclusion::queueReservationUpdate() {
	if (this->mUpdateQueued) return;
	this->mUpdateQueued = true;
	QMetaObject::invokeMethod(this, [this] {
		this->mUpdateQueued = false;
		if (std::exchange(this->mPendingRefresh, false)) this->mAppBar.invalidatePosition();
		this->updateReservation();
	}, Qt::QueuedConnection);
}

void AppBarExclusion::updateReservation() {
	if (!this->wantsReservation()) {
		this->removeReservation();
		return;
	}

	const auto edge = appbarEdge(this->mEdge).value();
	const auto snapshot = this->monitorSnapshot();
	if (!snapshot.valid || snapshot.geometry.isEmpty() || snapshot.devicePixelRatio <= 0) {
		this->removeReservation();
		return;
	}

	const auto physicalZone = static_cast<qint32>(std::lround(this->mExclusiveZone * snapshot.devicePixelRatio));
	if (physicalZone <= 0) {
		this->removeReservation();
		return;
	}

	const auto reserved = this->mAppBar.reserve(this->mHwnd, edge, snapshot.geometry, physicalZone);
	if (!reserved.isValid()) {
		if (!this->mRetryTimer.isActive()) this->mRetryTimer.start(RETRY_MS);
		return;
	}

	this->mRetryTimer.stop();
	this->placeHelper(snapshot.geometry, edge);
}

void AppBarExclusion::placeHelper(const QRect& monitor, UINT appbarEdgeValue) {
	if (this->mHwnd == nullptr || !monitor.isValid()) return;

	auto x = monitor.left();
	auto y = monitor.top();
	switch (appbarEdgeValue) {
	case ABE_RIGHT: x = monitor.right() - 1; break;
	case ABE_BOTTOM: y = monitor.bottom() - 1; break;
	default: break;
	}

	SetWindowPos(
	    this->mHwnd,
	    this->mFullscreenActive ? HWND_BOTTOM : HWND_TOPMOST,
	    x,
	    y,
	    1,
	    1,
	    SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS
	);
	this->mAppBar.notifyWindowPosChanged();
}

void AppBarExclusion::setFullscreenActive(bool active) {
	if (active == this->mFullscreenActive) return;
	this->mFullscreenActive = active;
	if (this->mHwnd == nullptr) return;

	SetWindowPos(
	    this->mHwnd,
	    active ? HWND_BOTTOM : HWND_TOPMOST,
	    0,
	    0,
	    0,
	    0,
	    SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS
	);
}

LRESULT AppBarExclusion::handleMessage(UINT message, WPARAM wparam, LPARAM lparam) {
	if (message == WinAppBar::callbackMessage()) {
		switch (wparam) {
		case ABN_STATECHANGE:
		case ABN_POSCHANGED:
			this->mPendingRefresh = true;
			this->queueReservationUpdate();
			break;
		case ABN_FULLSCREENAPP: this->setFullscreenActive(lparam != 0); break;
		default: break;
		}
		return 0;
	}

	if (message == WinAppBar::taskbarCreatedMessage()) {
		// Explorer's replacement does not inherit AppBar registrations. Drop the
		// dead registration locally, then reserve through the new taskbar.
		const auto owner = explorerOwner();
		if (owner == this->mExplorerOwner) return 0;
		this->mExplorerOwner = owner;
		this->mAppBar.invalidate();
		this->queueReservationUpdate();
		return 0;
	}

	switch (message) {
	case WM_DISPLAYCHANGE:
		this->mPendingRefresh = true;
		this->queueReservationUpdate();
		return 0;
	case WM_DPICHANGED:
		this->mPendingRefresh = true;
		this->queueReservationUpdate();
		return 0;
	case WM_NCDESTROY: this->mHwnd = nullptr; break;
	default: break;
	}

	return 1;
}

LRESULT CALLBACK
AppBarExclusion::windowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
	if (message == WM_NCCREATE) {
		auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam); // NOLINT(performance-no-int-to-ptr)
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
	}

	auto* self = reinterpret_cast<AppBarExclusion*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
	if (self != nullptr) {
		const auto result = self->handleMessage(message, wparam, lparam);
		if (result != 1) return result;
	}

	return DefWindowProcW(hwnd, message, wparam, lparam);
}

} // namespace qs::windows
