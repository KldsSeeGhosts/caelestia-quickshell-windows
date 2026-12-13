#include "panel_window.hpp"
#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <utility>

#include <dwmapi.h>
#include <dxgi.h>
#include <qabstractanimation.h>
#include <qbytearray.h>
#include <qcursor.h>
#include <qeasingcurve.h>
#include <qevent.h>
#include <qguiapplication.h>
#include <qhash.h>
#include <qlist.h>
#include <qlogging.h>
#include <qloggingcategory.h>
#include <qnamespace.h>
#include <qobject.h>
#include <qqmlengine.h>
#include <qquickwindow.h>
#include <qrect.h>
#include <qregion.h>
#include <qscopedvaluerollback.h>
#include <qscreen.h>
#include <qsgrendererinterface.h>
#include <qt_windows.h>
#include <qtenvironmentvariables.h>
#include <qtimer.h>
#include <qtmetamacros.h>
#include <qtypes.h>
#include <qvariant.h>
#include <qvariantanimation.h>
#include <qpa/qwindowsysteminterface.h>
#include <ranges>
#include <rhi/qrhi.h>
#include <shellapi.h>

#include "../core/generation.hpp"
#include "../core/qmlscreen.hpp"
#include "../core/types.hpp"
#include "../window/panelinterface.hpp"
#include "../window/proxywindow.hpp"
#include "appbar.hpp"
#include "blur.hpp"
#include "desktop_embedding.hpp"
#include "desktop_host.hpp"
#include "foreground_policy.hpp"
#include "fullscreen_app_state.hpp"
#include "fullscreen_occluders.hpp"
#include "input_mask.hpp"
#include "panel_animation.hpp"
#include "panel_effects.hpp"
#include "panel_geometry.hpp"
#include "panel_topmost.hpp"
#include "screen_identity.hpp"
#include "supervisor_bridge.hpp"
#include "redact.hpp"
#include "startup.hpp"
#include "system_surface.hpp"
#include "transition_trace.hpp"
#include "util.hpp"
#include "virtual_desktops.hpp"
#include "window_tracker.hpp"
#include "window_responsiveness.hpp"

namespace qs::windows {

namespace {
Q_LOGGING_CATEGORY(logPanel, "quickshell.windows.panel", QtWarningMsg);

void setChildStyle(HWND hwnd, bool child) {
	auto style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
	auto newStyle = child ? ((style & ~static_cast<DWORD>(WS_POPUP)) | WS_CHILD)
	                      : ((style & ~static_cast<DWORD>(WS_CHILD)) | WS_POPUP);
	if (newStyle != style) SetWindowLongPtrW(hwnd, GWL_STYLE, static_cast<LONG_PTR>(newStyle));
}

bool forceLayeredDesktopPanels() {
	static const bool force = qEnvironmentVariableIntValue("QS_DESKTOP_LAYERED") != 0;
	return force;
}

constexpr int MAX_RESTACKS = 20;
constexpr int FOLLOW_RETRY_MS = 200;
constexpr int FOLLOW_RETRY_MAX = 15;
// Exceeds the desktop worker's 5 s stall bound so sibling panels waiting on
// provider-busy do not exhaust retries while an earlier move is still in flight.
constexpr qint64 FOLLOW_BUSY_WAIT_BUDGET_MS = 6000;
constexpr qint64 FOLLOW_MAX_TOTAL_BUSY_WAIT_MS = 30000;
constexpr DWORD RESTACK_WINDOW_MS = 5000;
constexpr int FOCUS_EXPOSE_FALLBACK_MS = 500;
constexpr int CLOSE_FRAMES = 2;
constexpr int CLOSE_FRAME_TIMEOUT_MS = 150;
constexpr int FIRST_FRAME_TIMEOUT_MS = 250;
constexpr UINT MICROSOFT_VENDOR_ID = 0x1414;

bool systemAnimationsEnabled() {
	BOOL enabled = TRUE;
	if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0) == 0) return true;
	return enabled != FALSE;
}

bool primaryAdapterIsSoftware() {
	static const bool software = []() {
		IDXGIFactory1* factory = nullptr;
		if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) {
			return false;
		}

		auto result = false;
		IDXGIAdapter1* adapter = nullptr;

		if (SUCCEEDED(factory->EnumAdapters1(0, &adapter))) {
			DXGI_ADAPTER_DESC1 desc {};
			if (SUCCEEDED(adapter->GetDesc1(&desc))) {
				result =
				    (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 || desc.VendorId == MICROSOFT_VENDOR_ID;
			}
			adapter->Release();
		}

		factory->Release();
		return result;
	}();

	return software;
}

std::optional<bool> windowRendersInSoftware(QQuickWindow* window) {
	auto* renderer = window->rendererInterface();
	if (renderer != nullptr && !QSGRendererInterface::isApiRhiBased(renderer->graphicsApi())) {
		return true;
	}

	auto* rhi = window->rhi();
	if (rhi == nullptr) return std::nullopt;

	auto info = rhi->driverInfo();
	return info.deviceType == QRhiDriverInfo::CpuDevice || info.vendorId == MICROSOFT_VENDOR_ID;
}

bool expressiveOnSoftware() {
	static const bool forced = qEnvironmentVariableIntValue("QS_EXPRESSIVE_SOFTWARE") != 0;
	return forced;
}

bool softwareRendering(QQuickWindow* window) {
	if (window != nullptr) {
		if (auto known = windowRendersInSoftware(window)) return *known;
	}

	for (auto* other: QGuiApplication::topLevelWindows()) {
		auto* quick = qobject_cast<QQuickWindow*>(other);
		if (quick == nullptr || quick == window) continue;
		if (auto known = windowRendersInSoftware(quick)) return *known;
	}

	return primaryAdapterIsSoftware();
}

bool ownsForeground(HWND hwnd) {
	auto* current = GetForegroundWindow();

	while (current != nullptr) {
		if (current == hwnd) return true;
		current = GetWindow(current, GW_OWNER);
	}

	return false;
}

// Windows' secure attention, sign-in and UAC screens run on a non-default
// input desktop. The lock surface must never fight those screens.
bool defaultInputDesktop() {
	auto* desktop = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
	if (desktop == nullptr) return false;

	wchar_t name[64] {};
	DWORD needed = 0;
	const bool ok = GetUserObjectInformationW(desktop, UOI_NAME, name, sizeof(name), &needed) != FALSE;
	CloseDesktop(desktop);
	return ok && lstrcmpiW(name, L"Default") == 0;
}

HWND nextActivatableWindow(HWND from, HMONITOR monitor) {
	if (monitor == nullptr) return nullptr;
	for (auto* hwnd = GetWindow(from, GW_HWNDNEXT); hwnd != nullptr;
	     hwnd = GetWindow(hwnd, GW_HWNDNEXT))
	{
		if (isOwnProcessWindow(hwnd)
		    || !sameFocusReturnMonitor(monitor, MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL)))
			continue;
		if (!IsWindowVisible(hwnd) || !IsWindowEnabled(hwnd) || IsIconic(hwnd)) continue;

		auto exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
		if ((exStyle & (WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) != 0) continue;
		if ((exStyle & WS_EX_TOOLWINDOW) != 0 && (exStyle & WS_EX_APPWINDOW) == 0) continue;

		BOOL cloaked = FALSE;
		if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))
		    && cloaked != FALSE)
		{
			continue;
		}

		RECT rect {};
		if (!GetWindowRect(hwnd, &rect) || IsRectEmpty(&rect)) continue;

		return hwnd;
	}

	return nullptr;
}

bool overlaps(HWND a, HWND b) {
	RECT ra {};
	RECT rb {};
	RECT shared {};
	if (!GetWindowRect(a, &ra) || !GetWindowRect(b, &rb)) return true;
	return IntersectRect(&shared, &ra, &rb) != FALSE;
}

bool onTopOfOthers(HWND hwnd, QList<HWND>& ownAbove) {
	if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) return false;

	for (auto* above = GetWindow(hwnd, GW_HWNDPREV); above != nullptr;
	     above = GetWindow(above, GW_HWNDPREV))
	{
		if (isOwnProcessWindow(above)) ownAbove.append(above);
		else if (IsWindowVisible(above) && overlaps(hwnd, above)) {
			auto identity = system_surface::observe(above);
			// Leave Windows' own flyouts and other-desktop windows alone.
			if (!identity.cloaked && !system_surface::isShellSurface(identity)) return false;
		}
	}

	return true;
}

template <typename Pred>
bool onlyBelow(HWND hwnd, Pred allowed) {
	for (auto* below = GetWindow(hwnd, GW_HWNDNEXT); below != nullptr;
	     below = GetWindow(below, GW_HWNDNEXT))
	{
		if (!allowed(below)) return false;
	}

	return true;
}

bool positionUnchanged(const WINDOWPOS* pos) {
	constexpr UINT unchanged = SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER;
	constexpr UINT shownOrHidden = SWP_SHOWWINDOW | SWP_HIDEWINDOW;
	return pos != nullptr && (pos->flags & unchanged) == unchanged
	    && (pos->flags & shownOrHidden) == 0;
}

bool receivesMouseAt(HWND hwnd, POINT cursor) {
	return (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TRANSPARENT) == 0
	    && WindowFromPoint(cursor) == hwnd;
}

void reconcileMaskHover(QWindow* window, HWND hwnd, POINT cursor, bool hadHover) {
	if (hadHover == receivesMouseAt(hwnd, cursor)) return;
	if (hadHover) {
		QWindowSystemInterface::handleLeaveEvent(window);
		return;
	}

	// A mask update can expose a panel under a stationary cursor. Let native
	// leave messages drain before filling in the enter Qt may not receive.
	const QPointer<QWindow> guardedWindow = window;
	QTimer::singleShot(0, window, [guardedWindow, hwnd, cursor]() {
		POINT current {};
		if (!guardedWindow || hwndOf(guardedWindow) != hwnd || InputMaskTracker::mouseButtonsDown()
		    || !GetCursorPos(&current) || current.x != cursor.x || current.y != cursor.y
		    || !receivesMouseAt(hwnd, current))
			return;

		POINT client = current;
		if (ScreenToClient(hwnd, &client)) {
			QWindowSystemInterface::handleEnterEvent(
			    guardedWindow, QPointF(client.x, client.y), QPointF(current.x, current.y)
			);
		}
	});
}

bool isNullGuid(const GUID& guid) { return IsEqualGUID(guid, GUID {}) != FALSE; }

GUID currentDesktopId(const VirtualDesktops* desktops) {
	const auto current = desktops->currentIndex();
	const auto& list = desktops->desktops();
	if (current < 0 || current >= list.size()) return {};
	return list.at(current).id;
}

bool sameFollowTarget(
    const GUID& savedId,
    qsizetype savedIndex,
    const GUID& currentId,
    qsizetype currentIndex
) {
	if (!isNullGuid(savedId) || !isNullGuid(currentId)) {
		return !isNullGuid(savedId) && !isNullGuid(currentId)
		    && IsEqualGUID(savedId, currentId) != FALSE;
	}
	return savedIndex >= 0 && savedIndex == currentIndex;
}
} // namespace

class WinPanelStack {
public:
	static WinPanelStack* instance() {
		static WinPanelStack* stack = nullptr; // NOLINT

		if (stack == nullptr) {
			stack = new WinPanelStack();
			stack->mFollowRetryTimer.setSingleShot(true);
			stack->mLockSurfaceTimer.setInterval(250);
			QObject::connect(
			    &stack->mLockSurfaceTimer,
			    &QTimer::timeout,
			    WindowTracker::instance(),
			    [stack] { stack->maintainLockSurfaces(); }
			);
			QObject::connect(
			    &stack->mFollowRetryTimer,
			    &QTimer::timeout,
			    VirtualDesktops::instance(),
			    [] { stack->followCurrentDesktop(); }
			);

			QObject::connect(
			    VirtualDesktops::instance(),
			    &VirtualDesktops::currentChanged,
			    VirtualDesktops::instance(),
			    [] {
				    for (auto* panel: stack->mPanels) {
					    panel->followFailureCount = 0;
					    panel->followWaitingBusy = false;
				    }
				    stack->mFollowBusySinceMs.reset();
				    stack->mFollowFirstBusyMs.reset();
				    stack->mFollowNeedsFailureRetry = false;
				    stack->mFollowRetryTimer.stop();
				    stack->followCurrentDesktop();
				    DesktopHost::instance()->refreshAfterDesktopSwitch();
			    }
			);
			QObject::connect(
			    VirtualDesktops::instance(),
			    &VirtualDesktops::windowDesktopsChanged,
			    VirtualDesktops::instance(),
			    [] { stack->followCurrentDesktop(); }
			);
			QObject::connect(
			    VirtualDesktops::instance(),
			    &VirtualDesktops::desktopCommandIdle,
			    VirtualDesktops::instance(),
			    [] {
				    // Any completed desktop command (switch, create, move, or acquisition)
				    // frees the worker command slot: wake panels that hit provider-busy even
				    // if polling stopped at the busy deadline and no desktop change occurred.
				    if (stack->hasWaitingFollowPanel()) {
					    stack->mFollowBusySinceMs.reset();
					    stack->mFollowNeedsImmediateRetry = true;
					    stack->mFollowRetryTimer.start(0);
				    }
			    }
			);
			QObject::connect(
			    VirtualDesktops::instance(),
			    &VirtualDesktops::moveWindowCompleted,
			    VirtualDesktops::instance(),
			    [](quint64 sequence, quintptr hwndValue, bool succeeded, const QString&) {
				    auto* target = reinterpret_cast<HWND>(hwndValue);
				    auto* desktops = VirtualDesktops::instance();
				    const auto current = desktops->currentIndex();
				    const auto currentId = currentDesktopId(desktops);
				    auto matched = false;
				    auto panelNeedsRetry = false;
				    if (sequence != 0 && target != nullptr) {
					    for (auto* panel: stack->mPanels) {
						    if (panel->pendingFollowMoveSeq != sequence
						        || panel->pendingFollowMoveHwnd != target)
						    {
							    continue;
						    }
						    const auto targetId = panel->pendingFollowMoveDesktopId;
						    const auto targetDesktop = panel->pendingFollowMoveDesktop;
						    panel->clearPendingFollowMove();
						    panel->followWaitingBusy = false;
						    matched = true;
						    if (panel->hwnd() != target || panel->isEmbedded() || panel->pinnedHere(target)) {
							    break;
						    }
						    if (succeeded && sameFollowTarget(targetId, targetDesktop, currentId, current)) {
							    panel->stuckHwnd = target;
							    panel->stuckDesktopId = targetId;
							    panel->stuckDesktop = targetDesktop;
							    panel->stuckConfirmSeq = sequence;
							    panel->followFailureCount = 0;
						    } else {
							    panel->clearStuckFollowState();
							    if (!succeeded) ++panel->followFailureCount;
							    if (panel->followFailureCount < FOLLOW_RETRY_MAX) {
								    panelNeedsRetry = true;
							    }
						    }
						    break;
					    }
				    }
				    // Any completed move frees the desktop worker slot: renew the
				    // per-handoff busy wait window and immediately wake waiting panels,
				    // even if a failing panel hit its retry cap or the busy timer stopped.
				    if (panelNeedsRetry) stack->mFollowNeedsFailureRetry = true;
				    if (stack->mFollowRetryTimer.isActive() || stack->hasWaitingFollowPanel()) {
					    stack->mFollowBusySinceMs.reset();
					    stack->mFollowNeedsImmediateRetry = true;
					    stack->mFollowRetryTimer.start(0);
					    return;
				    }
				    if (panelNeedsRetry) {
					    stack->mFollowRetryTimer.start(FOLLOW_RETRY_MS);
					    return;
				    }
				    if (!matched) return;
				    if (!stack->hasPendingFollowMove()) {
					    stack->mFollowBusySinceMs.reset();
					    stack->mFollowFirstBusyMs.reset();
				    }
			    }
			);

			auto* self = stack;
			QObject::connect(
			    WindowTracker::instance(),
			    &WindowTracker::foregroundChanged,
			    WindowTracker::instance(),
			    [self](HWND, quint32) { self->scheduleStackRepair(); }
			);
			QObject::connect(
			    WindowTracker::instance(),
			    &WindowTracker::foregroundEvent,
			    WindowTracker::instance(),
			    [self](HWND hwnd, quint32, quint64) { self->rememberForeground(hwnd); }
			);
			QObject::connect(
			    WindowTracker::instance(),
			    &WindowTracker::activeWindowChanged,
			    WindowTracker::instance(),
			    [self]() { self->onActiveApplicationChanged(); }
			);
			QObject::connect(
			    WindowTracker::instance(),
			    &WindowTracker::flushed,
			    WindowTracker::instance(),
			    [self]() { self->scheduleStackRepair(); }
			);
			QObject::connect(
			    WindowTracker::instance(),
			    &WindowTracker::stackingChanged,
			    WindowTracker::instance(),
			    [self]() { self->scheduleStackRepair(); }
			);
		}

		return stack;
	}

	// The last application the foreground observer reported before a shell
	// surface took the foreground. A panel that gives up focus hands the
	// foreground back to it, so typing does not go nowhere after a launcher or
	// a pinned popout closes. Fed by the same raw events as Foreground, with
	// the same classification; the desktop and a windowless foreground clear
	// it through the tracker's active-application path below.
	void rememberForeground(HWND hwnd) {
		// Null-HWND foreground events never reach a consumer.
		if (hwnd == nullptr) return;
		this->mExternalForeground.observe(
		    hwnd,
		    foregroundAction(system_surface::observe(hwnd), isOwnProcessWindow(hwnd))
		);
	}

	// The tracker classifies the desktop and a windowless foreground as no
	// active application. There is no foreground event to observe for them, so
	// the remembered window is dropped here.
	void onActiveApplicationChanged() {
		if (WindowTracker::instance()->activeWindow() == nullptr) {
			this->mExternalForeground.onActiveApplicationLost();
		}
	}

	[[nodiscard]] HWND externalForeground() const { return this->mExternalForeground.hwnd; }

	[[nodiscard]] bool hasPendingFollowMove() const {
		return std::ranges::any_of(this->mPanels, [](WinPanelWindow* panel) {
			return !panel->isEmbedded() && panel->pendingFollowMoveSeq != 0;
		});
	}

	[[nodiscard]] bool hasWaitingFollowPanel() const {
		return std::ranges::any_of(this->mPanels, [](WinPanelWindow* panel) {
			return !panel->isEmbedded() && panel->followWaitingBusy;
		});
	}

	void scheduleFollowRetry(bool busyOnly) {
		if (busyOnly) {
			const auto now = static_cast<qint64>(GetTickCount64());
			if (!this->mFollowFirstBusyMs) this->mFollowFirstBusyMs = now;
			if (!this->mFollowBusySinceMs) this->mFollowBusySinceMs = now;
			if (now - *this->mFollowBusySinceMs >= FOLLOW_BUSY_WAIT_BUDGET_MS
			    || now - *this->mFollowFirstBusyMs >= FOLLOW_MAX_TOTAL_BUSY_WAIT_MS)
			{
				this->mFollowBusySinceMs.reset();
				this->mFollowFirstBusyMs.reset();
				if (!this->mFollowNeedsFailureRetry) this->mFollowRetryTimer.stop();
				return;
			}
			if (!this->mFollowRetryTimer.isActive()) this->mFollowRetryTimer.start(FOLLOW_RETRY_MS);
			return;
		}
		this->mFollowNeedsFailureRetry = true;
		if (!this->mFollowRetryTimer.isActive()) this->mFollowRetryTimer.start(FOLLOW_RETRY_MS);
	}

	void scheduleFollowPass() {
		this->mFollowNeedsImmediateRetry = true;
		this->mFollowRetryTimer.start(0);
	}

