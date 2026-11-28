#include "window_tracker.hpp"
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <appmodel.h>
#include <dwmapi.h>
#include <initguid.h>
#include <propkey.h>
#include <propsys.h>
#include <qfileinfo.h>
#include <qguiapplication.h>
#include <qhash.h>
#include <qlist.h>
#include <qlogging.h>
#include <qloggingcategory.h>
#include <qobject.h>
#include <qpoint.h>
#include <qproperty.h>
#include <qrect.h>
#include <qscreen.h>
#include <qset.h>
#include <qstring.h>
#include <qtimer.h>
#include <qtypes.h>
#include <shellapi.h>

#include "activation_policy.hpp"
#include "desktopentry_backend.hpp"
#include "fullscreen_geometry.hpp"
#include "hyprland/dispatch_refusals.hpp"
#include "native_desktop_accessor.hpp"
#include "process_image_name.hpp"
#include "redact.hpp"
#include "startup.hpp"
#include "system_surface.hpp"
#include "transition_trace.hpp"
#include "util.hpp"
#include "virtual_desktops.hpp"
#include "window_event_filter.hpp"
#include "window_identity_policy.hpp"
#include "window_responsiveness.hpp"

#ifndef EVENT_OBJECT_CLOAKED
#define EVENT_OBJECT_CLOAKED 0x8017
#define EVENT_OBJECT_UNCLOAKED 0x8018
#endif

namespace qs::windows {

namespace {
Q_LOGGING_CATEGORY(logTracker, "quickshell.windows.tracker", QtWarningMsg);

constexpr auto EVENT_WINDOW_CLASS = L"QuickshellWindowTrackerEvents";
constexpr UINT WM_QS_WINEVENTS = WM_APP + 1;
constexpr int MOVING_FLUSH_MS = 50;
constexpr int SWEEP_INTERVAL_MS = 10000;

std::mutex gEventMutex;                      // NOLINT
std::vector<WindowEvent> gEvents;            // NOLINT
std::unordered_set<HWND> gTracked;           // NOLINT
std::atomic<bool> gEventWakePending = false; // NOLINT
std::atomic<HWND> gEventTarget = nullptr;    // NOLINT
std::atomic<quint64> gEventSequence = 0;     // NOLINT

bool onlyForTracked(DWORD event) {
	switch (event) {
	case EVENT_OBJECT_LOCATIONCHANGE:
	case EVENT_OBJECT_STATECHANGE:
	case EVENT_OBJECT_REORDER:
	case EVENT_OBJECT_DESTROY:
	case EVENT_OBJECT_HIDE:
	case EVENT_SYSTEM_MOVESIZESTART:
	case EVENT_SYSTEM_MOVESIZEEND: return true;
	default: return false;
	}
}

bool mayBecomeTracked(HWND hwnd) {
	if (!IsWindowVisible(hwnd)) return false;
	auto exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	return (exStyle & WS_EX_TOOLWINDOW) == 0 || (exStyle & WS_EX_APPWINDOW) != 0;
}

void CALLBACK queueEvent(
    HWINEVENTHOOK /*hook*/,
    DWORD event,
    HWND hwnd,
    LONG idObject,
    LONG idChild,
    DWORD /*eventThread*/,
    DWORD eventTime
) {
	auto desktopReorder =
	    event == EVENT_OBJECT_REORDER
	    && window_events::isDesktopReorder(event, hwnd, idObject, idChild, GetDesktopWindow());
	if (!desktopReorder && (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || hwnd == nullptr))
		return;

	auto trackedOnly = onlyForTracked(event);
	if (!trackedOnly && event != EVENT_SYSTEM_FOREGROUND && GetAncestor(hwnd, GA_ROOT) != hwnd) {
		return;
	}

	{
		auto lock = std::lock_guard(gEventMutex);

		if (!desktopReorder && !gTracked.contains(hwnd)) {
			if (trackedOnly) return;

			auto announces = event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_NAMECHANGE;
			if (announces && !mayBecomeTracked(hwnd)) return;
		}

		if (!gEvents.empty() && gEvents.back().event == event && gEvents.back().hwnd == hwnd) return;
		// Number here, on the hook thread, so a main-thread reader can take a
		// boundary that already covers events queued but not yet drained.
		auto sequence = gEventSequence.fetch_add(1, std::memory_order_relaxed) + 1;
		gEvents.push_back({.event = event, .hwnd = hwnd, .time = eventTime, .sequence = sequence});
	}

	if (!gEventWakePending.exchange(true)) {
		auto* target = gEventTarget.load();
		if (target != nullptr) PostMessageW(target, WM_QS_WINEVENTS, 0, 0);
	}
}

void eventThreadMain(HANDLE stop) {
	MSG msg {};
	PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

	std::vector<HWINEVENTHOOK> hooks;
	auto hook = [&hooks](DWORD min, DWORD max, bool ownProcess) {
		auto* handle = SetWinEventHook(
		    min,
		    max,
		    nullptr,
		    &queueEvent,
		    0,
		    0,
		    WINEVENT_OUTOFCONTEXT | (ownProcess ? 0 : WINEVENT_SKIPOWNPROCESS)
		);

		if (handle != nullptr) hooks.push_back(handle);
	};

	hook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, true);
	hook(EVENT_SYSTEM_MOVESIZESTART, EVENT_SYSTEM_MOVESIZEEND, true);
	hook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, true);
	hook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_HIDE, true);
	hook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_NAMECHANGE, false);
	hook(EVENT_OBJECT_REORDER, EVENT_OBJECT_REORDER, false);
	hook(EVENT_OBJECT_STATECHANGE, EVENT_OBJECT_STATECHANGE, false);
	hook(EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED, true);

	if (hooks.size() < 8) {
		qCWarning(logTracker) << "Only" << hooks.size() << "of 8 window event hooks installed.";
	}

	for (;;) {
		auto status = MsgWaitForMultipleObjectsEx(1, &stop, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
		// Unlike PostThreadMessage(WM_QUIT), the stop event also works before
		// the thread has created its message queue or while the queue is full.
		if (status != WAIT_OBJECT_0 + 1) break;
		while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT
		       && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			if (msg.message == WM_QUIT) break;
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		if (msg.message == WM_QUIT) break;
	}

	for (auto* handle: hooks) UnhookWinEvent(handle);
}

