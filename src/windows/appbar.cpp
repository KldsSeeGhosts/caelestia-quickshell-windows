#include "appbar.hpp"
#include <cstdint>
#include <cwchar>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include <dwmapi.h>
#include <shellapi.h>

#include <qlogging.h>
#include <qloggingcategory.h>
#include <qrect.h>
#include <qtypes.h>

#include "system_surface.hpp"
#include "appbar_call.hpp"
#include "supervisor_bridge.hpp"
#include "util.hpp"
#include "transition_trace.hpp"

namespace qs::windows {

namespace {
Q_LOGGING_CATEGORY(logAppBar, "quickshell.windows.appbar", QtWarningMsg);

constexpr auto REGISTERED_KEY = L"Software\\Quickshell\\AppBars";

APPBARDATA appBarData(HWND hwnd) {
	APPBARDATA data {};
	data.cbSize = sizeof(data);
	data.hWnd = hwnd;
	data.uCallbackMessage = WinAppBar::callbackMessage();
	return data;
}

std::wstring registeredName(HWND hwnd) {
	wchar_t name[24] {};
	swprintf(name, std::size(name), L"%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(hwnd)));
	return name;
}

void rememberRegistration(HWND hwnd) {
#ifdef QS_TEST
	if (WinAppBar::boundedMessageHookForTesting()) return;
#endif
	DWORD pid = GetCurrentProcessId();
	RegSetKeyValueW(
	    HKEY_CURRENT_USER,
	    REGISTERED_KEY,
	    registeredName(hwnd).c_str(),
	    REG_DWORD,
	    &pid,
	    sizeof(pid)
	);
}

void forgetRegistration(HWND hwnd) {
#ifdef QS_TEST
	if (WinAppBar::boundedMessageHookForTesting()) return;
#endif
	RegDeleteKeyValueW(HKEY_CURRENT_USER, REGISTERED_KEY, registeredName(hwnd).c_str());
}

std::optional<UINT_PTR> boundedAppBarMessageWithTestHook(DWORD message, APPBARDATA& data) {
#ifdef QS_TEST
	if (const auto& hook = WinAppBar::boundedMessageHookForTesting()) return hook(message, data);
#endif
	return boundedAppBarMessage(message, data);
}

void traceWorkArea(HWND hwnd, const char* phase) {
	if (!transition_trace::enabled()) return;
	auto monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
	auto rects = monitorRects(monitor);
	if (rects.valid) {
		QS_TRANSITION_TRACE("work_area", {{"window", transition_trace::handle(reinterpret_cast<quintptr>(hwnd))},
		    {"monitor", transition_trace::handle(reinterpret_cast<quintptr>(monitor))},
		    {"phase", phase}, {"work", transition_trace::rect(rects.work)}});
	}
}

} // namespace

void WinAppBar::removeStale() {
	HKEY key = nullptr;
	if (RegOpenKeyExW(HKEY_CURRENT_USER, REGISTERED_KEY, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &key)
	    != ERROR_SUCCESS)
	{
		return;
	}

	auto entries = std::vector<std::pair<std::wstring, DWORD>>();
	for (DWORD i = 0;; i++) {
		wchar_t name[64] {};
		DWORD nameLength = std::size(name);
		DWORD type = 0;
		DWORD pid = 0;
		DWORD size = sizeof(pid);

		auto status = RegEnumValueW(key, i, name, &nameLength, nullptr, &type, reinterpret_cast<BYTE*>(&pid), &size);
		if (status == ERROR_MORE_DATA) continue;
		if (status != ERROR_SUCCESS) break;
		entries.emplace_back(std::wstring(name, nameLength), type == REG_DWORD ? pid : 0);
	}

	auto removed = 0;
	for (const auto& [name, pid]: entries) {
		auto* hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(std::wcstoull(name.c_str(), nullptr, 16)));

		if (hwnd != nullptr && IsWindow(hwnd)) {
			DWORD owner = 0;
			GetWindowThreadProcessId(hwnd, &owner);
			if (owner == pid) continue;
		} else if (hwnd != nullptr) {
			auto data = appBarData(hwnd);
			if (!boundedAppBarMessageWithTestHook(ABM_REMOVE, data)) continue;
			removed++;
		}

		RegDeleteValueW(key, name.c_str());
	}

	RegCloseKey(key);