	void followCurrentDesktop() {
		const auto passGeneration = ++this->mFollowPassGeneration;
		auto* desktops = VirtualDesktops::instance();
		const auto current = desktops->currentIndex();
		const auto currentId = currentDesktopId(desktops);
		const auto readSeq = desktops->windowReadSequence();
		auto needsBusyRetry = false;
		auto needsFailureRetry = false;
		auto anyPending = false;
		this->mFollowNeedsFailureRetry = false;
		this->mFollowNeedsImmediateRetry = false;
		QList<QPointer<WinPanelWindow>> candidates;
		candidates.reserve(this->mPanels.size());

		for (auto* panel: this->mPanels) {
			if (panel->isEmbedded()) {
				panel->followWaitingBusy = false;
				continue;
			}
			auto* hwnd = panel->hwnd();
			if (hwnd == nullptr || panel->pinnedHere(hwnd)) {
				panel->followWaitingBusy = false;
				continue;
			}
			if (panel->followAttemptHwnd != hwnd) {
				panel->followAttemptHwnd = hwnd;
				panel->followFailureCount = 0;
				panel->followWaitingBusy = false;
			}
			if (desktops->isWindowOnCurrent(hwnd)) {
				panel->clearPendingFollowMove();
				panel->stuckHwnd = hwnd;
				panel->stuckDesktopId = currentId;
				panel->stuckDesktop = current;
				panel->stuckConfirmSeq = 0;
				panel->followFailureCount = 0;
				panel->followWaitingBusy = false;
				continue;
			}
			// Honor a confirmed move to the current desktop until a window read
			// newer than that move has landed, so this panel does not reclaim the
			// desktop worker slot ahead of a waiting sibling.
			if (panel->stuckHwnd == hwnd
			    && sameFollowTarget(panel->stuckDesktopId, panel->stuckDesktop, currentId, current)
			    && panel->stuckConfirmSeq != 0 && readSeq < panel->stuckConfirmSeq)
			{
				panel->followWaitingBusy = false;
				continue;
			}
			if (panel->pendingFollowMoveSeq != 0 && panel->pendingFollowMoveHwnd == hwnd
			    && sameFollowTarget(
			        panel->pendingFollowMoveDesktopId,
			        panel->pendingFollowMoveDesktop,
			        currentId,
			        current
			    ))
			{
				panel->followWaitingBusy = false;
				anyPending = true;
				continue;
			}
			if (panel->followFailureCount >= FOLLOW_RETRY_MAX) {
				panel->followWaitingBusy = false;
				continue;
			}
			candidates.push_back(panel);
		}

		// Give waiting siblings and panels with fewer failures the next free
		// desktop worker slot before retrying a panel whose previous move failed.
		std::stable_sort(
		    candidates.begin(),
		    candidates.end(),
		    [](const QPointer<WinPanelWindow>& a, const QPointer<WinPanelWindow>& b) {
			    if (a == nullptr || b == nullptr) return a != nullptr;
			    if (a->followFailureCount != b->followFailureCount) {
				    return a->followFailureCount < b->followFailureCount;
			    }
			    return a->followWaitingBusy && !b->followWaitingBusy;
		    }
		);

		for (const auto& guard: candidates) {
			if (this->mFollowPassGeneration != passGeneration
			    || !sameFollowTarget(
			        currentId, current, currentDesktopId(desktops), desktops->currentIndex()
			    ))
			{
				return;
			}
			auto* panel = guard.data();
			if (panel == nullptr || !this->mPanels.contains(panel)) continue;
			auto* hwnd = panel->hwnd();
			if (hwnd == nullptr || panel->isEmbedded() || panel->pinnedHere(hwnd)) {
				panel->followWaitingBusy = false;
				continue;
			}
			quint64 pendingSeq = 0;
			QString failureReason;
			GUID targetId {};
			auto pendingRegistered = false;
			const auto registerPending = [&](quint64 seq) {
				if (guard == nullptr || !this->mPanels.contains(guard.data())
				    || guard->hwnd() != hwnd || guard->isEmbedded() || guard->pinnedHere(hwnd))
				{
					return;
				}
				const auto resolvedId = !isNullGuid(targetId) ? targetId : currentId;
				guard->pendingFollowMoveSeq = seq;
				guard->pendingFollowMoveHwnd = hwnd;
				guard->pendingFollowMoveDesktopId = resolvedId;
				guard->pendingFollowMoveDesktop = current;
				guard->clearStuckFollowState();
				pendingRegistered = true;
			};
			const auto stillValidTarget = [&]() {
				return this->mFollowPassGeneration == passGeneration && guard != nullptr
				    && this->mPanels.contains(guard.data()) && guard->hwnd() == hwnd
				    && !guard->isEmbedded() && !guard->pinnedHere(hwnd)
				    && sameFollowTarget(
				        currentId, current, currentDesktopId(desktops), desktops->currentIndex()
				    );
			};
			if (desktops->moveWindow(
			        hwnd,
			        current,
			        &pendingSeq,
			        &failureReason,
			        registerPending,
			        stillValidTarget,
			        &targetId,
			        isNullGuid(currentId) ? std::nullopt : std::optional<GUID>(currentId)
			    ))
			{
				if (this->mFollowPassGeneration != passGeneration) return;
				if (guard == nullptr || !this->mPanels.contains(panel) || panel->hwnd() != hwnd
				    || panel->isEmbedded() || panel->pinnedHere(hwnd))
				{
					continue;
				}
				panel->followWaitingBusy = false;
				const auto resolvedId = !isNullGuid(targetId) ? targetId : currentId;
				if (pendingSeq != 0) {
					// Async acceptance is not confirmation: preserve the retry
					// budget until moveWindowCompleted or a fresh snapshot. If
					// completion already arrived during a nested event loop,
					// registerPending registered and the handler already cleared it.
					if (!pendingRegistered) registerPending(pendingSeq);
					if (panel->pendingFollowMoveSeq == pendingSeq) anyPending = true;
				} else {
					panel->clearPendingFollowMove();
					panel->stuckHwnd = hwnd;
					panel->stuckDesktopId = resolvedId;
					panel->stuckDesktop = current;
					panel->stuckConfirmSeq = desktops->submittedSequence();
					panel->followFailureCount = 0;
				}
			} else {
				if (this->mFollowPassGeneration != passGeneration) return;
				if (guard == nullptr || !this->mPanels.contains(panel) || panel->hwnd() != hwnd
				    || panel->isEmbedded() || panel->pinnedHere(hwnd))
				{
					continue;
				}
				if (failureReason.isEmpty()) continue;
				// Preserve any accepted move sequence so its completion can still
				// be matched or discarded against its original target desktop.
				if (panel->pendingFollowMoveHwnd != hwnd) panel->clearPendingFollowMove();
				panel->clearStuckFollowState();
				if (failureReason == QStringLiteral("provider-busy")) {
					panel->followWaitingBusy = true;
					needsBusyRetry = true;
				} else {
					panel->followWaitingBusy = false;
					++panel->followFailureCount;
					if (panel->followFailureCount < FOLLOW_RETRY_MAX) needsFailureRetry = true;
				}
			}
		}

		if (this->mFollowPassGeneration != passGeneration) return;
		needsFailureRetry = needsFailureRetry || this->mFollowNeedsFailureRetry;
		this->mFollowNeedsFailureRetry = needsFailureRetry;
		if (this->mFollowNeedsImmediateRetry) {
			this->mFollowNeedsImmediateRetry = false;
			this->mFollowRetryTimer.start(0);
			return;
		}
		if (needsBusyRetry) {
			const auto now = static_cast<qint64>(GetTickCount64());
			if (!this->mFollowFirstBusyMs) this->mFollowFirstBusyMs = now;
			if (!this->mFollowBusySinceMs) this->mFollowBusySinceMs = now;
			const auto withinBudget = now - *this->mFollowBusySinceMs < FOLLOW_BUSY_WAIT_BUDGET_MS
			                       && now - *this->mFollowFirstBusyMs < FOLLOW_MAX_TOTAL_BUSY_WAIT_MS;
			if (withinBudget) {
				if (!this->mFollowRetryTimer.isActive()) this->mFollowRetryTimer.start(FOLLOW_RETRY_MS);
			} else {
				this->mFollowBusySinceMs.reset();
				this->mFollowFirstBusyMs.reset();
				// Stop timer polling at the busy deadline, but keep followWaitingBusy
				// armed so a later unrelated moveWindowCompleted still wakes waiting panels.
				if (needsFailureRetry) {
					if (!this->mFollowRetryTimer.isActive()) this->mFollowRetryTimer.start(FOLLOW_RETRY_MS);
				} else {
					this->mFollowRetryTimer.stop();
				}
			}
		} else if (needsFailureRetry) {
			this->mFollowBusySinceMs.reset();
			this->mFollowFirstBusyMs.reset();
			if (!this->mFollowRetryTimer.isActive()) this->mFollowRetryTimer.start(FOLLOW_RETRY_MS);
		} else if (!anyPending) {
			this->mFollowBusySinceMs.reset();
			this->mFollowFirstBusyMs.reset();
			this->mFollowRetryTimer.stop();
		} else {
			this->mFollowRetryTimer.stop();
		}
	}

	void addPanel(WinPanelWindow* panel) {
		if (!this->mPanels.contains(panel)) this->mPanels.push_back(panel);
	}

	// Windows has already applied the topology when it broadcasts
	// WM_DISPLAYCHANGE. Re-place every surface from its monitor's native
	// rectangle now, before Qt builds windows for an added screen inside
	// QGuiApplication::screenAdded. Embedded surfaces never receive the
	// broadcast themselves, so a top-level panel drives all of them.
	void handleDisplayChange() {
		// A removed screen's surface leaves the list when hiding it runs the
		// usual visibility path, so iterate over a snapshot.
		auto panels = this->mPanels;
		for (auto* panel: panels) panel->onDisplayChange();
	}

	void removePanel(WinPanelWindow* panel) {
		this->mPanels.removeOne(panel);
		this->mTopmostRepairs.remove(panel);
		if (this->mPanels.isEmpty()) {
			this->mFollowRetryTimer.stop();
			this->mFollowBusySinceMs.reset();
			this->mFollowFirstBusyMs.reset();
		}

		// Forget monitors with no panel left: a replugged display can reuse the
		// handle and must seed afresh instead of inheriting a stale lowering.
		for (auto it = this->mFullscreenApps.begin(); it != this->mFullscreenApps.end();) {
			auto used = std::ranges::any_of(this->mPanels, [&it](WinPanelWindow* other) {
				return other->hwnd() != nullptr
				    && MonitorFromWindow(other->hwnd(), MONITOR_DEFAULTTONEAREST) == it.key();
			});
			if (used) ++it;
			else {
				FullscreenOccluders::instance()->set(screenForMonitor(it.key()), false);
				this->mFullscreenWindows.remove(it.key());
				it = this->mFullscreenApps.erase(it);
			}
		}
	}

	void scheduleStackRepair() {
		if (this->mRepairPending) return;
		this->mRepairPending = true;
		// Run after Qt/Explorer finish the current positioning or focus change.
		// Coalesce tracker events and our own WINDOWPOS messages into one check.
		QTimer::singleShot(0, WindowTracker::instance(), [this]() {
			this->mRepairPending = false;
			for (auto* monitor: this->mFullscreenApps.keys()) {
				this->reconcileFullscreenApp(monitor, this->mFullscreenApps[monitor].generation());
			}
			this->restoreTopmostPanels();
		});
	}

	void updateLockSurfaceState() {
		const auto active = std::ranges::any_of(this->mPanels, [](WinPanelWindow* panel) {
			auto* hwnd = panel->hwnd();
			return panel->lockSurface() && hwnd != nullptr && IsWindowVisible(hwnd);
		});
		if (!active) {
			this->mLockSurfaceTimer.stop();
			return;
		}
		if (!this->mLockSurfaceTimer.isActive()) this->mLockSurfaceTimer.start();
		this->maintainLockSurfaces();
	}

	void maintainLockSurfaces() {
		auto* foreground = GetForegroundWindow();
		WinPanelWindow* focusPanel = nullptr;
		auto foregroundIsLock = false;
		auto anyVisible = false;

		for (auto* panel: this->mPanels) {
			if (!panel->lockSurface()) continue;
			auto* hwnd = panel->hwnd();
			if (hwnd == nullptr || !IsWindowVisible(hwnd)) continue;
			anyVisible = true;
			if (panel->topmostExpected) this->restack(hwnd, HWND_TOPMOST, false);
			if (hwnd == foreground) foregroundIsLock = true;
			if (focusPanel == nullptr && panel->bKeyboardFocus != PanelKeyboardFocus::None) {
				focusPanel = panel;
			}
		}

		if (!anyVisible) {
			this->mLockSurfaceTimer.stop();
			return;
		}
		if (foregroundIsLock || focusPanel == nullptr || !defaultInputDesktop()) return;

		// Focus stealing is normally report-only behavior. The user explicitly
		// opted into a lock surface that remains interactive until unlocked, so
		// that surface alone uses the existing foreground limitation. Secure
		// desktops are filtered above and are never fought.
		focusPanel->focusSource = ActivationSource::Lock;
		focusPanel->grabKeyboardFocus();
	}

