#include "util.hpp"

#include <atomic>
#include <cmath>
#include <string_view>

#include <qbytearray.h>
#include <qguiapplication.h>
#include <qpointer.h>
#include <qpoint.h>
#include <qrect.h>
#include <qscreen.h>
#include <qscreen_platform.h>
#include <qtypes.h>
#include <qwindow.h>

#include <dwmapi.h>
#include <objbase.h>

#include "activation_policy.hpp"
#include "focus_monitor.hpp"
#include "input_timing.hpp"
#include "window_responsiveness.hpp"

namespace qs::windows {

HMONITOR monitorForScreen(QScreen* screen) {
	if (screen == nullptr) return nullptr;
	auto* native = screen->nativeInterface<QNativeInterface::QWindowsScreen>();
	return native == nullptr ? nullptr : native->handle();
}

QScreen* screenForMonitor(HMONITOR monitor) {
	if (monitor == nullptr) return nullptr;

	for (auto* screen: QGuiApplication::screens()) {
		if (monitorForScreen(screen) == monitor) return screen;
	}

	return nullptr;
}

namespace {
FocusMonitor gFocusedMonitor; // NOLINT
std::atomic<bool> gManagedFocusFollowsMouse = false; // NOLINT
}

QScreen* focusedScreen() { return gFocusedMonitor.screen(); }

bool focusActiveWindow(QScreen* screen) { return gFocusedMonitor.activeWindow(screen); }

bool focusCursorMonitor(QScreen* screen, bool focusFollowsMouse) {
	return gFocusedMonitor.cursorEntered(screen, focusFollowsMouse);
}

bool focusClickedMonitor(QScreen* screen) { return gFocusedMonitor.clicked(screen); }

void setManagedFocusFollowsMouse(bool enabled) { gManagedFocusFollowsMouse.store(enabled); }

bool focusFollowsMouseEnabled() {
	if (gManagedFocusFollowsMouse.load()) return true;
	BOOL tracking = FALSE;
	return SystemParametersInfoW(SPI_GETACTIVEWINDOWTRACKING, 0, &tracking, 0) != 0
	    && tracking != FALSE;
}

QScreen* cursorScreenForFocus() {
	POINT cursor {};
	if (!focusFollowsMouseEnabled() || !GetCursorPos(&cursor)) return nullptr;
	return screenForMonitor(MonitorFromPoint(cursor, MONITOR_DEFAULTTONULL));
}

MonitorRects monitorRects(HMONITOR monitor) {
	MonitorRects rects;
	if (monitor == nullptr) return rects;

	MONITORINFO info {};
	info.cbSize = sizeof(info);
	if (!GetMonitorInfoW(monitor, &info)) return rects;

	rects.monitor = toQRect(info.rcMonitor);
	rects.work = toQRect(info.rcWork);
	rects.valid = true;
	return rects;
}

QPoint ScreenMapper::toLogical(const QPoint& physical) const {
	auto delta = physical - this->physicalOrigin;
	return this->logicalOrigin
	     + QPoint(
	           static_cast<int>(std::lround(delta.x() / this->dpr)),
	           static_cast<int>(std::lround(delta.y() / this->dpr))
	       );
}

QRect ScreenMapper::toLogical(const QRect& physical) const {
	auto topLeft = this->toLogical(physical.topLeft());
	auto bottomRight = this->toLogical(physical.topLeft() + QPoint(physical.width(), physical.height()));
	return QRect(topLeft, QSize(bottomRight.x() - topLeft.x(), bottomRight.y() - topLeft.y()));
}

QPoint ScreenMapper::toPhysical(const QPoint& logical) const {
	auto delta = logical - this->logicalOrigin;
	return this->physicalOrigin
	     + QPoint(
	           static_cast<int>(std::lround(delta.x() * this->dpr)),
	           static_cast<int>(std::lround(delta.y() * this->dpr))
	       );
}

QRect ScreenMapper::toPhysical(const QRect& logical) const {
	auto topLeft = this->toPhysical(logical.topLeft());
	auto bottomRight = this->toPhysical(logical.topLeft() + QPoint(logical.width(), logical.height()));
	return QRect(topLeft, QSize(bottomRight.x() - topLeft.x(), bottomRight.y() - topLeft.y()));
}

qint32 ScreenMapper::toPhysical(qint32 logicalLength) const {
	return static_cast<qint32>(std::lround(logicalLength * this->dpr));
}

HWND hwndOf(const QWindow* window) {
	// The offscreen QPA has no native window, but QPlatformWindow::winId() can
	// still be a bookkeeping value that is not an HWND. Treat it as windowless
	// so the native panel/desktop paths stay off and smoke gates do not drive
	// Win32 with a pseudo handle.
	if (QGuiApplication::platformName() == "offscreen") return nullptr;
	if (window == nullptr || window->handle() == nullptr) return nullptr;
	return reinterpret_cast<HWND>(window->winId()); // NOLINT(performance-no-int-to-ptr)
}

QRect toQRect(const RECT& rect) {
	return QRect(rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top);
}

RECT toRECT(const QRect& rect) {
	return RECT {
	    .left = rect.left(),
	    .top = rect.top(),
	    .right = rect.left() + rect.width(),
	    .bottom = rect.top() + rect.height(),
	};
}

DWORD windowsBuild() {
	static const DWORD build = []() -> DWORD {
		using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
		auto* ntdll = GetModuleHandleW(L"ntdll.dll");
		auto rtlGetVersion = ntdll == nullptr
		                       ? nullptr
		                       : reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"));
		if (rtlGetVersion == nullptr) return 0;

		OSVERSIONINFOW info {};
		info.dwOSVersionInfoSize = sizeof(info);
		return rtlGetVersion(&info) == 0 ? info.dwBuildNumber : 0;
	}();

	return build;
}

void runLauncher(LauncherTask task, const QString& dedupeKey) {
	const auto admission = submitLaunchRequest(
	    dedupeKey,
	    [task = std::move(task)](const LaunchDeadline& deadline) {
		    task(deadline);
		    return process::LaunchResult {
		        .status = process::LaunchStatus::Started,
		        .error = ERROR_SUCCESS,
		    };
	    }
	);
	(void)admission;
}

namespace {

thread_local uint64_t tActiveForegroundOpId = 0; // NOLINT

// Accepted Windows limitation, kept from the old forceForegroundWindow(): a
// key swallowed by the WH_KEYBOARD_LL hook was never delivered to this process,
// so Windows does not treat the shell as having received the last input event
// and SetForegroundWindow refuses. Lone-modifier taps can only use that hook
// path, so the default lone-Super launcher would otherwise open unfocused and
// type into the application behind it. The maintainer accepted this one
// escalation for hook-delivered activation only; hotkey, click and IPC
// activation never reach it. It runs once, with no retry, timer or synthetic
// input, and the accepted limitation is tracked in
// the shared architecture notes
bool forceForegroundFromHook(HWND hwnd) {
	auto* foreground = GetForegroundWindow();
	auto foregroundThread =
	    foreground == nullptr ? 0 : GetWindowThreadProcessId(foreground, nullptr);
	auto ownThread = GetCurrentThreadId();

	if (foregroundThread == 0 || foregroundThread == ownThread) return false;
	if (!windowResponding(foreground)) return false;

	const bool trace = input_timing::enabled();
	const uint64_t opId =
	    trace ? (tActiveForegroundOpId != 0 ? tActiveForegroundOpId : input_timing::nextOperationId())
	          : 0ULL;
	const uint64_t threadToken = trace ? input_timing::opaqueToken(foregroundThread) : 0ULL;

	const uint64_t attachStartNs = trace ? input_timing::nowNs() : 0ULL;
	const BOOL attached = AttachThreadInput(ownThread, foregroundThread, TRUE);
	if (trace) {
		input_timing::record(
		    input_timing::TimingKind::ForegroundAttach,
		    attachStartNs,
		    input_timing::nowNs(),
		    opId,
		    attached != FALSE ? 1 : 0,
		    threadToken,
		    0
		);
	}
	if (!attached) return false;

	auto ok = SetForegroundWindow(hwnd) != FALSE;

	const uint64_t detachStartNs = trace ? input_timing::nowNs() : 0ULL;
	const BOOL detached = AttachThreadInput(ownThread, foregroundThread, FALSE);
	if (trace) {
		input_timing::record(
		    input_timing::TimingKind::ForegroundDetach,
		    detachStartNs,
		    input_timing::nowNs(),
		    opId,
		    detached != FALSE ? 1 : 0,
		    threadToken,
		    ok ? 1u : 0u
		);
	}

	if (ok) SetFocus(hwnd);
	return ok;
}

} // namespace

bool requestForegroundWindow(HWND hwnd, ActivationSource source) {
	const bool trace = input_timing::enabled();
	const uint64_t prevOpId = tActiveForegroundOpId;
	const uint64_t opId = trace ? input_timing::nextOperationId() : 0ULL;
	const uint64_t startNs = trace ? input_timing::nowNs() : 0ULL;
	if (trace) tActiveForegroundOpId = opId;

	auto finish = [&](bool granted) {
		if (trace) {
			tActiveForegroundOpId = prevOpId;
			input_timing::record(
			    input_timing::TimingKind::ForegroundRequest,
			    startNs,
			    input_timing::nowNs(),
			    opId,
			    granted ? 1 : 0,
			    input_timing::opaqueToken(reinterpret_cast<uintptr_t>(hwnd)),
			    static_cast<uint32_t>(source)
			);
		}
		return granted;
	};

	if (hwnd == nullptr) return finish(false);

	auto* foreground = GetForegroundWindow();
	if (foreground == hwnd) return finish(true);

	DWORD targetPid = 0;
	GetWindowThreadProcessId(hwnd, &targetPid);

	// A handoff to another process is the one case where the shell must grant
	// the right before asking. When the shell does not own the foreground, its
	// right comes from an input event it received and no grant is valid.
	if (foregroundHandoff(isOwnProcessWindow(foreground), targetPid, GetCurrentProcessId())
	    == ForegroundHandoff::AllowTarget)
	{
		AllowSetForegroundWindow(targetPid);
	}

	// One request. A refusal means the foreground lock did not recognize an
	// input event for the shell; report it instead of forcing or retrying.
	if (SetForegroundWindow(hwnd)) return finish(true);

	// Only a swallowed hook key has no documented permission. The escalation
	// is still a single call, never a retry loop.
	return finish(mayForceForeground(source) && forceForegroundFromHook(hwnd));
}

ActivationSource activationSourceForCurrentState() {
	if (auto source = currentActivationSource()) return *source;
	return isOwnProcessWindow(GetForegroundWindow()) ? ActivationSource::Click
	                                                 : ActivationSource::Ipc;
}

bool isOwnProcessWindow(HWND hwnd) {
	if (hwnd == nullptr) return false;
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	return pid == GetCurrentProcessId();
}

namespace {

DWORD tokenIntegrity(HANDLE token) {
	DWORD size = 0;
	GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &size);
	if (size == 0) return 0;

