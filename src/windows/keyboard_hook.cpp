#include "keyboard_hook.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include <qcoreapplication.h>
#include <qlogging.h>
#include <qloggingcategory.h>
#include <qpointer.h>
#include <qtimer.h>
#include <windows.h>
#include <wtsapi32.h>

#include "input_mask.hpp"
#include "input_timing.hpp"
#include "util.hpp"

#ifdef QS_ELEVATED_HELPER_CLIENT
#include "elevated_helper/client.hpp"
#endif

namespace qs::windows::hotkeys {

namespace {

namespace input_timing = qs::windows::input_timing;

Q_LOGGING_CATEGORY(logKeyboardHook, "quickshell.windows.hotkeys", QtInfoMsg);

SRWLOCK gSnapshotLock = SRWLOCK_INIT; // NOLINT
std::shared_ptr<const HookSnapshot> gSnapshot; // NOLINT

std::shared_ptr<const HookSnapshot> routingSnapshot() {
	AcquireSRWLockShared(&gSnapshotLock);
	auto snapshot = gSnapshot;
	ReleaseSRWLockShared(&gSnapshotLock);
	return snapshot;
}

// A configuration publish must never hold up the low-level hook. Keep the
// snapshot pinned without refcounting or freeing it on the callback thread.
struct HookRoutingRead {
	bool locked = TryAcquireSRWLockShared(&gSnapshotLock) != FALSE;
	~HookRoutingRead() { release(); }
	const HookSnapshot* get() const { return locked ? gSnapshot.get() : nullptr; }
	void release() {
		if (std::exchange(locked, false)) ReleaseSRWLockShared(&gSnapshotLock);
	}
};
std::atomic<HWND> gTarget = nullptr;                         // NOLINT
std::atomic<UINT> gMessageBase = 0;                          // NOLINT
std::atomic<DWORD> gThreadId = 0;                            // NOLINT
std::atomic<bool> gStopRequested = false;                    // NOLINT
std::atomic<bool> gFailed = false;                           // NOLINT
std::atomic<bool> gSuppressLoneSuperTap = false; // NOLINT
std::atomic<bool (*)()> gEscapeFilter = nullptr; // NOLINT
std::atomic<void (*)()> gSuperPressed = nullptr; // NOLINT

using hookwatch::detail::keyboardHookState;
using hookwatch::detail::mouseHookState;

std::thread* gThread = nullptr; // NOLINT
std::atomic<uint64_t> gHookGeneration = 1; // NOLINT
std::atomic<bool> gHookGenerationLive = false;     // NOLINT
thread_local uint64_t tHookGeneration = 0;         // NOLINT

struct HeldKey {
	uint32_t id = 0;
	uint32_t serial = 0;
	DWORD lastTime = 0;
	bool active = false;
	bool super = false;
};

std::array<HeldKey, 256> gHeld {}; // NOLINT
bool gMaskHeld[256] = {};          // NOLINT
uint8_t gTapCandidate = 0;         // NOLINT
DWORD gTapStart = 0;               // NOLINT
uint8_t gHoldActive = 0;           // NOLINT
// A Super chord was swallowed since the Windows key went down. If an earlier
// native chord exposed Win-down, keep the legacy masked-release fallback.
bool gSuperChordConsumed = false; // NOLINT
bool gEscapeClaimed = false; // NOLINT
TaskbarShortcutFilter gTaskbarFilter; // NOLINT
UINT_PTR gWinLeaseTimer = 0;          // NOLINT
// Suppressed Win downs do not update GetAsyncKeyState. Keep the two sides
// separately, and publish only the physical hold for the mouse hook.
struct WinKey {
	bool down = false;
	bool forwarded = false;
	// The hook swallowed this down, so its repeat and release belong to the
	// hook as well. A down that passed through must pass its release too.
	bool consumed = false;
	// This down bypassed routing. A change of foreground cannot turn its
	// repeat, chord or release into a hook-owned gesture.
	bool bypassed = false;
	DWORD lastTime = 0;
	uint64_t pressTick = 0;
};
std::array<WinKey, 2> gWin {}; // NOLINT
// Publish hook-observed presses to the mouse thread. A bypassed down can
// qualify for a drag, but never for hook bind routing.
constexpr uint64_t WIN_PRESS_SWALLOWED = 1;
constexpr uint64_t WIN_PRESS_BYPASSED = 2;
constexpr int WIN_PRESS_FLAG_BITS = 2;
std::array<std::atomic<uint64_t>, 2> gWinPress {}; // NOLINT
std::atomic<uint64_t> gWinGapTick = 0; // NOLINT
uint64_t gAppliedWinGap = 0; // NOLINT
bool gReplayed[256] = {}; // NOLINT

// Set only while a caller waits for physical keys to come up. Posting every
// transition lets that caller see the release that matters and cancel on new
// input without a second hook or a polling loop.
std::atomic<HWND> gInputObserver = nullptr; // NOLINT
std::atomic<UINT> gInputObserverMessage = 0; // NOLINT
std::atomic<UINT> gInputObserverResetMessage = 0; // NOLINT
// Physical state as the hook sees it, including keys it swallows before
// Windows updates GetAsyncKeyState (the Win key and a hook-backed chord key).
// `gPhysicalSwallowed` marks a down the hook consumed, so reconciliation must
// leave it to the hook's own release instead of trusting the system state.
std::atomic<bool> gPhysicalDown[256] {}; // NOLINT
bool gPhysicalSwallowed[256] = {};       // NOLINT

// The hook thread's queue is the serialization point for physical state: a
// snapshot and its observer subscription are both taken there, so a release
// cannot slip between them.
constexpr UINT WM_QS_ARM_OBSERVER = WM_APP + 0x40;
constexpr UINT WM_QS_REFRESH_FOREGROUND = WM_APP + 0x41;
constexpr UINT WM_QS_RECONCILE_WIN = WM_APP + 0x42;
constexpr DWORD HOOK_START_TIMEOUT_MS = 5000;
constexpr DWORD HOOK_STOP_TIMEOUT_MS = 250;
constexpr DWORD OBSERVER_TIMEOUT_MS = 250;

struct InputObserverRequest {
	enum class State { Pending, Armed, Cancelled };
	~InputObserverRequest() { if (this->done != nullptr) CloseHandle(this->done); }
	HWND target = nullptr;
	UINT keyMessage = 0;
	UINT resetMessage = 0;
	HANDLE done = nullptr;
	std::vector<uint8_t> keys;
	std::atomic<State> state = State::Pending;
};
std::atomic<std::shared_ptr<InputObserverRequest>> gObserverRequest; // NOLINT

enum class ForegroundIntegrity { Unknown, KnownAllowed, KnownBlocked };

struct ForegroundIdentity {
	HWND hwnd = nullptr;
	DWORD pid = 0;
	DWORD tid = 0;

	bool operator==(const ForegroundIdentity&) const = default;
};

ForegroundIdentity identifyForeground(HWND hwnd) {
	if (hwnd == nullptr) return {};
	DWORD pid = 0;
	const auto tid = GetWindowThreadProcessId(hwnd, &pid);
	return {.hwnd = hwnd, .pid = pid, .tid = tid};
}

struct ForegroundValidation {
	ForegroundIdentity window;
	ForegroundIntegrity integrity = ForegroundIntegrity::Unknown;
	// Keep the process object alive while a reader uses the entry. Windows
	// cannot recycle its PID as long as there is an open handle to the object.
	std::shared_ptr<void> process;
};

// The integrity worker is the sole writer. It prepares the back slot and
// publishes it only when complete. Readers pin the active slot without
// waiting; process handles are acquired and released on the worker, not here.
class ForegroundIntegrityPublication {
public:
	static constexpr size_t CAPACITY = 8;

	void publish(uint64_t epoch, ForegroundValidation validation = {}) {
		auto active = this->active.load();
		auto& previous = this->buffers[active];
		auto& back = this->buffers[1 - active];
		AcquireSRWLockExclusive(&back.lock);
		back.epoch = epoch;
		back.entries = {};
		if (validation.window.pid != 0) {
			back.entries[0] = std::move(validation);
			if (previous.epoch == epoch) {
				size_t next = 1;
				const auto& current = back.entries[0].window;
				for (const auto& entry: previous.entries) {
					if (next == CAPACITY || entry.window.pid == 0) break;
					if (entry.window.pid == current.pid || entry.window.hwnd == current.hwnd)
						continue;
					back.entries[next++] = entry;
				}
			}
		}
		ReleaseSRWLockExclusive(&back.lock);
		this->active.store(1 - active);
	}

	[[nodiscard]] ForegroundIntegrity lookup(ForegroundIdentity window, uint64_t epoch) {
		for (int attempt = 0; attempt < 2; ++attempt) {
			auto active = this->active.load();
			auto& slot = this->buffers[active];
			if (!TryAcquireSRWLockShared(&slot.lock)) continue;
			if (this->active.load() != active) {
				ReleaseSRWLockShared(&slot.lock);
				continue;
			}
			auto integrity = ForegroundIntegrity::Unknown;
			if (slot.epoch == epoch) {
				for (const auto& entry: slot.entries) {
					if (entry.window.pid == 0) break;
					if (entry.window.pid != window.pid) continue;
					if (entry.process != nullptr) {
						// No OpenProcess or token query here. A zero timeout
						// observes exit without waiting for the process.
						if (WaitForSingleObject(entry.process.get(), 0) == WAIT_TIMEOUT)
							integrity = entry.integrity;
					} else if (entry.window == window) {
						// An inaccessible process can only publish a denial,
						// and only for the window the worker actually sampled.
						integrity = ForegroundIntegrity::KnownBlocked;
					}
					break;
				}
			}
			ReleaseSRWLockShared(&slot.lock);
			return integrity;
		}
		return ForegroundIntegrity::Unknown;
	}

private:
	struct Slot {
		SRWLOCK lock = SRWLOCK_INIT;
		uint64_t epoch = 0;
		std::array<ForegroundValidation, CAPACITY> entries;
	};
	std::array<Slot, 2> buffers {};
	std::atomic<unsigned int> active = 0;
};

ForegroundIntegrityPublication gForegroundIntegrity; // NOLINT
std::atomic<uint64_t> gForegroundEpoch = 1; // NOLINT

std::thread* gForegroundThread = nullptr;                // NOLINT
std::atomic<DWORD> gForegroundThreadId = 0;              // NOLINT
std::atomic<HANDLE> gForegroundReadyEvent = nullptr;     // NOLINT
std::atomic<HANDLE> gForegroundExitEvent = nullptr;      // NOLINT
std::atomic<bool> gForegroundStopRequested = false;     // NOLINT
std::atomic<bool> gForegroundRunning = false;           // NOLINT
constexpr DWORD FOREGROUND_WORKER_START_TIMEOUT_MS = 1000;
constexpr DWORD FOREGROUND_WORKER_STOP_TIMEOUT_MS = 2000;
bool gInputHooksQuitting = false;                       // NOLINT

bool startForegroundIntegrityWorker();
void stopForegroundIntegrityWorker(DWORD timeout = FOREGROUND_WORKER_STOP_TIMEOUT_MS);
void stopHookThread(bool notifyReset = false);
void restartKeyboardHookThread();
bool inputDesktopIsForeign();
bool isHiddenFromUs(HWND hwnd);
ForegroundIntegrity foregroundIntegrity(ForegroundIdentity window, uint64_t epoch);
bool foregroundAllowsReplay(HWND ownForeground = nullptr);

constexpr int HOOK_WATCHDOG_INTERVAL_MS = 2000;
constexpr uint64_t HOOK_STALE_INPUT_MS = 1500;
constexpr uint64_t HOOK_MAX_RETRY_MS = 16000;
constexpr uint64_t HOOK_UNMATCHED_GRACE_MS = HOOK_WATCHDOG_INTERVAL_MS;
constexpr int SESSION_SETTLE_MS = 500;
constexpr auto HOOK_MONITOR_CLASS = L"QuickshellLowLevelHookMonitor";

[[nodiscard]] constexpr bool hookMissedInput(uint64_t rawTick, uint64_t callbackTick, uint64_t installTick) {
	return rawTick > installTick && rawTick > callbackTick && rawTick - callbackTick > HOOK_STALE_INPUT_MS;
}

// GetMessageTime is a 32-bit tick. Choose the 64-bit tick closest to now so
// queued input keeps its original timestamp across a zero crossing.
[[nodiscard]] constexpr uint64_t tick64FromMessageTime(DWORD messageTime, uint64_t now) {
	const auto delta = static_cast<int32_t>(messageTime - static_cast<DWORD>(now));
	return static_cast<uint64_t>(static_cast<int64_t>(now) + delta);
}

void noteWinInputGap(uint64_t tick) {
	auto previous = gWinGapTick.load();
	while (previous < tick && !gWinGapTick.compare_exchange_strong(previous, tick)) {}
	if (previous >= tick) return;
	// A silently removed hook can still have a live message pump. Wake it
	// so its holds and observer catch up even if no more callbacks arrive.
	if (const auto thread = gThreadId.load(); thread != 0)
		PostThreadMessageW(thread, WM_QS_RECONCILE_WIN, 0, 0);
}

enum class WinHistoryEvent : uint64_t {
	LeftDown = 1,
	LeftUp,
	RightDown,
	RightUp,
	ChordDown,
	LeftMaskedUp,
	RightMaskedUp,
};

// KBDLLHOOKSTRUCT::time and GetMessageTime use the same input tick. Keep
// recent edges rather than just the last one: the GUI may dequeue an older
// Win message after the hook has processed more input.
std::array<std::atomic<uint64_t>, 32> gWinHistory {}; // NOLINT
constexpr int WIN_HISTORY_EVENT_BITS = 3;
constexpr uint64_t WIN_HISTORY_EVENT_MASK = (1ULL << WIN_HISTORY_EVENT_BITS) - 1;

WinHistoryEvent winEdge(WPARAM vk, bool up) {
	if (vk == VK_LWIN) return up ? WinHistoryEvent::LeftUp : WinHistoryEvent::LeftDown;
	return up ? WinHistoryEvent::RightUp : WinHistoryEvent::RightDown;
}

WinHistoryEvent maskedWinUp(WPARAM vk) {
	return vk == VK_LWIN ? WinHistoryEvent::LeftMaskedUp : WinHistoryEvent::RightMaskedUp;
}

uint64_t winHistoryStamp(uint64_t tick, WinHistoryEvent event) {
	return (tick << WIN_HISTORY_EVENT_BITS) | static_cast<uint64_t>(event);
}

void recordWinHistory(DWORD time, WinHistoryEvent event) {
	static thread_local size_t next = 0;
	const auto tick = tick64FromMessageTime(time, GetTickCount64());
	gWinHistory[next++ % gWinHistory.size()].store(winHistoryStamp(tick, event), std::memory_order_release);
}

bool hookSawWinEvent(WinHistoryEvent event, uint64_t tick) {
	const auto stamp = winHistoryStamp(tick, event);
	return std::ranges::any_of(gWinHistory, [stamp](const auto& entry) {
		return entry.load(std::memory_order_acquire) == stamp;
	});
}

bool hookSawChord(WPARAM tapKey, uint64_t downTick, uint64_t upTick) {
	const auto otherWinDown = winEdge(tapKey == VK_LWIN ? VK_RWIN : VK_LWIN, false);
	return std::ranges::any_of(gWinHistory, [=](const auto& entry) {
		const auto stamp = entry.load(std::memory_order_acquire);
		const auto event = static_cast<WinHistoryEvent>(stamp & WIN_HISTORY_EVENT_MASK);
		const auto tick = stamp >> WIN_HISTORY_EVENT_BITS;
		return (event == WinHistoryEvent::ChordDown || event == otherWinDown)
		    && downTick <= tick && tick <= upTick;
	});
}

[[nodiscard]] constexpr bool sessionConnectedAfterEvent(bool connected, WPARAM event) {
	if (event == WTS_CONSOLE_DISCONNECT || event == WTS_REMOTE_DISCONNECT) return false;
	if (event == WTS_CONSOLE_CONNECT || event == WTS_REMOTE_CONNECT) return true;
	return connected;
}

[[nodiscard]] constexpr bool sessionLockedAfterEvent(bool locked, WPARAM event) {
	if (event == WTS_SESSION_LOCK) return true;
	if (event == WTS_SESSION_UNLOCK) return false;
	return locked;
}

struct SessionSnapshot {
	bool connected = false;
	bool locked = true;
	bool lockKnown = false;
};

[[nodiscard]] constexpr SessionSnapshot sessionSnapshotFromInfoEx(const WTSINFOEX_LEVEL1_W& info) {
	const auto lockKnown = info.SessionFlags == WTS_SESSIONSTATE_LOCK
	                    || info.SessionFlags == WTS_SESSIONSTATE_UNLOCK;
	return {
	    .connected = info.SessionState == WTSActive,
	    // Treat unknown as locked so recovery stays fail-closed until the
	    // session is explicitly usable.
	    .locked = info.SessionFlags != WTS_SESSIONSTATE_UNLOCK,
	    .lockKnown = lockKnown,
	};
}

[[nodiscard]] constexpr bool sessionRecoveryTriggerEvent(WPARAM event) {
	return event == WTS_SESSION_UNLOCK || event == WTS_CONSOLE_CONNECT || event == WTS_REMOTE_CONNECT;
}

struct SessionNotificationState {
	bool registered = false;
	bool connected = false;
	bool locked = true;
	bool connectKnown = false;
	bool lockKnown = false;
	bool snapshotObserved = false;
	bool recoveryTriggerPending = false;