LRESULT CALLBACK eventWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	if (msg == WM_QS_WINEVENTS) {
		WindowTracker::instance()->drainEvents();
		return 0;
	}

	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

constexpr const wchar_t* UWP_FRAME_CLASS = L"ApplicationFrameWindow";
constexpr const wchar_t* UWP_CORE_CLASS = L"Windows.UI.Core.CoreWindow";

QString windowClass(HWND hwnd) {
	wchar_t buffer[128] {};
	auto length = GetClassNameW(hwnd, buffer, 128);
	return QString::fromWCharArray(buffer, length);
}

QString appUserModelIdOf(HWND hwnd) {
	IPropertyStore* store = nullptr;
	if (FAILED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&store))) || store == nullptr) {
		return {};
	}

	QString id;
	PROPVARIANT value;
	PropVariantInit(&value);

	if (SUCCEEDED(store->GetValue(PKEY_AppUserModel_ID, &value)) && value.vt == VT_LPWSTR) {
		id = QString::fromWCharArray(value.pwszVal);
	}

	PropVariantClear(&value);
	store->Release();
	return id;
}

QString appUserModelIdOf(HANDLE process) {
	UINT32 length = 0;
	if (GetApplicationUserModelId(process, &length, nullptr) != ERROR_INSUFFICIENT_BUFFER) return {};
	if (length == 0) return {};

	auto buffer = std::wstring(length, L'\0');
	if (GetApplicationUserModelId(process, &length, buffer.data()) != ERROR_SUCCESS) return {};
	return QString::fromWCharArray(buffer.data());
}

QString processImagePath(HANDLE process) {
	wchar_t buffer[1024] {};
	DWORD length = 1024;
	if (!QueryFullProcessImageNameW(process, 0, buffer, &length)) return {};
	return QString::fromWCharArray(buffer, length);
}

bool isShown(HWND hwnd) {
	DWORD cloaked = 0;
	return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))
	    && cloaked == 0;
}

} // namespace

TrackedWindow::TrackedWindow(WindowTracker* tracker, HWND hwnd)
    : QObject(tracker)
    , tracker(tracker)
    , mHwnd(hwnd)
    , fullscreenOwner(this->fullscreenOps, hwnd) {
	QObject::connect(this, &TrackedWindow::exePathChanged, this, &TrackedWindow::imagePathChanged);
}

TrackedWindow::~TrackedWindow() { this->releaseFullscreenOwnership(); }

void TrackedWindow::releaseFullscreenOwnership() {
	this->endingTracking = true;
	if (this->fullscreenOwner.release() == fullscreen_ownership::Release::Failed) {
		qCWarning(logTracker) << "Could not restore optional fullscreen ownership for"
		                      << this->addressHex();
	}
}

quint64 TrackedWindow::address() const {
	return static_cast<quint64>(reinterpret_cast<quintptr>(this->mHwnd));
}

QString TrackedWindow::addressHex() const { return QString::number(this->address(), 16); }

TrackedWindow* TrackedWindow::owner() const {
	auto* owner = GetWindow(this->mHwnd, GW_OWNER);
	return owner == nullptr ? nullptr : this->tracker->windowFor(owner);
}

void TrackedWindow::refreshIdentity() {
	DWORD pid = 0;
	this->mFrameThreadId = GetWindowThreadProcessId(this->mHwnd, &pid);
	this->mFrameProcessId = pid;

	auto className = windowClass(this->mHwnd);
	this->uwpFrame = className == QString::fromWCharArray(UWP_FRAME_CLASS);

	if (this->uwpFrame) {
		auto* core = FindWindowExW(this->mHwnd, nullptr, UWP_CORE_CLASS, nullptr);
		if (core != nullptr) GetWindowThreadProcessId(core, &pid);
	}

	QString exe;
	auto* process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);

	if (process != nullptr) {
		exe = processImagePath(process);
	}

	auto processName = QFileInfo(exe).fileName();
	if (processName.isEmpty()) processName = processImageNameFromSnapshot(pid);

	auto aumid = shouldQueryWindowPropertyStore(
	                 processName,
	                 className,
	                 [this] { return windowResponding(this->mHwnd); },
	                 system_surface::isShellHostProcess,
	                 system_surface::isShellClass
	             )
	               ? appUserModelIdOf(this->mHwnd)
	               : QString();

	if (process != nullptr) {
		if (aumid.isEmpty()) aumid = appUserModelIdOf(process);
		CloseHandle(process);
	}

	auto appId = aumid;
	if (appId.isEmpty() && !exe.isEmpty()) appId = appIdFromImageName(QFileInfo(exe).fileName());

	// A window with no application id never reaches the task list, so the
	// deferred User Account Control request of consent.exe (a SYSTEM process
	// this one cannot open) had no row to activate and waited forever.
	if (appId.isEmpty()) appId = appIdFromImageName(processName);

	WindowsDesktopEntryBackend::noteWindowExe(appId, exe);

	Qt::beginPropertyUpdateGroup();
	this->bPid = pid;
	this->bExePath = exe;
	this->bAumid = aumid;
	this->bElevated = isMoreElevated(this->mHwnd);
	this->bAppId = appId;
	Qt::endPropertyUpdateGroup();
}

void TrackedWindow::refreshTitle() {
	auto length = GetWindowTextLengthW(this->mHwnd);
	QString title;

	if (length > 0) {
		auto buffer = std::wstring(static_cast<size_t>(length) + 1, L'\0');
		auto copied = GetWindowTextW(this->mHwnd, buffer.data(), length + 1);
		title = QString::fromWCharArray(buffer.data(), copied);
	}

	this->bTitle = title;
}