	auto buffer = QByteArray(static_cast<qsizetype>(size), '\0');
	auto* label = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buffer.data());
	if (!GetTokenInformation(token, TokenIntegrityLevel, label, size, &size)) return 0;

	auto* sid = label->Label.Sid;
	auto count = *GetSidSubAuthorityCount(sid);
	if (count == 0) return 0;
	return *GetSidSubAuthority(sid, count - 1);
}

DWORD ownIntegrity() {
	static const DWORD level = []() -> DWORD {
		HANDLE token = nullptr;
		if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
			return SECURITY_MANDATORY_MEDIUM_RID;
		}
		auto level = tokenIntegrity(token);
		CloseHandle(token);
		return level == 0 ? SECURITY_MANDATORY_MEDIUM_RID : level;
	}();

	return level;
}

struct IntegrityResult {
	DWORD level = 0;
	DWORD error = ERROR_SUCCESS;
};

IntegrityResult queryIntegrity(DWORD pid) {
	auto* process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (process == nullptr) return {.error = GetLastError()};

	HANDLE token = nullptr;
	auto opened = OpenProcessToken(process, TOKEN_QUERY, &token) != FALSE;
	auto tokenError = GetLastError();
	CloseHandle(process);
	if (!opened) return {.error = tokenError};

	auto level = tokenIntegrity(token);
	CloseHandle(token);
	return {.level = level};
}