	[[nodiscard]] bool safe() const {
		return this->complete() && this->connected && !this->locked && !this->recoveryTriggerPending;
	}

	[[nodiscard]] bool complete() const { return this->connectKnown && this->lockKnown; }

	void markUnknown() {
		this->connectKnown = false;
		this->lockKnown = false;
	}

	bool applyEvent(WPARAM event) {
		const auto trigger = sessionRecoveryTriggerEvent(event);
		// Notifications can arrive between failed queries. They are enough
		// to request recovery but cannot replace a complete snapshot.
		if (!this->complete() || this->recoveryTriggerPending) {
			this->recoveryTriggerPending |= trigger;
			return false;
		}
		this->connected = sessionConnectedAfterEvent(this->connected, event);
		this->locked = sessionLockedAfterEvent(this->locked, event);
		return trigger && this->safe();
	}

	bool applySnapshot(const SessionSnapshot& snapshot) {
		const auto wasObserved = this->snapshotObserved;
		const auto wasSafe = this->connected && !this->locked;
		this->connected = snapshot.connected;
		this->locked = snapshot.locked;
		this->connectKnown = true;
		this->lockKnown = snapshot.lockKnown;
		this->snapshotObserved = true;
		if (!this->complete() || !this->connected || this->locked) return false;
		const auto triggered = std::exchange(this->recoveryTriggerPending, false);
		return triggered || (wasObserved && !wasSafe);
	}

	// Registration is retried until Remote Desktop Services can accept it. While
	// notifications or parts of the session state are unavailable, every poll
	// needs a fresh snapshot because changes cannot arrive as messages.
	bool poll(auto&& tryRegister, auto&& querySnapshot) {
		auto registeredNow = false;
		if (!this->registered) {
			this->registered = tryRegister();
			registeredNow = this->registered;
		}
		// A successful retry still needs an immediate snapshot. Unknown lock
		// state and latched recovery triggers also keep polling alive.
		if (this->registered && this->complete() && !this->recoveryTriggerPending && !registeredNow)
			return false;

		SessionSnapshot snapshot;
		if (!querySnapshot(snapshot)) {
			this->markUnknown();
			return false;
		}
		return this->applySnapshot(snapshot);
	}
};

enum class ForegroundOwner { External, OwnWindow };
enum class RecoveryDevice { Keyboard, Mouse };

ForegroundOwner foregroundOwner(ForegroundIdentity window) {
	return window.pid == GetCurrentProcessId() ? ForegroundOwner::OwnWindow
	                                           : ForegroundOwner::External;
}

struct HookRecovery {
	uint64_t rawTick = 0;
	uint64_t unmatchedSince = 0;
	uint64_t unmatchedCallbackTick = 0;
	uint64_t nextAttempt = 0;
	uint64_t retryDelay = HOOK_WATCHDOG_INTERVAL_MS;
	ForegroundOwner rawOwner = ForegroundOwner::External;
	bool sessionPending = false;
	bool ownBypassReported = false;

	void clearUnmatched() {
		this->unmatchedSince = 0;
		this->unmatchedCallbackTick = 0;
	}

	void noteRawInput(uint64_t tick, ForegroundOwner owner) {
		if (this->rawOwner != owner) this->clearUnmatched();
		this->rawTick = tick;
		this->rawOwner = owner;
	}

	bool poll(
	    const hookwatch::detail::HookState& hook,
	    uint64_t now,
	    bool safe,
	    ForegroundOwner owner,
	    RecoveryDevice device,
	    auto attempt
	) {
		if (!hook.needed) {
			*this = {};
			return false;
		}
		const bool keyboard = device == RecoveryDevice::Keyboard;
		const bool ownWindow = owner == ForegroundOwner::OwnWindow;
		if (!ownWindow) this->ownBypassReported = false;
		if (!safe || (keyboard && this->rawOwner != owner)) {
			// Input in a protected window or the previous foreground category
			// cannot establish that the keyboard hook is missing here.
			this->rawTick = 0;
			this->clearUnmatched();
		}
		if (!safe) return false;
		if (hook.active) {
			this->nextAttempt = 0;
			this->retryDelay = HOOK_WATCHDOG_INTERVAL_MS;
			if (!this->sessionPending) {
				const auto callbackTick = hook.callbackTick.load();
				const auto missed = hookMissedInput(this->rawTick, callbackTick, hook.installTick.load());
				if (!missed) {
					this->clearUnmatched();
					this->ownBypassReported = false;
					return false;
				}
				// A stalled GUI can deliver old raw input long after the hook saw
				// it. Require the unmatched evidence to survive a watchdog grace
				// window before reinstalling either hook. If a callback supersedes
				// the original evidence, unmatched input after it starts a fresh
				// grace window instead of inheriting the expired one.
				if (this->unmatchedSince == 0 || this->unmatchedCallbackTick != callbackTick) {
					this->unmatchedSince = now;
					this->unmatchedCallbackTick = callbackTick;
					return false;
				}
				if (now - this->unmatchedSince < HOOK_UNMATCHED_GRACE_MS) return false;
				if (keyboard) noteWinInputGap(this->rawTick);
				if (keyboard && ownWindow) {
					// Another hook may bypass us only while our windows have focus.
					// Keep the installed hook and let the panel handle its own Win
					// messages. Fresh external evidence can still trigger recovery.
					if (!std::exchange(this->ownBypassReported, true)) {
						qCWarning(logKeyboardHook)
						    << "Keyboard input bypassed the low-level hook with own-window foreground;"
						       " deferring re-arm until external input";
					}
					return false;
				}
			}
		}
		if (now < this->nextAttempt) return false;
		qCWarning(logKeyboardHook)
		    << "Re-arming the" << (keyboard ? "keyboard" : "mouse")
		    << "low-level hook with" << (ownWindow ? "own-window" : "external") << "foreground";
		const bool trace = input_timing::enabled();
		const auto eventKind = this->sessionPending
		                         ? input_timing::WatchdogEvent::SessionRecovery
		                         : (hook.active ? input_timing::WatchdogEvent::UnmatchedEviction
		                                        : input_timing::WatchdogEvent::Rearm);
		const uint64_t startNs = trace ? input_timing::nowNs() : 0ULL;
		this->sessionPending = false;
		this->rawTick = 0;
		this->clearUnmatched();
		this->nextAttempt = attempt() + this->retryDelay;
		if (trace) {
			input_timing::record(
			    input_timing::TimingKind::HookWatchdog,
			    startNs,
			    input_timing::nowNs(),
			    input_timing::nextOperationId(),
			    1,
			    0,
			    static_cast<uint32_t>(eventKind)
			);
		}
		if (this->retryDelay < HOOK_MAX_RETRY_MS) this->retryDelay *= 2;
		return true;
	}
};

struct SessionRecovery {
	uint64_t pendingAt = 0;
	uint64_t completedAt = 0;
	bool resumed = false;

	bool request(uint64_t now) {
		if (this->pendingAt != 0 || (this->completedAt != 0 && now - this->completedAt < SESSION_SETTLE_MS))
			return false;
		this->pendingAt = now + SESSION_SETTLE_MS;
		return true;
	}

	bool resume(uint64_t now, bool automatic) {
		// The user-present broadcast can follow the automatic resume much later.
		auto alreadyResumed = std::exchange(this->resumed, true);
		return (automatic || !alreadyResumed) && this->request(now);
	}

	bool take(uint64_t now, bool safe) {
		if (!safe || this->pendingAt == 0 || now < this->pendingAt) return false;
		this->pendingAt = 0;
		this->completedAt = now;
		return true;
	}
};

class LowLevelHookMonitor: public QObject {
public:
	explicit LowLevelHookMonitor(QObject* parent): QObject(parent) {
		this->timer.setInterval(HOOK_WATCHDOG_INTERVAL_MS);
		this->sessionTimer.setSingleShot(true);
		this->sessionTimer.setTimerType(Qt::PreciseTimer);
		this->sessionTimer.setInterval(SESSION_SETTLE_MS);
		QObject::connect(&this->timer, &QTimer::timeout, this, &LowLevelHookMonitor::poll);
		QObject::connect(&this->sessionTimer, &QTimer::timeout, this, &LowLevelHookMonitor::poll);
		this->createListener();
	}

	~LowLevelHookMonitor() override {
		if (this->sessionState.registered) this->unregisterSession(this->window);
		if (this->wtsModule != nullptr) FreeLibrary(this->wtsModule);
		if (this->rawRegistered) this->registerRawInput(RIDEV_REMOVE, nullptr);
		if (this->window != nullptr) DestroyWindow(this->window);
		if (this->classRegistered) UnregisterClassW(HOOK_MONITOR_CLASS, GetModuleHandleW(nullptr));
	}

	Q_DISABLE_COPY_MOVE(LowLevelHookMonitor);

	void updateDemand() {
		if (!keyboardHookState.needed) this->keyboardRecovery = {};
		if (!mouseHookState.needed) this->mouseRecovery = {};
		if (!this->timer.isActive()) this->timer.start();
	}

private:
	bool safeToRearm(HWND foreground) const {
		if (!this->sessionState.safe() || inputDesktopIsForeign()) return false;
		return foreground != nullptr && !isHiddenFromUs(foreground);
	}