void TrackedWindow::refreshState() {
	auto minimized = IsIconic(this->mHwnd) != FALSE;
	auto maximized = IsZoomed(this->mHwnd) != FALSE;

	auto* monitor = MonitorFromWindow(this->mHwnd, MONITOR_DEFAULTTONEAREST);
	auto* screen = this->tracker->screenFor(monitor);
	auto rects = monitorRects(monitor);

	RECT frame {};
	auto trace = transition_trace::enabled();
	RECT raw {};
	auto hasFrame = SUCCEEDED(
	    DwmGetWindowAttribute(this->mHwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))
	);
	if (!hasFrame || trace) GetWindowRect(this->mHwnd, &raw);
	if (!hasFrame) frame = raw;

	auto detection = fullscreen_geometry::detect(
	    minimized,
	    maximized,
	    toQRect(frame),
	    rects.monitor,
	    reinterpret_cast<quintptr>(monitor), // NOLINT(performance-no-int-to-ptr)
	    this->fullscreenLatch
	);
	this->fullscreenLatch = detection.latch;
	auto fullscreen = detection.fullscreen;
	// Cloaking is a visibility change, not a fullscreen exit. The tiler uses
	// the fullscreen episode and its latch; consumers that hide the shell use
	// this separate property and never turn a cloak into a tiling exit. A
	// shell cloak belongs to another virtual desktop; an app or inherited
	// cloak hides a window the application itself suspended.
	auto cloak = system_surface::cloakState(this->mHwnd);
	auto cloaked = cloak != system_surface::Cloak::None;
	auto appCloaked = cloak == system_surface::Cloak::App;
	auto style = GetWindowLongPtrW(this->mHwnd, GWL_STYLE);
	auto exStyle = GetWindowLongPtrW(this->mHwnd, GWL_EXSTYLE);
	auto styleChanged = this->styleSnapshot.update(style, exStyle);
	if (trace) {
		auto id = transition_trace::handle(reinterpret_cast<quintptr>(this->mHwnd));
		auto frameRect = toQRect(frame);
		if (!this->traceObserved || style != this->traceStyle || exStyle != this->traceExStyle) {
			QS_TRANSITION_TRACE(
			    "window_style",
			    {{"window", id},
			     {"style", QString::number(static_cast<quintptr>(style), 16)},
			     {"exstyle", QString::number(static_cast<quintptr>(exStyle), 16)}}
			);
		}
		if (!this->traceObserved || frameRect != this->traceRect) {
			QS_TRANSITION_TRACE(
			    "window_rect",
			    {{"window", id},
			     {"frame", transition_trace::rect(frameRect)},
			     {"raw", transition_trace::rect(toQRect(raw))}}
			);
		}
		if (!this->traceObserved || fullscreen != this->bFullscreen.value()) {
			QS_TRANSITION_TRACE(
			    "fullscreen",
			    {{"window", id},
			     {"active", fullscreen},
			     {"cloaked", cloaked},
			     {"app_cloaked", appCloaked},
			     {"initial", !this->traceObserved}}
			);
		}
		this->traceStyle = style;
		this->traceExStyle = exStyle;
		this->traceRect = frameRect;
		this->traceObserved = true;
	}

	Qt::beginPropertyUpdateGroup();
	this->bMinimized = minimized;
	this->bMaximized = maximized;
	this->bFullscreen = fullscreen;
	this->bCloaked = cloaked;
	this->bAppCloaked = appCloaked;
	this->bScreen = screen;

	if (screen != nullptr && rects.valid) {
		auto mapper = ScreenMapper(screen->geometry(), rects.monitor, screen->devicePixelRatio());

		if (!minimized) {
			this->bRect = mapper.toLogical(toQRect(frame));
		} else if (this->bRect.value().isNull()) {
			WINDOWPLACEMENT placement {};
			placement.length = sizeof(placement);
			if (GetWindowPlacement(this->mHwnd, &placement)) {
				this->bRect = mapper.toLogical(toQRect(placement.rcNormalPosition));
			}
		}
	}

	Qt::endPropertyUpdateGroup();
	if (styleChanged) emit this->styleChanged();
}

void TrackedWindow::refreshDesktop(bool askShell) {
	auto* desktops = this->tracker->desktops();
	auto shown = isShown(this->mHwnd);

	if (shown && !askShell && desktops->currentIndex() >= 0) {
		this->bDesktop = static_cast<qint32>(desktops->currentIndex());
		return;
	}

	this->bDesktop = static_cast<qint32>(desktops->windowDesktopIndex(this->mHwnd));
}

bool TrackedWindow::hasCurrentOwner() const {
	DWORD process = 0;
	auto thread = GetWindowThreadProcessId(this->mHwnd, &process);
	return window_action_detail::trackedOwnerMatches(
	    IsWindow(this->mHwnd),
	    process,
	    thread,
	    this->mFrameProcessId,
	    this->mFrameThreadId
	);
}

bool TrackedWindow::ensureCurrentOwner(const QString& action) {
	if (this->hasCurrentOwner()) return true;
	this->reportActionRefused(action, window_action_detail::trackedOwnerFailureReason(false));
	return false;
}

bool TrackedWindow::activate() {
	return this->activateImpl(true, activationSourceForCurrentState());
}

bool TrackedWindow::activateOnCurrentDesktop(ActivationSource source) {
	return this->activateImpl(false, source);
}

bool TrackedWindow::activateImpl(bool switchDesktop, ActivationSource source) {
	if (!this->ensureCurrentOwner(QStringLiteral("activate"))) return false;
	if (switchDesktop) {
		auto* desktops = this->tracker->desktops();
		auto desktop = desktops->windowDesktopIndex(this->mHwnd);

		// switchTo() returns false without switching when the accessor is not
		// loaded, so there is no completion event to wait for here.
		if (desktop != -1 && desktop != desktops->currentIndex()) {
			desktops->switchTo(desktop);
		}
	}

	if (IsIconic(this->mHwnd)) {
		SetLastError(ERROR_SUCCESS);
		auto restored = ShowWindowAsync(this->mHwnd, SW_RESTORE) != FALSE;

		// A minimized window of a higher-integrity process, such as a waiting
		// User Account Control request, refuses the restore. The policy names
		// the one case that may use the taskbar's own switch instead.
		if (minimizedActivation(restored, GetLastError(), source) == MinimizedActivation::TaskbarSwitch)
		{
			SwitchToThisWindow(this->mHwnd, TRUE);
			return true;
		}
	}

	auto* target = GetLastActivePopup(this->mHwnd);
	if (target == nullptr || !IsWindowVisible(target)) target = this->mHwnd;

	// Activation is one request as part of the user's action that starts it, a
	// taskbar click or a window-selector key. That input event is the documented
	// foreground-lock right; a refusal is reported, not retried on a timer after
	// the switch. Only a selector key the hook swallowed has no documented
	// permission, so only that current dispatch may use the accepted escalation.
	if (!requestForegroundWindow(target, source)) {
		qCDebug(logTracker) << "The foreground lock refused activation for" << target;
		return false;
	}
	return true;
}