bool hoverFocusBlocked(HWND foreground) {
	if (foreground == nullptr || isOwnProcessWindow(foreground)) return true;

	GUITHREADINFO info {.cbSize = sizeof(info)};
	return !GetGUIThreadInfo(0, &info) || info.hwndCapture != nullptr
	    || (info.flags & (GUI_INMOVESIZE | GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE));
}

bool hoverWindowEligible(HWND hwnd) {
	if (hwnd == nullptr || hwnd == GetDesktopWindow() || hwnd == GetShellWindow()
	    || isOwnProcessWindow(hwnd) || !IsWindowVisible(hwnd) || !IsWindowEnabled(hwnd)
	    || IsIconic(hwnd) || IsHungAppWindow(hwnd))
	{
		return false;
	}

	auto styles = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	if (styles & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) return false;

	wchar_t name[256] {};
	auto length = GetClassNameW(hwnd, name, 256);
	if (length == 0) return false;
	std::wstring_view windowClass(name, static_cast<size_t>(length));
	if (windowClass == L"Progman" || windowClass == L"WorkerW" || windowClass == L"Shell_TrayWnd"
	    || windowClass == L"Shell_SecondaryTrayWnd")
	{
		return false;
	}

	DWORD cloaked = 0;
	return FAILED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))
	    || cloaked == 0;
}