	void poll() {
		startForegroundIntegrityWorker();
		const auto now = GetTickCount64();
		if (this->pollSessionState() && this->sessionRecovery.request(now)) this->sessionTimer.start();
		auto foreground = identifyForeground(GetForegroundWindow());
		auto safe = this->safeToRearm(foreground.hwnd);
		if (this->sessionRecovery.take(now, safe)) {
			this->keyboardRecovery.sessionPending = keyboardHookState.needed;
			this->mouseRecovery.sessionPending = mouseHookState.needed;
		}
		auto triedKeyboard = this->keyboardRecovery.poll(
		    keyboardHookState, now, safe, foregroundOwner(foreground), RecoveryDevice::Keyboard, [] {
			    restartKeyboardHookThread();
			    return GetTickCount64();
		    }
		);
		// A keyboard install can wait on a thread. Recheck before touching
		// the mouse hook and preserve its session request if focus changed.
		if (triedKeyboard && mouseHookState.needed) {
			foreground = identifyForeground(GetForegroundWindow());
			safe = this->safeToRearm(foreground.hwnd);
		}
		this->mouseRecovery.poll(
		    mouseHookState,
		    GetTickCount64(),
		    safe,
		    foregroundOwner(foreground),
		    RecoveryDevice::Mouse,
		    [] {
			    const bool trace = input_timing::enabled();
			    const uint64_t startNs = trace ? input_timing::nowNs() : 0ULL;
			    InputMaskTracker::recoverMouseHook();
			    if (trace) {
				    input_timing::record(
				        input_timing::TimingKind::HookWatchdog,
				        startNs,
				        input_timing::nowNs(),
				        input_timing::nextOperationId(),
				        1,
				        0,
				        static_cast<uint32_t>(input_timing::WatchdogEvent::MouseRearm)
				    );
			    }
			    return GetTickCount64();
		    }
		);
	}

	static bool registerRawInput(DWORD flags, HWND target) {
		// Generic desktop mouse and keyboard. The flags leave legacy input on.
		const RAWINPUTDEVICE devices[] {{0x01, 0x02, flags, target}, {0x01, 0x06, flags, target}};
		return RegisterRawInputDevices(devices, 2, sizeof(RAWINPUTDEVICE)) != 0;
	}

	void noteRawInput(HRAWINPUT input, uint64_t messageTick) {
		RAWINPUTHEADER header {};
		UINT size = sizeof(header);
		if (GetRawInputData(input, RID_HEADER, &header, &size, sizeof(header)) != sizeof(header))
			return;
		// Never read the payload. Without raw input, use session recovery and
		// failed-install retries alone. LASTINPUTINFO cannot identify a device.
		if (header.dwType == RIM_TYPEKEYBOARD && keyboardHookState.needed) {
			const auto epoch = gForegroundEpoch.load();
			const auto foreground = identifyForeground(GetForegroundWindow());
			if (foregroundIntegrity(foreground, epoch) == ForegroundIntegrity::KnownAllowed)
				this->keyboardRecovery.noteRawInput(messageTick, foregroundOwner(foreground));
		} else if (header.dwType == RIM_TYPEMOUSE && mouseHookState.needed && foregroundAllowsReplay()) {
			this->mouseRecovery.rawTick = messageTick;
		}
	}

	bool tryRegisterSessionNotifications() {
		if (this->registerSession == nullptr || this->unregisterSession == nullptr || this->window == nullptr)
			return false;
		return this->registerSession(this->window, NOTIFY_FOR_THIS_SESSION) != 0;
	}

	bool querySessionSnapshot(SessionSnapshot& snapshot) {
		if (this->querySessionInformation == nullptr || this->freeWtsMemory == nullptr) return false;
		WTSINFOEXW* info = nullptr;
		DWORD bytes = 0;
		if (!this->querySessionInformation(
		        WTS_CURRENT_SERVER_HANDLE,
		        WTS_CURRENT_SESSION,
		        WTSSessionInfoEx,
		        reinterpret_cast<LPWSTR*>(&info),
		        &bytes
		    )
		    || info == nullptr)
			return false;

		const auto valid = bytes >= sizeof(WTSINFOEXW) && info->Level == 1;
		if (valid) snapshot = sessionSnapshotFromInfoEx(info->Data.WTSInfoExLevel1);
		this->freeWtsMemory(info);
		return valid;
	}

	bool applyQueriedSessionState() {
		SessionSnapshot snapshot;
		if (!this->querySessionSnapshot(snapshot)) {
			this->sessionState.markUnknown();
			return false;
		}
		return this->sessionState.applySnapshot(snapshot);
	}

	bool pollSessionState() {
		return this->sessionState.poll(
		    [this] { return this->tryRegisterSessionNotifications(); },
		    [this](SessionSnapshot& snapshot) { return this->querySessionSnapshot(snapshot); }
		);
	}

	void createListener() {
		auto* instance = GetModuleHandleW(nullptr);
		WNDCLASSW windowClass {};
		windowClass.lpfnWndProc = &LowLevelHookMonitor::windowProc;
		windowClass.hInstance = instance;
		windowClass.lpszClassName = HOOK_MONITOR_CLASS;
		this->classRegistered = RegisterClassW(&windowClass) != 0;
		if (!this->classRegistered) {
			qCWarning(logKeyboardHook) << "Could not register the low-level hook monitor window class:"
			                           << GetLastError();
			return;
		}

		// Power broadcasts do not reach message-only windows. A hidden top-level
		// window receives them without becoming visible or taking input.
		this->window = CreateWindowExW(
		    0,
		    HOOK_MONITOR_CLASS,
		    L"",
		    WS_POPUP,
		    0,
		    0,
		    0,
		    0,
		    nullptr,
		    nullptr,
		    instance,
		    this
		);
		if (this->window == nullptr) {
			qCWarning(logKeyboardHook) << "Could not create the low-level hook monitor window:" << GetLastError();
			return;
		}

		this->rawRegistered = this->registerRawInput(RIDEV_INPUTSINK, this->window);
		if (!this->rawRegistered)
			qCWarning(logKeyboardHook) << "Could not register device activity for hook recovery:" << GetLastError();

		this->wtsModule = LoadLibraryExW(L"wtsapi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (this->wtsModule == nullptr) {
			qCWarning(logKeyboardHook) << "Could not load session notifications for hook recovery:" << GetLastError();
			return;
		}
		this->registerSession = reinterpret_cast<BOOL(WINAPI*)(HWND, DWORD)>(
		    GetProcAddress(this->wtsModule, "WTSRegisterSessionNotification")
		);
		this->unregisterSession = reinterpret_cast<BOOL(WINAPI*)(HWND)>(
		    GetProcAddress(this->wtsModule, "WTSUnRegisterSessionNotification")
		);
		this->querySessionInformation = reinterpret_cast<BOOL(WINAPI*)(HANDLE, DWORD, WTS_INFO_CLASS, LPWSTR*, DWORD*)>(
		    GetProcAddress(this->wtsModule, "WTSQuerySessionInformationW")
		);
		this->freeWtsMemory = reinterpret_cast<void(WINAPI*)(PVOID)>(
		    GetProcAddress(this->wtsModule, "WTSFreeMemory")
		);
		// Register before querying so a reconnect cannot slip between the two.
		this->sessionState.registered = this->tryRegisterSessionNotifications();
		if (!this->sessionState.registered) {
			qCWarning(logKeyboardHook) << "Could not observe session changes for hook recovery:" << GetLastError();
		}
		if (this->applyQueriedSessionState() && this->sessionRecovery.request(GetTickCount64()))
			this->sessionTimer.start();
	}

	static LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
		if (message == WM_NCCREATE) {
			auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
			SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
		}
		auto* self = reinterpret_cast<LowLevelHookMonitor*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
		if (self != nullptr) {
			if (message == WM_INPUT) {
				self->noteRawInput(
				    reinterpret_cast<HRAWINPUT>(lParam),
				    tick64FromMessageTime(static_cast<DWORD>(GetMessageTime()), GetTickCount64())
				);
			} else if (message == WM_POWERBROADCAST) {
				if (wParam == PBT_APMSUSPEND) self->sessionRecovery.resumed = false;
				else if ((wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND)
				         && self->sessionRecovery.resume(GetTickCount64(), wParam == PBT_APMRESUMEAUTOMATIC))
					self->sessionTimer.start();
				return TRUE;
			} else if (message == WM_WTSSESSION_CHANGE) {
				if (self->sessionState.applyEvent(wParam) && self->sessionRecovery.request(GetTickCount64()))
					self->sessionTimer.start();
				return 0;
			}
		}
		return DefWindowProcW(hwnd, message, wParam, lParam);
	}

	QTimer timer;
	QTimer sessionTimer;
	HookRecovery keyboardRecovery;
	HookRecovery mouseRecovery;
	SessionRecovery sessionRecovery;
	HWND window = nullptr;
	HMODULE wtsModule = nullptr;
	BOOL (WINAPI* registerSession)(HWND, DWORD) = nullptr;
	BOOL (WINAPI* unregisterSession)(HWND) = nullptr;
	BOOL (WINAPI* querySessionInformation)(HANDLE, DWORD, WTS_INFO_CLASS, LPWSTR*, DWORD*) = nullptr;
	void (WINAPI* freeWtsMemory)(PVOID) = nullptr;
	SessionNotificationState sessionState;
	bool classRegistered = false;
	bool rawRegistered = false;
};

QPointer<LowLevelHookMonitor> gHookMonitor; // NOLINT

void hookwatchDemandChanged() {
#ifndef QS_TEST
	if (gInputHooksQuitting) return;
	auto* app = QCoreApplication::instance();
	if (app == nullptr) return;
	static const auto quitConnection = QObject::connect(app, &QCoreApplication::aboutToQuit, app, [] {
		gInputHooksQuitting = true;
		delete gHookMonitor.data();
		stopHookThread();
		stopForegroundIntegrityWorker(INFINITE);
	});
	static const bool offscreen = qEnvironmentVariable("QT_QPA_PLATFORM").startsWith("offscreen");
	if (keyboardHookState.needed || mouseHookState.needed) {
		startForegroundIntegrityWorker();
		if (!offscreen && gHookMonitor == nullptr) gHookMonitor = new LowLevelHookMonitor(app);
		if (gHookMonitor != nullptr) gHookMonitor->updateDemand();
	} else {
		delete gHookMonitor.data();
		stopForegroundIntegrityWorker();
	}
#endif
}

// input_mask.cpp can be linked without this implementation. The inline
// hookwatch state stays inert there, while the full keyboard implementation
// registers the worker/watchdog activation callback when it is present.
struct HookwatchCallbackRegistration {
	HookwatchCallbackRegistration() { hookwatch::detail::stateChanged = &hookwatchDemandChanged; }
};

const HookwatchCallbackRegistration gHookwatchCallbackRegistration; // NOLINT

ForegroundIntegrity foregroundIntegrity(ForegroundIdentity window, uint64_t epoch) {
	if (window.pid == 0 || window.tid == 0) return ForegroundIntegrity::Unknown;
	// The hook only receives input on its own desktop. On that desktop an
	// in-process window does not need a separate integrity check.
	const auto integrity = window.pid == GetCurrentProcessId() ? ForegroundIntegrity::KnownAllowed
	                                                          : gForegroundIntegrity.lookup(window, epoch);
	return epoch == gForegroundEpoch.load() ? integrity : ForegroundIntegrity::Unknown;
}

ForegroundIntegrity foregroundIntegrity() {
	const auto epoch = gForegroundEpoch.load();
	return foregroundIntegrity(identifyForeground(GetForegroundWindow()), epoch);
}

bool foregroundAllowsReplay(HWND ownForeground) {
	if (ownForeground == nullptr) return foregroundIntegrity() == ForegroundIntegrity::KnownAllowed;
	const auto foreground = identifyForeground(GetForegroundWindow());
	return foreground.hwnd == ownForeground && foregroundOwner(foreground) == ForegroundOwner::OwnWindow;
}

// Signalled once the hook is installed (or failed), and once the thread has
// stopped touching physical state.
std::atomic<HANDLE> gReadyEvent = nullptr; // NOLINT
std::atomic<HANDLE> gExitEvent = nullptr;  // NOLINT

// Shared ownership: the hotkey manager's routing and any feature that needs
// the hook while it runs (Super drags need Esc) both keep it installed.
HookOwnership gOwnership; // NOLINT

// Set when routing stops, applied on the hook thread before the next key. It
// drops bind-owned keys so their releases pass through and a restarted map
// cannot match a key that is already held.
std::atomic<bool> gRoutingStopped = false; // NOLINT

// What the handlers match when no routing is configured. Physical and
// modifier state is still tracked through it; nothing is posted or swallowed.
const HookSnapshot gNoRouting; // NOLINT

constexpr DWORD STALE_REPEAT_MS = 1500;
// A hook ahead of us can eat a release, or Win+L can change input desktops.
// Do not retain local holds forever in that case. Win repeats refresh this
// lease; a motionless hold longer than this is deliberately cancelled.
constexpr DWORD WIN_LEASE_MS = 30000;

void updateWinLeaseTimer() {
	if (gWin[0].down || gWin[1].down) {
		if (gWinLeaseTimer == 0) gWinLeaseTimer = SetTimer(nullptr, 0, 1000, nullptr);
	} else if (gWinLeaseTimer != 0) {
		KillTimer(nullptr, gWinLeaseTimer);
		gWinLeaseTimer = 0;
	}
}

bool isDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

constexpr int winVk(size_t side) { return side == 0 ? VK_LWIN : VK_RWIN; }

bool nativeWinDown() { return isDown(VK_LWIN) || isDown(VK_RWIN); }

bool trustedWinDown(size_t side, bool allowBypassed = false) {
	const auto press = gWinPress[side].load();
	if ((press >> WIN_PRESS_FLAG_BITS) <= gWinGapTick.load()) return false;
	if ((press & WIN_PRESS_BYPASSED) != 0 && !allowBypassed) return false;
	// Windows cannot confirm a swallowed down. It can confirm a native down.
	return (press & WIN_PRESS_SWALLOWED) != 0 || isDown(winVk(side));
}

uint8_t heldModifiers() {
	uint8_t mods = 0;
	if (isDown(VK_CONTROL)) mods |= ModCtrl;
	if (isDown(VK_MENU)) mods |= ModAlt;
	if (isDown(VK_SHIFT)) mods |= ModShift;
	if (KeyboardHook::superDown()) mods |= ModSuper;
	return mods;
}

int otherSide(DWORD vk) {
	switch (vk) {
	case VK_LWIN: return VK_RWIN;
	case VK_RWIN: return VK_LWIN;
	case VK_LCONTROL: return VK_RCONTROL;
	case VK_RCONTROL: return VK_LCONTROL;
	case VK_LMENU: return VK_RMENU;
	case VK_RMENU: return VK_LMENU;
	case VK_LSHIFT: return VK_RSHIFT;
	case VK_RSHIFT: return VK_LSHIFT;
	default: return 0;
	}
}

bool isExtendedKey(uint8_t vk) {
	switch (vk) {
	case VK_INSERT:
	case VK_DELETE:
	case VK_HOME:
	case VK_END:
	case VK_PRIOR:
	case VK_NEXT:
	case VK_LEFT:
	case VK_RIGHT:
	case VK_UP:
	case VK_DOWN:
	case VK_LWIN:
	case VK_RWIN:
	case VK_APPS:
	case VK_RCONTROL:
	case VK_RMENU:
	case VK_DIVIDE:
	case VK_SNAPSHOT: return true;
	default: return vk >= VK_BROWSER_BACK && vk <= VK_LAUNCH_APP2;
	}
}

INPUT keyInput(uint8_t vk, bool up, WORD scan = 0, bool extended = false) {
	INPUT input {};
	input.type = INPUT_KEYBOARD;
	input.ki.wVk = vk;
	input.ki.wScan = scan;
	input.ki.dwFlags = (up ? KEYEVENTF_KEYUP : 0) | (extended ? KEYEVENTF_EXTENDEDKEY : 0);
	input.ki.dwExtraInfo = KeyboardHook::INJECTION_MARKER;
	return input;
}

INPUT chordInput(uint8_t vk, bool up) {
	auto scan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
	return keyInput(vk, up, scan, isExtendedKey(vk));
}

INPUT replayInput(const KBDLLHOOKSTRUCT* info) {
	return keyInput(
	    static_cast<uint8_t>(info->vkCode),
	    (info->flags & LLKHF_UP) != 0,
	    static_cast<WORD>(info->scanCode),
	    (info->flags & LLKHF_EXTENDED) != 0
	);
}

void injectMask(HWND ownForeground = nullptr) {
	if (!foregroundAllowsReplay(ownForeground)) return;
	std::array<INPUT, 2> inputs {
	    keyInput(KeyboardHook::MASK_KEY, false),
	    keyInput(KeyboardHook::MASK_KEY, true),
	};
	SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
}

bool injectMaskedRelease(const KBDLLHOOKSTRUCT* original, HWND ownForeground = nullptr) {
	std::array<INPUT, 3> inputs {
	    keyInput(KeyboardHook::MASK_KEY, false),
	    keyInput(KeyboardHook::MASK_KEY, true),
	    keyInput(
	        static_cast<uint8_t>(original->vkCode),
	        true,
	        static_cast<WORD>(original->scanCode),
	        (original->flags & LLKHF_EXTENDED) != 0
	    ),
	};
	// The panel matches this replay against the original release in Win history.
	if (ownForeground != nullptr) inputs.back().ki.time = original->time;
	// A swallowed release whose replay did not make it in would leave the
	// modifier logically down, so the caller has to know.
	return foregroundAllowsReplay(ownForeground)
	    && SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT)) == inputs.size();
}