void TrackedWindow::reportActionRefused(const QString& action, const QString& reason) {
	auto elevated = isMoreElevated(this->mHwnd);
	this->bElevated = elevated;
	this->reportActionRefused(action, reason, elevated);
}

void TrackedWindow::reportActionFailure(const QString& action, DWORD error) {
	auto elevated = isMoreElevated(this->mHwnd);
	if (!window_action_detail::shouldReportFailure(error, elevated)) return;
	this->reportActionRefused(action, window_action_detail::refusalReason(error, elevated));
}

void TrackedWindow::close() {
	if (!this->ensureCurrentOwner(QStringLiteral("close"))) return;
	SetLastError(ERROR_SUCCESS);
	if (PostMessageW(this->mHwnd, WM_CLOSE, 0, 0)) {
		this->clearActionError();
		return;
	}
	auto error = GetLastError();
	if (error == ERROR_ACCESS_DENIED) {
		SetLastError(ERROR_SUCCESS);
		if (PostMessageW(this->mHwnd, WM_SYSCOMMAND, SC_CLOSE, 0)) {
			this->clearActionError();
			return;
		}
		error = GetLastError();
	}
	this->reportActionFailure(QStringLiteral("close"), error);
}

void TrackedWindow::setMinimized(bool minimized) {
	if (!this->ensureCurrentOwner(QStringLiteral("minimize"))) return;
	SetLastError(ERROR_SUCCESS);
	if (PostMessageW(this->mHwnd, WM_SYSCOMMAND, minimized ? SC_MINIMIZE : SC_RESTORE, 0)) {
		this->clearActionError();
		return;
	}
	this->reportActionFailure(
	    minimized ? QStringLiteral("minimize") : QStringLiteral("restore"),
	    GetLastError()
	);
}

void TrackedWindow::setMaximized(bool maximized) {
	if (!this->ensureCurrentOwner(QStringLiteral("maximize"))) return;
	SetLastError(ERROR_SUCCESS);
	if (PostMessageW(this->mHwnd, WM_SYSCOMMAND, maximized ? SC_MAXIMIZE : SC_RESTORE, 0)) {
		this->clearActionError();
		return;
	}
	this->reportActionFailure(
	    maximized ? QStringLiteral("maximize") : QStringLiteral("restore"),
	    GetLastError()
	);
}

void TrackedWindow::setFullscreen(bool fullscreen) {
	this->fullscreenOn(fullscreen ? this->bScreen.value() : nullptr);
}

void TrackedWindow::fullscreenOn(QScreen* screen) {
	if (!this->ensureCurrentOwner(QStringLiteral("fullscreen"))) return;
	if (screen == nullptr) {
		this->fullscreenOps.resetAccessDenied();
		auto release = this->fullscreenOwner.release();
		if (release == fullscreen_ownership::Release::Failed) {
			qCWarning(logTracker) << "Could not restore optional fullscreen for" << this->addressHex();
			auto reason = window_action_detail::fullscreenFailureReason(
			    this->fullscreenOps.accessDenied(),
			    IsWindow(this->mHwnd),
			    isMoreElevated(this->mHwnd)
			);
			if (!reason.isEmpty()) this->reportActionRefused(QStringLiteral("fullscreen"), reason);
			return;
		}
		if (release == fullscreen_ownership::Release::Restored
		    || release == fullscreen_ownership::Release::NotOwned)
			this->clearActionError();
		return;
	}

	if (this->endingTracking) return;
	auto rects = monitorRects(monitorForScreen(screen));
	if (!rects.valid) return;
	auto rect = toRECT(rects.monitor);
	this->fullscreenOps.resetAccessDenied();
	if (this->fullscreenOwner.enter(rect, this->bFullscreen.value())) {
		this->clearActionError();
	} else {
		auto reason = window_action_detail::fullscreenFailureReason(
		    this->fullscreenOps.accessDenied(),
		    IsWindow(this->mHwnd),
		    isMoreElevated(this->mHwnd)
		);
		if (!reason.isEmpty()) this->reportActionRefused(QStringLiteral("fullscreen"), reason);
	}
}

bool TrackedWindow::isTrackedAndOwned() const {
	return this->tracker != nullptr && this->tracker->windowFor(this->mHwnd) == this
	    && this->hasCurrentOwner();
}