	if (removed != 0) {
		qCInfo(logAppBar) << "Removed" << removed << "AppBar registrations left by a closed instance";
	}
}

UINT WinAppBar::callbackMessage() {
	static const UINT message = RegisterWindowMessageW(L"QuickshellAppBarNotify"); // NOLINT
	return message;
}

UINT WinAppBar::taskbarCreatedMessage() {
	static const UINT message = RegisterWindowMessageW(L"TaskbarCreated"); // NOLINT
	return message;
}

AppBarOwner currentAppBarOwner() {
	AppBarOwner owner;
	owner.hwnd = explorerTaskbarWindow();
	if (owner.hwnd != nullptr) owner.threadId = GetWindowThreadProcessId(owner.hwnd, &owner.processId);
	return owner;
}

#ifdef QS_TEST
namespace {
WinAppBar::BoundedMessageHook& boundedMessageHookStorage() {
	static WinAppBar::BoundedMessageHook hook;
	return hook;
}
} // namespace

void WinAppBar::setBoundedMessageHookForTesting(BoundedMessageHook hook) {
	boundedMessageHookStorage() = std::move(hook);
}

const WinAppBar::BoundedMessageHook& WinAppBar::boundedMessageHookForTesting() {
	return boundedMessageHookStorage();
}
#endif

bool WinAppBar::windowCoversMonitor(HWND hwnd) {
	if (hwnd == nullptr || !IsWindowVisible(hwnd) || isOwnProcessWindow(hwnd)) return false;

	// A maximized window is already accounted for by the tiler, and a
	// minimized one cannot be fullscreen.
	if (IsIconic(hwnd) || IsZoomed(hwnd)) return false;

	auto rects = monitorRects(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST));
	if (!rects.valid) return false;

	RECT frame {};
	if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame)))
	    && !GetWindowRect(hwnd, &frame))
	{
		return false;
	}

	// Taskbar ineligibility is not shell identity: a tool-window or
	// no-activate fullscreen video still seeds the AppBar fullscreen state.
	// Only a positively identified shell surface (and a cloaked window, which
	// is not on this desktop) is excluded. A window spanning monitors is a
	// desktop-wide overlay, not a fullscreen application on this one.
	auto identity = system_surface::observe(hwnd);
	return system_surface::isFullscreenOccluder(
	    identity,
	    toQRect(frame),
	    rects.monitor
	);
}

bool WinAppBar::ensureRegistered(HWND hwnd) {
	if (this->mRegistered && this->mRemovePending) {
		this->remove();
		if (this->mRegistered) return false;
	}
	if (this->mRegistered && this->mHwnd == hwnd) return true;
	if (this->mRegistered) {
		this->remove();
		if (this->mRegistered) return false;
	}

	static auto staleRemoved = false;
	if (!staleRemoved) {
		staleRemoved = true;
#ifdef QS_TEST
		if (!WinAppBar::boundedMessageHookForTesting()) WinAppBar::removeStale();
#else
		WinAppBar::removeStale();
#endif
	}

	auto data = appBarData(hwnd);
	traceWorkArea(hwnd, "before_register");
	// Record before sending, so a crash during registration is recoverable.
	// The channel removes a NEW that succeeds after the caller times out.
	rememberRegistration(hwnd);
	auto* supervisor = SupervisorBridge::instance();
	supervisor->reportAppBar(u"register", hwnd, 0, data.rc);
	auto registered = boundedAppBarMessageWithTestHook(ABM_NEW, data);
	if (!registered) {
		forgetRegistration(hwnd);
		supervisor->reportAppBar(u"remove", hwnd, 0, data.rc);
		return false;
	}
	if (!*registered) {
		boundedAppBarMessageWithTestHook(ABM_REMOVE, data);
		data = appBarData(hwnd);
		if (!boundedAppBarMessageWithTestHook(ABM_NEW, data).value_or(0)) {
			forgetRegistration(hwnd);
			supervisor->reportAppBar(u"remove", hwnd, 0, data.rc);
			QS_TRANSITION_TRACE("appbar_register", {{"window", transition_trace::handle(reinterpret_cast<quintptr>(hwnd))}, {"success", false}});
			qCWarning(logAppBar) << "Failed to register AppBar for window" << hwnd;
			return false;
		}
		qCDebug(logAppBar) << "Replaced a stale AppBar registration for" << hwnd;
	}
	QS_TRANSITION_TRACE("appbar_register", {{"window", transition_trace::handle(reinterpret_cast<quintptr>(hwnd))}, {"success", true}});
	traceWorkArea(hwnd, "after_register");

	this->mHwnd = hwnd;
	this->mRegistered = true;
	this->mRemovePending = false;
	this->mOwner = currentAppBarOwner();
	this->mReserved = QRect();
	this->mPositionValid = false;
	return true;
}