uint64_t postGeneration() {
	return tHookGeneration != 0 ? tHookGeneration : gHookGeneration.load();
}

void post(HookEvent event, uint32_t id, uint32_t serial) {
	if (gStopRequested.load() && event != HookReset && event != HookStatusChanged) return;
	auto* target = gTarget.load();
	if (target == nullptr) return;
	const auto generation = postGeneration();
	PostMessageW(
	    target,
	    gMessageBase.load() + event,
	    hookEventWParam(id, generation),
	    hookEventLParam(serial, generation)
	);
}

void postObserverMessage(HWND observer, UINT message, uint8_t vk, bool up) {
	const auto generation = postGeneration();
	PostMessageW(
	    observer,
	    message,
	    inputObserverWParam(vk, up, generation),
	    hookEventLParam(0, generation)
	);
}

void postAll(
    const HookSnapshot& snapshot,
    HookTrigger::Kind kind,
    uint8_t lone,
    HookEvent event
) {
	for (const auto& trigger: snapshot.triggers) {
		if (trigger.kind == kind && trigger.combo.lone == lone) post(event, trigger.id, snapshot.serial);
	}
}

bool hasTrigger(const HookSnapshot& snapshot, HookTrigger::Kind kind, uint8_t lone) {
	for (const auto& trigger: snapshot.triggers) {
		if (trigger.kind == kind && trigger.combo.lone == lone) return true;
	}
	return false;
}

bool defersSuper(const HookSnapshot& snapshot) {
	if (snapshot.nativeSuperTap) return false;
	return !snapshot.masks.empty() || std::ranges::any_of(snapshot.triggers, [](const HookTrigger& trigger) {
		return trigger.combo.lone == ModSuper || (trigger.combo.mods & ModSuper) != 0;
	});
}

std::shared_ptr<const HookSnapshot> activeSuperTapSnapshot() {
	if (!KeyboardHook::isRunning()) return {};
	auto snapshot = routingSnapshot();
	return snapshot != nullptr && defersSuper(*snapshot) ? snapshot : nullptr;
}

void cancelWin(const HookSnapshot* snapshot, bool releaseReplayed = true) {
	for (size_t i = 0; i < gWin.size(); i++) {
		const auto vk = i == 0 ? VK_LWIN : VK_RWIN;
		auto& key = gWin[i];
		gWinPress[i].store(0);
		if (releaseReplayed && key.consumed && key.forwarded) {
			auto input = chordInput(vk, true);
			if (foregroundAllowsReplay()) SendInput(1, &input, sizeof(INPUT));
		}
		if (key.consumed) {
			gPhysicalSwallowed[vk] = false;
			gPhysicalDown[vk].store(false, std::memory_order_release);
		}
		key = {};
	}
	updateWinLeaseTimer();
	if ((gHoldActive & ModSuper) != 0) {
		gHoldActive &= ~ModSuper;
		if (snapshot != nullptr) postAll(*snapshot, HookTrigger::Hold, ModSuper, HookReleased);
	}
	if (gTapCandidate == ModSuper) gTapCandidate = 0;
	gSuppressLoneSuperTap.store(false);
	gSuperChordConsumed = false;
}

// Called only on the keyboard thread. A foreground message invalidates the
// published press immediately, even if Windows has removed this hook.
void reconcileWin(const HookSnapshot& snapshot) {
	const auto gap = gWinGapTick.load();
	const auto newGap = gap > gAppliedWinGap;
	bool lost = false;
	for (size_t i = 0; i < gWin.size(); ++i) {
		auto& key = gWin[i];
		const auto vk = winVk(i);
		if (!key.down && !newGap) continue;
		const bool systemDown = isDown(vk);
		if (key.down && key.pressTick > gap && (key.consumed || systemDown)) continue;

		// Resample, but don't take ownership of a down not seen by the hook.
		// The release may already have reached Windows. Do not inject here.
		lost |= key.down;
		key = {};
		gWinPress[i].store(0);
		gPhysicalSwallowed[vk] = false;
		gPhysicalDown[vk].store(systemDown, std::memory_order_release);
	}
	gAppliedWinGap = gap;
	if (!lost && !newGap) return;

	if (lost) {
		if (gTapCandidate == ModSuper) gTapCandidate = 0;
		if ((gHoldActive & ModSuper) != 0) {
			gHoldActive &= ~ModSuper;
			postAll(snapshot, HookTrigger::Hold, ModSuper, HookReleased);
		}
		gSuperChordConsumed = false;
		gSuppressLoneSuperTap.store(false);
		gTaskbarFilter.reset();
		std::ranges::fill(gMaskHeld, false);
	}
	for (size_t vk = 0; vk < gHeld.size(); ++vk) {
		auto& held = gHeld[vk];
		if (!held.active || !held.super) continue;
		if (!lost && static_cast<int32_t>(held.lastTime - static_cast<DWORD>(gap)) > 0) continue;
		held.active = false;
		gPhysicalSwallowed[vk] = false;
		gPhysicalDown[vk].store(isDown(static_cast<int>(vk)), std::memory_order_release);
		post(HookReleased, held.id, held.serial);
	}
	if (auto* observer = gInputObserver.load(); observer != nullptr)
		postObserverMessage(observer, gInputObserverResetMessage.load(), 0, false);
}

bool expireWin(DWORD now, const HookSnapshot* snapshot) {
	for (size_t i = 0; i < gWin.size(); ++i) {
		const auto& key = gWin[i];
		if (!key.down || now - key.lastTime < WIN_LEASE_MS) continue;
		// The lease recovers missing releases. A native down Windows still
		// reports is not missing and must remain outside routing.
		if (!key.consumed && isDown(i == 0 ? VK_LWIN : VK_RWIN)) continue;
		cancelWin(snapshot);
		return true;
	}
	return false;
}

std::vector<uint8_t> physicalKeys() {
	auto keys = std::vector<uint8_t>();

	for (int vk = 0x08; vk <= 0xFE; ++vk) {
		// The generic modifier aliases duplicate a side-specific key the hook
		// reports separately. The mask key is injected by the hook itself.
		if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU) continue;
		if (vk == KeyboardHook::MASK_KEY) continue;
		if (gPhysicalDown[vk].load(std::memory_order_acquire)) keys.push_back(static_cast<uint8_t>(vk));
	}

	return keys;
}

// The hook starts after a registered chord's keys may already be down, so seed
// its physical view from Windows once. A later rearm reconciles instead.
void seedPhysicalState(DWORD now) {
	for (int vk = 0x08; vk <= 0xFE; ++vk) {
		if (vk == KeyboardHook::MASK_KEY) continue;
		gPhysicalDown[vk].store((GetAsyncKeyState(vk) & 0x8000) != 0, std::memory_order_release);
		gPhysicalSwallowed[vk] = false;
	}
	// If Windows already has a Win-down at install/rearm, we did not own
	// it. Don't take its chords or its release under the new hook.
	for (size_t i = 0; i < gWin.size(); ++i) {
		const auto vk = i == 0 ? VK_LWIN : VK_RWIN;
		if (gPhysicalDown[vk].load(std::memory_order_acquire)) {
			gWin[i] = {.down = true, .bypassed = true, .lastTime = now,
			           .pressTick = tick64FromMessageTime(now, GetTickCount64())};
		}
	}
	gAppliedWinGap = gWinGapTick.load();
	updateWinLeaseTimer();
}

// A release can be lost to another hook or an input-desktop change. A key the
// hook did not swallow is still visible to GetAsyncKeyState, so clear only
// those; a swallowed key has no system state and keeps the hook's own hold.
void reconcilePhysicalState() {
	for (int vk = 0x08; vk <= 0xFE; ++vk) {
		if (vk == KeyboardHook::MASK_KEY) continue;
		if (!gPhysicalDown[vk].load(std::memory_order_acquire)) continue;
		if (gPhysicalSwallowed[vk]) continue;
		if ((GetAsyncKeyState(vk) & 0x8000) != 0) continue;
		gPhysicalDown[vk].store(false, std::memory_order_release);
	}
}

// Cancel local ownership. On the same desktop, close any native chord the
// hook had already replayed; on a desktop switch, never inject into the new one.
void resetPhysicalState(bool releaseReplayed = true) {
	auto snapshot = routingSnapshot();
	// Routing may already have been removed by unregisterAll. Physical input
	// ownership still has to be closed, including forwarded Win-downs.
	cancelWin(snapshot.get(), releaseReplayed);

	gHeld.fill({});
	for (auto& masked: gMaskHeld) masked = false;
	gTapCandidate = 0;
	gHoldActive = 0;
	gSuppressLoneSuperTap.store(false);
	gSuperChordConsumed = false;
	gEscapeClaimed = false;
	gTaskbarFilter.reset();

	for (size_t vk = 0; vk < std::size(gReplayed); vk++) {
		if (!gReplayed[vk]) continue;
		auto input = chordInput(static_cast<uint8_t>(vk), true);
		if (releaseReplayed && foregroundAllowsReplay()) SendInput(1, &input, sizeof(INPUT));
		gReplayed[vk] = false;
	}

	for (auto& down: gPhysicalDown) down.store(false, std::memory_order_release);
	for (auto& swallowed: gPhysicalSwallowed) swallowed = false;
}