bool TrackedWindow::moveToDesktop(
    qsizetype index,
    quint64 existingMoveSequence,
    std::function<void(quint64, GUID)> onConfirmedSuccess,
    std::optional<GUID> requestedTargetId
) {
	const auto actionOrder = this->mActionOrder;
	quint64 moveSequence = existingMoveSequence;
	if (moveSequence != 0) {
		if (actionOrder->latestMoveSequence != moveSequence
		    || actionOrder->lastActionErrorSequence >= moveSequence)
		{
			return false;
		}
	} else {
		moveSequence = this->beginMoveRequest();
	}
	if (!this->isTrackedAndOwned()) {
		if (this->tracker->windowFor(this->mHwnd) == this) {
			this->reportActionRefusedWithSequence(
			    moveSequence,
			    QStringLiteral("move"),
			    qs::hyprland::ipc::moveRefusalReason(QStringLiteral("invalid-window"), false),
			    false
			);
		} else {
			this->tracker->reportActionRefusalWithSequence(
			    moveSequence,
			    QStringLiteral("move"),
			    qs::hyprland::ipc::moveRefusalReason(QStringLiteral("invalid-window"), false),
			    false,
			    actionOrder
			);
		}
		return false;
	}
	quint64 pendingSequence = 0;
	bool pendingRegistered = false;
	auto pendingOutcome = std::make_shared<std::optional<bool>>();
	auto targetDesktop = std::make_shared<GUID>(GUID {});
	QString failureCode;
	QPointer<TrackedWindow> self(this);
	QPointer<WindowTracker> guardedTracker(this->tracker);
	auto finishConfirmed = [self,
	                        actionOrder,
	                        targetDesktop,
	                        onConfirmedSuccess = std::move(onConfirmedSuccess)](
	                           quint64 confirmedSequence
	                       ) {
		if (!self || !self->isTrackedAndOwned()
		    || actionOrder->latestMoveSequence != confirmedSequence)
		{
			return;
		}
		self->refreshDesktop(true);
		if (!self || !self->isTrackedAndOwned()
		    || actionOrder->latestMoveSequence != confirmedSequence)
		{
			return;
		}
		if (onConfirmedSuccess) onConfirmedSuccess(confirmedSequence, *targetDesktop);
	};
	bool abortedBeforeMove = false;
	bool lostWindowDuringRecovery = false;
	const auto accepted = this->tracker->desktops()->moveWindow(
	    this->mHwnd,
	    index,
	    &pendingSequence,
	    &failureCode,
	    [self,
	     guardedTracker,
	     actionOrder,
	     moveSequence,
	     pendingOutcome,
	     finishConfirmed,
	     &pendingRegistered](quint64 sequence) {
		    if (!self || !guardedTracker || sequence == 0) return;
		    if (actionOrder->latestMoveSequence != moveSequence
		        || actionOrder->lastActionErrorSequence >= moveSequence)
		    {
			    return;
		    }
		    guardedTracker->notePendingUserMove(
		        sequence, self.data(), moveSequence, pendingOutcome, finishConfirmed
		    );
		    pendingRegistered = true;
	    },
	    [self, actionOrder, moveSequence, &abortedBeforeMove, &lostWindowDuringRecovery] {
		    if (actionOrder->latestMoveSequence != moveSequence
		        || actionOrder->lastActionErrorSequence >= moveSequence)
		    {
			    abortedBeforeMove = true;
			    return false;
		    }
		    if (!self || !self->isTrackedAndOwned()) {
			    lostWindowDuringRecovery = true;
			    return false;
		    }
		    return true;
	    },
	    targetDesktop.get(),
	    requestedTargetId
	);
	if (abortedBeforeMove) return false;
	if (lostWindowDuringRecovery) {
		failureCode = QStringLiteral("invalid-window");
		if (guardedTracker && guardedTracker->desktops() != nullptr) {
			guardedTracker->desktops()->refuseCommand(QStringLiteral("move"), failureCode);
		}
	}
	if (!self) {
		if (!accepted && guardedTracker && actionOrder->latestMoveSequence == moveSequence
		    && actionOrder->lastActionErrorSequence < moveSequence
		    && guardedTracker->lastActionErrorSequence() < moveSequence)
		{
			guardedTracker->reportActionRefusalWithSequence(
			    moveSequence,
			    QStringLiteral("move"),
			    qs::hyprland::ipc::moveRefusalReason(failureCode, false),
			    false,
			    actionOrder
			);
		}
		return false;
	}
	return this->finishMoveRequest(
	    accepted,
	    pendingSequence,
	    pendingRegistered,
	    *pendingOutcome,
	    failureCode,
	    moveSequence,
	    [](const TrackedWindow* window) { return window->hasCurrentOwner(); },
	    [](HWND hwnd) { return isMoreElevated(hwnd); },
	    finishConfirmed
	);
}

void TrackedWindow::moveTo(const QPoint& logical) {
	if (!this->ensureCurrentOwner(QStringLiteral("move"))) return;
	auto* screen = QGuiApplication::screenAt(logical);
	if (screen == nullptr) screen = this->bScreen.value();
	if (screen == nullptr) return;

	auto rects = monitorRects(monitorForScreen(screen));
	if (!rects.valid) return;

	auto mapper = ScreenMapper(screen->geometry(), rects.monitor, screen->devicePixelRatio());
	auto physical = mapper.toPhysical(logical);

	RECT raw {};
	RECT frame {};
	GetWindowRect(this->mHwnd, &raw);
	if (FAILED(
	        DwmGetWindowAttribute(this->mHwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))
	    ))
	{
		frame = raw;
	}

	SetLastError(ERROR_SUCCESS);
	if (SetWindowPos(
	        this->mHwnd,
	        nullptr,
	        physical.x() - (frame.left - raw.left),
	        physical.y() - (frame.top - raw.top),
	        0,
	        0,
	        SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS
	    ))
	{
		this->clearActionError();
		return;
	}
	this->reportActionFailure(QStringLiteral("move"), GetLastError());
}

namespace {
WindowTracker* trackerInstance = nullptr;
} // namespace


WindowTracker* WindowTracker::instance() {
	static auto* instance = new WindowTracker(); // NOLINT
	return instance;
}

WindowTracker* WindowTracker::instanceIfCreated() { return trackerInstance; }

quint64 WindowTracker::eventSequence() const {
	return gEventSequence.load(std::memory_order_relaxed);
}