	void restoreTopmostPanels() {
		// A topmost application can cover a panel without clearing its TOPMOST
		// bit. Check actual overlapping application order as well as the style.
		const auto now = GetTickCount64();
		for (auto* panel: this->mPanels) {
			auto* hwnd = panel->hwnd();
			const auto lockSurface = panel->lockSurface() && panel->bLayer == PanelLayer::Overlay;
			if (hwnd == nullptr || (panel->bLayer != PanelLayer::Top && !lockSurface) || panel->isEmbedded()
			    || !IsWindowVisible(hwnd))
			{
				continue;
			}
			if (!panel->topmostExpected) {
				this->mTopmostRepairs.remove(panel);
				continue;
			}
			if (lockSurface) {
				QList<HWND> ownAbove;
				auto topmost = (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
				if (panel_topmost::needsRestore(true, topmost, !onTopOfOthers(hwnd, ownAbove))) {
					this->restack(hwnd, HWND_TOPMOST, false);
				}
				continue;
			}
			auto& repair = this->mTopmostRepairs[panel];
			if (repair.hwnd != hwnd) repair = {.hwnd = hwnd};
			if (now < repair.nextAttempt) continue;
			QList<HWND> ownAbove;
			auto topmost = (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
			if (panel_topmost::needsRestore(true, topmost, !onTopOfOthers(hwnd, ownAbove))) {
				if (repair.stableSince && now - repair.stableSince >= 1000) repair.attempts = 0;
				repair.stableSince = 0;
				// Set this before SetWindowPos, which can reenter the native
				// event handler. No timer keeps fighting an idle competitor.
				repair.attempts = std::min(repair.attempts + 1, 8);
				repair.nextAttempt = now + (repair.attempts <= 2
					? 0 : (500ULL << (repair.attempts - 3)));
				this->restack(hwnd, HWND_TOPMOST, true);
			} else if (!repair.stableSince) {
				repair.stableSince = now;
			}
		}
	}

	void restack(HWND hwnd, HWND insertAfter, bool raiseOverlays) {
		constexpr UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;

		QList<HWND> ownAbove;
		auto inPlace = false;
		if (insertAfter == HWND_TOPMOST) inPlace = onTopOfOthers(hwnd, ownAbove);
		else if (insertAfter == HWND_BOTTOM) inPlace = onlyBelow(hwnd, &isOwnProcessWindow);

		QList<HWND> overlays;
		if (raiseOverlays && insertAfter == HWND_TOPMOST) {
			for (auto* panel: this->mPanels | std::views::reverse) {
				if (panel->bLayer != PanelLayer::Overlay) continue;
				auto* overlay = panel->hwnd();
				if (overlay == nullptr || overlay == hwnd || !IsWindowVisible(overlay)) continue;
				if (inPlace && ownAbove.contains(overlay)) continue;
				if (overlaps(hwnd, overlay)) overlays.append(overlay);
			}
		}

		if (overlays.isEmpty()) {
			if (!inPlace) SetWindowPos(hwnd, insertAfter, 0, 0, 0, 0, flags);
			return;
		}

		auto* batch = BeginDeferWindowPos(static_cast<int>(overlays.length()) + 1);
		auto* previous = HWND_TOPMOST;

		for (auto* overlay: overlays) {
			if (batch != nullptr) batch = DeferWindowPos(batch, overlay, previous, 0, 0, 0, 0, flags);
			previous = overlay;
		}

		if (batch != nullptr && !inPlace) {
			batch = DeferWindowPos(batch, hwnd, previous, 0, 0, 0, 0, flags);
		}

		if (batch != nullptr && EndDeferWindowPos(batch)) return;

		if (!inPlace) SetWindowPos(hwnd, insertAfter, 0, 0, 0, 0, flags);
		for (auto* overlay: overlays) SetWindowPos(overlay, HWND_TOPMOST, 0, 0, 0, 0, flags);
	}

	void lowerBackgrounds() {
		auto isBackground = [this](HWND hwnd) {
			return std::ranges::any_of(this->mPanels, [hwnd](WinPanelWindow* panel) {
				return panel->bLayer == PanelLayer::Background && panel->hwnd() == hwnd;
			});
		};

		for (auto* panel: this->mPanels) {
			if (panel->bLayer != PanelLayer::Background || panel->isEmbedded()) continue;
			auto* hwnd = panel->hwnd();
			if (hwnd == nullptr || onlyBelow(hwnd, isBackground)) continue;
			SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		}
	}

	[[nodiscard]] bool fullscreenAppActive(HMONITOR monitor) const {
		return this->mFullscreenApps.value(monitor).lowered();
	}

	void updateFullscreenPanels(HMONITOR monitor, bool wasLowered) {
		auto active = this->fullscreenAppActive(monitor);
		// The AppBar verdict is the one source of truth for "a fullscreen
		// application covers this screen"; QML reads it from the monitor.
		FullscreenOccluders::instance()->set(screenForMonitor(monitor), active);
		if (active == wasLowered) return;
		QS_TRANSITION_TRACE(
		    "panel_fullscreen",
		    {{"monitor", transition_trace::handle(reinterpret_cast<quintptr>(monitor))},
		     {"active", active}}
		);

		for (auto* panel: this->mPanels) {
			if (panel->bLayer == PanelLayer::Top && panel->hwnd() != nullptr
			    && MonitorFromWindow(panel->hwnd(), MONITOR_DEFAULTTONEAREST) == monitor)
			{
				panel->updateLayer();
			}
		}
	}

	enum class FullscreenAppAction { None, Lowered, Deferred };

	// ABN_FULLSCREENAPP has no HWND and is broadcast to AppBars on other
	// monitors too. Only lower for a confirmed fullscreen app on this monitor.
	FullscreenAppAction handleFullscreenApp(HMONITOR monitor, bool active) {
		auto& state = this->mFullscreenApps[monitor];
		auto wasLowered = state.lowered();
		if (!active) {
			state.close();
			this->mFullscreenWindows.remove(monitor);
			this->updateFullscreenPanels(monitor, wasLowered);
			return FullscreenAppAction::None;
		}

		auto* foreground = GetForegroundWindow();
		auto confirmed = foreground != nullptr
		              && MonitorFromWindow(foreground, MONITOR_DEFAULTTONEAREST) == monitor
		              && WinAppBar::windowCoversMonitor(foreground);
		auto opened = state.open(!confirmed);
		this->scheduleFullscreenReconcile(monitor, opened.generation);
		if (opened.lower) {
			this->mFullscreenWindows[monitor] = foreground;
			this->updateFullscreenPanels(monitor, wasLowered);
			return FullscreenAppAction::Lowered;
		}

		return FullscreenAppAction::Deferred;
	}

	// The AppBar callback only reports transitions that happen after
	// registration. A shell that starts (or restarts) while an application is
	// already fullscreen would otherwise raise its reserved bars above it.
	// Seed once per monitor: a callback that already reported a transition
	// there stays authoritative. Do not lower a neighbouring monitor.
	void seedFullscreenAppState(HMONITOR monitor) {
		auto& state = this->mFullscreenApps[monitor];
		auto wasLowered = state.lowered();
		auto* foreground = GetForegroundWindow();
		state.seed(
		    foreground != nullptr && MonitorFromWindow(foreground, MONITOR_DEFAULTTONEAREST) == monitor
		    && WinAppBar::windowCoversMonitor(foreground)
		);
		if (state.lowered() && !this->mFullscreenWindows.contains(monitor)) {
			this->mFullscreenWindows[monitor] = foreground;
		}
		this->updateFullscreenPanels(monitor, wasLowered);
	}

private:
	void scheduleFullscreenReconcile(HMONITOR monitor, quint64 generation) {
		// Every episode schedules its own bounded retries. Older timers stay
		// armed but are stale after a close or a new open bumps the generation.
		QTimer::singleShot(150, [this, monitor, generation]() {
			this->reconcileFullscreenApp(monitor, generation);
		});
		QTimer::singleShot(500, [this, monitor, generation]() {
			this->reconcileFullscreenApp(monitor, generation);
		});
	}

	void reconcileFullscreenApp(HMONITOR monitor, quint64 generation) {
		auto& state = this->mFullscreenApps[monitor];
		if (generation != state.generation() || (!state.pending() && !state.lowered())) return;

		auto* owner = this->mFullscreenWindows.value(monitor);
		auto* tracked = WindowTracker::instance()->windowFor(owner);
		// Use the tracker's exact-frame latch across a display-mode change,
		// when the application's frame and monitor size briefly disagree.
		auto ownerFullscreen = WinAppBar::windowCoversMonitor(owner)
		                    || (tracked != nullptr && tracked->fullscreen() && !tracked->minimized()
		                        && !tracked->cloaked());
		if (state.lowered() && owner != nullptr
		    && (!IsWindowVisible(owner) || !ownerFullscreen
		        || MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST) != monitor))
		{
			// A fullscreen app can close/minimize on an unfocused monitor.
			// Do not wait for focus to return there or an Explorer close.
			state.close();
			this->mFullscreenWindows.remove(monitor);
			this->updateFullscreenPanels(monitor, true);
			return;
		}

		auto* foreground = GetForegroundWindow();
		// Our drawer or a Windows switcher temporarily taking focus is not a
		// fullscreen exit. Neither is focusing an app on a neighbouring monitor.
		if (foreground == nullptr || isOwnProcessWindow(foreground)
		    || MonitorFromWindow(foreground, MONITOR_DEFAULTTONEAREST) != monitor)
			return;
		auto identity = system_surface::observe(foreground);
		if (identity.cloaked || system_surface::isShellSurface(identity)) return;
		auto honor = foreground == owner ? ownerFullscreen : WinAppBar::windowCoversMonitor(foreground);

		auto wasLowered = state.lowered();
		if (state.settle(generation, honor)) {
			if (state.lowered()) this->mFullscreenWindows[monitor] = foreground;
			else this->mFullscreenWindows.remove(monitor);
			QS_TRANSITION_TRACE(
			    "appbar_fullscreen_settled",
			    {{"active", state.lowered()},
			     {"window", transition_trace::handle(reinterpret_cast<quintptr>(foreground))},
			     {"monitor", transition_trace::handle(reinterpret_cast<quintptr>(monitor))}}
			);
			this->updateFullscreenPanels(monitor, wasLowered);
		}
	}

	QList<WinPanelWindow*> mPanels;
	RememberedForeground mExternalForeground;
	QHash<HMONITOR, fullscreen_app::State> mFullscreenApps;
	QHash<HMONITOR, HWND> mFullscreenWindows;
	struct TopmostRepair {
		HWND hwnd = nullptr;
		ULONGLONG nextAttempt = 0;
		ULONGLONG stableSince = 0;
		int attempts = 0;
	};
	QHash<WinPanelWindow*, TopmostRepair> mTopmostRepairs;
	QTimer mFollowRetryTimer;
	QTimer mLockSurfaceTimer;
	std::optional<qint64> mFollowBusySinceMs;
	std::optional<qint64> mFollowFirstBusyMs;
	quint64 mFollowPassGeneration = 0;
	bool mFollowNeedsFailureRetry = false;
	bool mFollowNeedsImmediateRetry = false;
	bool mRepairPending = false;
};

bool WinProxiedWindow::event(QEvent* event) {
	if (event->type() == QEvent::Show && this->mPanel != nullptr) {
		this->mPanel->prepareInputMaskForShow();
	}

	if (event->type() == QEvent::Resize && this->mPanel != nullptr) {
		auto handled = this->ProxiedWindow::event(event);
		this->mPanel->boundInputMask();
		return handled;
	}

	if (event->type() == QEvent::PlatformSurface) {
		auto* surfaceEvent = static_cast<QPlatformSurfaceEvent*>(event); // NOLINT

		if (surfaceEvent->surfaceEventType() == QPlatformSurfaceEvent::SurfaceCreated) {
			emit this->surfaceCreated();
		}
	}

	return this->ProxiedWindow::event(event);
}

void WinProxiedWindow::setPanel(WinPanelWindow* panel) { this->mPanel = panel; }

bool WinProxiedWindow::nativeEvent(const QByteArray& eventType, void* message, qintptr* result) {
	if (eventType == "windows_generic_MSG" && !this->mPanel.isNull()) {
		if (this->mPanel->handleNativeMessage(static_cast<MSG*>(message), result)) return true;
	}

	return this->ProxiedWindow::nativeEvent(eventType, message, result);
}

WinPanelWindow::WinPanelWindow(QObject* parent)
    : ProxyWindowBase(parent)
    , screenGuard(
          this,
          [this] { this->hideForScreenLoss(); },
          [this](QScreen* target) {
	          auto* handle = this->hwnd();
	          auto* monitor = monitorForScreen(target);
	          return handle != nullptr && monitorRects(monitor).valid
	              && MonitorFromWindow(handle, MONITOR_DEFAULTTONULL) == monitor;
          },
          [this] { this->restoreAfterScreenLoss(); },
          ScreenIdentityRegistry::instance()
      )
    , blur(new PanelBlur(this)) {
	// A panel created from QML during a key dispatch is that dispatch's open
	// request, but Reloadable shows it only after the dispatch has ended.
	this->pendingOpen.capture();

	this->bcExclusiveZone.setBinding([this]() -> qint32 {
		switch (this->bExclusionMode.value()) {
		case ExclusionMode::Ignore: return 0;
		case ExclusionMode::Normal: return this->bExclusiveZone;
		case ExclusionMode::Auto:
			auto edge = this->bcExclusionEdge.value();
			auto margins = this->bMargins.value();

			if (edge == Qt::TopEdge || edge == Qt::BottomEdge) {
				return this->bImplicitHeight + margins.top + margins.bottom;
			} else if (edge == Qt::LeftEdge || edge == Qt::RightEdge) {
				return this->bImplicitWidth + margins.left + margins.right;
			} else {
				return 0;
			}
		}

		return 0;
	});

	this->bcExclusionEdge.setBinding([this] { return this->bAnchors.value().exclusionEdge(); });

	this->pinRetryTimer.setSingleShot(true);
	QObject::connect(&this->pinRetryTimer, &QTimer::timeout, this, [this] {
		this->attemptPin(this->pinState.generation);
	});

	this->explorerRecoveryTimer.setSingleShot(true);
	this->explorerRecoveryTimer.setInterval(4000);
	QObject::connect(&this->explorerRecoveryTimer, &QTimer::timeout, this, [this] {
		auto* taskbar = explorerTaskbarWindow();
		DWORD pid = 0;
		const auto thread = taskbar != nullptr ? GetWindowThreadProcessId(taskbar, &pid) : 0;
		if (this->recoverExplorer(taskbar, pid, thread))
			WinPanelStack::instance()->scheduleStackRepair();
		else
			this->scheduleUpdateDimensions();
	});
	QObject::connect(SupervisorBridge::instance(), &SupervisorBridge::explorerSettled, this,
	    [this](quint64 pid, qint64 hwnd, int, bool) {
		    const auto wasWaiting = this->explorerRecoveryTimer.isActive();
		    this->explorerRecoveryTimer.stop();
		    // The bridge emits each epoch once. The HWND check in recovery
		    // also deduplicates a safety pass that already handled this tray.
		    auto* taskbar = reinterpret_cast<HWND>(static_cast<qintptr>(hwnd));
		    DWORD owner = 0;
		    const auto thread = taskbar != nullptr ? GetWindowThreadProcessId(taskbar, &owner) : 0;
		    if (owner == pid && this->recoverExplorer(taskbar, owner, thread))
			    WinPanelStack::instance()->scheduleStackRepair();
		    else if (wasWaiting)
			    this->scheduleUpdateDimensions();
	    });

	auto* host = DesktopHost::instance();
	auto queued = Qt::QueuedConnection;
	QObject::connect(
	    host,
	    &DesktopHost::parentChanged,
	    this,
	    [this] {
		    this->embedRefusedBy = nullptr;
		    this->updateLayer();
		    // A replaced host is a new native parent. Re-embed above already
		    // ran through updateLayer; make sure the revealed surface renders
		    // and is not left as an empty child of the old host. A panel the
		    // application hid keeps its HWND (deleteOnInvisible is false), so
		    // only a visible QML window may be shown again here.
		    this->resetEmbeddedPresent();
	    },
	    queued
	);
	QObject::connect(host, &DesktopHost::parentMoved, this, &WinPanelWindow::reconcileEmbedding, queued);
	QObject::connect(
	    host,
	    &DesktopHost::backgroundOrderChanged,
	    this,
	    [this] {
		    // A foreign wallpaper window appeared in, left, or changed
		    // visibility in the host. Re-check the native parent first (the
		    // host may have been replaced on the handback edge), then place
		    // the group again. Both are idempotent.
		    this->reconcileEmbedding();
	    },
	    queued
	);
	QObject::connect(
	    host,
	    &DesktopHost::underlayActiveChanged,
	    this,
	    [this] {
		    // the external wallpaper owned the desktop and is gone.
		    // The background window may have spent the whole session fully
		    // covered, so its last presented frame is not what the desktop
		    // must show now. Only the Background layer was the underlay; a
		    // visible embedded one is forced to present again even when the
		    // host itself did not change.
		    if (DesktopHost::instance()->underlayActive()) return;
		    if (this->bLayer.value() != PanelLayer::Background) return;
		    this->resetEmbeddedPresent();
	    },
	    queued
	);
	QObject::connect(
	    host,
	    &DesktopHost::aboveIconsChanged,
	    this,
	    &WinPanelWindow::updateLayer,
	    queued
	);
	QObject::connect(host, &DesktopHost::iconsRestacked, this, &WinPanelWindow::keepAboveIcons);
	QObject::connect(
	    ScreenIdentityRegistry::instance(),
	    &ScreenIdentityRegistry::screenChanged,
	    this,
	    [this](QScreen* screen) {
		    if (screen != this->mTrackedScreen) return;
		    this->appBar.invalidatePosition();
		    this->onScreenScaleChanged();
	    }
	);
}

WinPanelWindow::~WinPanelWindow() { this->releaseNativeState(); }

ProxiedWindow* WinPanelWindow::retrieveWindow(QObject* oldInstance) {
	auto* old = qobject_cast<WinPanelWindow*>(oldInstance);
	if (old == nullptr) return nullptr;

	auto* oldHwnd = old->hwnd();
	auto* preservedPinHwnd =
	    (oldHwnd != nullptr
	     && (old->mayBePinnedHwnd == oldHwnd || old->pinState.pinnedHere(oldHwnd)))
	      ? oldHwnd
	      : nullptr;
	const auto preservedPinExplorerPid =
	    preservedPinHwnd != nullptr ? old->mayBePinnedExplorerPid : 0;
	auto* preservedWatermarkHwnd =
	    (oldHwnd != nullptr && old->pinWatermarkHwnd == oldHwnd) ? oldHwnd : nullptr;
	const auto preservedWatermarkRequestId =
	    preservedWatermarkHwnd != nullptr ? old->pinWatermarkRequestId : 0;
	auto* preservedTaskbar = old->explorerTaskbar;
	const auto preservedTaskbarPid = old->explorerTaskbarPid;
	const auto preservedTaskbarThread = old->explorerTaskbarThread;
	const auto preservedRetiredExplorerPids = old->retiredExplorerPids;

	this->appBar.adopt(old->appBar);
	this->blur->adopt(old->blur);
	this->mEmbedParent = old->mEmbedParent;
	this->mEmbedInsertAfter = old->mEmbedInsertAfter;
	this->mEmbedAboveIcons = old->mEmbedAboveIcons;
	this->mEmbedRect = old->mEmbedRect;
	this->mInputMask = old->mInputMask;
	this->mHasInputMask = old->mHasInputMask;
	this->mRequestedMask = old->mRequestedMask;
	auto* adopted = old->disownWindow();
	this->inputRegion = std::exchange(old->inputRegion, {});
	this->mayBePinnedHwnd = preservedPinHwnd;
	this->mayBePinnedExplorerPid = preservedPinExplorerPid;
	this->pinWatermarkHwnd = preservedWatermarkHwnd;
	this->pinWatermarkRequestId = preservedWatermarkRequestId;
	this->explorerTaskbar = preservedTaskbar;
	this->explorerTaskbarPid = preservedTaskbarPid;
	this->explorerTaskbarThread = preservedTaskbarThread;
	this->retiredExplorerPids = preservedRetiredExplorerPids;
	return adopted;
}

ProxiedWindow* WinPanelWindow::createQQuickWindow() { return new WinProxiedWindow(this); }

void WinPanelWindow::connectWindow() {
	this->screenGuard.setWindow(this->window);
	this->ProxyWindowBase::connectWindow();

	if (auto* window = qobject_cast<WinProxiedWindow*>(this->window)) {
		window->setPanel(this);

		QObject::connect(
		    window,
		    &WinProxiedWindow::surfaceCreated,
		    this,
		    &WinPanelWindow::onSurfaceCreated
		);
	} else {
		qCWarning(logPanel) << "Backing window of" << this
		                    << "is not a WinProxiedWindow, native messages will be lost.";
	}

	// clang-format off
	QObject::connect(this->window, &QQuickWindow::visibleChanged, this, &WinPanelWindow::onWindowVisibleChanged);
	QObject::connect(this->window, &ProxiedWindow::exposed, this, &WinPanelWindow::onWindowExposed);
	QObject::connect(this->window, &QWindow::screenChanged, this, &WinPanelWindow::onWindowScreenChanged);
	QObject::connect(this->window, &QWindow::screenChanged, this, &WinPanelWindow::updateScreen);
	QObject::connect(this->window, &ProxiedWindow::devicePixelRatioChanged, this, &WinPanelWindow::onScreenScaleChanged);
	// clang-format on

	QObject::connect(
	    VirtualDesktops::instance(),
	    &VirtualDesktops::accessorReady,
	    this,
	    &WinPanelWindow::onDesktopAccessorReady,
	    Qt::UniqueConnection
	);
	QObject::connect(
	    VirtualDesktops::instance(),
	    &VirtualDesktops::ownWindowPinCompleted,
	    this,
	    &WinPanelWindow::onOwnWindowPinCompleted,
	    Qt::UniqueConnection
	);
	QObject::connect(
	    VirtualDesktops::instance(),
	    &VirtualDesktops::ownWindowPinDrained,
	    this,
	    &WinPanelWindow::onOwnWindowPinDrained,
	    Qt::UniqueConnection
	);

	this->updateScreen();

	if (auto* currentHwnd = this->hwnd(); currentHwnd == nullptr) {
		this->mEmbedParent = nullptr;
		this->mEmbedInsertAfter = nullptr;
		this->mEmbedAboveIcons = false;
		this->inputRegion = {};
		this->mayBePinnedHwnd = nullptr;
		this->mayBePinnedExplorerPid = 0;
		this->pinWatermarkHwnd = nullptr;
		this->pinWatermarkRequestId = 0;
	} else {
		if (this->mayBePinnedHwnd != nullptr && this->mayBePinnedHwnd != currentHwnd) {
			this->mayBePinnedHwnd = nullptr;
			this->mayBePinnedExplorerPid = 0;
		}
		if (this->pinWatermarkHwnd != nullptr && this->pinWatermarkHwnd != currentHwnd) {
			this->pinWatermarkHwnd = nullptr;
			this->pinWatermarkRequestId = 0;
		}
	}

	Qt::WindowFlags flags = Qt::Tool | Qt::FramelessWindowHint;
	if (this->bLayer.value() >= PanelLayer::Top) flags |= Qt::WindowStaysOnTopHint;
	if (this->bKeyboardFocus.value() == PanelKeyboardFocus::None) {
		flags |= Qt::WindowDoesNotAcceptFocus;
	}

	this->window->setFlags(flags);
	if (this->hwnd() != nullptr) this->applyNativeStyles();
	this->updateLayer();
	this->updateFocus();

	if (this->window->handle() != nullptr) {
		this->nativeInit();
	} else {
		this->updateDimensions();
	}
}

ProxiedWindow* WinPanelWindow::disownWindow(bool keepItemOwnership) {
	this->releaseNativeState();
	return this->ProxyWindowBase::disownWindow(keepItemOwnership);
}

void WinPanelWindow::releaseNativeState() {
	this->screenGuard.setWindow(nullptr);
	this->foregroundWinGuard.reset();
	this->cancelDeferredClose();

	if (this->mClosing && this->window != nullptr && this->window->isVisible()) {
		this->quietVisibilityChange = true;
		this->window->setVisible(false);
		this->quietVisibilityChange = false;
	}

	this->mClosing = false;
	this->resetAnimation();

	if (this->window != nullptr) {
		if (std::exchange(this->maskTracked, false))
			InputMaskTracker::instance()->remove(this->window);

		if (auto* window = qobject_cast<WinProxiedWindow*>(this->window)) {
			window->setPanel(nullptr);
		}
	}

	this->appBar.remove();
	this->blur->release();
	if (this->embedUnpinRequestId != 0) {
		VirtualDesktops::instance()->cancelOwnWindowPin(this->embedUnpinRequestId);
	}
	this->embedWaitingForPinHwnd = nullptr;
	this->embedUnpinRequestId = 0;
	this->embedUnpinExplorerPid = 0;
	this->embedUnpinFailedHwnd = nullptr;
	this->embedUnpinDisconnectRetries = 0;
	this->mayBePinnedHwnd = nullptr;
	this->mayBePinnedExplorerPid = 0;
	this->pinWatermarkHwnd = nullptr;
	this->pinWatermarkRequestId = 0;
	this->inFlightPinExplorerPid = 0;
	this->resetPinState(true);
	this->clearStuckFollowState();
	this->clearPendingFollowMove();
	this->followAttemptHwnd = nullptr;
	this->followFailureCount = 0;
	this->followWaitingBusy = false;
	WinPanelStack::instance()->removePanel(this);

	this->mEmbedParent = nullptr;
	this->mEmbedInsertAfter = nullptr;
	this->mEmbedAboveIcons = false;
	this->mButtonHeld = false;
	this->destroyedHwnd = nullptr;
	this->maskRouted = false;
	this->focusOnExpose = false;
}

void WinPanelWindow::trySetWidth(qint32 implicitWidth) {
	if (!this->bAnchors.value().horizontalConstraint()) {
		const auto direct = this->hwnd() == nullptr || this->mTrackedScreen == nullptr;
		if (direct) this->ProxyWindowBase::trySetWidth(implicitWidth);

		if (direct) this->updateDimensions();
		else this->scheduleUpdateDimensions();
	}
}

void WinPanelWindow::trySetHeight(qint32 implicitHeight) {
	if (!this->bAnchors.value().verticalConstraint()) {
		const auto direct = this->hwnd() == nullptr || this->mTrackedScreen == nullptr;
		if (direct) this->ProxyWindowBase::trySetHeight(implicitHeight);

		if (direct) this->updateDimensions();
		else this->scheduleUpdateDimensions();
	}
}

void WinPanelWindow::onReload(QObject* oldInstance) {
	auto instant = std::exchange(this->mInstantVisibility, oldInstance != nullptr);
	this->ProxyWindowBase::onReload(oldInstance);
	this->mInstantVisibility = instant;

	// The first show happens inside the reload. Whatever it did not consume
	// belongs to an open that never showed and must not reach a later one.
	this->pendingOpen.clear();
}

void WinPanelWindow::setScreen(QuickshellScreenInfo* screen) {
	this->screenGuard.setTarget(screen != nullptr ? screen->screen : nullptr);
	auto instant = std::exchange(this->mInstantVisibility, true);
	this->ProxyWindowBase::setScreen(screen);
	this->mInstantVisibility = instant;
	this->updateScreen();
}

bool WinPanelWindow::aboveWindows() const { return this->bLayer.value() > PanelLayer::Bottom; }

bool WinPanelWindow::isVisibleDirect() const {
	return !this->mClosing && this->ProxyWindowBase::isVisibleDirect();
}

void WinPanelWindow::setVisibleDirect(bool visible) {
	if (visible) this->cancelDeferredClose();
	if (visible && this->screenGuard.isBlocked()) return;
	if (!visible) {
		if (this->mClosing) return;

		std::optional<PanelAnimationChoice> choice;
		if (this->isVisibleDirect() && this->hwnd() != nullptr && this->window->isExposed()) {
			choice = this->animationChoice();
		}

		if (choice.has_value()) {
			this->beginClose(*choice);
			return;
		}

		this->cancelDeferredClose();
		this->resetAnimation();
		this->releaseForeground();
		this->ProxyWindowBase::setVisibleDirect(false);
		return;
	}

	if (this->mClosing) {
		this->reopen();
		return;
	}

	auto wasShown = this->isVisibleDirect();

	if (this->mScreen == nullptr && !wasShown) {
		if (this->window == nullptr) this->createWindow();
		this->followFocusedScreen();
	}

	std::optional<PanelAnimationChoice> choice;
	if (!wasShown) choice = this->animationChoice();

	if (choice.has_value()) {
		if (this->window == nullptr) this->createWindow();
		this->prepareShowAnimation(*choice);
	}

	this->ProxyWindowBase::setVisibleDirect(true);

	if (choice.has_value()) {
		if (this->isVisibleDirect()) this->runAnimation(true);
		else this->resetAnimation();
	}
}

void WinPanelWindow::hideForScreenLoss() {
	if (this->window == nullptr || !this->window->isVisible()) return;
	// Keep the requested visibility: Qt's fallback must not turn a temporary
	// screen loss into a QML close, or animate the old surface on another screen.
	this->cancelDeferredClose();
	auto requested = std::exchange(this->mVisible, false);
	this->quietVisibilityChange = true;
	this->window->setVisible(false);
	this->quietVisibilityChange = false;
	this->mVisible = requested;
	this->bBackerVisibility = false;
	this->mClosing = false;
	this->resetAnimation();
}

void WinPanelWindow::restoreAfterScreenLoss() {
	if (!this->mVisible || this->window == nullptr) return;

	// Recover the existing surface without treating it as a new user open.
	// Qt's Windows QPA honors this property when showing a native window.
	constexpr auto noActivate = "_q_showWithoutActivating";
	QPointer<WinPanelWindow> panel(this);
	QPointer<ProxiedWindow> backer(this->window);
	auto previous = backer->property(noActivate);
	backer->setProperty(noActivate, true);
	this->restoringAfterScreenLoss = true;
	this->ProxyWindowBase::setVisibleDirect(true);
	if (panel != nullptr) panel->restoringAfterScreenLoss = false;
	if (backer != nullptr) backer->setProperty(noActivate, previous);
}

void WinPanelWindow::followFocusedScreen() {
	if (this->window == nullptr || this->mEmbedParent != nullptr) return;

	QScreen* screen = nullptr;
	POINT cursor {};
	if (GetCursorPos(&cursor)) {
		screen = screenForMonitor(MonitorFromPoint(cursor, MONITOR_DEFAULTTONULL));
	}
	if (screen == nullptr) screen = focusedScreen();
	if (screen == nullptr) screen = QGuiApplication::screenAt(QCursor::pos());
	if (screen == nullptr || this->window->screen() == screen) return;

	this->window->setScreen(screen);
	this->updateScreen();
}

void WinPanelWindow::setAboveWindows(bool aboveWindows) {
	this->setLayer(aboveWindows ? PanelLayer::Top : PanelLayer::Bottom);
}

bool WinPanelWindow::focusable() const {
	return this->bKeyboardFocus.value() != PanelKeyboardFocus::None;
}

void WinPanelWindow::setFocusable(bool focusable) {
	this->setKeyboardFocus(focusable ? PanelKeyboardFocus::OnDemand : PanelKeyboardFocus::None);
}

HWND WinPanelWindow::hwnd() const { return hwndOf(this->window); }

void WinPanelWindow::onSurfaceCreated() {
	this->inputRegion = {};
	this->nativeInit();
}

void WinPanelWindow::nativeInit() {
	if (this->hwnd() == nullptr) return;

	// Apply the mask on creation, before the native window is shown.
	this->routeInputMask();

	if (this->window->isVisible()) {
		WinPanelStack::instance()->addPanel(this);
		QPointer<WinPanelWindow> guard(this);
		this->stickToAllDesktops();
		if (guard == nullptr || this->hwnd() == nullptr) return;
	}

	applyPanelDwmAttributes(this->hwnd());
	this->applyNativeStyles();
	this->updateDimensions();
	this->updateLayer();
	this->updateFocus();
	// A new native window starts with no capture exclusion.
	this->applyCaptureExclusion();
	this->blur->attach();
}

void WinPanelWindow::applyCaptureExclusion() {
	auto* hwnd = this->hwnd();
	if (hwnd == nullptr) return;

	auto outcome = this->captureExclusion.apply(hwnd, this->bExcludeFromCapture.value());
	if (!outcome.firstFailure) return;

	// An older Windows build, or a window type the call rejects. The panel keeps
	// working and is captured normally.
	qCDebug(logPanel) << "Could not change the capture exclusion of" << this << "(error"
	                  << outcome.error << "), it stays visible to screen capture";
}

void WinPanelWindow::applyNativeStyles() {
	auto* hwnd = this->hwnd();
	if (hwnd == nullptr) return;

	auto exStyle = static_cast<std::uint32_t>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
	auto styled = panel_focus_style::applyExtendedStyle(exStyle, this->bKeyboardFocus.value());
	if (styled != exStyle) {
		SetWindowLongPtrW(hwnd, GWL_EXSTYLE, static_cast<LONG_PTR>(styled));
	}

	if (this->mEmbedParent != nullptr) {
		setChildStyle(hwnd, true);
		setExStyleBits(hwnd, WS_EX_NOPARENTNOTIFY, true);

		if (forceLayeredDesktopPanels()) {
			setExStyleBits(hwnd, WS_EX_LAYERED, true);
			SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
		}
	}
}

void WinPanelWindow::resetPinState(bool clearPinned) {
	const auto inFlightId = this->pinState.inFlightRequestId;
	this->pinRetryTimer.stop();
	this->pinState.reset(clearPinned);
	this->inFlightPinExplorerPid = 0;
	if (inFlightId != 0) VirtualDesktops::instance()->cancelOwnWindowPin(inFlightId);
}

void WinPanelWindow::schedulePinRetry(int delayMs) { this->pinRetryTimer.start(delayMs); }

void WinPanelWindow::finishPinAttempt(HWND hwnd, quint64 expectedGeneration, bool pinned) {
	if (!this->pinState.applyResult(hwnd, expectedGeneration, pinned)) return;
	if (pinned) {
		this->mayBePinnedHwnd = hwnd;
		this->mayBePinnedExplorerPid = this->explorerTaskbarPid;
		this->embedUnpinFailedHwnd = nullptr;
		this->embedUnpinDisconnectRetries = 0;
		return;
	}
	qCDebug(logPanel) << "Could not pin" << this
	                  << "to all desktops; it will follow the current one";
	WinPanelStack::instance()->followCurrentDesktop();
}

void WinPanelWindow::stickToAllDesktops() {
	auto* hwnd = this->hwnd();
	if (hwnd == nullptr || this->mEmbedParent != nullptr) {
		if (this->embedUnpinRequestId != 0) {
			VirtualDesktops::instance()->cancelOwnWindowPin(this->embedUnpinRequestId);
		}
		this->embedWaitingForPinHwnd = nullptr;
		this->embedUnpinRequestId = 0;
		this->embedUnpinExplorerPid = 0;
		this->embedUnpinFailedHwnd = nullptr;
		this->embedUnpinDisconnectRetries = 0;
		this->mayBePinnedHwnd = nullptr;
		this->mayBePinnedExplorerPid = 0;
		if (hwnd == nullptr) {
			this->pinWatermarkHwnd = nullptr;
			this->pinWatermarkRequestId = 0;
		}
		this->resetPinState(true);
		this->clearStuckFollowState();
		this->clearPendingFollowMove();
		this->followAttemptHwnd = nullptr;
		this->followFailureCount = 0;
		this->followWaitingBusy = false;
		return;
	}
	if (this->mayBePinnedHwnd != nullptr && this->mayBePinnedHwnd != hwnd) {
		this->mayBePinnedHwnd = nullptr;
		this->mayBePinnedExplorerPid = 0;
		this->embedUnpinFailedHwnd = nullptr;
		this->embedUnpinDisconnectRetries = 0;
	}
	if (this->pinWatermarkHwnd != nullptr && this->pinWatermarkHwnd != hwnd) {
		this->pinWatermarkHwnd = nullptr;
		this->pinWatermarkRequestId = 0;
	}
	if (this->embedWaitingForPinHwnd != nullptr) {
		if (this->embedWaitingForPinHwnd == hwnd) {
			if (!this->hasEmbeddingTarget() && this->embedUnpinRequestId != 0) {
				VirtualDesktops::instance()->cancelOwnWindowPin(this->embedUnpinRequestId);
				this->embedUnpinRequestId = 0;
				this->embedUnpinExplorerPid = 0;
			}
			return;
		}
		if (this->embedUnpinRequestId != 0) {
			VirtualDesktops::instance()->cancelOwnWindowPin(this->embedUnpinRequestId);
		}
		this->embedWaitingForPinHwnd = nullptr;
		this->embedUnpinRequestId = 0;
		this->embedUnpinExplorerPid = 0;
	}
	if (this->pinnedHere(hwnd)) {
		this->followWaitingBusy = false;
		return;
	}

	auto* desktops = VirtualDesktops::instance();
	quint64 cancelledPinId = 0;
	const auto shouldSchedulePin = this->pinState.prepare(hwnd, &cancelledPinId);
	if (cancelledPinId != 0) {
		this->inFlightPinExplorerPid = 0;
		desktops->cancelOwnWindowPin(cancelledPinId);
	}

	if (this->followAttemptHwnd != hwnd) {
		this->followAttemptHwnd = hwnd;
		this->followFailureCount = 0;
		this->followWaitingBusy = false;
	}

	const auto current = desktops->currentIndex();
	const auto currentId = currentDesktopId(desktops);
	const auto readSeq = desktops->windowReadSequence();

	const auto confirmedPendingRead =
	    this->stuckHwnd == hwnd
	    && sameFollowTarget(this->stuckDesktopId, this->stuckDesktop, currentId, current)
	    && this->stuckConfirmSeq != 0 && readSeq < this->stuckConfirmSeq;

	if (desktops->isWindowOnCurrent(hwnd)) {
		this->clearPendingFollowMove();
		this->stuckHwnd = hwnd;
		this->stuckDesktopId = currentId;
		this->stuckDesktop = current;
		this->stuckConfirmSeq = 0;
		this->followFailureCount = 0;
		this->followWaitingBusy = false;
	} else if (!confirmedPendingRead) {
		if ((this->pendingFollowMoveSeq == 0 || this->pendingFollowMoveHwnd != hwnd
		     || !sameFollowTarget(
		         this->pendingFollowMoveDesktopId,
		         this->pendingFollowMoveDesktop,
		         currentId,
		         current
		     ))
		    && this->followFailureCount < FOLLOW_RETRY_MAX)
		{
			// Queue the fallback follow move onto the next event-loop turn through
			// WinPanelStack so synchronous callers (nativeInit, onWindowVisibleChanged,
			// updateLayer, updateEmbedding) cannot be re-entered or destroyed mid-call
			// by a VirtualDesktops::moveWindow() signal.
			WinPanelStack::instance()->scheduleFollowPass();
		}
	}

	if (shouldSchedulePin && !this->pinRetryTimer.isActive()) {
		this->schedulePinRetry(0);
	}
}

void WinPanelWindow::attemptPin(quint64 expectedGeneration) {
	auto* hwnd = this->hwnd();
	if (hwnd == nullptr || this->window == nullptr || !this->window->isVisible()
	    || this->mEmbedParent != nullptr || this->embedWaitingForPinHwnd == hwnd)
	{
		return;
	}
	if (expectedGeneration == this->pinState.generation && this->pinState.attemptHwnd != hwnd) {
		this->stickToAllDesktops();
		return;
	}
	quint64 cancelledPinId = 0;
	const auto allowed = this->pinState.canAttempt(hwnd, expectedGeneration, &cancelledPinId);
	if (cancelledPinId != 0) {
		this->inFlightPinExplorerPid = 0;
		VirtualDesktops::instance()->cancelOwnWindowPin(cancelledPinId);
	}
	if (!allowed) return;

	auto* desktops = VirtualDesktops::instance();
	if (!desktops->accessorLoaded()) return;

	// Pinned panels stay visible through a switch. Without a pin, Explorer
	// cloaks them on SwitchDesktop and followCurrentDesktop() has to move
	// each one back afterwards, which shows the bare desktop meanwhile.
	quint64 requestId = 0;
	const auto pinResult = desktops->pinOwnWindow(hwnd, &requestId);
	const auto pinExplorerPid = desktops->ownWindowPinExplorerPid();
	if (pinResult == OwnWindowPin::Pinned) {
		this->mayBePinnedHwnd = hwnd;
		this->mayBePinnedExplorerPid =
		    pinExplorerPid != 0 ? static_cast<DWORD>(pinExplorerPid) : this->explorerTaskbarPid;
		if (requestId != 0) {
			if (this->pinWatermarkHwnd != hwnd || requestId >= this->pinWatermarkRequestId) {
				this->pinWatermarkHwnd = hwnd;
				this->pinWatermarkRequestId = requestId;
			}
		}
		this->embedUnpinFailedHwnd = nullptr;
		this->embedUnpinDisconnectRetries = 0;
	} else if (pinResult == OwnWindowPin::Pending && requestId != 0) {
		// Preserve 0 when submitted during a taskbar gap so delayed
		// recoverExplorer(B) does not misattribute a fresh worker targeting B
		// to the old Explorer A and cancel it.
		this->inFlightPinExplorerPid = static_cast<DWORD>(pinExplorerPid);
	}
	const auto nowMs = static_cast<qint64>(GetTickCount64());
	const auto action =
	    this->pinState.onSubmitResult(hwnd, expectedGeneration, pinResult, nowMs, requestId);
	if (this->pinState.inFlightRequestId == 0) this->inFlightPinExplorerPid = 0;
	switch (action) {
	case PanelPinState::SubmitAction::None: break;
	case PanelPinState::SubmitAction::RetryLater:
		// Another panel pin holds the pinning worker. Try again shortly
		// instead of giving up on pinning this window for good.
		this->schedulePinRetry(PanelPinState::BUSY_RETRY_MS);
		break;
	case PanelPinState::SubmitAction::FallbackLegacy: {
		const auto pinned =
		    desktops->isWindowPinned(hwnd).value_or(false) || desktops->pinWindow(hwnd, true);
		this->finishPinAttempt(hwnd, expectedGeneration, pinned);
		break;
	}
	case PanelPinState::SubmitAction::TriggerFollow:
		qCDebug(logPanel) << "Could not pin" << this
		                  << "to all desktops; it will follow the current one";
		WinPanelStack::instance()->followCurrentDesktop();
		break;
	}
}

void WinPanelWindow::onOwnWindowPinCompleted(
    quint64 requestId,
    quintptr hwndValue,
    OwnWindowPin result,
    bool mayBePinned,
    quint32 explorerPid
) {
	auto* completedHwnd = reinterpret_cast<HWND>(hwndValue);
	auto* currentHwnd = this->hwnd();
	const auto visible = this->window != nullptr && this->window->isVisible();
	const auto embedded = this->mEmbedParent != nullptr;
	auto* desktops = VirtualDesktops::instance();
	const auto liveExplorerPid = desktops->liveExplorerPid();
	const auto fromPreviousExplorer =
	    this->isStaleExplorerSession(explorerPid, liveExplorerPid);
	if (!fromPreviousExplorer && completedHwnd != nullptr && completedHwnd == currentHwnd && !embedded) {
		const auto isNewerOrEqualRequest =
		    this->pinWatermarkHwnd != currentHwnd || this->pinWatermarkRequestId == 0
		    || requestId == 0 || requestId >= this->pinWatermarkRequestId;
		auto advanceWatermark = [&] {
			if (requestId != 0) {
				this->pinWatermarkHwnd = currentHwnd;
				this->pinWatermarkRequestId = requestId;
			}
		};
		if (result == OwnWindowPin::Pinned) {
			// Preserve an unresolved pin even if hide or embed cancellation cleared
			// inFlightRequestId before the worker finished.
			if (isNewerOrEqualRequest) {
				this->mayBePinnedHwnd = currentHwnd;
				this->mayBePinnedExplorerPid =
				    explorerPid != 0 ? static_cast<DWORD>(explorerPid) : this->explorerTaskbarPid;
				advanceWatermark();
				this->pinState.pinned = true;
				this->pinState.pinnedHwnd = currentHwnd;
				this->pinState.failedHwnd = nullptr;
				this->pinState.disconnectRetries = 0;
			}
		} else if (mayBePinned) {
			// PinView disconnected or faulted with an unknown mutation outcome, or an
			// unpin failed: fence embedding until explicit unpin confirms removal, but
			// clear any prior confirmed pin so top-level pinning re-verifies/retries.
			if (isNewerOrEqualRequest) {
				this->mayBePinnedHwnd = currentHwnd;
				this->mayBePinnedExplorerPid =
				    explorerPid != 0 ? static_cast<DWORD>(explorerPid) : this->explorerTaskbarPid;
				advanceWatermark();
				if (this->pinState.pinnedHwnd == currentHwnd) {
					this->pinState.pinned = false;
					this->pinState.pinnedHwnd = nullptr;
					this->pinState.failedHwnd = nullptr;
					this->pinState.attemptHwnd = nullptr;
				}
			}
		} else if (result == OwnWindowPin::Unpinned) {
			const auto confirmedByLiveExplorer =
			    liveExplorerPid != 0 && explorerPid != 0
			    && static_cast<DWORD>(explorerPid) == static_cast<DWORD>(liveExplorerPid);
			const auto matchesPinnedSession =
			    confirmedByLiveExplorer || this->mayBePinnedExplorerPid == 0 || explorerPid == 0
			    || this->mayBePinnedExplorerPid == static_cast<DWORD>(explorerPid);
			if (matchesPinnedSession && isNewerOrEqualRequest) {
				advanceWatermark();
				if (this->mayBePinnedHwnd == currentHwnd) {
					this->mayBePinnedHwnd = nullptr;
					this->mayBePinnedExplorerPid = 0;
				}
				if (this->pinState.pinnedHwnd == currentHwnd) {
					this->pinState.pinned = false;
					this->pinState.pinnedHwnd = nullptr;
					this->pinState.failedHwnd = nullptr;
					this->pinState.attemptHwnd = nullptr;
				}
				this->embedUnpinFailedHwnd = nullptr;
				this->embedUnpinDisconnectRetries = 0;
			}
		}
	}
	if (this->embedWaitingForPinHwnd != nullptr) {
		if (this->embedWaitingForPinHwnd == completedHwnd) {
			if (desktops->isOwnWindowPinActive(completedHwnd)) {
				// Retirement notified early while the old pin worker is still running:
				// keep the embedding fence until onOwnWindowPinDrained confirms the COM
				// operation settled.
				return;
			}
			const auto wasOurUnpin =
			    this->embedUnpinRequestId != 0 && requestId == this->embedUnpinRequestId;
			if (wasOurUnpin) {
				this->embedUnpinRequestId = 0;
				this->embedUnpinExplorerPid = 0;
				this->embedWaitingForPinHwnd = nullptr;
				if (!this->hasEmbeddingTarget()) {
					if (visible && !embedded) this->stickToAllDesktops();
					return;
				}
				if (fromPreviousExplorer || result == OwnWindowPin::Unpinned) {
					this->updateEmbedding();
					this->scheduleUpdateDimensions();
				} else if (result == OwnWindowPin::Disconnected) {
					if (desktops->accessorLoaded()
					    && this->embedUnpinDisconnectRetries < PanelPinState::MAX_DISCONNECT_RETRIES)
					{
						++this->embedUnpinDisconnectRetries;
						this->embedWaitingForPinHwnd = completedHwnd;
						this->retryEmbedding();
					} else if (desktops->accessorLoaded()) {
						this->embedUnpinFailedHwnd = completedHwnd;
						qCWarning(logPanel) << "Deferring desktop embedding for" << this
						                    << "because unpinning disconnected repeatedly";
					}
				} else if (result != OwnWindowPin::Unavailable || desktops->accessorLoaded()) {
					this->embedUnpinFailedHwnd = completedHwnd;
					qCWarning(logPanel) << "Deferring desktop embedding for" << this
					                    << "because window could not be unpinned";
				}
				return;
			}
			this->embedWaitingForPinHwnd = nullptr;
			if (this->hasEmbeddingTarget()) {
				this->updateEmbedding();
				this->scheduleUpdateDimensions();
			} else if (visible && !embedded) {
				this->stickToAllDesktops();
			}
			return;
		}
		if (this->embedUnpinRequestId == 0
		    && !desktops->isOwnWindowPinActive(this->embedWaitingForPinHwnd))
		{
			// Another panel freed the pin worker slot while we waited to submit an unpin.
			this->embedWaitingForPinHwnd = nullptr;
			if (this->hasEmbeddingTarget()) {
				this->updateEmbedding();
				this->scheduleUpdateDimensions();
			} else if (visible && !embedded) {
				this->stickToAllDesktops();
			}
			return;
		}
	}
	if (fromPreviousExplorer) {
		const auto matchedInFlight = this->pinState.inFlightRequestId != 0
		                          && this->pinState.inFlightRequestId == requestId
		                          && this->pinState.inFlightHwnd == completedHwnd
		                          && this->pinState.inFlightGeneration == this->pinState.generation;
		if (this->pinState.inFlightRequestId == requestId) {
			this->pinState.inFlightHwnd = nullptr;
			this->pinState.inFlightGeneration = 0;
			this->pinState.inFlightRequestId = 0;
			this->inFlightPinExplorerPid = 0;
		}
		if (matchedInFlight && completedHwnd != nullptr && completedHwnd == currentHwnd && visible
		    && !embedded && !this->pinState.pinnedHere(currentHwnd))
		{
			if (desktops->accessorLoaded()) {
				if (this->pinState.disconnectRetries < PanelPinState::MAX_DISCONNECT_RETRIES) {
					++this->pinState.disconnectRetries;
					this->schedulePinRetry(PanelPinState::BUSY_RETRY_MS);
				} else {
					this->pinState.applyResult(currentHwnd, this->pinState.generation, false);
					qCDebug(logPanel) << "Could not pin" << this
					                  << "to all desktops after Explorer restart; it will follow the current one";
					WinPanelStack::instance()->followCurrentDesktop();
				}
			}
		} else if (completedHwnd != nullptr && completedHwnd == currentHwnd
		           && !desktops->isOwnWindowPinActive(currentHwnd) && this->pinRetryTimer.isActive()
		           && visible && !embedded && !this->pinState.pinnedHere(currentHwnd)
		           && !this->pinState.inFlightFor(currentHwnd))
		{
			this->pinState.busySinceMs.reset();
			this->schedulePinRetry(0);
		}
		return;
	}
	const auto gen = this->pinState.generation;

	const auto action = this->pinState.onAsyncCompletion(
	    requestId,
	    completedHwnd,
	    result,
	    currentHwnd,
	    visible,
	    embedded,
	    desktops->accessorLoaded(),
	    this->pinRetryTimer.isActive()
	);
	if (this->pinState.inFlightRequestId == 0) this->inFlightPinExplorerPid = 0;
	switch (action) {
	case PanelPinState::CompletionAction::None: break;
	case PanelPinState::CompletionAction::FallbackLegacy: {
		const auto pinned = desktops->isWindowPinned(completedHwnd).value_or(false)
		                 || desktops->pinWindow(completedHwnd, true);
		this->finishPinAttempt(completedHwnd, gen, pinned);
		break;
	}
	case PanelPinState::CompletionAction::TriggerFollow:
		qCDebug(logPanel) << "Could not pin" << this
		                  << "to all desktops; it will follow the current one";
		WinPanelStack::instance()->followCurrentDesktop();
		break;
	case PanelPinState::CompletionAction::RetryImmediate: this->schedulePinRetry(0); break;
	case PanelPinState::CompletionAction::RetryLater:
		this->schedulePinRetry(PanelPinState::BUSY_RETRY_MS);
		break;
	}
}

void WinPanelWindow::onOwnWindowPinDrained(
    quint64 requestId,
    quintptr hwndValue,
    bool stillPinned,
    bool mayBePinned,
    bool confirmedUnpinned,
    bool disconnected,
    quint32 explorerPid
) {
	auto* drainedHwnd = reinterpret_cast<HWND>(hwndValue);
	auto* currentHwnd = this->hwnd();
	auto* desktops = VirtualDesktops::instance();
	const auto liveExplorerPid = desktops->liveExplorerPid();
	const auto fromPreviousExplorer =
	    this->isStaleExplorerSession(explorerPid, liveExplorerPid);
	if (!fromPreviousExplorer && drainedHwnd != nullptr && drainedHwnd == currentHwnd
	    && this->mEmbedParent == nullptr)
	{
		const auto isNewerOrEqualRequest =
		    this->pinWatermarkHwnd != currentHwnd || this->pinWatermarkRequestId == 0
		    || requestId == 0 || requestId >= this->pinWatermarkRequestId;
		auto advanceWatermark = [&] {
			if (requestId != 0) {
				this->pinWatermarkHwnd = currentHwnd;
				this->pinWatermarkRequestId = requestId;
			}
		};
		if (stillPinned) {
			if (isNewerOrEqualRequest) {
				this->mayBePinnedHwnd = currentHwnd;
				this->mayBePinnedExplorerPid =
				    explorerPid != 0 ? static_cast<DWORD>(explorerPid) : this->explorerTaskbarPid;
				advanceWatermark();
				this->pinState.pinned = true;
				this->pinState.pinnedHwnd = currentHwnd;
				this->pinState.failedHwnd = nullptr;
				this->pinState.disconnectRetries = 0;
			}
		} else if (mayBePinned) {
			if (isNewerOrEqualRequest) {
				this->mayBePinnedHwnd = currentHwnd;
				this->mayBePinnedExplorerPid =
				    explorerPid != 0 ? static_cast<DWORD>(explorerPid) : this->explorerTaskbarPid;
				advanceWatermark();
				if (this->pinState.pinnedHwnd == currentHwnd) {
					this->pinState.pinned = false;
					this->pinState.pinnedHwnd = nullptr;
				}
			}
		} else if (confirmedUnpinned) {
			const auto confirmedByLiveExplorer =
			    liveExplorerPid != 0 && explorerPid != 0
			    && static_cast<DWORD>(explorerPid) == static_cast<DWORD>(liveExplorerPid);
			const auto matchesPinnedSession =
			    confirmedByLiveExplorer || this->mayBePinnedExplorerPid == 0 || explorerPid == 0
			    || this->mayBePinnedExplorerPid == static_cast<DWORD>(explorerPid);
			if (matchesPinnedSession && isNewerOrEqualRequest) {
				advanceWatermark();
				if (this->mayBePinnedHwnd == currentHwnd) {
					this->mayBePinnedHwnd = nullptr;
					this->mayBePinnedExplorerPid = 0;
				}
				if (this->pinState.pinnedHwnd == currentHwnd) {
					this->pinState.pinned = false;
					this->pinState.pinnedHwnd = nullptr;
				}
				this->embedUnpinFailedHwnd = nullptr;
				this->embedUnpinDisconnectRetries = 0;
			}
		}
	}
	if (this->embedWaitingForPinHwnd != nullptr && this->embedWaitingForPinHwnd == drainedHwnd) {
		if (desktops->isOwnWindowPinActive(drainedHwnd)) return;
		const auto wasOurUnpin =
		    this->embedUnpinRequestId != 0 && requestId == this->embedUnpinRequestId;
		this->embedWaitingForPinHwnd = nullptr;
		this->embedUnpinRequestId = 0;
		this->embedUnpinExplorerPid = 0;
		if (!fromPreviousExplorer && wasOurUnpin && !confirmedUnpinned) {
			if (!this->hasEmbeddingTarget()) {
				if (this->window != nullptr && this->window->isVisible()
				    && this->mEmbedParent == nullptr)
				{
					this->stickToAllDesktops();
				}
				return;
			}
			if (disconnected) {
				if (desktops->accessorLoaded()
				    && this->embedUnpinDisconnectRetries < PanelPinState::MAX_DISCONNECT_RETRIES)
				{
					++this->embedUnpinDisconnectRetries;
					this->embedWaitingForPinHwnd = drainedHwnd;
					this->retryEmbedding();
				} else if (desktops->accessorLoaded()) {
					this->embedUnpinFailedHwnd = drainedHwnd;
					qCWarning(logPanel) << "Skipping desktop embedding for" << this
					                    << "because drained unpin request disconnected repeatedly";
				}
			} else if (desktops->accessorLoaded()) {
				this->embedUnpinFailedHwnd = drainedHwnd;
				qCWarning(logPanel) << "Skipping desktop embedding for" << this
				                    << "because drained unpin request left window pinned";
			}
			return;
		}
		if (this->hasEmbeddingTarget()) {
			this->updateEmbedding();
			this->scheduleUpdateDimensions();
		} else if (this->window != nullptr && this->window->isVisible() && this->mEmbedParent == nullptr) {
			this->stickToAllDesktops();
		}
		return;
	}
	if (drainedHwnd != nullptr && drainedHwnd == currentHwnd
	    && !desktops->isOwnWindowPinActive(currentHwnd) && this->pinRetryTimer.isActive()
	    && this->window != nullptr && this->window->isVisible() && this->mEmbedParent == nullptr
	    && !this->pinState.pinnedHere(currentHwnd) && !this->pinState.inFlightFor(currentHwnd))
	{
		// A draining request for this HWND just settled: wake any busy retry now.
		this->pinState.busySinceMs.reset();
		this->schedulePinRetry(0);
	}
}

void WinPanelWindow::onDesktopAccessorReady() {
	// A recovered provider may offer pinning/unpinning again. Re-verify via
	// IsViewPinned before PinView, but keep mayBePinnedHwnd intact until Explorer
	// actually restarts or UnpinView confirms removal.
	this->embedUnpinFailedHwnd = nullptr;
	this->embedUnpinDisconnectRetries = 0;
	this->resetPinState(true);
	this->clearStuckFollowState();
	this->clearPendingFollowMove();
	this->followFailureCount = 0;
	this->followWaitingBusy = false;
	if (this->mEmbedParent == nullptr && this->hasEmbeddingTarget()) {
		this->updateEmbedding();
	} else if (this->window != nullptr && this->window->isVisible()) {
		this->stickToAllDesktops();
	}
}

bool WinPanelWindow::recoverExplorer(HWND taskbar, DWORD pid, DWORD thread) {
	if (!thread || (taskbar == this->explorerTaskbar && pid == this->explorerTaskbarPid
	               && thread == this->explorerTaskbarThread))
		return false;
	const auto previousPid = this->explorerTaskbarPid;
	const auto pinSessionChanged =
	    pid != 0
	    && ((this->mayBePinnedExplorerPid != 0 && this->mayBePinnedExplorerPid != pid)
	        || (this->inFlightPinExplorerPid != 0 && this->inFlightPinExplorerPid != pid)
	        || (this->embedUnpinExplorerPid != 0 && this->embedUnpinExplorerPid != pid));
	const auto explorerRestarted = (previousPid != 0 && pid != previousPid) || pinSessionChanged;
	this->explorerTaskbar = taskbar;
	this->explorerTaskbarPid = pid;
	this->explorerTaskbarThread = thread;
	auto* currentHwnd = this->hwnd();
	const auto preserveCurrentExplorerPin =
	    explorerRestarted && currentHwnd != nullptr && pid != 0
	    && this->mayBePinnedHwnd == currentHwnd && this->mayBePinnedExplorerPid == pid;
	const auto preserveCurrentExplorerConfirmedPin =
	    preserveCurrentExplorerPin && this->pinState.pinnedHere(currentHwnd);
	const auto preserveCurrentExplorerInFlight =
	    explorerRestarted && pid != 0 && this->pinState.inFlightRequestId != 0
	    && (this->inFlightPinExplorerPid == pid || this->inFlightPinExplorerPid == 0);
	const auto preserveCurrentExplorerUnpin =
	    explorerRestarted && pid != 0 && this->embedUnpinRequestId != 0
	    && (this->embedUnpinExplorerPid == pid || this->embedUnpinExplorerPid == 0);
	if (explorerRestarted) {
		auto* desktops = VirtualDesktops::instance();
		if (previousPid != 0 && previousPid != pid) this->retiredExplorerPids.insert(previousPid);
		if (this->mayBePinnedExplorerPid != 0 && this->mayBePinnedExplorerPid != pid) {
			this->retiredExplorerPids.insert(this->mayBePinnedExplorerPid);
		}
		if (this->inFlightPinExplorerPid != 0 && this->inFlightPinExplorerPid != pid) {
			this->retiredExplorerPids.insert(this->inFlightPinExplorerPid);
		}
		if (this->embedUnpinExplorerPid != 0 && this->embedUnpinExplorerPid != pid) {
			this->retiredExplorerPids.insert(this->embedUnpinExplorerPid);
		}
		if (pid != 0) this->retiredExplorerPids.remove(pid);
		if (!preserveCurrentExplorerPin) {
			this->mayBePinnedHwnd = nullptr;
			this->mayBePinnedExplorerPid = 0;
			this->embedUnpinFailedHwnd = nullptr;
			this->embedUnpinDisconnectRetries = 0;
		}
		if (this->embedUnpinRequestId != 0 && !preserveCurrentExplorerUnpin) {
			desktops->cancelOwnWindowPin(this->embedUnpinRequestId);
			this->embedUnpinRequestId = 0;
			this->embedUnpinExplorerPid = 0;
		}
		if (currentHwnd != nullptr && !preserveCurrentExplorerInFlight && !preserveCurrentExplorerUnpin) {
			desktops->cancelOwnWindowPinForHwnd(currentHwnd);
		}
	}
	if (preserveCurrentExplorerInFlight) {
		if (!preserveCurrentExplorerPin) {
			this->pinState.pinned = false;
			this->pinState.pinnedHwnd = nullptr;
			this->pinState.failedHwnd = nullptr;
			this->pinState.disconnectRetries = 0;
		}
	} else if (!preserveCurrentExplorerConfirmedPin && !preserveCurrentExplorerUnpin) {
		this->resetPinState(true);
	}
	this->clearStuckFollowState();
	this->clearPendingFollowMove();
	this->followFailureCount = 0;
	this->followWaitingBusy = false;
	this->appBar.invalidate();
	this->scheduleUpdateDimensions();
	this->blur->syncPlacement();
	if (preserveCurrentExplorerConfirmedPin || preserveCurrentExplorerInFlight
	    || preserveCurrentExplorerUnpin)
	{
		if (this->mEmbedParent == nullptr && this->hasEmbeddingTarget()) {
			QTimer::singleShot(0, this, &WinPanelWindow::updateEmbedding);
		}
	} else {
		QTimer::singleShot(0, this, &WinPanelWindow::onDesktopAccessorReady);
	}
	return true;
}

void WinPanelWindow::onWindowVisibleChanged() {
	if (this->window->isVisible()) {
		this->routeInputMask();
		if (this->explorerTaskbar == nullptr) {
			this->explorerTaskbar = explorerTaskbarWindow();
			if (this->explorerTaskbar != nullptr)
				this->explorerTaskbarThread = GetWindowThreadProcessId(
				    this->explorerTaskbar, &this->explorerTaskbarPid
				);
		}
		startup::watchWindow(this->window);
		auto* stack = WinPanelStack::instance();
		stack->addPanel(this);
		// The four reserved AppBars are registered as topmost. Seed the stack
		// from the desktop once so they come up below a fullscreen application
		// that was already running; the ABN_FULLSCREENAPP callback owns every
		// later transition, and the reservation itself never changes. Seed after
		// updateDimensions() so the window is already on its own monitor.
		this->updateFocusFlag();
		this->updateDimensions();
		stack->seedFullscreenAppState(MonitorFromWindow(this->hwnd(), MONITOR_DEFAULTTONEAREST));
		this->updateLayer();
		QPointer<WinPanelWindow> guard(this);
		this->stickToAllDesktops();
		if (guard == nullptr) return;
		this->focusWhenExposed();
	} else {
		this->focusOnExpose = false;
		this->resetPinState(false);
		this->clearPendingFollowMove();
		this->clearStuckFollowState();
		this->followFailureCount = 0;
		this->followWaitingBusy = false;
		this->appBar.remove();
		WinPanelStack::instance()->removePanel(this);
	}

	this->blur->syncPlacement();
	InputMaskTracker::instance()->refresh();
	WinPanelStack::instance()->updateLockSurfaceState();
}

void WinPanelWindow::updateScreen() {
	auto* newScreen =
	    this->mScreen ? this->mScreen : (this->window ? this->window->screen() : nullptr);

	if (newScreen == this->mTrackedScreen) return;

	if (this->mTrackedScreen != nullptr) {
		QObject::disconnect(this->mTrackedScreen, nullptr, this, nullptr);
	}

	this->mTrackedScreen = newScreen;
	this->mTrackedScreenDpr = newScreen != nullptr ? newScreen->devicePixelRatio() : 1;

	if (this->mTrackedScreen != nullptr) {
		// clang-format off
		QObject::connect(this->mTrackedScreen, &QScreen::geometryChanged, this, &WinPanelWindow::onScreenScaleChanged);
		QObject::connect(this->mTrackedScreen, &QScreen::availableGeometryChanged, this, &WinPanelWindow::scheduleUpdateDimensions);
		QObject::connect(this->mTrackedScreen, &QScreen::logicalDotsPerInchChanged, this, &WinPanelWindow::onScreenScaleChanged);
		QObject::connect(this->mTrackedScreen, &QScreen::physicalDotsPerInchChanged, this, &WinPanelWindow::onScreenScaleChanged);
		// clang-format on
	}

	this->updateDimensions();
}

void WinPanelWindow::onScreenScaleChanged() {
	auto screenDpr = this->mTrackedScreen != nullptr ? this->mTrackedScreen->devicePixelRatio() : 1;
	auto previousScreenDpr = std::exchange(this->mTrackedScreenDpr, screenDpr);
	if (this->mEmbedParent != nullptr && this->window != nullptr && this->mTrackedScreen != nullptr
	    && !this->scaleRecreatePending
	    && embeddedPanelNeedsScaleRecreate(
	        previousScreenDpr,
	        screenDpr,
	        this->window->devicePixelRatio()
	    ))
	{
		this->scaleRecreatePending = true;
		QTimer::singleShot(300, this, [this]() {
			this->scaleRecreatePending = false;
			if (this->window == nullptr || this->mEmbedParent == nullptr
			    || this->mTrackedScreen == nullptr
			    || qFuzzyCompare(
			        this->window->devicePixelRatio(),
			        this->mTrackedScreen->devicePixelRatio()
			    ))
				return;

			qCInfo(logPanel) << "Screen scale changed under" << this
			                 << "inside the desktop, recreating its window";
			auto visible = this->window->isVisible();
			this->deleteWindow();
			this->createWindow();
			if (visible) this->setVisible(true);
		});
	}

	this->scheduleUpdateDimensions();
}

void WinPanelWindow::scheduleUpdateDimensions() {
	if (this->dimensionsUpdatePending) return;
	this->dimensionsUpdatePending = true;
	const auto serial = ++this->dimensionsUpdateSerial;

	QTimer::singleShot(0, this, [this, serial]() {
		if (!this->dimensionsUpdatePending || serial != this->dimensionsUpdateSerial) return;

		this->dimensionsUpdatePending = false;
		this->updateDimensions();
	});
}

void WinPanelWindow::flushUpdateDimensions() {
	if (!this->dimensionsUpdatePending) return;

	++this->dimensionsUpdateSerial;
	this->dimensionsUpdatePending = false;
	this->updateDimensions();
}

void WinPanelWindow::updateDimensions() { this->updateDimensions(MonitorRects {}); }

void WinPanelWindow::updateDimensions(const MonitorRects& nativeRects) {
	if (this->window == nullptr || this->mTrackedScreen == nullptr) return;
	if (this->dimensionsUpdateRunning) {
		this->scheduleUpdateDimensions();
		return;
	}

	const auto running = QScopedValueRollback(this->dimensionsUpdateRunning, true);

#ifdef QS_TEST
	++this->dimensionUpdateCount;
#endif

	auto* screen = this->mTrackedScreen.data();
	auto screenGeometry = screen->geometry();
	auto availableGeometry = screen->availableGeometry();
	auto rects = nativeRects.valid ? nativeRects : monitorRects(monitorForScreen(screen));
	auto scale = screen->devicePixelRatio();
	if (nativeRects.valid) {
		// WM_DISPLAYCHANGE: Windows has applied the topology, but QScreen still
		// describes the old one until Qt delivers geometryChanged. The work rect
		// follows from the same mapper below.
		screenGeometry = panelScreenRect(nativeRects.monitor, scale);
	}
	auto mapper = ScreenMapper(screenGeometry, rects.monitor, scale);
	auto* hwnd = this->hwnd();

	auto ignoreZones = this->bExclusionMode == ExclusionMode::Ignore
	                || (this->bExclusionMode == ExclusionMode::Normal && this->bExclusiveZone < 0);

	QRect base;
	if (ignoreZones) base = screenGeometry;
	else if (rects.valid) base = mapper.toLogical(rects.work);
	else base = availableGeometry;

	auto edge = this->bcExclusionEdge.value();
	auto zone = this->bcExclusiveZone.value();
	auto wantsAppBar = !ignoreZones && edge != 0 && zone > 0 && hwnd != nullptr && rects.valid
	                && this->isVisibleDirect();

	if (wantsAppBar && !startup::settled()) {
		wantsAppBar = false;

		if (!this->appBarDeferred) {
			this->appBarDeferred = true;
			startup::afterFirstFrame(this, [this]() {
				this->appBarDeferred = false;
				this->scheduleUpdateDimensions();
			});
		}
	}

	if (wantsAppBar && !this->explorerRecoveryTimer.isActive()) {
		UINT abEdge = ABE_TOP;
		switch (edge) {
		case Qt::LeftEdge: abEdge = ABE_LEFT; break;
		case Qt::RightEdge: abEdge = ABE_RIGHT; break;
		case Qt::TopEdge: abEdge = ABE_TOP; break;
		case Qt::BottomEdge: abEdge = ABE_BOTTOM; break;
		default: break;
		}

		auto reserved = this->appBar.reserve(hwnd, abEdge, rects.monitor, mapper.toPhysical(zone));
		if (!reserved.isValid() && !this->appBarRetryPending) {
			this->appBarRetryPending = true;
			QTimer::singleShot(1000, this, [this]() {
				this->appBarRetryPending = false;
				this->scheduleUpdateDimensions();
			});
		}

		if (reserved.isValid()) {
			auto reservedLogical = mapper.toLogical(reserved);

			switch (edge) {
			case Qt::TopEdge: base.setTop(std::min(base.top(), reservedLogical.top())); break;
			case Qt::BottomEdge: base.setBottom(std::max(base.bottom(), reservedLogical.bottom())); break;
			case Qt::LeftEdge: base.setLeft(std::min(base.left(), reservedLogical.left())); break;
			case Qt::RightEdge: base.setRight(std::max(base.right(), reservedLogical.right())); break;
			default: break;
			}
		}
	} else if (!wantsAppBar) {
		this->appBar.remove();
	}

	if (this->mClosing) return;

	auto anchors = this->bAnchors.value();
	auto margins = this->bMargins.value();
	Qt::Edges edges;
	if (anchors.mLeft) edges |= Qt::LeftEdge;
	if (anchors.mRight) edges |= Qt::RightEdge;
	if (anchors.mTop) edges |= Qt::TopEdge;
	if (anchors.mBottom) edges |= Qt::BottomEdge;
	auto geometry = anchoredPanelGeometry(
	    base,
	    {this->implicitWidth(), this->implicitHeight()},
	    edges,
	    {margins.left, margins.top, margins.right, margins.bottom}
	);

	if (this->mEmbedParent != nullptr) this->mEmbedRect = mapper.toPhysical(geometry);

	if (this->mEmbedParent != nullptr && !windowResponding(this->mEmbedParent)) {
		this->retryEmbedding();
		return;
	}

	if (this->window->geometry() != geometry) {
		qCDebug(logPanel) << "Placing" << this << "at" << geometry << "on"
		                  << qs::windows::logId(screenName(screen));
#ifdef QS_TEST
		++this->geometryPlacementCount;
#endif
		this->window->setGeometry(geometry);
#ifdef QS_TEST
		if (this->geometryChangeProbeForTesting) this->geometryChangeProbeForTesting();
#endif
	}

	if (this->mEmbedParent != nullptr) {
		this->placeEmbedded();
		if (!this->wantsEmbedding()) this->updateLayer();
	} else if (hwnd != nullptr && rects.valid) {
		// setGeometry() can be a no-op when the logical rectangle is unchanged
		// but a reused QScreen now has another physical origin or DPR.
		auto physical = mapper.toPhysical(geometry);
		RECT current {};
		if (GetWindowRect(hwnd, &current) && toQRect(current) != physical)
			SetWindowPos(
			    hwnd,
			    nullptr,
			    physical.x(),
			    physical.y(),
			    physical.width(),
			    physical.height(),
			    SWP_NOACTIVATE | SWP_NOZORDER
			);
	}
	this->updateMask();
	this->routeInputMask();
	InputMaskTracker::instance()->refresh();
}

void WinPanelWindow::onDisplayChange() {
	auto* screen = this->mTrackedScreen.data();
	if (screen == nullptr) return;

	auto rects = monitorRects(monitorForScreen(screen));
	if (!rects.valid) {
		// Windows has already detached this monitor, but Qt still holds the
		// QScreen and would migrate the visible surface to the primary when it
		// emits screenRemoved. Hide it on its old monitor first.
		this->screenGuard.screenDetached();
		return;
	}

	this->appBar.invalidatePosition();
	this->updateDimensions(rects);
}

void WinPanelWindow::updateLayer() {
	if (this->window == nullptr) return;

	auto layer = this->bLayer.value();
	auto* hwnd = this->hwnd();

	if (hwnd != nullptr) this->updateEmbedding();

	auto onTop = layer >= PanelLayer::Top;
	if (this->window->flags().testFlag(Qt::WindowStaysOnTopHint) != onTop) {
		this->window->setFlag(Qt::WindowStaysOnTopHint, onTop);
	}

	if (hwnd == nullptr) return;

	this->applyNativeStyles();

	if (this->mEmbedParent != nullptr) {
		InputMaskTracker::instance()->refresh();
		return;
	}

	HWND insertAfter = nullptr;
	switch (layer) {
	case PanelLayer::Background:
	case PanelLayer::Bottom: insertAfter = HWND_BOTTOM; break;
	case PanelLayer::Top:
		insertAfter = WinPanelStack::instance()->fullscreenAppActive(
		                  MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
		              )
		                ? HWND_BOTTOM
		                : HWND_TOPMOST;
		break;
	case PanelLayer::Overlay: insertAfter = HWND_TOPMOST; break;
	}

	this->topmostExpected = insertAfter == HWND_TOPMOST;
	auto* stack = WinPanelStack::instance();
	stack->restack(hwnd, insertAfter, layer != PanelLayer::Overlay);
	if (layer == PanelLayer::Bottom) stack->lowerBackgrounds();

	InputMaskTracker::instance()->refresh();
}

bool WinPanelWindow::reservesSpace() const {
	auto mode = this->bExclusionMode.value();
	if (mode == ExclusionMode::Ignore) return false;
	if (mode == ExclusionMode::Normal && this->bExclusiveZone.value() < 0) return false;
	return this->bcExclusionEdge.value() != 0 && this->bcExclusiveZone.value() > 0;
}

bool WinPanelWindow::wantsEmbedding() const {
	return DesktopHost::instance()->enabled() && this->bLayer.value() <= PanelLayer::Bottom
	    && this->bKeyboardFocus.value() == PanelKeyboardFocus::None && !this->reservesSpace();
}

bool WinPanelWindow::wantsAboveIcons() const {
	return DesktopHost::instance()->allowsAboveIcons(this->bNamespace.value());
}

bool WinPanelWindow::hasEmbeddingTarget() const {
	if (!this->wantsEmbedding()) return false;
	auto* host = DesktopHost::instance();
	auto* parent = this->wantsAboveIcons() ? host->iconsHost() : host->parentWindow();
	return parent != nullptr && parent != this->embedRefusedBy;
}

void WinPanelWindow::updateEmbedding() {
	auto* hwnd = this->hwnd();
	if (hwnd == nullptr) return;

	// A parent destroyed from Explorer or Wallpaper Engine can take the child
	// window with it before Qt sees a native destroy notification. Recreate
	// instead of trying to SetParent an invalid handle, so the panel comes
	// back as a real window in the host that discovery reports now.
	if (!IsWindow(hwnd)) {
		if (this->destroyedHwnd != hwnd) {
			this->destroyedHwnd = hwnd;
			this->visibleWhenDestroyed = this->window != nullptr && this->window->isVisible();
			QTimer::singleShot(0, this, &WinPanelWindow::recreateDestroyedWindow);
		}
		return;
	}

	if (this->mEmbedParent != nullptr && GetAncestor(hwnd, GA_PARENT) != this->mEmbedParent) {
		this->mEmbedParent = nullptr;
		this->mEmbedInsertAfter = nullptr;
		this->mEmbedAboveIcons = false;
	}

	auto* host = DesktopHost::instance();
	auto embed = this->wantsEmbedding();
	auto aboveIcons = embed && this->wantsAboveIcons();

	HWND parent = nullptr;
	if (embed) parent = aboveIcons ? host->iconsHost() : host->parentWindow();
	if (parent != nullptr && parent == this->embedRefusedBy) parent = nullptr;
	if (parent == nullptr) aboveIcons = false;
	auto* insertAfter = parent == nullptr || aboveIcons ? nullptr : host->insertAfter();

	if (parent == nullptr && this->mEmbedParent == nullptr && this->embedWaitingForPinHwnd != nullptr) {
		auto* desktops = VirtualDesktops::instance();
		if (this->embedUnpinRequestId != 0) {
			desktops->cancelOwnWindowPin(this->embedUnpinRequestId);
			this->embedUnpinRequestId = 0;
			this->embedUnpinExplorerPid = 0;
		}
		if (!desktops->isOwnWindowPinActive(this->embedWaitingForPinHwnd)) {
			this->embedWaitingForPinHwnd = nullptr;
			if (this->window != nullptr && this->window->isVisible()) {
				QPointer<WinPanelWindow> guard(this);
				this->stickToAllDesktops();
				if (guard == nullptr) return;
			}
		}
	} else if (parent == nullptr && this->mEmbedParent == nullptr
	           && this->embedWaitingForPinHwnd == nullptr && this->window != nullptr
	           && this->window->isVisible() && !this->pinnedHere(hwnd))
	{
		// No embedding host remains (e.g., host disappeared after an inconclusive
		// unpin cleared the confirmed pin while waiting to embed): restore
		// top-level pinning for the visible panel.
		QPointer<WinPanelWindow> guard(this);
		this->stickToAllDesktops();
		if (guard == nullptr) return;
	}

	if (parent == this->mEmbedParent && insertAfter == this->mEmbedInsertAfter
	    && aboveIcons == this->mEmbedAboveIcons)
	{
		return;
	}

	if (parent != nullptr) this->embedInto(parent, insertAfter, aboveIcons);
	else this->unembed();
}

void WinPanelWindow::embedInto(HWND parent, HWND insertAfter, bool aboveIcons) {
	auto* hwnd = this->hwnd();
	// SetParent has no timeout and joins input queues across processes. Avoid
	// the known-hung case and retry once the desktop responds. This is only a
	// preflight, not cancellation if Explorer hangs inside SetParent.
	if (!windowResponding(parent)) {
		this->retryEmbedding();
		return;
	}
	auto wasEmbedded = this->mEmbedParent != nullptr;

	if (!wasEmbedded) {
		auto* desktops = VirtualDesktops::instance();
		if (this->mayBePinnedHwnd != nullptr && this->mayBePinnedHwnd != hwnd) {
			this->mayBePinnedHwnd = nullptr;
			this->mayBePinnedExplorerPid = 0;
			this->embedUnpinFailedHwnd = nullptr;
			this->embedUnpinDisconnectRetries = 0;
		}
		if (this->pinWatermarkHwnd != nullptr && this->pinWatermarkHwnd != hwnd) {
			this->pinWatermarkHwnd = nullptr;
			this->pinWatermarkRequestId = 0;
		}
		// Fence child-style conversion and SetParent while any pin worker
		// (active, retired-but-draining, or pending completion delivery) still
		// owns a request for this HWND, even if hide previously cleared pinState.
		if (desktops->isOwnWindowPinActive(hwnd)) {
			if (this->embedUnpinRequestId != 0 && this->embedWaitingForPinHwnd == hwnd) {
				// Wait for the unpin we already submitted for this embedding transition.
				return;
			}
			this->embedWaitingForPinHwnd = hwnd;
			desktops->cancelOwnWindowPinForHwnd(hwnd);
			this->resetPinState(false);
			this->clearStuckFollowState();
			this->clearPendingFollowMove();
			this->followFailureCount = 0;
			this->followWaitingBusy = false;
			return;
		}
		this->embedWaitingForPinHwnd = nullptr;
		this->embedUnpinRequestId = 0;
		this->embedUnpinExplorerPid = 0;
		if (this->pinState.pinnedHere(hwnd) || this->mayBePinnedHwnd == hwnd) {
			if (this->embedUnpinFailedHwnd == hwnd) return;
			quint64 unpinReqId = 0;
			const auto unpinResult = desktops->unpinOwnWindow(hwnd, &unpinReqId);
			switch (unpinResult) {
			case OwnWindowPin::Pending: {
				const auto unpinExplorerPid = desktops->ownWindowPinExplorerPid();
				this->embedWaitingForPinHwnd = hwnd;
				this->embedUnpinRequestId = unpinReqId;
				this->embedUnpinExplorerPid = static_cast<DWORD>(unpinExplorerPid);
				this->resetPinState(false);
				this->clearStuckFollowState();
				this->clearPendingFollowMove();
				this->followFailureCount = 0;
				this->followWaitingBusy = false;
				return;
			}
			case OwnWindowPin::Busy:
				this->embedWaitingForPinHwnd = hwnd;
				this->resetPinState(false);
				this->clearStuckFollowState();
				this->clearPendingFollowMove();
				this->followFailureCount = 0;
				this->followWaitingBusy = false;
				this->retryEmbedding();
				return;
			case OwnWindowPin::Unpinned:
				this->mayBePinnedHwnd = nullptr;
				this->mayBePinnedExplorerPid = 0;
				this->embedUnpinFailedHwnd = nullptr;
				this->embedUnpinDisconnectRetries = 0;
				break;
			case OwnWindowPin::Disconnected:
				if (desktops->accessorLoaded()
				    && this->embedUnpinDisconnectRetries < PanelPinState::MAX_DISCONNECT_RETRIES)
				{
					++this->embedUnpinDisconnectRetries;
					this->embedWaitingForPinHwnd = hwnd;
					this->retryEmbedding();
				} else if (desktops->accessorLoaded()) {
					this->embedUnpinFailedHwnd = hwnd;
					qCWarning(logPanel) << "Skipping desktop embedding for" << this
					                    << "because unpinning disconnected repeatedly";
				}
				return;
			case OwnWindowPin::Unavailable: {
				if (desktops->pinSupported()
				    && (!desktops->isWindowPinned(hwnd).value_or(true)
				        || desktops->pinWindow(hwnd, false)))
				{
					this->mayBePinnedHwnd = nullptr;
					this->mayBePinnedExplorerPid = 0;
					this->embedUnpinFailedHwnd = nullptr;
					this->embedUnpinDisconnectRetries = 0;
					break;
				}
				if (desktops->accessorLoaded()) {
					this->embedUnpinFailedHwnd = hwnd;
					qCWarning(logPanel) << "Skipping desktop embedding for" << this
					                    << "because window may remain pinned and unpinning is unavailable";
				}
				return;
			}
			case OwnWindowPin::Pinned:
			case OwnWindowPin::Refused:
				this->embedUnpinFailedHwnd = hwnd;
				qCWarning(logPanel) << "Skipping desktop embedding for" << this
				                    << "because Explorer refused to unpin it";
				return;
			}
		}
	}

	// Cancel any in-flight pin or follow state before converting the window to a
	// child or calling SetParent, so PinView cannot run against an embedding HWND.
	this->mayBePinnedHwnd = nullptr;
	this->mayBePinnedExplorerPid = 0;
	this->embedUnpinFailedHwnd = nullptr;
	this->embedUnpinDisconnectRetries = 0;
	this->resetPinState(true);
	this->clearStuckFollowState();
	this->clearPendingFollowMove();
	this->followFailureCount = 0;
	this->followWaitingBusy = false;

	if (!wasEmbedded) {
		RECT rect {};
		if (GetWindowRect(hwnd, &rect)) this->mEmbedRect = toQRect(rect);
		setChildStyle(hwnd, true);
	}

	this->mEmbedParent = parent;
	this->mEmbedInsertAfter = insertAfter;
	this->mEmbedAboveIcons = aboveIcons;

	SetLastError(0);
	if (SetParent(hwnd, parent) == nullptr && GetLastError() != 0) {
		qCWarning(logPanel) << "Could not put" << this << "into the desktop, error" << GetLastError()
		                    << "- it stays a window";
		DesktopHost::instance()->noteEmbedRefused(parent);
		this->embedRefusedBy = parent;
		if (wasEmbedded) this->unembed();
		else {
			this->mEmbedParent = nullptr;
			this->mEmbedInsertAfter = nullptr;
			this->mEmbedAboveIcons = false;
			setChildStyle(hwnd, false);
			if (this->window != nullptr && this->window->isVisible()) this->stickToAllDesktops();
		}
		return;
	}

	qCDebug(logPanel) << "Put" << this << "into the desktop window" << parent
	                  << (aboveIcons ? "above the icons" : "behind the icons");

	this->embedRefusedBy = nullptr;
	this->restackCount = 0;
	this->appBar.remove();
	this->applyNativeStyles();
	this->placeEmbedded();
	// The old embed may have been a hidden or replaced host, or a surface that
	// never presented while the external wallpaper covered it. A visible QML
	// window must be a visible child of the new one and present again.
	this->resetEmbeddedPresent();
	this->routeInputMask();
	this->blur->attach();
}

void WinPanelWindow::unembed() {
	auto* hwnd = this->hwnd();
	auto wasEmbedded = this->mEmbedParent != nullptr;
	if (wasEmbedded && IsWindow(this->mEmbedParent) && !windowResponding(this->mEmbedParent)) {
		this->retryEmbedding();
		return;
	}
	this->mEmbedParent = nullptr;
	this->mEmbedInsertAfter = nullptr;
	this->mEmbedAboveIcons = false;
	this->mButtonHeld = false;
	if (hwnd == nullptr || !wasEmbedded) return;

	markDesktopBackground(hwnd, false);
	SetParent(hwnd, nullptr);
	setChildStyle(hwnd, false);
	setExStyleBits(hwnd, WS_EX_NOPARENTNOTIFY, false);
	if (forceLayeredDesktopPanels()) setExStyleBits(hwnd, WS_EX_LAYERED, false);
	this->routeInputMask();

	UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_FRAMECHANGED;
	auto rect = this->mEmbedRect;
	if (!rect.isValid()) flags |= SWP_NOMOVE | SWP_NOSIZE;
	SetWindowPos(hwnd, nullptr, rect.x(), rect.y(), rect.width(), rect.height(), flags);

	qCDebug(logPanel) << "Took" << this << "out of the desktop";

	// An embedded child window cannot hold the affinity, a top-level one can.
	this->applyCaptureExclusion();
	this->blur->attach();
	if (this->window->isVisible()) this->stickToAllDesktops();
}

QRect WinPanelWindow::embeddedRect() const {
	auto rect = toRECT(this->mEmbedRect);
	MapWindowPoints(HWND_DESKTOP, this->mEmbedParent, reinterpret_cast<POINT*>(&rect), 2); // NOLINT
	return toQRect(rect);
}

void WinPanelWindow::placeEmbedded() {
	auto* hwnd = this->hwnd();
	if (hwnd == nullptr || this->mEmbedParent == nullptr || !this->mEmbedRect.isValid()) return;
	if (!windowResponding(this->mEmbedParent)) {
		this->retryEmbedding();
		return;
	}

	auto rect = this->embeddedRect();
	// The WorkerW host has no insert-after; its z-order is a group property.
	// The Progman fallback embeds below SHELLDLL_DefView and keeps that
	// explicit position.
	auto backgroundGroup = this->bLayer.value() == PanelLayer::Background && !this->mEmbedAboveIcons
	                    && this->mEmbedInsertAfter == nullptr;
	markDesktopBackground(hwnd, backgroundGroup);

	UINT flags = SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS;
	auto* insertAfter = this->mEmbedAboveIcons ? HWND_TOP : this->mEmbedInsertAfter;
	if (insertAfter == nullptr && !this->mEmbedAboveIcons) flags |= SWP_NOZORDER;

	this->placingEmbedded = true;
	SetWindowPos(hwnd, insertAfter, rect.x(), rect.y(), rect.width(), rect.height(), flags);
	this->placingEmbedded = false;

	if (backgroundGroup) {
		placeDesktopBackgrounds(
		    this->mEmbedParent,
		    DesktopHost::instance()->externalWallpaperEnabled()
		);
	}
	if (this->mEmbedAboveIcons) this->routeInputMask();
}

void WinPanelWindow::retryEmbedding() {
	if (this->embedRetryPending) return;
	this->embedRetryPending = true;
	QTimer::singleShot(500, this, [this]() {
		this->embedRetryPending = false;
		this->updateEmbedding();
		this->scheduleUpdateDimensions();
	});
}

void WinPanelWindow::reconcileEmbedding() {
	auto* hwnd = this->hwnd();
	if (hwnd == nullptr || this->window == nullptr) return;

	reconcileEmbeddedPanel(
	    this->mEmbedParent,
	    [this] {
		    this->updateEmbedding();
		    return this->mEmbedParent;
	    },
	    [this] { this->placeEmbedded(); },
	    [this] { return this->window != nullptr && this->window->isVisible(); },
	    [this] { this->resetEmbeddedPresent(); }
	);
}

void WinPanelWindow::resetEmbeddedPresent() {
	auto* hwnd = this->hwnd();
	if (hwnd == nullptr || this->mEmbedParent == nullptr || this->window == nullptr
	    || !this->window->isVisible())
	{
		return;
	}

	// a covered background can keep a swapchain that never presented,
	// and QQuickWindow::update() only asks for a frame when the scene graph
	// has changes to schedule. The desktop is about to show this window, so
	// force a frame and a native expose; otherwise the revealed HWND keeps
	// compositing an empty surface over the desktop.
	ShowWindow(hwnd, SW_SHOWNA);
	this->window->requestUpdate();
	RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_FRAME);
#ifdef QS_TEST
	this->presentResetCount++;
#endif
}

