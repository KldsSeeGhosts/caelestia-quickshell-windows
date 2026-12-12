#pragma once

// Compile-time desktop boundary for the *production* tiling.cpp. No native
// tracker, virtual desktop, util implementation, user32 or DWM import is linked
// into this fixture. The Qt application uses the offscreen QPA plugin.
#include <cmath>
#include <functional>
#include <limits>
#include <optional>
#include <utility>

#include <qguiapplication.h>
#include <qhash.h>
#include <qmargins.h>
#include <qpointer.h>
#include <qscreen.h>
#include <qt_windows.h>

#include <dwmapi.h>

#include "../accessor_state.hpp"
#include "../desktop_index.hpp"
#include "../focus_monitor.hpp"
#include "../fullscreen_geometry.hpp"
#include "../move_size_operation.hpp"
#include "../window_style_snapshot.hpp"

// Redirect at the translation-unit boundary, including calls from constructor rescue.
#define GetWindowRect fakeGetWindowRect
#define DwmGetWindowAttribute fakeDwmGetWindowAttribute
#define DwmSetWindowAttribute fakeDwmSetWindowAttribute
#define SetWindowPos fakeSetWindowPos
#define IsIconic fakeIsIconic
#define IsZoomed fakeIsZoomed
#define IsHungAppWindow fakeIsHungAppWindow
#define IsWindow fakeIsWindow
#define GetWindow fakeGetWindow
#define IsWindowVisible fakeIsWindowVisible
#define GetWindowLongPtrW fakeGetWindowLongPtrW
#define GetClassNameW fakeGetClassNameW
#define GetWindowDpiAwarenessContext fakeGetWindowDpiAwarenessContext
#define GetAwarenessFromDpiAwarenessContext fakeGetAwarenessFromDpiAwarenessContext
#define GetDpiForWindow fakeGetDpiForWindow
#define SetThreadDpiAwarenessContext fakeSetThreadDpiAwarenessContext
#define GetWindowPlacement fakeGetWindowPlacement
#define SetWindowPlacement fakeSetWindowPlacement
#define GetForegroundWindow fakeGetForegroundWindow
#define GetCursorPos fakeGetCursorPos
#define CreateMutexW fakeCreateMutexW
#define GetLastError fakeGetLastError
#define CloseHandle fakeCloseHandle
#define ReleaseMutex fakeReleaseMutex
#define OpenMutexW fakeOpenMutexW
#define GlobalFindAtomW fakeGlobalFindAtomW
#define GlobalAddAtomW fakeGlobalAddAtomW
#define SetPropW fakeSetPropW
#define RemovePropW fakeRemovePropW
#define GetPropW fakeGetPropW
#define EnumWindows fakeEnumWindows
#define MonitorFromRect fakeMonitorFromRect
#define MonitorFromWindow fakeMonitorFromWindow
#define MonitorFromPoint fakeMonitorFromPoint
#define GetSystemMetrics fakeGetSystemMetrics
#define SystemParametersInfoW fakeSystemParametersInfoW

namespace qs::windows {

struct FakeWindow {
	enum class Cloak { None, Shell, App };
	struct PendingMove {
		QRect rawRect;
		qint64 sentAt = 0;
		qint64 applyAt = 0;
	};