WindowTracker::WindowTracker() {
	trackerInstance = this;
	this->mDesktops = VirtualDesktops::instance();

	this->flushTimer.setSingleShot(true);
	QObject::connect(&this->flushTimer, &QTimer::timeout, this, &WindowTracker::flush);

	this->sweepTimer.setInterval(SWEEP_INTERVAL_MS);
	QObject::connect(&this->sweepTimer, &QTimer::timeout, this, [this]() {
		if (this->sweepDestroyed()) {
			this->updateActive();
			emit this->flushed();
		}
	});
	this->sweepTimer.start();

	this->updateScreens();
	QObject::connect(
	    ScreenIdentityRegistry::instance(),
	    &ScreenIdentityRegistry::screenChanged,
	    this,
	    &WindowTracker::onScreensChanged
	);

	if (auto* app = qobject_cast<QGuiApplication*>(QGuiApplication::instance())) {
		// instance() is process-lifetime, so its destructor is not the normal
		// exit path. Release before the application event loop stops.
		QObject::connect(app, &QCoreApplication::aboutToQuit, this, [this]() {
			for (auto* window: this->findChildren<TrackedWindow*>(Qt::FindDirectChildrenOnly)) {
				window->releaseFullscreenOwnership();
			}
		});
		QObject::connect(app, &QGuiApplication::screenAdded, this, &WindowTracker::onScreensChanged);
		QObject::connect(app, &QGuiApplication::screenRemoved, this, [this](QScreen* screen) {
			for (auto* window: this->mWindows) window->forgetScreen(screen);
			this->onScreensChanged();
		});
	}

	QObject::connect(
	    this->mDesktops,
	    &VirtualDesktops::desktopsChanged,
	    this,
	    &WindowTracker::onDesktopsChanged
	);
	QObject::connect(this->mDesktops, &VirtualDesktops::windowDesktopsChanged, this, [this] {
		// Reconsider windows rejected while their first membership query
		// was pending, without enumerating the desktop on every snapshot.
		for (auto hwnd: std::exchange(this->desktopCandidates, {}))
			if (IsWindow(hwnd)) this->candidates.insert(hwnd);
		this->onDesktopsChanged();
	});

	QObject::connect(
	    this->mDesktops,
	    &VirtualDesktops::moveWindowCompleted,
	    this,
	    &WindowTracker::onMoveWindowCompleted
	);

	QObject::connect(this->mDesktops, &VirtualDesktops::currentChanged, this, [this]() {
		for (auto* window: this->mWindows) {
			if (isShown(window->hwnd())) window->refreshDesktop(false);
		}

		this->foregroundDirty = true;
		this->schedule();
	});

	this->startEventThread();

	startup::afterFirstFrame(this, [this]() { this->rescan(); });
}

WindowTracker::~WindowTracker() {
	auto window = gEventTarget.exchange(nullptr);
	if (this->eventThread.joinable()) {
		SetEvent(this->eventThreadStop);
		this->eventThread.join();
	}
	if (this->eventThreadStop != nullptr) CloseHandle(this->eventThreadStop);
	if (window != nullptr) DestroyWindow(window);
	{
		auto lock = std::lock_guard(gEventMutex);
		gEvents.clear();
		gTracked.clear();
	}
	gEventWakePending.store(false);
	for (auto* window: this->findChildren<TrackedWindow*>(Qt::FindDirectChildrenOnly)) {
		window->releaseFullscreenOwnership();
	}
	if (trackerInstance == this) trackerInstance = nullptr;
}

void WindowTracker::startEventThread() {
	WNDCLASSW wndClass {};
	wndClass.lpfnWndProc = &eventWindowProc;
	wndClass.hInstance = GetModuleHandleW(nullptr);
	wndClass.lpszClassName = EVENT_WINDOW_CLASS;
	RegisterClassW(&wndClass);

	auto* window = CreateWindowExW(
	    0,
	    EVENT_WINDOW_CLASS,
	    L"",
	    0,
	    0,
	    0,
	    0,
	    0,
	    HWND_MESSAGE,
	    nullptr,
	    wndClass.hInstance,
	    nullptr
	);

	if (window == nullptr) {
		qCWarning(logTracker) << "Failed to create the event window, windows won't be tracked live.";
		return;
	}

	this->eventThreadStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (this->eventThreadStop != nullptr) {
		gEventTarget.store(window);
		try {
			this->eventThread = std::thread(&eventThreadMain, this->eventThreadStop);
			return;
		} catch (...) {
			gEventTarget.store(nullptr);
			CloseHandle(this->eventThreadStop);
			this->eventThreadStop = nullptr;
		}
	}
	DestroyWindow(window);
	qCWarning(
	    logTracker
	) << "Failed to start the window event thread, windows won't be tracked live.";
}

void WindowTracker::drainEvents() {
	gEventWakePending.store(false);

	auto events = std::move(this->spareEvents);
	events.clear();

	{
		auto lock = std::lock_guard(gEventMutex);
		events.swap(gEvents);
	}

	for (const auto& e: events) this->onEvent(e.event, e.hwnd, e.time, e.sequence);

	events.clear();
	this->spareEvents = std::move(events);
}