void WinPanelWindow::keepAboveIcons() {
	auto* hwnd = this->hwnd();
	if (hwnd == nullptr || !this->mEmbedAboveIcons) return;

	auto covered = false;
	for (auto* above = GetWindow(hwnd, GW_HWNDPREV); above != nullptr;
	     above = GetWindow(above, GW_HWNDPREV))
	{
		if (IsWindowVisible(above) && !isOwnProcessWindow(above)) {
			covered = true;
			break;
		}
	}

	if (!covered) return;

	auto now = GetTickCount();
	if (this->restackCount == 0 || now - this->restackWindowStart > RESTACK_WINDOW_MS) {
		this->restackCount = 0;
		this->restackWindowStart = now;
	}

	if (++this->restackCount > MAX_RESTACKS) {
		if (this->restackCount == MAX_RESTACKS + 1) {
			qCWarning(logPanel) << "Explorer keeps covering" << this
			                    << "with the desktop icons; leaving it there";
		}

		return;
	}

	qCDebug(logPanel) << "Putting" << this << "back above the desktop icons";
	this->placeEmbedded();
}

void WinPanelWindow::routeInputMask() {
	auto* hwnd = this->hwnd();
	if (hwnd == nullptr) return;

	const auto wantsTracker =
	    this->mClosing || (this->mHasInputMask && !this->mEmbedAboveIcons
	                       && (!this->nativeInputMask() || this->mInputMask.isEmpty()));
	// Keep the existing desktop-child behaviour: release the clip during
	// capture so desktop drags can cross mask boundaries.
	const auto wantsRegion = this->mHasInputMask
	                      && (this->mEmbedAboveIcons ? !this->mButtonHeld : !wantsTracker);
	std::optional<QRegion> region;
	if (wantsRegion) {
		region = toPhysicalRegion(
		    this->mInputMask,
		    this->window->devicePixelRatio(),
		    this->mEmbedAboveIcons ? RegionEdges::Cover : RegionEdges::HitTest
		);
	}

	// Mouse movement gets native enter/leave routing. Only a mask change
	// under a stationary cursor still needs explicit reconciliation.
	POINT cursor {};
	RECT bounds {};
	const auto visible = IsWindowVisible(hwnd);
	const auto checkHover = !this->mEmbedAboveIcons && visible
	                     && this->inputRegion.needsUpdate(hwnd, region) && GetCursorPos(&cursor)
	                     && GetWindowRect(hwnd, &bounds) && PtInRect(&bounds, cursor)
	                     && !InputMaskTracker::mouseButtonsDown();
	const auto hadHover = checkHover && receivesMouseAt(hwnd, cursor);

	// Do not expose the whole HWND to input when clearing a native clip. A
	// hidden tracked window starts transparent and is evaluated once shown.
	if (wantsTracker && (!visible || (!region && this->inputRegion.hasRegion(hwnd)))) {
		setExStyleBits(hwnd, WS_EX_TRANSPARENT, true);
	}

	const auto applied = this->inputRegion.apply(hwnd, region);
	if (!applied) qCWarning(logPanel) << "Could not set the window region of" << this;

	if (wantsTracker || (!applied && this->mHasInputMask && !this->mEmbedAboveIcons)) {
		if (!wantsTracker && !visible) setExStyleBits(hwnd, WS_EX_TRANSPARENT, true);
		this->maskTracked = true;
		InputMaskTracker::instance()->setMask(
		    this->window, this->mClosing ? QRegion() : this->mInputMask
		);
		// The tracker reconciles enters. It did not see the leave if we
		// had to set transparency before clearing a native clip.
		if (hadHover && !receivesMouseAt(hwnd, cursor))
			QWindowSystemInterface::handleLeaveEvent(this->window);
	} else if (applied) {
		if (std::exchange(this->maskTracked, false))
			InputMaskTracker::instance()->remove(this->window);

		if (checkHover) reconcileMaskHover(this->window, hwnd, cursor, hadHover);
	}
}