// Runs on the hook thread, where a key transition cannot interleave between
// the snapshot and the subscription.
void armObserver(InputObserverRequest& request) {
	using State = InputObserverRequest::State;
	if (request.state.load() != State::Pending) return;
	auto snapshot = routingSnapshot();
	reconcileWin(snapshot ? *snapshot : gNoRouting);
	reconcilePhysicalState();
	request.keys = physicalKeys();
	gInputObserverMessage.store(request.keyMessage, std::memory_order_relaxed);
	gInputObserverResetMessage.store(request.resetMessage, std::memory_order_relaxed);
	gInputObserver.store(request.target, std::memory_order_release);
	auto pending = State::Pending;
	if (!request.state.compare_exchange_strong(pending, State::Armed))
		gInputObserver.store(nullptr, std::memory_order_release);
	if (request.done != nullptr) SetEvent(request.done);
}

void notifyInputReset() {
	if (auto snapshot = routingSnapshot()) {
		post(HookReset, 0, snapshot->serial);
	}

	if (auto* observer = gInputObserver.load(std::memory_order_acquire); observer != nullptr) {
		postObserverMessage(observer, gInputObserverResetMessage.load(std::memory_order_relaxed), 0, false);
	}
}

void CALLBACK inputDesktopChanged(
    HWINEVENTHOOK /*hook*/,
    DWORD event,
    HWND /*hwnd*/,
    LONG /*idObject*/,
    LONG /*idChild*/,
    DWORD /*thread*/,
    DWORD /*time*/
) {
	if (event != EVENT_SYSTEM_DESKTOPSWITCH || gStopRequested.load()) return;

	const bool trace = input_timing::enabled();
	const uint64_t startNs = trace ? input_timing::nowNs() : 0ULL;
	gForegroundEpoch.fetch_add(1);
	resetPhysicalState(false);
	if (const auto worker = gForegroundThreadId.load(); worker != 0)
		PostThreadMessageW(worker, WM_QS_REFRESH_FOREGROUND, 0, 0);
	notifyInputReset();
	if (trace) {
		input_timing::record(
		    input_timing::TimingKind::HookWatchdog,
		    startNs,
		    input_timing::nowNs(),
		    input_timing::nextOperationId(),
		    1,
		    gHookGeneration.load(std::memory_order_relaxed),
		    static_cast<uint32_t>(input_timing::WatchdogEvent::DesktopSwitch)
		);
	}
}

// Replay the deferred downs AND this event in one batch. Passing the physical
// key after SendInput would let it overtake the queued Win-down.
LRESULT forwardWin(const KBDLLHOOKSTRUCT* info, bool mask) {
	std::array<INPUT, 5> inputs {};
	UINT count = 0;
	for (size_t i = 0; i < gWin.size(); i++) {
		// Only a down this hook swallowed is deferred and still needs replaying.
		// A down that reached Windows directly must not be sent twice.
		if (gWin[i].consumed && !gWin[i].forwarded && trustedWinDown(i)) {
			inputs[count++] = chordInput(i == 0 ? VK_LWIN : VK_RWIN, false);
		}
	}
	if (count == 0) return 0;
	inputs[count] = replayInput(info);
	UINT total = count + 1;
	if (mask) {
		inputs[total++] = keyInput(KeyboardHook::MASK_KEY, false);
		inputs[total++] = keyInput(KeyboardHook::MASK_KEY, true);
	}
	if (!foregroundAllowsReplay()) return 0;
	auto sent = SendInput(total, inputs.data(), sizeof(INPUT));
	// Even a partial insertion may have sent a modifier down. Its release
	// must be replayed (or passed if that fails); cancellation releases it too.
	for (UINT i = 0; i < sent && i < count; i++) {
		gWin[inputs[i].ki.wVk == VK_LWIN ? 0 : 1].forwarded = true;
	}
	// The key itself may have been inserted even if a trailing mask was not.
	if (sent <= count) return 0;
	gReplayed[info->vkCode] = true;
	return 1;
}

uint32_t winIntegrityReason(ForegroundIntegrity integrity) {
	switch (integrity) {
	case ForegroundIntegrity::Unknown: return input_timing::FlagWinUnknownForeground;
	case ForegroundIntegrity::KnownBlocked: return input_timing::FlagWinIntegrityRefusal;
	case ForegroundIntegrity::KnownAllowed: return 0;
	}
	return 0;
}

struct WinDecision {
	bool swallow = false;
	uint32_t reasons = 0;
};

WinDecision onWin(
    const HookSnapshot& snapshot,
    const KBDLLHOOKSTRUCT* info,
    bool up,
    ForegroundIntegrity integrity,
    bool taskbarMaskedRelease
) {
	auto index = info->vkCode == VK_LWIN ? 0 : 1;
	auto& key = gWin[index];
	auto& other = gWin[1 - index];
	auto reasons = winIntegrityReason(integrity);
	const auto allowed = integrity == ForegroundIntegrity::KnownAllowed;
	if (!up) {
		const auto tick = tick64FromMessageTime(info->time, GetTickCount64());
		if (tick <= gWinGapTick.load()) return {.reasons = reasons | input_timing::FlagWinOwnershipLost};
		// As with ordinary held binds, a new press after a typematic-sized
		// gap can recover an unseen release, unless Windows still sees the
		// forwarded down. Never switch ownership of its typematic repeats.
		const auto systemDown = isDown(static_cast<int>(info->vkCode));
		if (key.down && !systemDown && info->time - key.lastTime > STALE_REPEAT_MS) {
			cancelWin(&snapshot);
			reasons |= input_timing::FlagWinOwnershipLost;
		}
		if (key.down) {
			if (!allowed && gTapCandidate == ModSuper) {
				gTapCandidate = 0;
				reasons |= input_timing::FlagWinOwnershipLost;
			}
			key.lastTime = info->time;
			return {.swallow = key.consumed, .reasons = reasons};
		}
		// A new gesture without a validated foreground passes through. Even
		// if validation arrives before key-up, don't claim this sequence.
		if (!allowed || systemDown || other.bypassed
		    || (!other.down && isDown(winVk(1 - index))))
		{
			gTapCandidate = 0;
			key = {.down = true, .bypassed = true, .lastTime = info->time, .pressTick = tick};
			gWinPress[index].store((tick << WIN_PRESS_FLAG_BITS) | WIN_PRESS_BYPASSED);
			return {.reasons = reasons | (systemDown ? input_timing::FlagWinOwnershipLost : 0u)};
		}
		// Physical Super state is tracked even when routing owns no Super
		// chord: the mouse hook checks for drags and a later routing start
		// must see the key that is really held. Only binding work is gated.
		const auto deferDown = defersSuper(snapshot);
		if (deferDown) {
			if (!other.down) {
				gSuppressLoneSuperTap.store(false);
				gSuperChordConsumed = false;
			}
			if (gTapCandidate != 0) gTapCandidate = 0;
			else if (heldModifiers() == 0 && hasTrigger(snapshot, HookTrigger::Tap, ModSuper)) {
				gTapCandidate = ModSuper;
				gTapStart = info->time;
			}
		}
		key = {.down = true, .forwarded = !deferDown, .consumed = deferDown, .lastTime = info->time,
		       .pressTick = tick};
		gWinPress[index].store((tick << WIN_PRESS_FLAG_BITS) | (deferDown ? WIN_PRESS_SWALLOWED : 0));
		if (!other.down) {
			if (auto* callback = gSuperPressed.load(std::memory_order_acquire)) callback();
		}
		if (deferDown) {
			if (!other.down) {
				gHoldActive |= ModSuper;
				postAll(snapshot, HookTrigger::Hold, ModSuper, HookPressed);
			}
			return {.swallow = true, .reasons = reasons};
		}
		return {.reasons = reasons};
	}
	if (!key.down) {
		reasons |= input_timing::FlagWinOwnershipLost;
		// The down bypassed our hook, but Windows still sees it. A bare up
		// can open Start before the foreground panel sees any key message.
		if (allowed && (taskbarMaskedRelease || defersSuper(snapshot))
		    && isDown(static_cast<int>(info->vkCode)))
		{
			if (taskbarMaskedRelease) {
				return {.swallow = injectMaskedRelease(info), .reasons = reasons};
			}
			auto* foreground = GetForegroundWindow();
			if (foreground != nullptr && injectMaskedRelease(info, foreground)) {
				recordWinHistory(info->time, maskedWinUp(info->vkCode));
				return {.swallow = true, .reasons = reasons | input_timing::FlagWinUnhookedReleaseMasked};
			}
		}
		return {.reasons = reasons};
	}
	auto forwarded = key.forwarded;
	auto consumed = key.consumed;
	auto chordConsumed = gSuperChordConsumed;
	key = {};
	gWinPress[index].store(0);
	// If the down never reached Windows, its up belongs to the hook even if
	// focus changed. Otherwise Windows must receive the up. Only native
	// chords explicitly replayed or masked by this hook can replace it.
	auto swallow = consumed && !forwarded;
	if (allowed && taskbarMaskedRelease && (forwarded || !consumed)) {
		swallow = injectMaskedRelease(info);
	} else if (allowed && forwarded && chordConsumed && !other.down) {
		swallow = injectMaskedRelease(info);
	} else if (allowed && consumed && forwarded) {
		// Queue after any pending replay of the Win-down.
		auto input = replayInput(info);
		swallow = foregroundAllowsReplay() && SendInput(1, &input, sizeof(INPUT)) == 1;
	}
	if (!other.down) {
		if ((gHoldActive & ModSuper) != 0) {
			gHoldActive &= ~ModSuper;
			postAll(snapshot, HookTrigger::Hold, ModSuper, HookReleased);
		}
		if (consumed && !forwarded && gTapCandidate == ModSuper && !gSuppressLoneSuperTap.load()
		    && info->time - gTapStart <= snapshot.tapTimeoutMs)
		{
			// Check again at dispatch. A cache miss is not permission to
			// deliver a shell action, and never causes a bare tap replay.
			if (allowed) reasons |= winIntegrityReason(foregroundIntegrity());
			if (reasons == 0) postAll(snapshot, HookTrigger::Tap, ModSuper, HookTapped);
			else reasons |= input_timing::FlagWinOwnershipLost;
		}
		gTapCandidate = 0;
		gSuppressLoneSuperTap.store(false);
		gSuperChordConsumed = false;
	}
	return {.swallow = swallow, .reasons = reasons};
}

DWORD integrityLevel(HANDLE token) {
	DWORD size = 0;
	GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &size);
	if (size == 0) return 0;

	auto buffer = std::make_unique<uint8_t[]>(size);
	if (!GetTokenInformation(token, TokenIntegrityLevel, buffer.get(), size, &size)) return 0;

	auto* label = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buffer.get());
	auto count = *GetSidSubAuthorityCount(label->Label.Sid);
	return count == 0 ? 0 : *GetSidSubAuthority(label->Label.Sid, count - 1);
}

DWORD ownIntegrityLevel() {
	static const DWORD level = []() {
		HANDLE token = nullptr;
		if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return DWORD(0);
		auto level = integrityLevel(token);
		CloseHandle(token);
		return level;
	}();

	return level;
}

ForegroundValidation validateForeground(ForegroundIdentity window) {
	auto validation = ForegroundValidation {
	    .window = window,
	    .integrity = ForegroundIntegrity::KnownBlocked,
	};
	auto* process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, window.pid);
	if (process == nullptr) return validation;
	validation.process = std::shared_ptr<void>(process, [](HANDLE handle) { CloseHandle(handle); });
	HANDLE token = nullptr;
	if (OpenProcessToken(process, TOKEN_QUERY, &token)) {
		auto level = integrityLevel(token);
		if (level != 0 && level <= ownIntegrityLevel()) {
			validation.integrity = ForegroundIntegrity::KnownAllowed;
		}
		CloseHandle(token);
	}
	return validation;
}

bool isHiddenFromUs(HWND hwnd) {
	const auto window = identifyForeground(hwnd);
	if (window.pid == 0 || window.tid == 0) return true;
	if (window.pid == GetCurrentProcessId()) return false;
	const auto validation = validateForeground(window);
	return validation.integrity != ForegroundIntegrity::KnownAllowed
	    || WaitForSingleObject(validation.process.get(), 0) != WAIT_TIMEOUT
	    || identifyForeground(hwnd) != window;
}

void checkForeground(HWND hwnd) {
	const auto epoch = gForegroundEpoch.load();
	const auto window = identifyForeground(hwnd);
	if (window.pid == 0 || window.tid == 0 || window.pid == GetCurrentProcessId()
	    || inputDesktopIsForeign())
		return;
	auto validation = validateForeground(window);
	if (identifyForeground(hwnd) == window && epoch == gForegroundEpoch.load()) {
		gForegroundIntegrity.publish(epoch, std::move(validation));
	}
}

void CALLBACK foregroundChanged(
    HWINEVENTHOOK /*hook*/,
    DWORD /*event*/,
    HWND hwnd,
    LONG idObject,
    LONG /*idChild*/,
    DWORD /*thread*/,
    DWORD /*time*/
) {
	if (idObject != OBJID_WINDOW) return;
	// Validate the window from the event, even if another window has already
	// taken focus. The hook looks up the current window independently.
	checkForeground(hwnd);
}