	QRect frame {40, 60, 600, 400};
	QMargins frameInsets;
	// Keep the restored rectangle in screen coordinates, like GetWindowRect.
	// The placement API below models Win32's workspace-coordinate boundary.
	QRect normal = frame;
	QRect lastPlacement;
	HANDLE parked = nullptr;
	QString appId = QStringLiteral("editor");
	QString title = QStringLiteral("Editor");
	QString className = QStringLiteral("TestWindow");
	quint32 pid = 100;
	quint64 started = 1000;
	int desktop = 0;
	bool own = false;
	bool elevated = false;
	bool minimized = false;
	bool maximized = false;
	std::optional<bool> nativeZoomed;
	bool currentOwner = true;
	QList<bool> maximizeRequests;
	bool fullscreen = false;
	// DWM cloaking is a visibility change. The tracker keeps the fullscreen
	// episode and its latch; only shell/foreground consumers look at this. A
	// shell cloak is another virtual desktop; an app cloak hides the window.
	Cloak cloak = Cloak::None;
	bool hung = false;
	bool ignoreMoves = false;
	// Delayed/asynchronous SetWindowPos simulation (default off for existing tests).
	bool deferMoves = false;
	int moveDelayMs = 0;
	int resizeDelayMs = 0;
	QList<PendingMove> pendingMoves;
	int maxPendingMoves = 0;
	int maxStaleMoves = 0;
	qint64 firstMoveAppliedAt = -1;
	qint64 lastMoveAppliedAt = -1;
	DWORD moveError = 0;
	bool hideOnMoveError = false;
	QSize minimumSize;
	QSize maximumSize;
	bool exists = true;
	bool visible = true;
	// Index into FakeDesktop::screens, or -1 for the fixture's primary screen.
	int monitor = -1;
	// DPI_AWARENESS_* of the window's own process: 0 unaware, 1 system aware,
	// 2 per monitor aware. A virtualized (unaware) window reports its rectangle
	// on a 96-DPI grid that `dpiScale` stretches to physical pixels.
	quint32 dpiAwareness = 2;
	qreal dpiScale = 1.0;
	LONG_PTR style = WS_THICKFRAME;
	LONG_PTR exStyle = 0;
	int styleReads = 0;
	int frameReads = 0;
	int moves = 0;
	int placements = 0;
	COLORREF borderColour = 0xffffffff;
	int borderWrites = 0;
	bool refuseNextBorder = false;
	DWM_WINDOW_CORNER_PREFERENCE cornerPreference = DWMWCP_DEFAULT;
	int cornerWrites = 0;
	bool refuseCornerRead = false;
};

struct MonitorRects {
	QRect monitor;
	QRect work;
	bool valid = false;
};

struct FakeDesktop {
	QHash<HWND, FakeWindow> windows;
	QList<MonitorRects> monitors {{{0, 0, 1920, 1080}, {0, 0, 1920, 1080}, true}};
	// Monitor index -> live QScreen. Empty while a fixture only needs the
	// primary screen.
	QList<QPointer<QScreen>> screens;
	// What the Hyprland compatibility layer last published as focusedmon.
	FocusMonitor focus;
	QPoint cursor;
	bool focusFollowsMouse = false;
	qint64 now = 10000;
	bool mutexHeld = false;
	bool mutexOpen = false;
	QString mutexName;
	DWORD error = 0;
	int rescues = 0;
	// DPI awareness of the calling thread. The real tiler asks for physical
	// pixels around a virtualized window; a test can start from the virtualized
	// grid the placement bug was seen from.
	quint32 threadAwareness = 2;
	int awarenessSwitches = 0;
	bool borderSupported = true;
	bool animationsEnabled = true;
	HWND active = nullptr;
	HWND foreground = nullptr;
	bool* refreshRequested = nullptr;
	// Opt in to recording activation requests without acknowledging them.
	QList<HWND>* activations = nullptr;
	std::function<void(HWND)> onSetWindowPos;
};

inline FakeDesktop fakeDesktop;
inline qint64 tilingNow() { return fakeDesktop.now; }
inline DWORD windowsBuild() { return fakeDesktop.borderSupported ? 22000 : 19045; }

inline RECT toRECT(const QRect& r) { return {r.x(), r.y(), r.x() + r.width(), r.y() + r.height()}; }
inline QRect toQRect(const RECT& r) { return {r.left, r.top, r.right - r.left, r.bottom - r.top}; }

// Scale a rectangle between physical pixels and a window's virtualized 96-DPI
// grid, the way Windows draws a DPI-unaware window.
inline QRect scaleRect(const QRect& rect, qreal factor) {
	auto scale = [factor](int value) { return static_cast<int>(std::lround(value * factor)); };
	return {scale(rect.x()), scale(rect.y()), scale(rect.width()), scale(rect.height())};
}

// The compositor rounds a virtualized window onto whole units of its own grid,
// so a physical request lands up to one physical pixel away.
inline QRect snapRect(const QRect& rect, qreal scale) {
	if (scale <= 0.0) return rect;
	auto snap = [scale](int value) {
		return static_cast<int>(std::lround(std::lround(value / scale) * scale));
	};
	return {snap(rect.x()), snap(rect.y()), snap(rect.width()), snap(rect.height())};
}

inline quint32 fakeAwarenessOf(DPI_AWARENESS_CONTEXT context) {
	if (context == DPI_AWARENESS_CONTEXT_UNAWARE) return DPI_AWARENESS_UNAWARE;
	if (context == DPI_AWARENESS_CONTEXT_SYSTEM_AWARE) return DPI_AWARENESS_SYSTEM_AWARE;
	return DPI_AWARENESS_PER_MONITOR_AWARE;
}

inline DPI_AWARENESS_CONTEXT fakeContextOf(quint32 awareness) {
	if (awareness == DPI_AWARENESS_UNAWARE) return DPI_AWARENESS_CONTEXT_UNAWARE;
	if (awareness == DPI_AWARENESS_SYSTEM_AWARE) return DPI_AWARENESS_CONTEXT_SYSTEM_AWARE;
	return DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2;
}
inline HMONITOR MonitorFromRect(const RECT* native, DWORD flags) {
	auto rect = toQRect(*native);
	qsizetype best = 0;
	qint64 bestArea = 0;
	qint64 bestDistance = std::numeric_limits<qint64>::max();
	for (qsizetype i = 0; i < fakeDesktop.monitors.size(); i++) {
		auto monitor = fakeDesktop.monitors.at(i).monitor;
		auto overlap = rect.intersected(monitor);
		auto area = qint64(overlap.width()) * overlap.height();
		auto delta = rect.center()
		           - QPoint(
		                 qBound(monitor.left(), rect.center().x(), monitor.right()),
		                 qBound(monitor.top(), rect.center().y(), monitor.bottom())
		           );
		auto distance = qint64(delta.x()) * delta.x() + qint64(delta.y()) * delta.y();
		if (area > bestArea || (area == bestArea && distance < bestDistance)) {
			best = i;
			bestArea = area;
			bestDistance = distance;
		}
	}
	if (bestArea == 0 && flags == MONITOR_DEFAULTTONULL) return nullptr;
	return reinterpret_cast<HMONITOR>(best + 1);
}
inline MonitorRects monitorRects(HMONITOR monitor) {
	auto index = reinterpret_cast<quintptr>(monitor);
	if (index == 0 || index > quintptr(fakeDesktop.monitors.size())) return {};
	return fakeDesktop.monitors.at(index - 1);
}
inline FakeWindow& fakeWindow(HWND h) {
	if (!fakeDesktop.windows.contains(h)) qFatal("Attempt to access a non-fixture HWND");
	return fakeDesktop.windows[h];
}
inline bool isOwnProcessWindow(HWND h) { return fakeWindow(h).own; }
inline bool isMoreElevated(HWND h) { return fakeWindow(h).elevated; }
inline QRect fakeRawRect(const FakeWindow& window) {
	return window.frame.adjusted(
	    -window.frameInsets.left(),
	    -window.frameInsets.top(),
	    window.frameInsets.right(),
	    window.frameInsets.bottom()
	);
}
inline void applyFakeRawMove(FakeWindow& window, const QRect& rawRect, qint64 appliedAt) {
	auto rect = rawRect;
	if (window.dpiAwareness != DPI_AWARENESS_PER_MONITOR_AWARE
	    && fakeDesktop.threadAwareness != DPI_AWARENESS_PER_MONITOR_AWARE)
	{
		// The request is taken on the window's virtualized grid, so the
		// physical result drifts away from the requested tile.
		rect = scaleRect(rect, window.dpiScale);
	} else if (window.dpiAwareness != DPI_AWARENESS_PER_MONITOR_AWARE) {
		rect = snapRect(rect, window.dpiScale);
	}
	if (!window.frameInsets.isNull()) {
		rect = rect.adjusted(
		    window.frameInsets.left(),
		    window.frameInsets.top(),
		    -window.frameInsets.right(),
		    -window.frameInsets.bottom()
		);
	}
	rect.setSize(rect.size().expandedTo(window.minimumSize));
	if (window.maximumSize.isValid()) rect.setSize(rect.size().boundedTo(window.maximumSize));
	window.frame = rect;
	if (window.firstMoveAppliedAt < 0) window.firstMoveAppliedAt = appliedAt;
	window.lastMoveAppliedAt = appliedAt;
}
inline BOOL GetWindowRect(HWND h, RECT* r) {
	auto& window = fakeWindow(h);
	window.frameReads++;
	if (!window.exists) {
		fakeDesktop.error = ERROR_INVALID_WINDOW_HANDLE;
		return FALSE;
	}
	auto rect = fakeRawRect(window);
	// A window that is not per-monitor aware reports its rectangle on its own
	// scaled grid unless the reader is per-monitor aware too. This is the
	// mismatch that made every placement look wrong.
	if (window.dpiAwareness != DPI_AWARENESS_PER_MONITOR_AWARE
	    && fakeDesktop.threadAwareness != DPI_AWARENESS_PER_MONITOR_AWARE)
	{
		rect = scaleRect(rect, 1.0 / window.dpiScale);
	}
	*r = toRECT(rect);
	return TRUE;
}
inline HRESULT DwmGetWindowAttribute(HWND h, DWORD attribute, void* r, DWORD size) {
	auto& window = fakeWindow(h);
	if (attribute == DWMWA_EXTENDED_FRAME_BOUNDS && size == sizeof(RECT)) {
		window.frameReads++;
		// The extended frame bounds stay in physical pixels, whatever the caller.
		*static_cast<RECT*>(r) = toRECT(window.frame);
		return S_OK;
	}
	if (attribute == DWMWA_CLOAKED && size == sizeof(DWORD)) {
		*static_cast<DWORD*>(r) = window.cloak == FakeWindow::Cloak::App ? DWM_CLOAKED_APP
		    : window.cloak == FakeWindow::Cloak::Shell ? DWM_CLOAKED_SHELL : 0;
		return S_OK;
	}
	if (attribute == DWMWA_WINDOW_CORNER_PREFERENCE && size == sizeof(DWM_WINDOW_CORNER_PREFERENCE)) {
		if (window.refuseCornerRead) return E_FAIL;
		*static_cast<DWM_WINDOW_CORNER_PREFERENCE*>(r) = window.cornerPreference;
		return S_OK;
	}
	qFatal("Unexpected native DWM query in fixture");
}
inline HRESULT DwmSetWindowAttribute(HWND h, DWORD attribute, const void* value, DWORD size) {
	auto& window = fakeWindow(h);
	if (attribute == DWMWA_WINDOW_CORNER_PREFERENCE && size == sizeof(DWM_WINDOW_CORNER_PREFERENCE)) {
		window.cornerPreference = *static_cast<const DWM_WINDOW_CORNER_PREFERENCE*>(value);
		window.cornerWrites++;
		return S_OK;
	}
	if (attribute != DWMWA_BORDER_COLOR || size != sizeof(COLORREF)) {
		qFatal("Unexpected native DWM write in fixture");
	}
	if (window.refuseNextBorder) {
		window.refuseNextBorder = false;
		return E_FAIL;
	}
	window.borderColour = *static_cast<const COLORREF*>(value);
	window.borderWrites++;
	return S_OK;
}
inline BOOL SetWindowPos(HWND h, HWND, int x, int y, int w, int height, UINT) {
	auto& window = fakeWindow(h);
	window.moves++;
	if (fakeDesktop.onSetWindowPos) fakeDesktop.onSetWindowPos(h);
	if (window.moveError != 0 || !window.exists) {
		fakeDesktop.error = window.exists ? window.moveError : ERROR_INVALID_WINDOW_HANDLE;
		if (window.hideOnMoveError) window.visible = false;
		return FALSE;
	}
	if (!window.ignoreMoves) {
		const auto rawRect = QRect(x, y, w, height);
		if (window.deferMoves || window.moveDelayMs > 0 || window.resizeDelayMs > 0) {
			const auto lastSize = window.pendingMoves.isEmpty()
			                        ? fakeRawRect(window).size()
			                        : window.pendingMoves.last().rawRect.size();
			const bool isResize = rawRect.size() != lastSize;
			const int delay =
			    (isResize && window.resizeDelayMs > 0) ? window.resizeDelayMs : window.moveDelayMs;
			const qint64 startAt = window.pendingMoves.isEmpty()
			                         ? fakeDesktop.now
			                         : std::max(fakeDesktop.now, window.pendingMoves.last().applyAt);
			window.pendingMoves.append({rawRect, fakeDesktop.now, startAt + delay});
			const int depth = static_cast<int>(window.pendingMoves.size());
			if (depth > window.maxPendingMoves) window.maxPendingMoves = depth;
			const int stale = qMax(0, depth - 1);
			if (stale > window.maxStaleMoves) window.maxStaleMoves = stale;
		} else {
			applyFakeRawMove(window, rawRect, fakeDesktop.now);
		}
	}
	return TRUE;
}
inline DPI_AWARENESS_CONTEXT GetWindowDpiAwarenessContext(HWND h) {
	return fakeContextOf(fakeWindow(h).dpiAwareness);
}
inline DPI_AWARENESS GetAwarenessFromDpiAwarenessContext(DPI_AWARENESS_CONTEXT context) {
	return static_cast<DPI_AWARENESS>(fakeAwarenessOf(context));
}
inline UINT GetDpiForWindow(HWND h) {
	auto& window = fakeWindow(h);
	if (window.dpiAwareness == DPI_AWARENESS_PER_MONITOR_AWARE) {
		return static_cast<UINT>(std::lround(96.0 * window.dpiScale));
	}
	return 96; // A virtualized window is told it runs at 96 DPI.
}
inline DPI_AWARENESS_CONTEXT SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT context) {
	auto previous = fakeDesktop.threadAwareness;
	fakeDesktop.threadAwareness = fakeAwarenessOf(context);
	fakeDesktop.awarenessSwitches++;
	return fakeContextOf(previous);
}
inline BOOL IsIconic(HWND h) { return fakeWindow(h).minimized; }
inline BOOL IsZoomed(HWND h) {
	const auto& window = fakeWindow(h);
	return window.nativeZoomed.value_or(window.maximized);
}
inline BOOL IsHungAppWindow(HWND h) { return fakeWindow(h).hung; }
inline BOOL IsWindow(HWND h) {
	return fakeDesktop.windows.contains(h) && fakeWindow(h).exists;
}
inline HWND GetWindow(HWND h, UINT) {
	fakeWindow(h);
	return nullptr;
}
inline BOOL IsWindowVisible(HWND h) {
	return IsWindow(h) && fakeWindow(h).visible;
}
inline LONG_PTR GetWindowLongPtrW(HWND h, int index) {
	auto& window = fakeWindow(h);
	window.styleReads++;
	return index == GWL_STYLE ? window.style : window.exStyle;
}
inline int GetClassNameW(HWND h, LPWSTR buffer, int size) {
	auto name = fakeWindow(h).className.left(size - 1);
	name.toWCharArray(buffer);
	buffer[name.size()] = 0;
	return static_cast<int>(name.size());
}
inline BOOL GetWindowPlacement(HWND h, WINDOWPLACEMENT* p) {
	auto& window = fakeWindow(h);
	auto native = toRECT(window.normal);
	auto rects = monitorRects(MonitorFromRect(&native, MONITOR_DEFAULTTONEAREST));
	auto offset = (window.exStyle & WS_EX_TOOLWINDOW)
	                ? QPoint()
	                : rects.work.topLeft() - rects.monitor.topLeft();
	p->rcNormalPosition = toRECT(window.normal.translated(-offset));
	p->showCmd =
	    window.minimized ? SW_SHOWMINIMIZED : (window.maximized ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL);
	return TRUE;
}
inline BOOL SetWindowPlacement(HWND h, const WINDOWPLACEMENT* p) {
	auto& window = fakeWindow(h);
	window.placements++;
	window.lastPlacement = toQRect(p->rcNormalPosition);
	auto rects = monitorRects(MonitorFromRect(&p->rcNormalPosition, MONITOR_DEFAULTTONEAREST));
	auto offset = (window.exStyle & WS_EX_TOOLWINDOW)
	                ? QPoint()
	                : rects.work.topLeft() - rects.monitor.topLeft();
	window.normal = window.lastPlacement.translated(offset);
	window.minimized = p->showCmd == SW_SHOWMINIMIZED;
	window.maximized = p->showCmd == SW_SHOWMAXIMIZED;
	return TRUE;
}
inline HWND GetForegroundWindow() { return fakeDesktop.foreground; }
inline BOOL GetCursorPos(POINT* p) {
	*p = {fakeDesktop.cursor.x(), fakeDesktop.cursor.y()};
	return TRUE;
}
// The default drag threshold; no other metric is read by the tiler.
inline int GetSystemMetrics(int index) {
	if (index != SM_CXDRAG && index != SM_CYDRAG) qFatal("Unexpected system metric in fixture");
	return 4;
}
inline BOOL SystemParametersInfoW(UINT action, UINT, PVOID param, UINT) {
	if (action != SPI_GETCLIENTAREAANIMATION || param == nullptr) {
		qFatal("Unexpected SystemParametersInfoW query in fixture");
	}
	*static_cast<BOOL*>(param) = fakeDesktop.animationsEnabled ? TRUE : FALSE;
	return TRUE;
}
inline HANDLE CreateMutexW(LPSECURITY_ATTRIBUTES, BOOL, LPCWSTR name) {
	fakeDesktop.mutexName = QString::fromWCharArray(name);
	fakeDesktop.error = fakeDesktop.mutexHeld ? ERROR_ALREADY_EXISTS : 0;
	fakeDesktop.mutexOpen = true;
	return reinterpret_cast<HANDLE>(1);
}
inline DWORD GetLastError() { return fakeDesktop.error; }
inline BOOL CloseHandle(HANDLE) {
	fakeDesktop.mutexOpen = false;
	return TRUE;
}
inline BOOL ReleaseMutex(HANDLE) { return TRUE; }
inline HANDLE OpenMutexW(DWORD, BOOL, LPCWSTR) {
	fakeDesktop.rescues++;
	return nullptr;
}
inline ATOM GlobalFindAtomW(LPCWSTR) { return 1; }
inline ATOM GlobalAddAtomW(LPCWSTR) { return 1; }
inline BOOL SetPropW(HWND h, LPCWSTR, HANDLE value) {
	fakeWindow(h).parked = value;
	return TRUE;
}
inline HANDLE RemovePropW(HWND h, LPCWSTR) { return std::exchange(fakeWindow(h).parked, nullptr); }
inline HANDLE GetPropW(HWND h, LPCWSTR) { return fakeWindow(h).parked; }
inline BOOL EnumWindows(WNDENUMPROC callback, LPARAM param) {
	for (auto h: fakeDesktop.windows.keys()) {
		if (!callback(h, param)) return FALSE;
	}
	return TRUE;
}
inline HMONITOR MonitorFromWindow(HWND h, DWORD flags) {
	auto& window = fakeWindow(h);
	auto native = toRECT(window.minimized || window.maximized ? window.normal : window.frame);
	return MonitorFromRect(&native, flags);
}
inline HMONITOR MonitorFromPoint(POINT point, DWORD flags) {
	auto rect = RECT {point.x, point.y, point.x + 1, point.y + 1};
	return MonitorFromRect(&rect, flags);
}
inline HMONITOR monitorForScreen(QScreen* screen) {
	for (qsizetype i = 0; i < fakeDesktop.screens.size(); i++) {
		if (fakeDesktop.screens.at(i) == screen) return reinterpret_cast<HMONITOR>(i + 1);
	}
	return reinterpret_cast<HMONITOR>(1);
}
inline QScreen* screenForMonitor(HMONITOR monitor) {
	auto index = reinterpret_cast<quintptr>(monitor);
	if (index == 0 || index > quintptr(fakeDesktop.screens.size())) return nullptr;
	return fakeDesktop.screens.at(index - 1).data();
}
inline QString screenName(QScreen* screen) { return screen ? screen->name() : QString(); }
inline QScreen* cursorScreenForFocus() {
	if (!fakeDesktop.focusFollowsMouse) return nullptr;
	POINT cursor {};
	GetCursorPos(&cursor);
	return screenForMonitor(MonitorFromPoint(cursor, MONITOR_DEFAULTTONULL));
}
inline QScreen* focusedScreen() {
	auto* screen = fakeDesktop.focus.screen();
	return screen != nullptr ? screen : QGuiApplication::primaryScreen();
}