void WinPanelWindow::setButtonHeld(bool held) {
	if (held == this->mButtonHeld) return;
	this->mButtonHeld = held;
	this->routeInputMask();
}

void WinPanelWindow::onWindowScreenChanged() {
	if (this->mEmbedParent == nullptr || this->mTrackedScreen == nullptr
	    || this->screenRestorePending)
	{
		return;
	}

	if (this->window->screen() == this->mTrackedScreen) return;
	this->screenRestorePending = true;

	QTimer::singleShot(0, this, [this] {
		this->screenRestorePending = false;

		if (this->window != nullptr && this->mEmbedParent != nullptr && this->mTrackedScreen != nullptr
		    && this->window->screen() != this->mTrackedScreen)
		{
			this->window->setScreen(this->mTrackedScreen);
		}
	});
}

void WinPanelWindow::recreateDestroyedWindow() {
	auto* dead = std::exchange(this->destroyedHwnd, nullptr);
	if (dead == nullptr || this->window == nullptr || IsWindow(dead)) return;

	qCInfo(logPanel) << "The desktop went away with" << this << "inside, recreating its window";

	auto visible = this->visibleWhenDestroyed;
	this->deleteWindow();
	this->createWindow();
	if (visible) this->setVisible(true);
}

void WinPanelWindow::updateFocus() {
	if (this->window == nullptr) return;

	auto focus = this->bKeyboardFocus.value();

	if (this->hwnd() != nullptr && this->wantsEmbedding() != (this->mEmbedParent != nullptr)) {
		this->updateLayer();
	}

	this->updateFocusFlag();
	if (this->hwnd() != nullptr) this->applyNativeStyles();

	if (focus == PanelKeyboardFocus::None) {
		// A pinned popout gives up focus without closing, so this is the only
		// release point for it. It does nothing unless the panel still owns the
		// foreground.
		this->releaseForeground();
	} else if (focus == PanelKeyboardFocus::Exclusive && this->isVisibleDirect()) {
		this->focusWhenExposed();
	}

	InputMaskTracker::instance()->refresh();
}