void WindowTracker::onEvent(DWORD event, HWND hwnd, DWORD time, quint64 sequence) {
	auto tracked = this->byHwnd.contains(hwnd);

	switch (event) {
	case EVENT_SYSTEM_FOREGROUND:
		QS_TRANSITION_TRACE(
		    "foreground",
		    {{"window", transition_trace::handle(reinterpret_cast<quintptr>(hwnd))},
		     {"eventTimeMs", static_cast<qint64>(time)}}
		);
		this->foregroundDirty = true;
		if (!tracked) this->candidates.insert(hwnd);
		emit this->foregroundChanged(hwnd, time);
		emit this->foregroundEvent(hwnd, time, sequence);
		break;
	case EVENT_OBJECT_REORDER:
		if (hwnd == GetDesktopWindow()) {
			// Do not make the desktop a toplevel or dirty every application's
			// geometry just because a different application was raised.
			emit this->stackingChanged();
			return;
		}
		[[fallthrough]];
	case EVENT_OBJECT_LOCATIONCHANGE:
	case EVENT_OBJECT_STATECHANGE:
		if (!tracked) return;
		this->dirty[hwnd].state = true;

		if (this->moving.contains(hwnd)) {
			// The tiler previews a drop from this; the refresh below stays coalesced.
			if (event == EVENT_OBJECT_LOCATIONCHANGE) {
				emit this->movingLocationChanged(this->byHwnd.value(hwnd));
			}
			if (!this->flushTimer.isActive()) this->flushTimer.start(MOVING_FLUSH_MS);
			return;
		}
		break;
	case EVENT_OBJECT_DESTROY:
	case EVENT_OBJECT_HIDE:
		if (!tracked) return;
		this->dirty[hwnd].eligibility = true;
		break;
	case EVENT_OBJECT_SHOW:
		if (tracked) {
			this->dirty[hwnd].eligibility = true;
		} else if (this->isEligible(hwnd)) {
			// Publish before the foreground event in this batch can change FocusMonitor.
			this->addWindow(hwnd);
			if (hwnd == GetForegroundWindow()) this->foregroundDirty = true;
		} else {
			this->candidates.insert(hwnd);
		}
		break;
	case EVENT_OBJECT_NAMECHANGE:
		if (tracked) {
			// A name change never re-runs the style or eligibility checks: a
			// transient style during fullscreen or maximise would drop the window
			// and its tiling state. flush() asks only the title-selector question.
			this->dirty[hwnd].title = true;
		} else {
			this->candidates.insert(hwnd);
		}
		// The observer behind the shell's active-window display has no polling.
		// It listens to the same hook and needs this one extra notification.
		if (hwnd == GetForegroundWindow()
		    || (this->mActive != nullptr && this->mActive->hwnd() == hwnd))
		{
			emit this->foregroundNameChanged(hwnd);
		}
		break;
	case EVENT_OBJECT_CLOAKED:
	case EVENT_OBJECT_UNCLOAKED:
		this->mDesktops->noteCloakChange();
		this->foregroundDirty = true;
		if (tracked) {
			auto& d = this->dirty[hwnd];
			d.eligibility = true;
			d.desktop = true;
			if (event == EVENT_OBJECT_CLOAKED) d.askShell = true;
			d.state = true;
		} else {
			this->candidates.insert(hwnd);
		}
		break;
	case EVENT_SYSTEM_MINIMIZESTART:
	case EVENT_SYSTEM_MINIMIZEEND:
		if (tracked) this->dirty[hwnd].state = true;
		else this->candidates.insert(hwnd);
		break;
	case EVENT_SYSTEM_MOVESIZESTART:
	case EVENT_SYSTEM_MOVESIZEEND:
		if (tracked) {
			this->moveSize(
			    hwnd, event == EVENT_SYSTEM_MOVESIZESTART, MoveSizeOperation::Inferred
			);
		}
		return;
	default: return;
	}

	this->schedule();
}

void WindowTracker::moveSize(HWND hwnd, bool started, MoveSizeOperation operation) {
	auto* window = this->byHwnd.value(hwnd);
	if (window == nullptr) return;
	this->dirty[hwnd].state = true;

	if (started) {
		this->moving.insert(hwnd);
		emit this->moveSizeStarted(window, operation);
	} else {
		this->moving.remove(hwnd);
		emit this->moveSizeEnded(window);
	}

	this->schedule();
}

void WindowTracker::noteMoveSize(HWND hwnd, bool started, MoveSizeOperation operation) {
	// Synthetic move-size event, not queued and never a foreground event.
	this->moveSize(hwnd, started, operation);
}

void WindowTracker::schedule() {
	if (!this->flushTimer.isActive() || this->flushTimer.interval() != 0) this->flushTimer.start(0);
}

void WindowTracker::flush() {
	auto candidates = std::move(this->candidates);
	this->candidates.clear();

	for (auto* hwnd: candidates) {
		if (!this->byHwnd.contains(hwnd) && this->isEligible(hwnd)) {
			this->addWindow(hwnd);
			if (hwnd == GetForegroundWindow()) this->foregroundDirty = true;
		}
	}

	auto dirty = std::move(this->dirty);
	this->dirty.clear();

	for (auto iter = dirty.constBegin(); iter != dirty.constEnd(); ++iter) {
		auto* window = this->byHwnd.value(iter.key());
		if (window == nullptr) continue;

		const auto& d = iter.value();

		if (d.eligibility && !this->isEligible(iter.key())) {
			this->removeWindow(window);
			continue;
		}

		// A tracked window did not match a title selector when it was added, so a
		// match now is a new match. Once the title stops matching, the window
		// returns through the candidate path (an untracked name change).
		if (d.title && system_surface::extraShellSurfaceRulesUseTitles()
		    && system_surface::titleChangeMakesShellSurface(system_surface::windowTitle(iter.key())))
		{
			this->removeWindow(window);
			continue;
		}

		Qt::beginPropertyUpdateGroup();
		if (d.title) window->refreshTitle();
		if (d.state) window->refreshState();
		if (d.desktop) window->refreshDesktop(d.askShell);
		if (d.desktop && window->uwpFrame) window->refreshIdentity();
		Qt::endPropertyUpdateGroup();
	}

	if (this->foregroundDirty) {
		this->foregroundDirty = false;
		this->sweepDestroyed();
		this->updateActive();
	}

	emit this->flushed();
}

bool WindowTracker::sweepDestroyed() {
	auto removed = false;

	for (auto* window: QList(this->mWindows)) {
		if (!IsWindow(window->hwnd())) {
			this->removeWindow(window);
			removed = true;
		}
	}

	return removed;
}

bool WindowTracker::isEligible(HWND hwnd) const {
	if (hwnd == nullptr || !IsWindow(hwnd)) return false;

	auto identity = system_surface::observe(hwnd);
	if (!identity.visible || !identity.root || identity.child) return false;
	if (!system_surface::isTaskListWindow(identity)) return false;

	if (!identity.appWindow) {
		HWND walk = nullptr;
		auto* next = GetAncestor(hwnd, GA_ROOTOWNER);

		while (next != walk) {
			walk = next;
			next = GetLastActivePopup(walk);
			if (IsWindowVisible(next)) break;
		}

		if (walk != hwnd) return false;
	}

	if (system_surface::isShellSurface(identity)) return false;
	if (!identity.hasTitle) return false;
	// A window that is already tracked keeps its fullscreen episode and tile
	// through a cloak change. Cloaked windows are never added to the task
	// model; the shell and foreground consumers use cloaked()/isShown instead.
	if (identity.cloaked && this->mDesktops->isWindowOnCurrent(hwnd) && !this->byHwnd.contains(hwnd))
	{
		this->desktopCandidates.insert(hwnd);
		return false;
	}

	return true;
}