QRect WinAppBar::reserve(HWND hwnd, UINT edge, const QRect& monitor, qint32 size) {
	if (hwnd == nullptr || size <= 0 || !monitor.isValid()) return {};

	if (this->mPositionValid && this->mRegistered && !this->mRemovePending && this->mHwnd == hwnd && this->mEdge == edge
	    && this->mMonitor == monitor && this->mSize == size)
	{
		return this->mReserved;
	}

	this->mPositionValid = false;
	if (!this->ensureRegistered(hwnd)) return {};

	auto data = appBarData(hwnd);
	data.uEdge = edge;
	data.rc = toRECT(monitor);

	auto applySize = [&]() {
		switch (edge) {
		case ABE_TOP: data.rc.bottom = data.rc.top + size; break;
		case ABE_BOTTOM: data.rc.top = data.rc.bottom - size; break;
		case ABE_LEFT: data.rc.right = data.rc.left + size; break;
		case ABE_RIGHT: data.rc.left = data.rc.right - size; break;
		default: break;
		}
	};

	applySize();
	if (!boundedAppBarMessageWithTestHook(ABM_QUERYPOS, data)) return {};
	applySize();

	auto granted = toQRect(data.rc);

	if (this->mEdge != edge || this->mReserved != granted) {
		traceWorkArea(hwnd, "before_position");
		auto result = boundedAppBarMessageWithTestHook(ABM_SETPOS, data);
		if (!result) return {};
		QS_TRANSITION_TRACE("appbar_position", {{"window", transition_trace::handle(reinterpret_cast<quintptr>(hwnd))},
		    {"edge", static_cast<int>(edge)}, {"rect", transition_trace::rect(toQRect(data.rc))}, {"success", *result != 0}});
		traceWorkArea(hwnd, "after_position");
		this->mEdge = edge;
		this->mReserved = toQRect(data.rc);
		SupervisorBridge::instance()->reportAppBar(u"update", hwnd, static_cast<int>(edge), data.rc);
		qCDebug(logAppBar) << "Reserved" << this->mReserved << "on edge" << edge << "for" << hwnd;
	}

	this->mMonitor = monitor;
	this->mSize = size;
	this->mPositionValid = true;
	return this->mReserved;
}

void WinAppBar::invalidatePosition() {
	if (this->mRegistered) traceWorkArea(this->mHwnd, "position_invalidated");
	this->mPositionValid = false;
}

void WinAppBar::remove() {
	if (!this->mRegistered) return;

	const auto owner = currentAppBarOwner();
	if (this->mOwner.threadId != 0 && owner != this->mOwner) {
		forgetRegistration(this->mHwnd);
		this->invalidate();
		return;
	}

	auto data = appBarData(this->mHwnd);
	data.uEdge = this->mEdge;
	data.rc = toRECT(this->mReserved);
	traceWorkArea(this->mHwnd, "before_remove");
	auto result = boundedAppBarMessageWithTestHook(ABM_REMOVE, data);
	QS_TRANSITION_TRACE("appbar_remove", {{"window", transition_trace::handle(reinterpret_cast<quintptr>(this->mHwnd))}, {"success", result.value_or(0) != 0}});
	traceWorkArea(this->mHwnd, "after_remove");
	if (!result) {
		this->mRemovePending = true;
		this->invalidatePosition();
		return;
	}
	forgetRegistration(this->mHwnd);
	SupervisorBridge::instance()->reportAppBar(u"remove", this->mHwnd, static_cast<int>(data.uEdge), data.rc);
	this->invalidate();
}

void WinAppBar::invalidate() {
	this->mRegistered = false;
	this->mHwnd = nullptr;
	this->mEdge = 0;
	this->mReserved = QRect();
	this->mMonitor = QRect();
	this->mSize = 0;
	this->mPositionValid = false;
	this->mRemovePending = false;
	this->mOwner = {};
}

void WinAppBar::adopt(WinAppBar& other) {
	if (&other == this) return;
	this->remove();

	this->mHwnd = other.mHwnd;
	this->mRegistered = other.mRegistered;
	this->mEdge = other.mEdge;
	this->mReserved = other.mReserved;
	this->mMonitor = other.mMonitor;
	this->mSize = other.mSize;
	this->mPositionValid = other.mPositionValid;
	this->mRemovePending = other.mRemovePending;
	this->mOwner = other.mOwner;
	other.invalidate();
}

void WinAppBar::notifyActivate() {
	if (!this->mRegistered) return;
	auto data = appBarData(this->mHwnd);
	auto* shell = explorerTaskbarWindow();
	if (!appBarChannel().notify(shell, ABM_ACTIVATE, data, appBarOperation(shell)))
		qCDebug(logAppBar) << "Could not enqueue AppBar activation";
}

void WinAppBar::notifyWindowPosChanged() {
	if (!this->mRegistered) return;
	auto data = appBarData(this->mHwnd);
	auto* shell = explorerTaskbarWindow();
	if (!appBarChannel().notify(shell, ABM_WINDOWPOSCHANGED, data, appBarOperation(shell)))
		qCDebug(logAppBar) << "Could not enqueue AppBar position change";
}

} // namespace qs::windows