void WinPanelWindow::updateFocusFlag() {
	auto noFocus = this->bKeyboardFocus.value() == PanelKeyboardFocus::None;
	if (this->window->flags().testFlag(Qt::WindowDoesNotAcceptFocus) == noFocus) return;

	if (!noFocus || this->window->handle() == nullptr) {
		this->applyFocusFlag();
		return;
	}

	if (this->focusFlagPending || !this->isVisibleDirect()) return;
	this->focusFlagPending = true;

	QTimer::singleShot(0, this, [this]() {
		this->focusFlagPending = false;
		if (this->window != nullptr && this->isVisibleDirect()) this->applyFocusFlag();
	});
}

void WinPanelWindow::applyFocusFlag() {
	auto noFocus = this->bKeyboardFocus.value() == PanelKeyboardFocus::None;
	if (this->window->flags().testFlag(Qt::WindowDoesNotAcceptFocus) != noFocus) {
		this->window->setFlag(Qt::WindowDoesNotAcceptFocus, noFocus);
	}
	if (this->hwnd() != nullptr) this->applyNativeStyles();
	this->routeInputMask();
	InputMaskTracker::instance()->refresh();
}

void WinPanelWindow::focusWhenExposed() {
	if (this->focusOnExpose || this->restoringAfterScreenLoss) return;

	// Capture the dispatch that asked for focus before the expose event or its
	// fallback runs. Only a swallowed hook key may later use the escalation; a
	// click or hotkey activation keeps its documented permission. A first show
	// deferred by Reloadable carries the source captured at creation, once.
	this->focusSource =
	    this->pendingOpen.take().value_or(activationSourceForCurrentState());
	this->focusOnExpose = true;

	auto request = ++this->focusRequest;
	auto delay = this->window->isExposed() ? 0 : FOCUS_EXPOSE_FALLBACK_MS;

	QTimer::singleShot(delay, this, [this, request]() {
		if (this->focusOnExpose && request == this->focusRequest) this->takeFocusOnExpose();
	});
}