class VirtualDesktops: public AccessorState {
	Q_OBJECT;

public:
	struct Desktop {
		GUID id {};
		QString name;
	};
	using AccessorState::setAccessorLoaded;
	using AccessorState::setPinExports;
	QList<Desktop> fixtures {Desktop {}};
	bool refuseMoves = false;
	const QList<Desktop>& desktops() const { return fixtures; }
	qsizetype count() const { return fixtures.size(); }
	qsizetype currentIndex() const { return 0; }
	qsizetype indexOf(const GUID& id) const { return desktopIndexOf(this->desktops(), id); }
	static QString guidToString(const GUID& guid) {
		return QStringLiteral("fake-desktop-%1").arg(guid.Data1);
	}
	bool moveWindow(HWND hwnd, qsizetype index) {
		if (refuseMoves || index < 0 || index >= this->count()) return false;
		fakeWindow(hwnd).desktop = static_cast<int>(index);
		return true;
	}
signals:
	void desktopsChanged();
};

class TrackedWindow: public QObject {
	Q_OBJECT;

public:
	explicit TrackedWindow(quintptr id): handle(reinterpret_cast<HWND>(id)) {}
	HWND hwnd() const { return handle; }
	QString addressHex() const { return QString::number(reinterpret_cast<quintptr>(handle), 16); }
	QString appId() const { return fakeWindow(handle).appId; }
	QString exePath() const { return appId() + QStringLiteral(".exe"); }
	QString title() const { return fakeWindow(handle).title; }
	QRect rect() const { return fakeWindow(handle).frame; }
	QScreen* screen() const {
		auto index = fakeWindow(handle).monitor;
		if (index >= 0 && index < fakeDesktop.screens.size())
			return fakeDesktop.screens.at(index).data();
		return QGuiApplication::primaryScreen();
	}
	bool minimized() const { return fakeWindow(handle).minimized; }
	bool maximized() const { return fakeWindow(handle).maximized; }
	bool isTrackedAndOwned() const;
	void setMaximized(bool value) { fakeWindow(handle).maximizeRequests.append(value); }
	void setFullscreen(bool value) { fakeWindow(handle).fullscreen = value; }
	bool fullscreen() const { return fakeWindow(handle).fullscreen; }
	bool cloaked() const { return fakeWindow(handle).cloak != FakeWindow::Cloak::None; }
	bool appCloaked() const { return fakeWindow(handle).cloak == FakeWindow::Cloak::App; }
	bool hidden() const { return this->minimized() || this->appCloaked(); }
	void refreshState() {
		auto& native = fakeWindow(handle);
		// Production refresh keeps the fullscreen episode and latch across a
		// cloak change. The fixture stores that episode directly, so a cloak
		// refresh must not fold visibility into `fullscreen`.
		if (styleSnapshot.update(native.style, native.exStyle)) emit this->styleChanged();
	}
	// Derive the episode from geometry the way the fixed tracker does. DWM
	// cloaking is deliberately not an input: a cloak is not a fullscreen exit.
	void refreshFullscreenEpisode() {
		auto& native = fakeWindow(handle);
		auto rects = monitorRects(monitorForScreen(screen()));
		auto detection = fullscreen_geometry::detect(
		    native.minimized,
		    native.maximized,
		    native.frame,
		    rects.monitor,
		    1,
		    this->fullscreenLatch
		);
		this->fullscreenLatch = detection.latch;
		if (detection.fullscreen == native.fullscreen) return;
		native.fullscreen = detection.fullscreen;
		emit this->fullscreenChanged();
	}
	int desktop() const { return fakeWindow(handle).desktop; }
	bool activate() {
		if (!fakeDesktop.activations) qFatal("Unexpected focus mutation in fixture");
		fakeDesktop.activations->append(handle);
		return true;
	}
signals:
	void minimizedChanged();
	void appCloakedChanged();
	void maximizedChanged();
	void fullscreenChanged();
	void styleChanged();
	void desktopChanged();
	void screenChanged();
	void titleChanged();
	void rectChanged();

private:
	HWND handle;
	WindowStyleSnapshot styleSnapshot;
	fullscreen_geometry::Latch fullscreenLatch;
};