HWND hoverWindowAt(POINT cursor) {
	auto* hit = WindowFromPoint(cursor);
	return hit == nullptr ? nullptr : GetAncestor(hit, GA_ROOT);
}

} // namespace

bool isMoreElevated(HWND hwnd) {
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	auto own = ownIntegrity();
	auto integrity = queryIntegrity(pid);
	// Only an access denial is evidence of a boundary. A closed process or
	// another query failure must not invent elevation for explicit actions.
	return integrity.level > own
	    || (integrity.error == ERROR_ACCESS_DENIED && own < SECURITY_MANDATORY_HIGH_RID);
}

bool focusHoveredWindow(POINT cursor, bool raise) {
	auto* foreground = GetForegroundWindow();
	if (hoverFocusBlocked(foreground)) return false;

	auto* target = hoverWindowAt(cursor);
	if (target == foreground || !hoverWindowEligible(target)) return false;

	DWORD pid = 0;
	auto tid = GetWindowThreadProcessId(target, &pid);
	if (tid == 0 || pid == 0) return false;

	// Unlike an explicit click, hover must fail closed when we cannot
	// establish the target's integrity (including access denied).
	auto integrity = queryIntegrity(pid);
	if (integrity.level == 0 || integrity.level >= SECURITY_MANDATORY_HIGH_RID
	    || integrity.level > ownIntegrity())
	{
		return false;
	}

	DWORD currentPid = 0;
	POINT current {};
	if (!GetCursorPos(&current) || current.x != cursor.x || current.y != cursor.y
	    || hoverWindowAt(current) != target || GetForegroundWindow() != foreground
	    || GetWindowThreadProcessId(target, &currentPid) != tid || currentPid != pid)
	{
		return false;
	}

	// Activating without raising is best-effort. Remember the previous window
	// in the same topmost band so we can return the target to its old place.
	auto* above = raise ? nullptr : GetWindow(target, GW_HWNDPREV);
	if (!requestForegroundWindow(target, ActivationSource::Ipc)) return false;

	if (above != nullptr && IsWindow(above)
	    && ((GetWindowLongPtrW(above, GWL_EXSTYLE) ^ GetWindowLongPtrW(target, GWL_EXSTYLE))
	        & WS_EX_TOPMOST) == 0)
	{
		SetWindowPos(
		    target, above, 0, 0, 0, 0,
		    SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS
		);
	}
	return true;
}