void WinPanelWindow::onWindowExposed() {
	if (this->focusOnExpose && this->window->isExposed()) this->takeFocusOnExpose();
}

void WinPanelWindow::takeFocusOnExpose() {
	this->focusOnExpose = false;

	if (this->window == nullptr || !this->isVisibleDirect()
	    || this->bKeyboardFocus == PanelKeyboardFocus::None)
		return;

	qCDebug(logPanel) << "Taking keyboard focus for" << this << "as it is shown";
	this->grabKeyboardFocus();
}

void WinPanelWindow::updateLockSurfaceCb() {
	WinPanelStack::instance()->scheduleStackRepair();
	WinPanelStack::instance()->updateLockSurfaceState();
}

void WinPanelWindow::grabKeyboardFocus() {
	if (!panel_focus_style::allowsKeyboardFocusGrab(this->bKeyboardFocus.value())) return;

	auto* hwnd = this->hwnd();
	if (hwnd == nullptr) return;

	// An exclusive panel is focused when the user opens it: the hotkey or the
	// click on the shell surface is the input event the documented foreground
	// lock recognizes. A swallowed hook key has no such event; that source alone
	// may use the escalation in requestForegroundWindow(). Showing a window, a
	// QML property change and a timer are not input, so a refusal is reported
	// instead of forced.
	auto source = this->focusSource;
	this->focusSource = ActivationSource::Ipc;
	if (!requestForegroundWindow(hwnd, source)) {
		qCWarning(logPanel) << "The foreground lock refused exclusive keyboard focus for" << this;
	}
}

void WinPanelWindow::applyInputMask(const QRegion& region, bool hasMask) {
	if (this->window == nullptr) return;

	this->mRequestedMask = region;
	this->applyBoundedMask(hasMask);
}

void WinPanelWindow::onPolished() {
	this->setAnimationTransformsBypassed(true);
	this->ProxyWindowBase::onPolished();
	this->setAnimationTransformsBypassed(false);
}

void WinPanelWindow::prepareInputMaskForShow() {
	// A hidden content item may not have queued a polish. Qt delivers Show
	// before making the HWND visible, after layout has had its pre-show pass.
	if (this->pendingPolish.inputMask) this->onPolished();
}

void WinPanelWindow::boundInputMask() {
	if (this->window == nullptr || !this->maskRouted || !this->mHasInputMask) return;
	this->applyBoundedMask(true);
}

void WinPanelWindow::applyBoundedMask(bool hasMask) {
	auto region = hasMask
	                ? this->mRequestedMask.intersected(QRect(QPoint(0, 0), this->window->size()))
	                : this->mRequestedMask;

	if (this->maskRouted && hasMask == this->mHasInputMask && region == this->mInputMask) return;

	this->mInputMask = region;
	this->mHasInputMask = hasMask;
	this->routeInputMask();
	this->maskRouted = true;

	this->blur->setInputMask(region, hasMask);
}

bool WinPanelWindow::handleNativeMessage(MSG* msg, qintptr* result) {
	if (this->window == nullptr) return false;

	if (this->foregroundWinGuard.handleMessage(*msg)) {
		*result = 0;
		return true;
	}

	if (msg->message == WM_MOUSEACTIVATE) {
		auto activation =
		    panel_focus_style::mouseActivationResult(this->bKeyboardFocus.value());
		if (activation) {
			*result = *activation;
			return true;
		}
	}

	if (msg->message == WM_WINDOWPOSCHANGING) {
		auto* pos = reinterpret_cast<WINDOWPOS*>(msg->lParam); // NOLINT(performance-no-int-to-ptr)
		auto* target = this->screenGuard.targetScreen();
		// Embedded windows have parent-relative coordinates and their position
		// is enforced below. For top-level tool windows, hide before Windows
		// commits a move to another physical monitor, even before Qt signals it.
		if (target != nullptr && this->mEmbedParent == nullptr && this->window->isVisible()
		    && !(pos->flags & SWP_NOMOVE))
		{
			RECT rect {};
			auto monitor = monitorForScreen(target);
			if (monitor != nullptr && GetWindowRect(msg->hwnd, &rect)) {
				auto width = (pos->flags & SWP_NOSIZE) ? rect.right - rect.left : pos->cx;
				auto height = (pos->flags & SWP_NOSIZE) ? rect.bottom - rect.top : pos->cy;
				rect = {pos->x, pos->y, pos->x + width, pos->y + height};
				auto destination = MonitorFromRect(&rect, MONITOR_DEFAULTTONULL);
				if (destination != nullptr && destination != monitor) this->screenGuard.movedOffTarget();
			}
		}
		if (this->screenGuard.isBlocked()) {
			pos->flags &= ~SWP_SHOWWINDOW;
			pos->flags |= SWP_HIDEWINDOW;
		}
		if ((pos->flags & SWP_SHOWWINDOW) && this->maskTracked && !IsWindowVisible(msg->hwnd)) {
			// Qt can rewrite the extended style after creating the HWND.
			// Set only the input style before Windows commits the show.
			setExStyleBits(msg->hwnd, WS_EX_TRANSPARENT, true);
		}
	} else if (msg->message == WM_WINDOWPOSCHANGED) {
		auto* pos = reinterpret_cast<const WINDOWPOS*>(msg->lParam); // NOLINT(performance-no-int-to-ptr)
		if (this->screenGuard.isBlocked()) this->screenGuard.scheduleRestore();
		else if ((pos->flags & SWP_SHOWWINDOW) && this->maskTracked)
			InputMaskTracker::instance()->refresh();
	}

	if (this->mEmbedParent != nullptr) {
		switch (msg->message) {
		case WM_WINDOWPOSCHANGING: {
			auto* pos = reinterpret_cast<WINDOWPOS*>(msg->lParam); // NOLINT(performance-no-int-to-ptr)

			if (this->mEmbedRect.isValid()) {
				auto rect = this->embeddedRect();

				if (!(pos->flags & SWP_NOMOVE)) {
					pos->x = rect.x();
					pos->y = rect.y();
				}

				if (!(pos->flags & SWP_NOSIZE)) {
					pos->cx = rect.width();
					pos->cy = rect.height();
				}
			}

			if (!this->placingEmbedded) pos->flags |= SWP_NOZORDER;

			*result = 0;
			return true;
		}
		case WM_LBUTTONDOWN:
		case WM_LBUTTONDBLCLK:
		case WM_RBUTTONDOWN:
		case WM_RBUTTONDBLCLK:
		case WM_MBUTTONDOWN:
		case WM_MBUTTONDBLCLK:
		case WM_XBUTTONDOWN:
		case WM_XBUTTONDBLCLK:
			if (this->mEmbedAboveIcons) this->setButtonHeld(true);
			break;
		case WM_LBUTTONUP:
		case WM_RBUTTONUP:
		case WM_MBUTTONUP:
		case WM_XBUTTONUP:
			if (GetCapture() != msg->hwnd) this->setButtonHeld(false);
			break;
		case WM_CAPTURECHANGED:
			if (reinterpret_cast<HWND>(msg->lParam) != msg->hwnd) this->setButtonHeld(false); // NOLINT
			break;
		case WM_DESTROY:
			markDesktopBackground(msg->hwnd, false);
			this->mEmbedParent = nullptr;
			this->mEmbedInsertAfter = nullptr;
			this->mEmbedAboveIcons = false;
			this->inputRegion = {};
			this->mButtonHeld = false;
			this->destroyedHwnd = msg->hwnd;
			this->visibleWhenDestroyed = this->window->isVisible();
			QTimer::singleShot(0, this, &WinPanelWindow::recreateDestroyedWindow);
			return false;
		default: break;
		}
	}

	if (msg->message == WinAppBar::callbackMessage()) {
		switch (msg->wParam) {
		case ABN_STATECHANGE:
		case ABN_POSCHANGED:
			this->appBar.invalidatePosition();
			this->scheduleUpdateDimensions();
			break;
		case ABN_FULLSCREENAPP: {
			auto active = msg->lParam != 0;
			auto* foreground = GetForegroundWindow();
			auto identity = system_surface::Identity();

			if (active && foreground != nullptr) {
				identity = system_surface::observe(foreground);
			}

			// Confirm geometry and monitor before lowering. An ordinary app
			// owning the foreground is not itself proof of fullscreen.
			auto* monitor = MonitorFromWindow(this->hwnd(), MONITOR_DEFAULTTONEAREST);
			auto action = WinPanelStack::instance()->handleFullscreenApp(monitor, active);

			QS_TRANSITION_TRACE(
			    "appbar_fullscreen",
			    {{"active", active},
			     {"monitor", transition_trace::handle(reinterpret_cast<quintptr>(monitor))},
			     {"deferred", action == WinPanelStack::FullscreenAppAction::Deferred},
			     {"window", transition_trace::handle(reinterpret_cast<quintptr>(foreground))},
			     {"class", identity.windowClass}}
			);
			break;
		}
		default: break;
		}

		if (msg->wParam == ABN_FULLSCREENAPP && !msg->lParam) {
			WinPanelStack::instance()->restoreTopmostPanels();
		}
		*result = 0;
		return true;
	}

	if (msg->message == WinAppBar::taskbarCreatedMessage()) {
		auto* taskbar = explorerTaskbarWindow();
		DWORD pid = 0;
		auto thread = taskbar != nullptr ? GetWindowThreadProcessId(taskbar, &pid) : 0;
		if (SupervisorBridge::instance()->isCoordinatingExplorer()) {
			// Ignore the tray hook's rebroadcast for the same Explorer. A real
			// replacement must wait for the supervisor's suppression pass.
			if ((!thread || taskbar != this->explorerTaskbar || pid != this->explorerTaskbarPid
			     || thread != this->explorerTaskbarThread) && !this->explorerRecoveryTimer.isActive())
				this->explorerRecoveryTimer.start();
		} else {
			this->explorerRecoveryTimer.stop();
			this->recoverExplorer(taskbar, pid, thread);
		}
		return false;
	}

	switch (msg->message) {
	case WM_ACTIVATE:
		this->appBar.notifyActivate();
		// Losing activation does not take it back. The event-driven focus guard
		// closes the surface when the user chooses another window, so an
		// exclusive panel never re-grabs focus on a timer after the user has
		// moved on.
		break;
	case WM_WINDOWPOSCHANGED: {
		auto* pos = reinterpret_cast<WINDOWPOS*>(msg->lParam); // NOLINT(performance-no-int-to-ptr)

		if (!positionUnchanged(pos)) {
			this->appBar.notifyWindowPosChanged();
			InputMaskTracker::instance()->refresh();
		}

		this->blur->syncPlacement();
		if (this->topmostExpected && pos != nullptr && !(pos->flags & SWP_NOZORDER)) {
			WinPanelStack::instance()->scheduleStackRepair();
		}
		break;
	}
	case WM_DISPLAYCHANGE: WinPanelStack::instance()->handleDisplayChange(); break;
	case WM_DPICHANGED: this->appBar.invalidatePosition(); break;
	case WM_SETTINGCHANGE:
	case WM_THEMECHANGED:
	case WM_SYSCOLORCHANGE:
		if (auto* manager = BlurManager::instance()) manager->scheduleSystemCheck();
		break;
	case WM_POWERBROADCAST:
		if (msg->wParam == PBT_APMPOWERSTATUSCHANGE) {
			if (auto* manager = BlurManager::instance()) manager->scheduleSystemCheck();
		}
		break;
	case WM_DWMCOMPOSITIONCHANGED:
		if (auto* manager = BlurManager::instance()) manager->scheduleSystemCheck(true);
		break;
	case WM_WINDOWPOSCHANGING:
		if (this->bLayer == PanelLayer::Background || this->bLayer == PanelLayer::Bottom) {
			auto* pos = reinterpret_cast<WINDOWPOS*>(msg->lParam); // NOLINT(performance-no-int-to-ptr)
			if (!(pos->flags & SWP_NOZORDER) && pos->hwndInsertAfter != HWND_BOTTOM) {
				if (this->bLayer == PanelLayer::Background) pos->hwndInsertAfter = HWND_BOTTOM;
				else pos->flags |= SWP_NOZORDER;
			}
		}
		break;
	default: break;
	}

	return false;
}

bool WinPanelWindow::animationsAllowed() const {
	if (this->mInstantVisibility || !startup::settled()) return false;
	if (this->mEmbedParent != nullptr || this->wantsEmbedding()) return false;
	if (this->mColor.alpha() != 0) return false;

	auto* manager = BlurManager::instance();
	if (manager == nullptr || manager->shutDown() || !manager->panelAnimations()) return false;

	return systemAnimationsEnabled();
}

std::optional<PanelAnimationChoice> WinPanelWindow::animationChoice() const {
	if (!this->animationsAllowed()) return std::nullopt;

	auto* manager = BlurManager::instance();
	if (auto* generation = EngineGeneration::findObjectGeneration(this)) {
		manager->setShellDir(generation->rootPath.path());
	}

	auto rule = manager->ruleFor(this->bNamespace.value());
	if (!rule.animation.animates()) return std::nullopt;

	auto choice = PanelAnimationChoice {.style = rule.animation};
	if (!manager->expressiveAnimations()) return choice;

	if (!expressiveOnSoftware() && softwareRendering(this->window)) {
		static auto logged = false;
		if (!std::exchange(logged, true)) {
			qCInfo(logPanel) << "No GPU, expressive panel animations use the standard ones";
		}

		return choice;
	}

	choice.effect = resolvePanelEffect(rule.animation, rule.effect);
	return choice;
}