void WindowTracker::addWindow(HWND hwnd) {
	auto* window = new TrackedWindow(this, hwnd);

	Qt::beginPropertyUpdateGroup();
	window->refreshIdentity();
	window->refreshTitle();
	window->refreshState();
	window->refreshDesktop(false);
	Qt::endPropertyUpdateGroup();

	this->mWindows.append(window);
	this->byHwnd.insert(hwnd, window);

	{
		auto lock = std::lock_guard(gEventMutex);
		gTracked.insert(hwnd);
	}

	qCDebug(logTracker) << "Tracking" << window->addressHex() << qs::windows::logId(window->appId());
	emit this->windowAdded(window);
}

void WindowTracker::removeWindow(TrackedWindow* window) {
	qCDebug(logTracker) << "Dropping" << window->addressHex();
	// Do this before callbacks and deleteLater(), including hide/eligibility
	// removal while the native window is still alive.
	window->releaseFullscreenOwnership();

	this->mWindows.removeOne(window);
	this->byHwnd.remove(window->hwnd());
	this->moving.remove(window->hwnd());

	{
		auto lock = std::lock_guard(gEventMutex);
		gTracked.erase(window->hwnd());
	}

	if (this->mActive == window) this->setActive(nullptr);

	emit this->windowRemoved(window);
	emit window->closed();
	window->deleteLater();
}

void WindowTracker::updateActive() {
	auto* foreground = GetForegroundWindow();

	if (foreground == nullptr) {
		this->setActive(nullptr);
		return;
	}

	auto* window = this->byHwnd.value(foreground);

	if (window == nullptr) {
		auto identity = system_surface::observe(foreground);

		if (system_surface::isShellSurface(identity)) {
			QS_TRANSITION_TRACE(
			    "foreground_shell",
			    {{"window", transition_trace::handle(reinterpret_cast<quintptr>(foreground))},
			     {"class", identity.windowClass},
			     {"desktop", system_surface::isDesktopSurface(identity)}}
			);
			// The task switcher, Task View, Start/Search and the foreground
			// staging windows are shell overlays, not applications. Keeping the
			// last application through them avoids the active-window churn that
			// closes and reopens shell UI while Alt is held. The desktop itself
			// does mean that no application is focused.
			if (system_surface::isDesktopSurface(identity)) {
				this->setActive(nullptr);
			} else if (this->mActive != nullptr && !isShown(this->mActive->hwnd())) {
				this->setActive(nullptr);
			}

			return;
		}
	}

	if (window == nullptr && isOwnProcessWindow(foreground) && !this->isEligible(foreground)) {
		if (this->mActive != nullptr && !isShown(this->mActive->hwnd())) this->setActive(nullptr);
		return;
	}

	if (window == nullptr && this->isEligible(foreground)) {
		this->addWindow(foreground);
		window = this->byHwnd.value(foreground);
	}

	if (window != nullptr && !isShown(foreground)) {
		qCDebug(logTracker) << "Foreground" << window->addressHex() << "is on another desktop";
		window = nullptr;
	}

	this->setActive(window);
}

void WindowTracker::refreshForeground() {
	this->foregroundDirty = true;
	this->schedule();
}

void WindowTracker::setActive(TrackedWindow* window) {
	if (window == this->mActive) return;
	QS_TRANSITION_TRACE(
	    "focus",
	    {{"window",
	      transition_trace::handle(window ? reinterpret_cast<quintptr>(window->hwnd()) : 0)}}
	);

	Qt::beginPropertyUpdateGroup();
	if (this->mActive != nullptr) this->mActive->bActivated = false;
	this->mActive = window;
	if (window != nullptr) window->bActivated = true;
	Qt::endPropertyUpdateGroup();

	emit this->activeWindowChanged();
}

void WindowTracker::rescan() {
	QSet<HWND> seen;

	EnumWindows(
	    [](HWND hwnd, LPARAM param) -> BOOL {
		    auto* seen = reinterpret_cast<QSet<HWND>*>(param); // NOLINT(performance-no-int-to-ptr)
		    seen->insert(hwnd);
		    return TRUE;
	    },
	    reinterpret_cast<LPARAM>(&seen)
	);

	for (auto* window: QList(this->mWindows)) {
		if (!seen.contains(window->hwnd()) || !this->isEligible(window->hwnd())) {
			this->removeWindow(window);
		}
	}

	for (auto* hwnd: seen) {
		if (!this->byHwnd.contains(hwnd) && this->isEligible(hwnd)) this->addWindow(hwnd);
	}

	this->updateActive();
	emit this->flushed();
}

QScreen* WindowTracker::screenFor(HMONITOR monitor) const {
	return this->screensByMonitor.value(monitor);
}

qsizetype WindowTracker::screenIndex(QScreen* screen) {
	return QGuiApplication::screens().indexOf(screen);
}

void WindowTracker::updateScreens() {
	this->screensByMonitor.clear();

	for (auto* screen: QGuiApplication::screens()) {
		auto* monitor = monitorForScreen(screen);
		if (monitor != nullptr) this->screensByMonitor.insert(monitor, screen);
	}
}

void TrackedWindow::forgetScreen(QScreen* screen) {
	if (this->bScreen.value() == screen) this->bScreen = nullptr;
}

void WindowTracker::onScreensChanged() {
	this->updateScreens();
	for (auto* window: this->mWindows) this->dirty[window->hwnd()].state = true;
	this->schedule();
}

void WindowTracker::onMoveWindowCompleted(
    quint64 sequence,
    quintptr rawHwnd,
    bool succeeded,
    const QString& code
) {
	this->completePendingUserMove(
	    sequence,
	    rawHwnd,
	    succeeded,
	    code,
	    [](const TrackedWindow* window) { return window->hasCurrentOwner(); },
	    [](HWND hwnd) { return isMoreElevated(hwnd); }
	);
}

void WindowTracker::onDesktopsChanged() {
	for (auto* window: this->mWindows) this->dirty[window->hwnd()].desktop = true;
	this->schedule();
}

} // namespace qs::windows