class WindowTracker: public QObject {
	Q_OBJECT;

public:
	static WindowTracker* instance() {
		static WindowTracker tracker;
		return &tracker;
	}
	static WindowTracker* instanceIfCreated() { return instance(); }
	QList<TrackedWindow*> fixtures;
	QList<TrackedWindow*> pendingDiscovery;
	void rescan() {
		// Synthetic startup enumeration, never EnumWindows or native input.
		fixtures.append(pendingDiscovery);
		pendingDiscovery.clear();
	}
	VirtualDesktops fakeDesktops;
	const QList<TrackedWindow*>& windows() const { return fixtures; }
	VirtualDesktops* desktops() { return &fakeDesktops; }
	TrackedWindow* activeWindow() const {
		for (auto* window: fixtures) {
			if (window->hwnd() == fakeDesktop.active) return window;
		}
		return nullptr;
	}
	TrackedWindow* windowFor(HWND hwnd) const {
		for (auto* window: fixtures) {
			if (window->hwnd() == hwnd) return window;
		}
		return nullptr;
	}
	QScreen* screenFor(HMONITOR monitor) const {
		auto* screen = screenForMonitor(monitor);
		return screen != nullptr ? screen : QGuiApplication::primaryScreen();
	}
	void refreshForeground() {
		if (!fakeDesktop.refreshRequested) qFatal("Unexpected foreground refresh in fixture");
		*fakeDesktop.refreshRequested = true;
	}
	// Production publishes every EVENT_SYSTEM_FOREGROUND on the raw stream and
	// only then updates the active window, so a foreground event for the window
	// that is already active changes nothing. Deliver both halves in that order.
	void deliverForegroundEvent(HWND hwnd) {
		auto* previous = this->activeWindow();
		emit this->foregroundEvent(hwnd, static_cast<quint32>(fakeDesktop.now), 0);
		fakeDesktop.active = hwnd;
		if (this->activeWindow() != previous) emit this->activeWindowChanged();
	}
signals:
	void windowAdded(TrackedWindow*);
	void windowRemoved(TrackedWindow*);
	void activeWindowChanged();
	void foregroundEvent(HWND hwnd, quint32 time, quint64 sequence);
	void moveSizeStarted(TrackedWindow*, MoveSizeOperation operation);
	void moveSizeEnded(TrackedWindow*);
	void movingLocationChanged(TrackedWindow*);
	void tilingActiveChanged();
};

inline bool TrackedWindow::isTrackedAndOwned() const {
	return WindowTracker::instance()->windowFor(handle) == this && fakeWindow(handle).currentOwner;
}

} // namespace qs::windows