void runForegroundIntegrityWorker(auto createQueue) {
	MSG msg {};
	createQueue(&msg);
	// Publish the id only after the queue exists. If stop raced queue
	// creation, either it posts WM_QUIT or the worker observes the request.
	gForegroundThreadId.store(GetCurrentThreadId());

	HWINEVENTHOOK foregroundHook = nullptr;
	if (!gForegroundStopRequested.load()) {
		foregroundHook = SetWinEventHook(
		    EVENT_SYSTEM_FOREGROUND,
		    EVENT_SYSTEM_FOREGROUND,
		    nullptr,
		    &foregroundChanged,
		    0,
		    0,
		    WINEVENT_OUTOFCONTEXT
		);
		if (foregroundHook == nullptr) {
			qCWarning(logKeyboardHook) << "Could not observe foreground integrity:" << GetLastError();
		} else {
			checkForeground(GetForegroundWindow());
			gForegroundRunning.store(!gForegroundStopRequested.load());
		}
	}

	if (auto ready = gForegroundReadyEvent.load(); ready != nullptr) SetEvent(ready);

	while (foregroundHook != nullptr && !gForegroundStopRequested.load()
	       && GetMessageW(&msg, nullptr, 0, 0) > 0)
	{
		if (msg.message == WM_QS_REFRESH_FOREGROUND) {
			checkForeground(GetForegroundWindow());
			continue;
		}
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}

	gForegroundRunning.store(false);
	if (foregroundHook != nullptr) UnhookWinEvent(foregroundHook);
	const auto epoch = gForegroundEpoch.fetch_add(1) + 1;
	gForegroundIntegrity.publish(epoch);
	gForegroundIntegrity.publish(epoch); // Drop process handles from both slots.
	gForegroundThreadId.store(0);
	if (auto exited = gForegroundExitEvent.load(); exited != nullptr) SetEvent(exited);
}