Qt::Edge WinPanelWindow::slideEdge(const PanelAnimationStyle& style) const {
	auto anchors = this->bAnchors.value();
	auto edges = Qt::Edges();
	if (anchors.mTop) edges |= Qt::TopEdge;
	if (anchors.mBottom) edges |= Qt::BottomEdge;
	if (anchors.mLeft) edges |= Qt::LeftEdge;
	if (anchors.mRight) edges |= Qt::RightEdge;

	auto panel = this->window != nullptr ? QRectF(this->window->geometry()) : QRectF();
	auto screen = this->mTrackedScreen != nullptr ? QRectF(this->mTrackedScreen->geometry()) : panel;
	return panelSlideEdge(style.edge, panel, screen, edges);
}

PanelAnimationTiming WinPanelWindow::animationTiming() const {
	if (this->mAnimationEffect == PanelEffect::Standard) return PanelAnimationTiming::hyprland();

	auto size = this->window != nullptr ? QSizeF(this->window->size()) : QSizeF();
	auto overshoot = panelSpringOvershoot(
	    this->mAnimationStyle,
	    this->mAnimationEffect,
	    this->mAnimationEdge,
	    size
	);
	return PanelAnimationTiming::expressive(this->mAnimationEffect, overshoot);
}

std::optional<qreal> WinPanelWindow::animationTravel() const {
	if (this->mAnimationEffect != PanelEffect::Reveal || this->window == nullptr) return std::nullopt;
	return panelRevealTravel(this->mAnimationEdge, QSizeF(this->window->size()));
}

void WinPanelWindow::prepareShowAnimation(const PanelAnimationChoice& choice) {
	this->mAnimationStyle = choice.style;
	this->mAnimationEffect = choice.effect;
	this->mAnimationEdge = this->slideEdge(choice.style);
	this->mAnimationState.jumpTo(false);
	this->blur->setSuspended(true);
	this->prepareEffectLayer();
	this->applyAnimationFrame();
}

void WinPanelWindow::prepareEffectLayer() {
	if (!panelEffectUsesShader(this->mAnimationEffect)) {
		this->mEffectLayer.reset();
		return;
	}

	if (this->mEffectLayer != nullptr && this->mEffectLayer->item() != nullptr) return;
	this->mEffectLayer.reset();

	auto* generation = EngineGeneration::findObjectGeneration(this);
	auto alive = generation != nullptr && generation->root != nullptr;
	auto* engine = alive ? generation->engine : nullptr;
	auto* root = this->window != nullptr ? this->window->contentItem() : nullptr;
	auto* source = this->contentItem();
	auto* renderer = this->window != nullptr ? this->window->rendererInterface() : nullptr;
	auto shaders =
	    renderer != nullptr && QSGRendererInterface::isApiRhiBased(renderer->graphicsApi());

	if (engine != nullptr && root != nullptr && source != nullptr && shaders) {
		this->mEffectLayer = PanelEffects::instance()->createLayer(
		    engine,
		    generation->root,
		    root,
		    source,
		    this->mAnimationEffect == PanelEffect::Blur
		);
	}

	if (this->mEffectLayer == nullptr) {
		qCDebug(logPanel) << "No effect layer for" << this << "so it animates the standard way";
		this->mAnimationEffect = PanelEffect::Standard;
	}
}

void WinPanelWindow::runAnimation(bool show) {
	if (this->mAnimation != nullptr) this->mAnimation->stop();
	this->cancelFrameWait();

	auto fromHidden =
	    show && this->mAnimationState.motion() <= 0 && this->mAnimationState.opacity() <= 0;
	if (fromHidden) this->mAnimationEdge = this->slideEdge(this->mAnimationStyle);
	this->mCascadePending = fromHidden && this->mAnimationEffect == PanelEffect::Cascade;

	this->mAnimationState.start(show, this->mAnimationStyle, this->animationTiming());

	if (this->mAnimation == nullptr) {
		this->mAnimation = new QVariantAnimation(this);
		this->mAnimation->setEasingCurve(QEasingCurve::Linear);

		QObject::connect(
		    this->mAnimation,
		    &QVariantAnimation::valueChanged,
		    this,
		    &WinPanelWindow::onAnimationTick
		);

		QObject::connect(
		    this->mAnimation,
		    &QAbstractAnimation::finished,
		    this,
		    &WinPanelWindow::onAnimationFinished
		);
	}

	if (this->mAnimationState.duration() <= 0 && !this->mCascadePending) {
		this->onAnimationFinished();
		return;
	}

	this->applyAnimationFrame();

	if (fromHidden && (this->window == nullptr || !this->window->isExposed())) {
		this->waitForFrames(1, FIRST_FRAME_TIMEOUT_MS, &WinPanelWindow::startAnimationClock);
		return;
	}

	this->runAnimationClock();
}

void WinPanelWindow::startAnimationClock() {
	if (this->mAnimation == nullptr || this->mAnimation->state() != QAbstractAnimation::Stopped) {
		return;
	}

	if (!this->mAnimationState.showing() || this->mAnimationState.settled()) return;
	this->runAnimationClock();
}

void WinPanelWindow::runAnimationClock() {
	if (std::exchange(this->mCascadePending, false)) this->beginCascade();

	auto duration = this->mAnimationState.duration();
	if (duration <= 0) {
		this->onAnimationFinished();
		return;
	}

	this->mAnimation->setStartValue(0.0);
	this->mAnimation->setEndValue(duration);
	this->mAnimation->setDuration(static_cast<int>(std::ceil(duration)));
	this->mAnimation->start();
}

void WinPanelWindow::beginCascade() {
	this->resetCascade();
	this->mAnimationState.startCascade(0);

	auto* content = this->contentItem();
	if (content == nullptr || this->window == nullptr) return;

	auto sections = panelCascadeSections(content, this->mAnimationEdge);
	if (sections.isEmpty()) return;

	auto size = QSizeF(this->window->size());
	this->mCascadeDistance = panelCascadeDistance(this->mAnimationEdge, size);
	this->mCascadeSpring = SpringCurve::withOvershoot(panelCascadeOvershoot(this->mCascadeDistance));

	for (auto* item: sections) {
		auto section = CascadeSection {
		    .item = item,
		    .transform = std::make_unique<PanelContentTransform>(),
		};

		section.transform->appendToItem(item);
		if (item->opacity() == 1) section.appliedOpacity = 1;
		this->mCascade.push_back(std::move(section));
	}

	auto count = static_cast<qsizetype>(this->mCascade.size());
	this->mAnimationState.startCascade(PanelCascadeTiming::expressive().durationFor(count));
	qCDebug(logPanel) << "Cascading" << count << "sections of" << this;

	this->applyCascadeFrame();
}

void WinPanelWindow::onAnimationTick(const QVariant& value) {
	if (this->mAnimation == nullptr || this->mAnimation->state() != QAbstractAnimation::Running) {
		return;
	}

	this->mAnimationState.advance(value.toReal());
	this->applyAnimationFrame();
}

void WinPanelWindow::onAnimationFinished() {
	this->mAnimationState.advance(this->mAnimationState.duration());
	this->applyAnimationFrame();

	if (this->mAnimationState.showing()) this->resetAnimation();
	else if (this->mClosing) this->hideAfterLastFrames();
}

void WinPanelWindow::applyAnimationFrame() {
	auto* item = this->window != nullptr ? this->window->contentItem() : nullptr;
	if (item == nullptr) return;

	if (item != this->mAnimatedItem) {
		this->mContentTransform.reset();
		if (this->mAnimatedItem != nullptr) this->mAnimatedItem->setOpacity(1);
		this->mAnimatedItem = item;
	}

	auto size = QSizeF(this->window->size());
	auto dpr = this->devicePixelRatio();
	auto frame = panelAnimationFrame(
	    this->mAnimationStyle,
	    this->mAnimationEdge,
	    size,
	    this->mAnimationState.motion(),
	    this->mAnimationState.opacity(),
	    dpr,
	    this->animationTravel()
	);

	if (frame.offset.isNull() && frame.scale == 1) {
		this->mContentTransform.reset();
	} else {
		if (this->mContentTransform == nullptr) {
			this->mContentTransform = std::make_unique<PanelContentTransform>();
			this->mContentTransform->appendToItem(item);
		}

		this->mContentTransform->setFrame(frame, size);
	}

	item->setOpacity(frame.opacity);

	if (this->mEffectLayer != nullptr) {
		auto effect = panelEffectFrame(
		    this->mAnimationEffect,
		    this->mAnimationEdge,
		    size,
		    this->mAnimationState.effect(),
		    frame.offset
		);

		this->mEffectLayer->apply(effect, size, dpr);
	}

	this->applyCascadeFrame();
}

void WinPanelWindow::applyCascadeFrame() {
	if (this->mCascade.empty()) return;

	const auto& timing = PanelCascadeTiming::expressive();
	auto elapsed = this->mAnimationState.cascadeTime();
	auto dpr = this->devicePixelRatio();

	for (std::size_t i = 0; i < this->mCascade.size(); i++) {
		auto& section = this->mCascade[i];
		auto* item = section.item.data();
		if (item == nullptr) continue;

		auto cascade = panelCascadeFrame(
		    timing,
		    this->mCascadeSpring,
		    static_cast<qsizetype>(i),
		    elapsed,
		    this->mAnimationEdge,
		    this->mCascadeDistance,
		    dpr
		);

		auto frame = PanelAnimationFrame();
		frame.offset = cascade.offset;
		section.transform->setFrame(frame, item->size());

		if (section.appliedOpacity < 0) continue;

		if (item->opacity() != section.appliedOpacity) {
			section.appliedOpacity = -1;
			continue;
		}

		item->setOpacity(cascade.opacity);
		section.appliedOpacity = item->opacity();
	}
}

void WinPanelWindow::setAnimationTransformsBypassed(bool bypassed) {
	if (this->mContentTransform != nullptr) this->mContentTransform->setBypassed(bypassed);

	for (auto& section: this->mCascade) {
		section.transform->setBypassed(bypassed);
	}
}

void WinPanelWindow::resetCascade() {
	for (auto& section: this->mCascade) {
		auto* item = section.item.data();
		if (item == nullptr || section.appliedOpacity < 0) continue;
		if (item->opacity() == section.appliedOpacity) item->setOpacity(1);
	}

	this->mCascade.clear();
	this->mCascadePending = false;
}

void WinPanelWindow::resetAnimatedItem() {
	this->resetCascade();
	this->mEffectLayer.reset();
	this->mContentTransform.reset();
	if (this->mAnimatedItem != nullptr) this->mAnimatedItem->setOpacity(1);
	this->mAnimatedItem = nullptr;
}

void WinPanelWindow::resetAnimation() {
	if (this->mAnimation != nullptr) this->mAnimation->stop();
	this->cancelFrameWait();

	this->mAnimationState.jumpTo(true);
	this->resetAnimatedItem();
	this->blur->setSuspended(false);
}

void WinPanelWindow::deferClose(const PanelAnimationChoice& choice) {
	this->mDeferredCloseChoice = choice;
	this->queueDeferredClose(++this->mCloseRequestSerial);
}

void WinPanelWindow::cancelDeferredClose() {
	this->mDeferredCloseChoice.reset();
	++this->mCloseRequestSerial;
}

void WinPanelWindow::queueDeferredClose(quint64 serial) {
	QTimer::singleShot(0, this, [this, serial]() { this->runDeferredClose(serial); });
}

void WinPanelWindow::runDeferredClose(quint64 serial) {
	if (!this->mDeferredCloseChoice.has_value() || serial != this->mCloseRequestSerial) return;

	if (this->dimensionsUpdateRunning) {
		this->queueDeferredClose(serial);
		return;
	}

	if (this->dimensionsUpdatePending) {
		this->flushUpdateDimensions();

		if (!this->mDeferredCloseChoice.has_value() || serial != this->mCloseRequestSerial) return;
		if (this->dimensionsUpdateRunning || this->dimensionsUpdatePending) {
			this->queueDeferredClose(serial);
			return;
		}
	}

	const auto choice = *this->mDeferredCloseChoice;
	this->mDeferredCloseChoice.reset();
	this->beginClose(choice);
}

void WinPanelWindow::beginClose(const PanelAnimationChoice& choice) {
	if (this->dimensionsUpdateRunning) {
		this->deferClose(choice);
		return;
	}

	const auto closeRequest = ++this->mCloseRequestSerial;
	const auto visibleBeforeClose = this->mVisible;
	this->flushUpdateDimensions();

	const auto showRequestedDuringFlush = !visibleBeforeClose && this->mVisible;
	if (closeRequest != this->mCloseRequestSerial || this->window == nullptr
	    || !this->window->isVisible() || showRequestedDuringFlush)
	{
		return;
	}

	if (this->dimensionsUpdateRunning || this->dimensionsUpdatePending) {
		this->deferClose(choice);
		return;
	}

	if (this->mAnimationState.settled()) {
		this->mAnimationStyle = choice.style;
		this->mAnimationEffect = choice.effect;
		this->mAnimationEdge = this->slideEdge(choice.style);
		this->prepareEffectLayer();
	}

	qCDebug(logPanel) << "Closing" << this << "with" << this->mAnimationStyle.toString()
	                  << panelEffectName(this->mAnimationEffect);

#ifdef QS_TEST
	++this->closeStartCount;
#endif

	this->mClosing = true;
	this->focusOnExpose = false;
	this->appBar.remove();
	this->routeInputMask();
	this->releaseForeground();
	this->blur->setSuspended(true);
	this->runAnimation(false);

	this->bBackerVisibility = false;
	emit this->visibleChanged();
}

void WinPanelWindow::reopen() {
	qCDebug(logPanel) << "Reopening" << this << "while it closes";

	this->mClosing = false;
	this->routeInputMask();

	if (this->animationsAllowed()) this->runAnimation(true);
	else this->resetAnimation();

	this->bBackerVisibility = true;
	this->onWindowVisibleChanged();
	if (this->pendingPolish.inputMask) this->schedulePolish();
	emit this->visibleChanged();
}

void WinPanelWindow::waitForFrames(int frames, int timeoutMs, void (WinPanelWindow::*done)()) {
	this->cancelFrameWait();

	auto* window = this->window;
	if (window == nullptr || !window->isVisible()) {
		(this->*done)();
		return;
	}

	auto request = this->mFrameWaitRequest;
	this->mFramesLeft = frames;

	this->mFrameWait = QObject::connect(
	    window,
	    &QQuickWindow::frameSwapped,
	    this,
	    [this, request, done]() {
		    if (request != this->mFrameWaitRequest) return;

		    if (--this->mFramesLeft > 0) {
			    if (this->window != nullptr) this->window->update();
			    return;
		    }

		    this->cancelFrameWait();
		    (this->*done)();
	    },
	    Qt::QueuedConnection
	);

	QTimer::singleShot(timeoutMs, this, [this, request, done]() {
		if (request != this->mFrameWaitRequest) return;
		this->cancelFrameWait();
		(this->*done)();
	});

	window->update();
}

void WinPanelWindow::cancelFrameWait() {
	this->mFrameWaitRequest++;
	if (this->mFrameWait) QObject::disconnect(this->mFrameWait);
	this->mFrameWait = {};
}

void WinPanelWindow::hideAfterLastFrames() {
	auto* window = this->window;

	if (window == nullptr || !window->isVisible() || !window->isExposed()) {
		this->finishClose();
		return;
	}

	this->waitForFrames(CLOSE_FRAMES, CLOSE_FRAME_TIMEOUT_MS, &WinPanelWindow::finishClose);
}

void WinPanelWindow::finishClose() {
	if (!this->mClosing) return;

	this->mClosing = false;
	this->cancelFrameWait();

	if (this->window != nullptr && this->window->isVisible()) {
		this->quietVisibilityChange = true;
		this->window->setVisible(false);
		this->quietVisibilityChange = false;
	}

	this->resetAnimation();
	this->routeInputMask();
	this->scheduleUpdateDimensions();
}

void WinPanelWindow::releaseForeground() {
	auto* hwnd = this->hwnd();
	if (hwnd == nullptr) return;

	auto holdsForeground = ownsForeground(hwnd);
	auto* monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);
	auto* remembered = WinPanelStack::instance()->externalForeground();
	auto usable = remembered != nullptr && IsWindow(remembered) != FALSE
	    && IsWindowVisible(remembered) != FALSE && IsIconic(remembered) == FALSE;
	auto own = remembered != nullptr && isOwnProcessWindow(remembered);
	auto sameMonitor = usable
	    && sameFocusReturnMonitor(monitor, MonitorFromWindow(remembered, MONITOR_DEFAULTTONULL));

	// The application the panel took the foreground from gets it back, but only
	// while the shell still owns the foreground and that application is still
	// there. Otherwise this would steal focus from whatever the user moved to,
	// or hand it to a window that cannot take typing.
	if (shouldRestoreRememberedForeground(holdsForeground, usable, own, sameMonitor)) {
		qCDebug(logPanel) << "Returning keyboard focus from" << this << "to" << remembered;
		// A single clean handoff from the process that owns the foreground. A
		// refusal is reported, not retried; releasing focus is not an
		// activation request, so it never uses the hook escalation.
		if (!requestForegroundWindow(remembered, ActivationSource::Ipc)) {
			qCDebug(logPanel) << "The foreground lock refused the keyboard focus return for"
			                  << remembered;
		}
		return;
	}

	if (!holdsForeground) return;

	// A cross-monitor picker may have displaced an app on another display.
	// Stay on this panel's display instead of activating that app (or the first
	// global Z-order candidate), which moves the next launcher to the wrong screen.
	auto* next = nextActivatableWindow(hwnd, monitor);
	if (next == nullptr) next = GetShellWindow();
	if (next == nullptr) return;

	qCDebug(logPanel) << "Handing keyboard focus from" << this << "to" << next << "as it closes";
	// The shell owns the foreground here, so this is the documented handoff to
	// another process, not a self-grant. A refusal is reported, not retried.
	// Closing is not an activation request; it never uses the hook escalation.
	if (!requestForegroundWindow(next, ActivationSource::Ipc)) {
		qCDebug(logPanel) << "The foreground lock refused the keyboard focus handoff for" << next;
	}
}

WinPanelInterface::WinPanelInterface(QObject* parent)
    : PanelWindowInterface(parent)
    , panel(new WinPanelWindow(this)) {
	this->connectSignals();

	// clang-format off
	QObject::connect(this->panel, &WinPanelWindow::anchorsChanged, this, &WinPanelInterface::anchorsChanged);
	QObject::connect(this->panel, &WinPanelWindow::marginsChanged, this, &WinPanelInterface::marginsChanged);
	QObject::connect(this->panel, &WinPanelWindow::exclusiveZoneChanged, this, &WinPanelInterface::exclusiveZoneChanged);
	QObject::connect(this->panel, &WinPanelWindow::exclusionModeChanged, this, &WinPanelInterface::exclusionModeChanged);
	QObject::connect(this->panel, &WinPanelWindow::layerChanged, this, &WinPanelInterface::aboveWindowsChanged);
	QObject::connect(this->panel, &WinPanelWindow::keyboardFocusChanged, this, &WinPanelInterface::focusableChanged);
	QObject::connect(this->panel, &WinPanelWindow::excludeFromCaptureChanged, this, &WinPanelInterface::excludeFromCaptureChanged);
	QObject::connect(this->panel, &WinPanelWindow::nativeInputMaskChanged, this, &WinPanelInterface::nativeInputMaskChanged);
	QObject::connect(this->panel, &WinPanelWindow::lockSurfaceChanged, this, &WinPanelInterface::lockSurfaceChanged);
	// clang-format on
}

void WinPanelInterface::onReload(QObject* oldInstance) {
	QQmlEngine::setContextForObject(this->panel, QQmlEngine::contextForObject(this));

	auto* old = qobject_cast<WinPanelInterface*>(oldInstance);
	this->panel->reload(old != nullptr ? old->panel : nullptr);
}

ProxyWindowBase* WinPanelInterface::proxyWindow() const { return this->panel; }

// NOLINTBEGIN
#define proxyPair(type, get, set)                                                                  \
	type WinPanelInterface::get() const { return this->panel->get(); }                               \
	void WinPanelInterface::set(type value) { this->panel->set(value); }

proxyPair(Anchors, anchors, setAnchors);
proxyPair(Margins, margins, setMargins);
proxyPair(qint32, exclusiveZone, setExclusiveZone);
proxyPair(ExclusionMode::Enum, exclusionMode, setExclusionMode);
proxyPair(bool, focusable, setFocusable);
proxyPair(bool, aboveWindows, setAboveWindows);
proxyPair(bool, excludeFromCapture, setExcludeFromCapture);
proxyPair(bool, nativeInputMask, setNativeInputMask);
proxyPair(bool, lockSurface, setLockSurface);

#undef proxyPair
// NOLINTEND

} // namespace qs::windows