bool isTrayHookWindow(HWND hwnd) {
	return hwnd != nullptr && GetPropW(hwnd, TRAY_HOOK_PROP) != nullptr;
}

namespace {
std::atomic<int> gTrayHookYields = 0; // NOLINT
} // namespace

bool trayHookYielding() { return gTrayHookYields.load() > 0; }

UINT trayHookRepairMessage() {
	static const UINT message = RegisterWindowMessageW(L"QuickshellTrayHookRepair"); // NOLINT
	return message;
}

void requestTrayHookRepair() {
	// The ask comes after a yield, so our window can be below Explorer's: walk
	// the class instead of taking the first one.
	HWND hwnd = nullptr;
	while ((hwnd = FindWindowExW(nullptr, hwnd, L"Shell_TrayWnd", nullptr)) != nullptr) {
		if (!isTrayHookWindow(hwnd)) continue;
		PostMessageW(hwnd, trayHookRepairMessage(), 0, 0);
		return;
	}
}

TrayHookYield::TrayHookYield() {
	if (gTrayHookYields.fetch_add(1) != 0) return;

	auto* first = FindWindowW(L"Shell_TrayWnd", nullptr);
	if (!isTrayHookWindow(first)) return;

	auto* explorer = explorerTaskbarWindow();
	if (explorer == nullptr) return;

	SetWindowPos(first, explorer, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

TrayHookYield::~TrayHookYield() {
	if (gTrayHookYields.fetch_sub(1) != 1) return;

	requestTrayHookRepair();
}

HWND explorerTaskbarWindow() {
	const auto selfPid = GetCurrentProcessId();
	HWND hwnd = nullptr;
	while ((hwnd = FindWindowExW(nullptr, hwnd, L"Shell_TrayWnd", nullptr)) != nullptr) {
		if (isTrayHookWindow(hwnd)) continue;
		DWORD pid = 0;
		GetWindowThreadProcessId(hwnd, &pid);
		if (pid != 0 && pid != selfPid) return hwnd;
	}
	return nullptr;
}

void applyPanelDwmAttributes(HWND hwnd) {
	if (hwnd == nullptr) return;

	auto corner = static_cast<DWM_WINDOW_CORNER_PREFERENCE>(DWMWCP_DONOTROUND);
	DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));

	COLORREF border = DWMWA_COLOR_NONE;
	DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &border, sizeof(border));

	BOOL enabled = TRUE;
	DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &enabled, sizeof(enabled));
	DwmSetWindowAttribute(hwnd, DWMWA_EXCLUDED_FROM_PEEK, &enabled, sizeof(enabled));

	auto policy = static_cast<DWMNCRENDERINGPOLICY>(DWMNCRP_DISABLED);
	DwmSetWindowAttribute(hwnd, DWMWA_NCRENDERING_POLICY, &policy, sizeof(policy));

	markNonRude(hwnd);
}

void markNonRude(HWND hwnd) {
	SetPropW(hwnd, L"NonRudeHWND", reinterpret_cast<HANDLE>(TRUE)); // NOLINT
}

void setExStyleBits(HWND hwnd, LONG_PTR bits, bool enabled) {
	if (hwnd == nullptr) return;
	auto style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	auto newStyle = enabled ? (style | bits) : (style & ~bits);
	if (newStyle != style) SetWindowLongPtrW(hwnd, GWL_EXSTYLE, newStyle);
}

void prioritizeInputThread(int priority) {
	SetThreadPriority(GetCurrentThread(), priority);

	THREAD_POWER_THROTTLING_STATE state {};
	state.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
	state.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
	state.StateMask = 0;
	SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &state, sizeof(state));
}

void optOutOfProcessPowerThrottling() {
	PROCESS_POWER_THROTTLING_STATE state {};
	state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
	state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
	state.StateMask = 0;
	SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
}

} // namespace qs::windows