void foregroundIntegrityWorkerMain() {
	runForegroundIntegrityWorker([](MSG* msg) {
		PeekMessageW(msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
	});
}

bool reapForegroundIntegrityWorker(DWORD timeout) {
	if (gForegroundThread == nullptr) return true;
	auto exited = gForegroundExitEvent.load();
	if (exited == nullptr || WaitForSingleObject(exited, timeout) != WAIT_OBJECT_0) return false;
	gForegroundThread->join();
	delete gForegroundThread;
	gForegroundThread = nullptr;
	CloseHandle(gForegroundExitEvent.exchange(nullptr));
	CloseHandle(gForegroundReadyEvent.exchange(nullptr));
	return true;
}

bool startForegroundIntegrityWorker() {
	if (gForegroundRunning.load() && !gForegroundStopRequested.load()) return true;
	if (!reapForegroundIntegrityWorker(0)) return false;

	auto ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	auto exited = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (ready == nullptr || exited == nullptr) {
		if (ready != nullptr) CloseHandle(ready);
		if (exited != nullptr) CloseHandle(exited);
		return false;
	}

	gForegroundReadyEvent.store(ready);
	gForegroundExitEvent.store(exited);
	gForegroundThreadId.store(0);
	gForegroundStopRequested.store(false);
	try {
		gForegroundThread = new std::thread(&foregroundIntegrityWorkerMain);
	} catch (...) {
		CloseHandle(gForegroundReadyEvent.exchange(nullptr));
		CloseHandle(gForegroundExitEvent.exchange(nullptr));
		return false;
	}

	if (WaitForSingleObject(ready, FOREGROUND_WORKER_START_TIMEOUT_MS) != WAIT_OBJECT_0
	    || !gForegroundRunning.load())
	{
		stopForegroundIntegrityWorker();
		return false;
	}
	return true;
}

void stopForegroundIntegrityWorker(DWORD timeout) {
	if (gForegroundThread == nullptr) return;
	gForegroundStopRequested.store(true);
	if (auto threadId = gForegroundThreadId.load(); threadId != 0) {
		PostThreadMessageW(threadId, WM_QUIT, 0, 0);
	}
	if (!reapForegroundIntegrityWorker(timeout) && timeout != 0) {
		qCWarning(logKeyboardHook) << "Foreground integrity worker did not stop within its deadline";
	}
}

LRESULT onModifier(
    const HookSnapshot& snapshot, const KBDLLHOOKSTRUCT* info, uint8_t bit, bool up, bool blocked,
    [[maybe_unused]] ForegroundIntegrity integrity
) {
	auto vk = static_cast<int>(info->vkCode);
	auto otherDown = isDown(otherSide(info->vkCode));

	if (!up) {
		if (isDown(vk)) return 0;

		if (gTapCandidate != 0) {
			gTapCandidate = 0;
		} else if (!blocked && heldModifiers() == 0 && !nativeWinDown()
		           && hasTrigger(snapshot, HookTrigger::Tap, bit))
		{
			gTapCandidate = bit;
			gTapStart = info->time;
		}

		if (!otherDown
#ifdef QS_ELEVATED_HELPER_CLIENT
		    && !(integrity == ForegroundIntegrity::KnownBlocked && elevated_helper::relayConnected())
#endif
		) {
			gHoldActive |= bit;
			postAll(snapshot, HookTrigger::Hold, bit, HookPressed);
		}

		return 0;
	}

	auto tap = gTapCandidate == bit;
	auto plan = planModifierRelease(bit, false, otherDown, tap, blocked || !foregroundAllowsReplay(), false);
	if (tap) gTapCandidate = 0;
	auto replayed = plan.maskAndReplay && injectMaskedRelease(info);

	if ((gHoldActive & bit) != 0 && !otherDown) {
		gHoldActive &= ~bit;
		postAll(snapshot, HookTrigger::Hold, bit, HookReleased);
	}
	if (plan.postTap && foregroundAllowsReplay() && info->time - gTapStart <= snapshot.tapTimeoutMs) {
		postAll(snapshot, HookTrigger::Tap, bit, HookTapped);
	}

	// A masked release is swallowed only when its replay made it in, so the
	// modifier cannot be left logically down; a Ctrl or Shift tap has no mask
	// and keeps passing the physical release through.
	return swallowModifierRelease(plan, replayed) ? 1 : 0;
}

LRESULT onKey(
    const HookSnapshot& snapshot,
    const KBDLLHOOKSTRUCT* info,
    bool up,
    TaskbarShortcutDecision taskbar,
    bool blocked
) {
	auto vk = static_cast<uint8_t>(info->vkCode);
	auto& held = gHeld.at(vk);

	// A fast repeat/up can already be waiting ahead of the injected down.
	// Queue the rest of this key sequence too, or an up could precede its down.
	if (gReplayed[vk]) {
		auto input = replayInput(info);
		if (up) gReplayed[vk] = false;
		return foregroundAllowsReplay() && SendInput(1, &input, sizeof(INPUT)) == 1 ? 1 : 0;
	}

	if (up) {
		gMaskHeld[vk] = false;
		if (!held.active) return taskbar.swallow ? 1 : 0;
		held.active = false;
		post(HookReleased, held.id, held.serial);
		return 1;
	}

	gTapCandidate = 0;

	if (held.active) {
		if (info->time - held.lastTime <= STALE_REPEAT_MS) {
			held.lastTime = info->time;
			post(HookRepeated, held.id, held.serial);
			return 1;
		}

		held.active = false;
	}

	auto mods = heldModifiers();

	// An unowned native Win must not match a shell bind. Record the chord
	// even if a registered hotkey or the taskbar filter keeps it from the panel.
	if ((mods & ModSuper) == 0 && nativeWinDown()) {
		recordWinHistory(info->time, WinHistoryEvent::ChordDown);
		return taskbar.swallow ? 1 : 0;
	}
	if (blocked) return taskbar.swallow ? 1 : 0;

	if (vk == VK_DELETE && (mods & ModCtrl) != 0 && (mods & ModAlt) != 0) return 0;

	// A registered Super chord is consumed by RegisterHotKey, so the hook
	// cannot swallow it. Tap the masking key while the Windows key is still
	// down instead; Windows then treats the chord as used and does not open the
	// Start menu when the Windows key is released.
	bool registered = false;
	for (const auto& combo: snapshot.masks) {
		if (combo.vk != vk || combo.mods != mods) continue;
		registered = true;
		if (!gMaskHeld[vk] && (gWin[0].forwarded || gWin[1].forwarded)) {
			injectMask();
			gMaskHeld[vk] = true;
		}
		break;
	}

	for (const auto& trigger: snapshot.triggers) {
		if (trigger.kind != HookTrigger::Combo) continue;
		if (trigger.combo.vk != vk || trigger.combo.mods != mods) continue;
		// A newly installed route cannot take over a native down or repeat.
		if (isDown(vk)) continue;

		held = HeldKey {
		    .id = trigger.id,
		    .serial = snapshot.serial,
		    .lastTime = info->time,
		    .active = true,
		    .super = (mods & ModSuper) != 0,
		};
		post(HookPressed, trigger.id, snapshot.serial);

		if ((mods & ModAlt) != 0 || gWin[0].forwarded || gWin[1].forwarded) injectMask();
		if ((mods & ModSuper) != 0) gSuperChordConsumed = true;
		return 1;
	}

	// Both hook-backed and RegisterHotKey binds win over the taskbar policy.
	// Do not forward a deferred Win-down for a filtered chord.
	if (!registered && taskbar.swallow) {
		gSuperChordConsumed = true;
		return 1;
	}
	return forwardWin(info, registered);
}

LRESULT CALLBACK hookProc(int code, WPARAM wParam, LPARAM lParam) {
	const bool trace = input_timing::enabled();
	const uint64_t entryNs = trace ? input_timing::nowNs() : 0ULL;
	const uint64_t opId = trace ? input_timing::nextOperationId() : 0ULL;

	if (code != HC_ACTION || gStopRequested.load()) {
		if (!trace) return CallNextHookEx(nullptr, code, wParam, lParam);
		const uint64_t beforeNextNs = input_timing::nowNs();
		input_timing::record(
		    input_timing::TimingKind::HookOwnedProcessing,
		    entryNs,
		    beforeNextNs,
		    opId,
		    0,
		    0,
		    input_timing::FlagHookNonAction
		);
		const LRESULT result = CallNextHookEx(nullptr, code, wParam, lParam);
		input_timing::record(
		    input_timing::TimingKind::HookNextHook,
		    beforeNextNs,
		    input_timing::nowNs(),
		    opId,
		    static_cast<int64_t>(result),
		    0,
		    input_timing::FlagHookNonAction
		);
		return result;
	}

	auto* info = reinterpret_cast<KBDLLHOOKSTRUCT*>(lParam); // NOLINT(performance-no-int-to-ptr)
	const uint32_t traceFlags = (info->flags & LLKHF_INJECTED) != 0 ? input_timing::FlagHookInjected : 0u;
	if (trace) {
		input_timing::recordHookArrivalAge(info->time, entryNs, opId, traceFlags);
	}
	qs::windows::noteHookDelay(true, info->time);
	if ((info->flags & LLKHF_INJECTED) == 0) hookwatch::noteInput(keyboardHookState);

#ifdef QS_ELEVATED_HELPER_CLIENT
	if ((info->flags & LLKHF_INJECTED) != 0 && info->dwExtraInfo == elevated_helper::RelayInjectionMarker
	    && elevated_helper::relayConnected())
	{
		// The elevated hook can replace a physical Win/Alt release. Clear
		// bypassed downs so the next Medium-foreground press starts fresh.
		if ((info->flags & LLKHF_UP) != 0 && info->vkCode <= 0xff) {
			const auto vk = static_cast<uint8_t>(info->vkCode);
			const auto mod = modifierBit(vk);
			if (mod == ModSuper) {
				const auto side = vk == VK_LWIN ? 0 : 1;
				if (gWin[side].bypassed) {
					gWin[side] = {};
					gWinPress[side].store(0);
				}
				updateWinLeaseTimer();
			}
			if ((mod == ModAlt || mod == ModSuper) && !gPhysicalSwallowed[vk]) {
				gPhysicalDown[vk].store(false, std::memory_order_release);
				if (auto* observer = gInputObserver.load(std::memory_order_acquire))
					postObserverMessage(observer, gInputObserverMessage.load(), vk, true);
			}
		}
		return CallNextHookEx(nullptr, code, wParam, lParam);
	}
#endif

	if ((info->flags & LLKHF_INJECTED) != 0 && info->dwExtraInfo == KeyboardHook::INJECTION_MARKER) {
		if (taskbarShortcutFilterEnabled()) {
			gTaskbarFilter
			    .handle(static_cast<int>(info->vkCode), (info->flags & LLKHF_UP) != 0, true, 0, false);
		}
		if (!trace) return CallNextHookEx(nullptr, code, wParam, lParam);
		const uint32_t ownFlags = traceFlags | input_timing::FlagHookOwnInjection;
		const uint64_t beforeNextNs = input_timing::nowNs();
		input_timing::record(
		    input_timing::TimingKind::HookOwnedProcessing,
		    entryNs,
		    beforeNextNs,
		    opId,
		    0,
		    0,
		    ownFlags
		);
		const LRESULT result = CallNextHookEx(nullptr, code, wParam, lParam);
		input_timing::record(
		    input_timing::TimingKind::HookNextHook,
		    beforeNextNs,
		    input_timing::nowNs(),
		    opId,
		    static_cast<int64_t>(result),
		    0,
		    ownFlags
		);
		return result;
	}

	const auto up = (info->flags & LLKHF_UP) != 0;
	const auto win = info->vkCode == VK_LWIN || info->vkCode == VK_RWIN;
	if (win) recordWinHistory(info->time, winEdge(info->vkCode, up));
	HookRoutingRead read;
	auto* snapshot = read.get();
	auto& routing = snapshot != nullptr ? *snapshot : gNoRouting;
	reconcileWin(routing);
	auto integrity = read.locked ? foregroundIntegrity() : ForegroundIntegrity::Unknown;
	auto blocked = integrity != ForegroundIntegrity::KnownAllowed || gWin[0].bypassed || gWin[1].bypassed;
	auto swallow = 0;
	uint32_t winReasons = 0;
	TaskbarShortcutDecision taskbar;
	// Don't start filtering new shortcuts in an unvalidated foreground, but
	// keep handling releases. A native Win repeat must not reset a pending
	// release mask when the filter never saw the original down.
	if (taskbarShortcutFilterEnabled() && (integrity == ForegroundIntegrity::KnownAllowed || up)
	    && !(win && !up && isDown(static_cast<int>(info->vkCode))))
	{
		auto mods = heldModifiers();
		// The taskbar filter also handles native Win sequences. Only an
		// eligible chord may take priority as a shell bind.
		const bool unownedWin = (mods & ModSuper) == 0 && nativeWinDown();
		bool bound = false;
		if (!blocked && !unownedWin) {
			for (const auto& trigger: routing.triggers) {
				bound |= trigger.kind == HookTrigger::Combo && trigger.combo.vk == info->vkCode
				      && trigger.combo.mods == mods;
			}
			for (const auto& combo: routing.masks) {
				bound |= combo.vk == info->vkCode && combo.mods == mods;
			}
		}
		taskbar = gTaskbarFilter.handle(
		    static_cast<int>(info->vkCode),
		    up,
		    false,
		    unownedWin ? static_cast<uint8_t>(mods | ModSuper) : mods,
		    gWin[info->vkCode == VK_LWIN ? 1 : 0].down
		        || isDown(info->vkCode == VK_LWIN ? VK_RWIN : VK_LWIN),
		    bound
		);
	}

	// Routing stopped. Drop the keys its binds owned: their releases pass
	// through instead of being swallowed for a map that no longer exists, and
	// a restarted map can never match a key that is already held.
	if (gRoutingStopped.exchange(false, std::memory_order_acq_rel)) {
		gHeld.fill({});
		for (auto& masked: gMaskHeld) masked = false;
		if (gTapCandidate == ModSuper) winReasons |= input_timing::FlagWinOwnershipLost;
		gTapCandidate = 0;
		gHoldActive = 0;
	}

	// Esc that cancels a Super drag is consumed with its release. The filter
	// claims it only while such a drag is active, so Esc passes otherwise.
	if (info->vkCode == VK_ESCAPE && !up && !gEscapeClaimed) {
		auto* filter = gEscapeFilter.load(std::memory_order_acquire);
		gEscapeClaimed = filter != nullptr && filter();
		if (gEscapeClaimed) swallow = 1;
	} else if (info->vkCode == VK_ESCAPE && gEscapeClaimed) {
		// The claimed press's repeats and release.
		if (up) gEscapeClaimed = false;
		swallow = 1;
	}

	if (swallow == 0 && info->vkCode <= 0xFF) {
		// Physical and modifier state is tracked whenever the hook is
		// installed, routing or not: Super down/up feeds superDown(), and the
		// releases of keys the hook swallowed must still be handled. Only bind
		// matching and swallowing use the routing snapshot.
		thread_local uint32_t routingSerial = 0;
		if (routingSerial != routing.serial) {
			routingSerial = routing.serial;
			if (gTapCandidate == ModSuper) winReasons |= input_timing::FlagWinOwnershipLost;
			gTapCandidate = gHoldActive = 0;
		}
		auto bit = modifierBit(info->vkCode);

		if (expireWin(info->time, snapshot)) winReasons |= input_timing::FlagWinOwnershipLost;
		if (bit == ModSuper) {
			auto decision = onWin(routing, info, up, integrity, taskbar.maskedRelease);
			swallow = decision.swallow ? 1 : 0;
			winReasons |= decision.reasons;
			if (!decision.swallow) winReasons |= input_timing::FlagWinPassThrough;
		} else {
			swallow = bit != 0 ? onModifier(routing, info, bit, up, blocked, integrity)
			                   : onKey(routing, info, up, taskbar, blocked);
		}
	}
	updateWinLeaseTimer();

	// Record the physical transition after the decision, so a swallowed down
	// is known to have no GetAsyncKeyState counterpart, then notify the
	// observer. Both happen on the hook thread, in event order.
	if (info->vkCode <= 0xFF) {
		auto vk = static_cast<uint8_t>(info->vkCode);
		gPhysicalDown[vk].store(!up, std::memory_order_release);
		gPhysicalSwallowed[vk] = !up && swallow != 0;

		if (auto* observer = gInputObserver.load(std::memory_order_acquire);
		    observer != nullptr && !gStopRequested.load())
		{
			postObserverMessage(
			    observer,
			    gInputObserverMessage.load(std::memory_order_relaxed),
			    static_cast<uint8_t>(info->vkCode),
			    up
			);
		}
	}

	if (swallow != 0) {
		if (!up && info->vkCode == VK_ESCAPE && gEscapeClaimed)
			recordWinHistory(info->time, WinHistoryEvent::ChordDown);
		if (trace) {
			input_timing::record(
			    input_timing::TimingKind::HookOwnedProcessing,
			    entryNs,
			    input_timing::nowNs(),
			    opId,
			    1,
			    0,
			    traceFlags | winReasons | input_timing::FlagHookSwallowed
			);
		}
		return 1;
	}

	read.release();
	if (!trace) return CallNextHookEx(nullptr, code, wParam, lParam);

	const uint64_t beforeNextNs = input_timing::nowNs();
	input_timing::record(
	    input_timing::TimingKind::HookOwnedProcessing,
	    entryNs,
	    beforeNextNs,
	    opId,
	    0,
	    0,
	    traceFlags | winReasons
	);
	const LRESULT result = CallNextHookEx(nullptr, code, wParam, lParam);
	input_timing::record(
	    input_timing::TimingKind::HookNextHook,
	    beforeNextNs,
	    input_timing::nowNs(),
	    opId,
	    static_cast<int64_t>(result),
	    0,
	    traceFlags
	);
	return result;
}

void signalReady() {
	if (auto ready = gReadyEvent.load(); ready != nullptr) SetEvent(ready);
}

void hookThreadMain(uint64_t generation) {
	MSG msg {};
	PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
	gThreadId.store(GetCurrentThreadId());
	tHookGeneration = generation;

	if (gStopRequested.load()) {
		gThreadId.store(0);
		signalReady();
		if (auto exited = gExitEvent.load(); exited != nullptr) SetEvent(exited);
		return;
	}

	prioritizeInputThread(THREAD_PRIORITY_TIME_CRITICAL);

	const bool traceInstall = input_timing::enabled();
	const uint64_t installStartNs = traceInstall ? input_timing::nowNs() : 0ULL;
	auto* hook = SetWindowsHookExW(WH_KEYBOARD_LL, &hookProc, GetModuleHandleW(nullptr), 0);
	const DWORD installError = hook == nullptr ? GetLastError() : 0;
	if (traceInstall) {
		input_timing::record(
		    input_timing::TimingKind::HookWatchdog,
		    installStartNs,
		    input_timing::nowNs(),
		    input_timing::nextOperationId(),
		    hook != nullptr ? 1 : static_cast<int64_t>(installError),
		    generation,
		    static_cast<uint32_t>(
		        hook != nullptr ? input_timing::WatchdogEvent::Install
		                        : input_timing::WatchdogEvent::InstallFailed
		    )
		);
	}

	if (hook == nullptr) {
		gFailed.store(true);
		qCWarning(logKeyboardHook) << "Failed to install the keyboard hook (error" << installError
		                           << "), binds with the Windows key are unavailable.";
		gThreadId.store(0);
		signalReady();
		if (auto exited = gExitEvent.load(); exited != nullptr) SetEvent(exited);
		return;
	}

	gHookGenerationLive.store(true, std::memory_order_release);
	hookwatch::noteInstalled(keyboardHookState);

	// A secure desktop (lock screen, UAC, switch user) takes every hold away
	// without a release. Reset on the switch instead of retaining stale keys.
	auto* desktopHook = SetWinEventHook(
	    EVENT_SYSTEM_DESKTOPSWITCH,
	    EVENT_SYSTEM_DESKTOPSWITCH,
	    nullptr,
	    &inputDesktopChanged,
	    0,
	    0,
	    WINEVENT_OUTOFCONTEXT
	);

	seedPhysicalState(GetTickCount());
	signalReady();

	while (!gStopRequested.load() && GetMessageW(&msg, nullptr, 0, 0) > 0) {
		if (msg.message == WM_QS_ARM_OBSERVER) {
			if (auto request = gObserverRequest.exchange(nullptr); request && !gStopRequested.load())
				armObserver(*request);
			continue;
		}
		if (msg.message == WM_QS_RECONCILE_WIN) {
			if (!gStopRequested.load()) {
				auto snapshot = routingSnapshot();
				reconcileWin(snapshot ? *snapshot : gNoRouting);
			}
			continue;
		}
		if (msg.message == WM_TIMER && gWinLeaseTimer != 0 && msg.wParam == gWinLeaseTimer) {
			auto snapshot = routingSnapshot();
			reconcileWin(snapshot ? *snapshot : gNoRouting);
			const auto startNs = input_timing::enabled() ? input_timing::nowNs() : 0;
			if (expireWin(GetTickCount(), snapshot.get()) && startNs != 0) {
				input_timing::record(
				    input_timing::TimingKind::HookWatchdog,
				    startNs,
				    input_timing::nowNs(),
				    input_timing::nextOperationId(),
				    0,
				    generation,
				    static_cast<uint32_t>(input_timing::WatchdogEvent::WinLeaseExpired)
				);
			}
		}
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}

	if (desktopHook != nullptr) UnhookWinEvent(desktopHook);
	resetPhysicalState(!inputDesktopIsForeign());
	const bool traceUninstall = input_timing::enabled();
	const uint64_t uninstallStartNs = traceUninstall ? input_timing::nowNs() : 0ULL;
	const BOOL unhooked = UnhookWindowsHookEx(hook);
	if (traceUninstall) {
		input_timing::record(
		    input_timing::TimingKind::HookWatchdog,
		    uninstallStartNs,
		    input_timing::nowNs(),
		    input_timing::nextOperationId(),
		    unhooked != FALSE ? 1 : 0,
		    generation,
		    static_cast<uint32_t>(input_timing::WatchdogEvent::Uninstall)
		);
	}

	// Last write to the thread id: a request that observes this event knows the
	// thread will not touch physical state or its request any more.
	gThreadId.store(0);
	if (auto exited = gExitEvent.load(); exited != nullptr) SetEvent(exited);
}

bool reapHookThread(DWORD timeout) {
	if (gThread == nullptr) return true;
	auto exited = gExitEvent.load();
	if (WaitForSingleObject(exited, timeout) != WAIT_OBJECT_0) return false;
	gThread->join();
	delete gThread;
	gThread = nullptr;
	CloseHandle(gExitEvent.exchange(nullptr));
	CloseHandle(gReadyEvent.exchange(nullptr));
	return true;
}

void setKeyboardActive(bool active) {
	if (std::exchange(keyboardHookState.active, active) != active) post(HookStatusChanged, 0, 0);
}

void stopHookThread(bool notifyReset) {
	const bool trace = input_timing::enabled();
	const uint64_t startNs = trace ? input_timing::nowNs() : 0ULL;
	gStopRequested.store(true);
	// Invalidate queued hook input before publishing the reset. Events posted
	// by a thread that outlives its join deadline keep its older generation.
	// Repeated teardown of the same hook must not invalidate the reset itself.
	if (gHookGenerationLive.exchange(false, std::memory_order_acq_rel))
		gHookGeneration.fetch_add(1, std::memory_order_acq_rel);
	auto threadId = gThreadId.load();
	if (threadId != 0) PostThreadMessageW(threadId, WM_QUIT, 0, 0);
	const bool reaped = reapHookThread(HOOK_STOP_TIMEOUT_MS);
	if (!reaped)
		qCWarning(logKeyboardHook) << "Keyboard hook did not stop within its deadline";
	if (notifyReset) notifyInputReset();
	gInputObserver.store(nullptr);
	gObserverRequest.store(nullptr);
	setKeyboardActive(false);
	if (trace) {
		input_timing::record(
		    input_timing::TimingKind::HookWatchdog,
		    startNs,
		    input_timing::nowNs(),
		    input_timing::nextOperationId(),
		    reaped ? 1 : 0,
		    gHookGeneration.load(std::memory_order_relaxed),
		    static_cast<uint32_t>(
		        reaped ? input_timing::WatchdogEvent::Stop
		               : input_timing::WatchdogEvent::StopTimeout
		    )
		);
	}
}

// Installs the thread unless it is already up. Routing target and message base
// stay whatever the last start()/retain() set, so a hook kept alive by another
// owner keeps answering the hotkey manager until it stops routing.
bool startHookThread() {
	if (KeyboardHook::isRunning()) return true;
	if (!reapHookThread(0)) return false;

	auto ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	auto exited = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (ready == nullptr || exited == nullptr) {
		if (ready != nullptr) CloseHandle(ready);
		if (exited != nullptr) CloseHandle(exited);
		return false;
	}

	gReadyEvent.store(ready);
	gExitEvent.store(exited);
	gThreadId.store(0);
	gStopRequested.store(false);
	gFailed.store(false);
	try {
		gThread = new std::thread(&hookThreadMain, gHookGeneration.load());
	} catch (...) {
		CloseHandle(gReadyEvent.exchange(nullptr));
		CloseHandle(gExitEvent.exchange(nullptr));
		stopHookThread();
		return false;
	}

	auto answered = WaitForSingleObject(ready, HOOK_START_TIMEOUT_MS) == WAIT_OBJECT_0;
	auto started = answered && !gFailed.load() && gThreadId.load() != 0;
	if (!started) {
		stopHookThread();
	} else {
		setKeyboardActive(true);
	}
	return started;
}

void restartKeyboardHookThread() {
	const bool trace = input_timing::enabled();
	const uint64_t startNs = trace ? input_timing::nowNs() : 0ULL;
	if (keyboardHookState.active) stopHookThread(true);
	// Keep the routing target and owner demand even when the old thread has
	// not exited or installation of the replacement fails.
	const bool restarted = startHookThread();
	if (!restarted) qCWarning(logKeyboardHook) << "Could not re-arm the keyboard low-level hook";
	if (trace) {
		input_timing::record(
		    input_timing::TimingKind::HookWatchdog,
		    startNs,
		    input_timing::nowNs(),
		    input_timing::nextOperationId(),
		    restarted ? 1 : 0,
		    gHookGeneration.load(std::memory_order_relaxed),
		    static_cast<uint32_t>(
		        restarted ? input_timing::WatchdogEvent::Rearm
		                  : input_timing::WatchdogEvent::RearmFailed
		    )
		);
	}
}

bool inputDesktopIsForeign() {
	auto* input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
	if (input == nullptr) return true;
	auto* thread = GetThreadDesktop(GetCurrentThreadId());

	wchar_t inputName[256] {};
	wchar_t threadName[256] {};
	DWORD needed = 0;
	auto inputNamed = GetUserObjectInformationW(input, UOI_NAME, inputName, sizeof(inputName), &needed) != 0;
	needed = 0;
	auto threadNamed = thread != nullptr
	                 && GetUserObjectInformationW(thread, UOI_NAME, threadName, sizeof(threadName), &needed) != 0;
	CloseDesktop(input);
	return !inputNamed || !threadNamed || wcscmp(inputName, threadName) != 0;
}

} // namespace

bool ForegroundWinGuard::handleMessage(const MSG& msg) {
	if (msg.message == WM_KILLFOCUS || msg.message == WM_DESTROY
	    || (msg.message == WM_ACTIVATE && LOWORD(msg.wParam) == WA_INACTIVE))
	{
		this->reset();
		return false;
	}

	const auto down = msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN;
	const auto up = msg.message == WM_KEYUP || msg.message == WM_SYSKEYUP;
	if (!down && !up) return false;
	const auto ownInjection = static_cast<ULONG_PTR>(GetMessageExtraInfo()) == KeyboardHook::INJECTION_MARKER;
	// Our own mask key is not a physical chord and must not cancel the tap.
	if (ownInjection && msg.wParam == KeyboardHook::MASK_KEY) return false;
	if (msg.wParam != VK_LWIN && msg.wParam != VK_RWIN) {
		if (down) this->reset();
		return false;
	}
	if (msg.hwnd == nullptr || msg.hwnd != GetForegroundWindow()) {
		this->reset();
		return false;
	}
	const auto tick = tick64FromMessageTime(static_cast<DWORD>(GetMessageTime()), GetTickCount64());
	const auto maskedUp = up && ownInjection && hookSawWinEvent(maskedWinUp(msg.wParam), tick);
	if (!maskedUp && (ownInjection || hookSawWinEvent(winEdge(msg.wParam, up), tick))) {
		// Only the masked release for a missed down may complete a panel tap.
		// Ordinary hook-owned edges and replays must never produce a second tap.
		this->reset();
		return false;
	}
	// This is input evidence even in native Start mode or while the hook
	// thread is unavailable. The GUI never mutates hook-owned state directly.
	if (!maskedUp) noteWinInputGap(tick);
	const auto snapshot = activeSuperTapSnapshot();
	if (snapshot == nullptr) {
		this->reset();
		return false;
	}

	const auto repeat = down && (HIWORD(msg.lParam) & KF_REPEAT) != 0;
	if (!repeat && !maskedUp) {
		qCWarning(logKeyboardHook)
		    << "Own-foreground panel received Win" << (up ? "up" : "down")
		    << "without a matching low-level hook arrival";
	}
	if (up) {
		if (this->tapKey == msg.wParam && this->routingSerial == snapshot->serial
		    && this->hookGeneration == KeyboardHook::activeHookGeneration()
		    && tick - this->tapStart <= snapshot->tapTimeoutMs
		    && !hookSawChord(msg.wParam, this->tapStart, tick))
		{
			postAll(*snapshot, HookTrigger::Tap, ModSuper, HookTapped);
		}
		this->reset();
	} else if (repeat) {
		if (this->tapKey != msg.wParam) this->reset();
	} else {
		// Back up the release hook if it also misses this key-up. If the
		// message is stale and Win is already up, a mask cannot help it.
		if (isDown(static_cast<int>(msg.wParam))) injectMask(msg.hwnd);

		const auto otherWin = msg.wParam == VK_LWIN ? VK_RWIN : VK_LWIN;
		const auto keyDown = [](int vk) { return (GetKeyState(vk) & 0x8000) != 0; };
		// The other Win key may have gone down before this window took focus.
		if ((this->tapKey != 0 && this->tapKey != msg.wParam) || KeyboardHook::superDown()
		    || isDown(otherWin) || keyDown(otherWin) || keyDown(VK_CONTROL)
		    || keyDown(VK_SHIFT) || keyDown(VK_MENU))
		{
			this->reset();
		} else {
			this->tapKey = msg.wParam;
			this->tapStart = tick;
			this->hookGeneration = KeyboardHook::activeHookGeneration();
			this->routingSerial = snapshot->serial;
		}
	}
	return true;
}

uint8_t modifierBit(DWORD vk) {
	switch (vk) {
	case VK_LWIN:
	case VK_RWIN: return ModSuper;
	case VK_CONTROL:
	case VK_LCONTROL:
	case VK_RCONTROL: return ModCtrl;
	case VK_MENU:
	case VK_LMENU:
	case VK_RMENU: return ModAlt;
	case VK_SHIFT:
	case VK_LSHIFT:
	case VK_RSHIFT: return ModShift;
	default: return 0;
	}
}

bool KeyboardHook::start(HWND target, UINT messageBase) {
	if (gInputHooksQuitting) return false;
	gTarget.store(target);
	gMessageBase.store(messageBase);
	gOwnership.setRouting(true);
	hookwatch::setNeeded(keyboardHookState, true);
	return startHookThread();
}

void KeyboardHook::stop() {
	// Stop routing, but keep the hook while another owner still needs it. An
	// active Super drag holds it so Esc can cancel without configured binds.
	gOwnership.setRouting(false);

	// Routing is over. A holder may keep the hook installed for its own filter;
	// physical state tracking continues, but no stale bind may match a key.
	setSnapshot(nullptr);
	gRoutingStopped.store(true, std::memory_order_release);
	gTarget.store(nullptr);

	// Opted-in taskbar filtering owns the hook for the process lifetime.
	if (gOwnership.needed() || taskbarShortcutFilterEnabled()) return;

	stopHookThread();
	hookwatch::setNeeded(keyboardHookState, false);
}

bool KeyboardHook::retain() {
	gOwnership.hold();
	if (gInputHooksQuitting) return false;

	// A feature's reference is independent of the hotkey manager's routing, so
	// it is enough on its own for the hook to be installed.
	hookwatch::setNeeded(keyboardHookState, true);
	return startHookThread();
}

void KeyboardHook::release() {
	gOwnership.drop();
	if (gOwnership.needed() || taskbarShortcutFilterEnabled()) return;

	stopHookThread();
	hookwatch::setNeeded(keyboardHookState, false);
}

bool KeyboardHook::isRunning() {
	return keyboardHookState.active && gThreadId.load() != 0 && !gStopRequested.load();
}
bool KeyboardHook::ownsLoneSuperTap() { return activeSuperTapSnapshot() != nullptr; }
bool KeyboardHook::anyTrackedKeyDown() {
	return std::ranges::any_of(gPhysicalDown, [](const std::atomic<bool>& down) {
		return down.load(std::memory_order_acquire);
	});
}
bool KeyboardHook::foregroundBlocked() { return !foregroundAllowsReplay(); }
uint64_t KeyboardHook::activeHookGeneration() { return gHookGeneration.load(); }
bool KeyboardHook::superDown() {
	return !gStopRequested.load() && (trustedWinDown(0) || trustedWinDown(1));
}
bool KeyboardHook::superDownForDrag() {
	if (superDown()) return true;
	return !gStopRequested.load() && (trustedWinDown(0, true) || trustedWinDown(1, true))
	    && foregroundAllowsReplay();
}
uint64_t KeyboardHook::superInputGap() { return gWinGapTick.load(); }

void KeyboardHook::setSnapshot(std::shared_ptr<const HookSnapshot> snapshot) {
	AcquireSRWLockExclusive(&gSnapshotLock);
	gSnapshot.swap(snapshot);
	ReleaseSRWLockExclusive(&gSnapshotLock);
}

void KeyboardHook::noteSuperChord() { gSuppressLoneSuperTap.store(true); }
void KeyboardHook::setEscapeFilter(bool (*filter)()) { gEscapeFilter.store(filter, std::memory_order_release); }

void KeyboardHook::setSuperPressedCallback(void (*callback)()) {
	gSuperPressed.store(callback, std::memory_order_release);
}

bool KeyboardHook::armInputObserver(
    HWND target,
    UINT message,
    UINT resetMessage,
    std::vector<uint8_t>& keys
) {
	auto threadId = gThreadId.load();
	auto exited = gExitEvent.load();
	if (!isRunning() || threadId == 0 || exited == nullptr) return false;

	auto request = std::make_shared<InputObserverRequest>();
	request->target = target;
	request->keyMessage = message;
	request->resetMessage = resetMessage;
	request->done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (!request->done) return false;
	gObserverRequest.store(request);
	if (!PostThreadMessageW(threadId, WM_QS_ARM_OBSERVER, 0, 0)) {
		gObserverRequest.store(nullptr);
		return false;
	}

	HANDLE handles[] = {request->done, exited};
	auto wait = WaitForMultipleObjects(2, handles, FALSE, OBSERVER_TIMEOUT_MS);
	using State = InputObserverRequest::State;
	if (wait != WAIT_OBJECT_0) {
		if (request->state.exchange(State::Cancelled) == State::Armed) clearInputObserver();
		gObserverRequest.store(nullptr);
		return false;
	}
	keys = std::move(request->keys);
	return true;
}

void KeyboardHook::clearInputObserver() { gInputObserver.store(nullptr, std::memory_order_release); }

bool KeyboardHook::sendKey(uint8_t vk) {
	auto scan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
	auto extended = isExtendedKey(vk);

	std::array<INPUT, 2> inputs {
	    keyInput(vk, false, scan, extended),
	    keyInput(vk, true, scan, extended),
	};

	return SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT)) == inputs.size();
}

bool KeyboardHook::sendChord(uint8_t mods, uint8_t vk, int times) {
	struct Group {
		uint8_t bit;
		uint8_t left;
		uint8_t right;
	};

	static constexpr std::array<Group, 4> groups {{
	    {.bit = ModCtrl, .left = VK_LCONTROL, .right = VK_RCONTROL},
	    {.bit = ModAlt, .left = VK_LMENU, .right = VK_RMENU},
	    {.bit = ModShift, .left = VK_LSHIFT, .right = VK_RSHIFT},
	    {.bit = ModSuper, .left = VK_LWIN, .right = VK_RWIN},
	}};

	std::vector<INPUT> lift;
	std::vector<INPUT> press;
	std::vector<INPUT> restore;
	auto masked = false;

	for (const auto& group: groups) {
		if ((mods & group.bit) != 0) {
			if (!isDown(group.left) && !isDown(group.right)) {
				press.push_back(chordInput(group.left, false));
			}

			continue;
		}

		for (auto key: {group.left, group.right}) {
			if (!isDown(key)) continue;
			lift.push_back(chordInput(key, true));
			restore.push_back(chordInput(key, false));
			masked = masked || group.bit == ModSuper || group.bit == ModAlt;
		}
	}

	std::vector<INPUT> inputs;
	auto mask = [&inputs]() {
		inputs.push_back(keyInput(KeyboardHook::MASK_KEY, false));
		inputs.push_back(keyInput(KeyboardHook::MASK_KEY, true));
	};

	if (masked) mask();
	inputs.insert(inputs.end(), lift.begin(), lift.end());
	inputs.insert(inputs.end(), press.begin(), press.end());

	for (auto i = 0; i < times; i++) {
		inputs.push_back(chordInput(vk, false));
		inputs.push_back(chordInput(vk, true));
	}

	for (auto input = press.rbegin(); input != press.rend(); ++input) {
		input->ki.dwFlags |= KEYEVENTF_KEYUP;
		inputs.push_back(*input);
	}

	inputs.insert(inputs.end(), restore.begin(), restore.end());
	if (masked) mask();

	return SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT)) == inputs.size();
}

} // namespace qs::windows::hotkeys
