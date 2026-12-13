#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <thread>
#include <vector>

#include <qcoreapplication.h>
#include <qfile.h>
#include <qguiapplication.h>
#include <qjsonarray.h>
#include <qjsondocument.h>
#include <qjsonobject.h>
#include <qpointer.h>
#include <qpoint.h>
#include <qrect.h>
#include <qscreen.h>
#include <qscreen_platform.h>
#include <qtemporarydir.h>
#include <qtest.h>
#include <qthreadpool.h>
#include <qwindow.h>

#include <dwmapi.h>
#include <objbase.h>
#include <windows.h>

#include "../input_timing.hpp"

namespace {

UINT WINAPI fakeSendInput(UINT count, LPINPUT inputs, int size);
SHORT WINAPI fakeGetAsyncKeyState(int vk);
LRESULT WINAPI fakeCallNextHookEx(HHOOK hook, int code, WPARAM message, LPARAM data);
BOOL WINAPI fakePostMessageW(HWND target, UINT message, WPARAM id, LPARAM serial);
UINT_PTR WINAPI fakeSetTimer(HWND, UINT_PTR, UINT, TIMERPROC);
BOOL WINAPI fakeKillTimer(HWND, UINT_PTR);
HWND WINAPI fakeGetForegroundWindow();
DWORD WINAPI fakeGetWindowThreadProcessId(HWND hwnd, LPDWORD processId);
DWORD WINAPI fakeGetCurrentThreadId();
DWORD WINAPI fakeGetCurrentProcessId();
BOOL WINAPI fakeIsWindow(HWND hwnd);
BOOL WINAPI fakeIsHungAppWindow(HWND hwnd);
LRESULT WINAPI fakeSendMessageTimeoutW(
    HWND hwnd,
    UINT msg,
    WPARAM wParam,
    LPARAM lParam,
    UINT flags,
    UINT timeout,
    PDWORD_PTR result
);
BOOL WINAPI fakeAllowSetForegroundWindow(DWORD pid);
BOOL WINAPI fakeSetForegroundWindow(HWND hwnd);
BOOL WINAPI fakeAttachThreadInput(DWORD idAttach, DWORD idAttachTo, BOOL attach);
HWND WINAPI fakeSetFocus(HWND hwnd);

} // namespace

// Exercise the real keyboard hook callback, hook recovery state machine, and
// foreground activation escalation with fake Win32 APIs and a deterministic
// monotonic clock so no system hook, foreground window, or input is touched.
#define SendInput fakeSendInput
#define GetAsyncKeyState fakeGetAsyncKeyState
#define CallNextHookEx fakeCallNextHookEx
#define PostMessageW fakePostMessageW
#define SetTimer fakeSetTimer
#define KillTimer fakeKillTimer
#define GetForegroundWindow fakeGetForegroundWindow
#define GetWindowThreadProcessId fakeGetWindowThreadProcessId
#define GetCurrentThreadId fakeGetCurrentThreadId
#define GetCurrentProcessId fakeGetCurrentProcessId
#define IsWindow fakeIsWindow
#define IsHungAppWindow fakeIsHungAppWindow
#define SendMessageTimeoutW fakeSendMessageTimeoutW
#define AllowSetForegroundWindow fakeAllowSetForegroundWindow
#define SetForegroundWindow fakeSetForegroundWindow
#define AttachThreadInput fakeAttachThreadInput
#define SetFocus fakeSetFocus
#include "../keyboard_hook.cpp"
#include "../input_mask.cpp"
#include "../util.cpp"
#undef SendInput
#undef GetAsyncKeyState
#undef CallNextHookEx
#undef PostMessageW
#undef SetTimer
#undef KillTimer
#undef GetForegroundWindow
#undef GetWindowThreadProcessId
#undef GetCurrentThreadId
#undef GetCurrentProcessId
#undef IsWindow
#undef IsHungAppWindow
#undef SendMessageTimeoutW
#undef AllowSetForegroundWindow
#undef SetForegroundWindow
#undef AttachThreadInput
#undef SetFocus

namespace qs::windows {
bool SuperDragManager::onMouseHook(WPARAM, const MSLLHOOKSTRUCT*) { return false; }
void SuperDragManager::onHookStopped() {}
void DesktopDropManager::onMouseHook(WPARAM, const MSLLHOOKSTRUCT*) {}
} // namespace qs::windows

namespace {

namespace timing = qs::windows::input_timing;
using namespace qs::windows::hotkeys;

constexpr uint64_t MS = 1'000'000ULL;

std::atomic<uint64_t> gFakeNowNs {10'000'000'000ULL};
std::atomic<uint32_t> gFakeTickMs {50'000U};

uint64_t fakeClockNs() noexcept { return gFakeNowNs.load(std::memory_order_relaxed); }
uint32_t fakeTickMs() noexcept { return gFakeTickMs.load(std::memory_order_relaxed); }

void advanceNs(uint64_t deltaNs) noexcept {
	gFakeNowNs.fetch_add(deltaNs, std::memory_order_relaxed);
}

struct FakeWin32State {
	std::array<bool, 256> keyDown {};
	HWND foreground = nullptr;
	DWORD ownThreadId = 1001;
	DWORD ownPid = 2001;
	DWORD foregroundThreadId = 3003;
	DWORD foregroundPid = 4004;
	DWORD targetPid = 2001;
	bool foregroundResponding = true;

	uint64_t nextHookDelayNs = 0;
	LRESULT nextHookResult = 0;

	std::deque<BOOL> setForegroundResults;
	uint64_t setForegroundDelayNs = 0;

	BOOL attachResult = TRUE;
	uint64_t attachDelayNs = 0;
	BOOL detachResult = TRUE;
	uint64_t detachDelayNs = 0;

	int attachCalls = 0;
	int detachCalls = 0;
	int setFocusCalls = 0;

	uint64_t escapeFilterDelayNs = 0;
	bool escapeFilterClaims = false;
};

FakeWin32State gFake;

void resetAll(bool enableTracing) {
	gFake = {};
	gFakeNowNs.store(10'000'000'000ULL, std::memory_order_relaxed);
	gFakeTickMs.store(50'000U, std::memory_order_relaxed);
	timing::setClockForTesting(&fakeClockNs);
	timing::setTickMsForTesting(&fakeTickMs);
	timing::setEnabled(enableTracing);
	timing::reset();

	gStopRequested.store(false);
	KeyboardHook::setSnapshot(nullptr);
	gEscapeFilter.store(nullptr);
	gEscapeClaimed = false;
	gWin = {};
	for (auto& press: gWinPress) press.store(0);
	gWinGapTick.store(0);
	gAppliedWinGap = 0;
	gHeld.fill({});
	for (auto& masked: gMaskHeld) masked = false;
	for (auto& down: gPhysicalDown) down.store(false);
	for (auto& swallowed: gPhysicalSwallowed) swallowed = false;
	for (auto& replayed: gReplayed) replayed = false;
	gTapCandidate = 0;
	gHoldActive = 0;
	gSuperChordConsumed = false;
	gInputObserver.store(nullptr);
	const auto epoch = gForegroundEpoch.fetch_add(1) + 1;
	gForegroundIntegrity.publish(epoch);
}

bool fakeEscapeFilter() {
	if (gFake.escapeFilterDelayNs > 0) advanceNs(gFake.escapeFilterDelayNs);
	return gFake.escapeFilterClaims;
}

UINT WINAPI fakeSendInput(UINT count, LPINPUT, int) { return count; }

SHORT WINAPI fakeGetAsyncKeyState(int vk) {
	if (vk < 0 || vk >= 256) return 0;
	return gFake.keyDown[static_cast<size_t>(vk)] ? SHORT(0x8000) : 0;
}

LRESULT WINAPI fakeCallNextHookEx(HHOOK, int, WPARAM, LPARAM) {
	if (gFake.nextHookDelayNs > 0) advanceNs(gFake.nextHookDelayNs);
	return gFake.nextHookResult;
}

BOOL WINAPI fakePostMessageW(HWND, UINT, WPARAM, LPARAM) { return TRUE; }
UINT_PTR WINAPI fakeSetTimer(HWND, UINT_PTR, UINT, TIMERPROC) { return 1; }
BOOL WINAPI fakeKillTimer(HWND, UINT_PTR) { return TRUE; }

HWND WINAPI fakeGetForegroundWindow() { return gFake.foreground; }

DWORD WINAPI fakeGetWindowThreadProcessId(HWND hwnd, LPDWORD processId) {
	if (hwnd == gFake.foreground) {
		if (processId != nullptr) *processId = gFake.foregroundPid;
		return gFake.foregroundThreadId;
	}
	if (processId != nullptr) *processId = gFake.targetPid;
	return gFake.ownThreadId;
}

DWORD WINAPI fakeGetCurrentThreadId() { return gFake.ownThreadId; }
DWORD WINAPI fakeGetCurrentProcessId() { return gFake.ownPid; }
BOOL WINAPI fakeIsWindow(HWND hwnd) { return hwnd != nullptr ? TRUE : FALSE; }
BOOL WINAPI fakeIsHungAppWindow(HWND) { return gFake.foregroundResponding ? FALSE : TRUE; }

LRESULT WINAPI fakeSendMessageTimeoutW(HWND, UINT, WPARAM, LPARAM, UINT, UINT, PDWORD_PTR result) {
	if (result != nullptr) *result = 0;
	return gFake.foregroundResponding ? 1 : 0;
}

BOOL WINAPI fakeAllowSetForegroundWindow(DWORD) { return TRUE; }

BOOL WINAPI fakeSetForegroundWindow(HWND) {
	if (gFake.setForegroundDelayNs > 0) advanceNs(gFake.setForegroundDelayNs);
	if (gFake.setForegroundResults.empty()) return TRUE;
	const BOOL res = gFake.setForegroundResults.front();
	gFake.setForegroundResults.pop_front();
	return res;
}

BOOL WINAPI fakeAttachThreadInput(DWORD, DWORD, BOOL attach) {
	if (attach != FALSE) {
		gFake.attachCalls++;
		if (gFake.attachDelayNs > 0) advanceNs(gFake.attachDelayNs);
		return gFake.attachResult;
	}
	gFake.detachCalls++;
	if (gFake.detachDelayNs > 0) advanceNs(gFake.detachDelayNs);
	return gFake.detachResult;
}

HWND WINAPI fakeSetFocus(HWND hwnd) {
	gFake.setFocusCalls++;
	return hwnd;
}

std::vector<timing::TimingRecord> filterByKind(
    const std::vector<timing::TimingRecord>& records,
    timing::TimingKind kind
) {
	std::vector<timing::TimingRecord> out;
	for (const auto& rec: records) {
		if (rec.kind == kind) out.push_back(rec);
	}
	return out;
}

const timing::TimingRecord* findRecord(
    const std::vector<timing::TimingRecord>& records,
    uint64_t opId,
    timing::TimingKind kind
) {
	for (const auto& rec: records) {
		if (rec.operationId == opId && rec.kind == kind) return &rec;
	}
	return nullptr;
}

} // namespace

class TestInputTiming: public QObject {
	Q_OBJECT

private slots:
	void cleanup() {
		timing::setClockForTesting(nullptr);
		timing::setTickMsForTesting(nullptr);
		timing::setEnabled(false);
		timing::reset();
	}

	void envFlagAndClockConversion() {
		QVERIFY(!timing::envFlagEnabled(nullptr));
		QVERIFY(!timing::envFlagEnabled(L""));
		QVERIFY(!timing::envFlagEnabled(L"0"));
		QVERIFY(!timing::envFlagEnabled(L"false"));
		QVERIFY(!timing::envFlagEnabled(L"no"));
		QVERIFY(!timing::envFlagEnabled(L"off"));
		QVERIFY(!timing::envFlagEnabled(L"2"));

		QVERIFY(timing::envFlagEnabled(L"1"));
		QVERIFY(timing::envFlagEnabled(L"true"));
		QVERIFY(timing::envFlagEnabled(L"TRUE"));
		QVERIFY(timing::envFlagEnabled(L"yes"));
		QVERIFY(timing::envFlagEnabled(L"On"));

		QCOMPARE(timing::qpcTicksToNs(12345, 0), 0ULL);
		QCOMPARE(timing::qpcTicksToNs(10'000'000ULL, 10'000'000ULL), 1'000'000'000ULL);
		QCOMPARE(timing::qpcTicksToNs(24'000'000ULL, 24'000'000ULL), 1'000'000'000ULL);
		QCOMPARE(timing::qpcTicksToNs(12'000ULL, 24'000'000ULL), 500'000ULL);
		// Multi-day uptime ticks must not overflow 64-bit arithmetic.
		const uint64_t tenDaysTicks = 24'000'000ULL * 86'400ULL * 10ULL;
		QCOMPARE(
		    timing::qpcTicksToNs(tenDaysTicks, 24'000'000ULL),
		    1'000'000'000ULL * 86'400ULL * 10ULL
		);
	}

	void disabledModeIsInert() {
		resetAll(false);
		QVERIFY(!timing::enabled());

		// Keyboard hook callback.
		KBDLLHOOKSTRUCT key {};
		key.vkCode = 'A';
		key.time = 49'000;
		gFake.nextHookDelayNs = 1'000 * MS;
		QCOMPARE(hookProc(HC_ACTION, WM_KEYDOWN, reinterpret_cast<LPARAM>(&key)), LRESULT(0));

		// Hook watchdog recovery.
		hookwatch::detail::HookState hookState {};
		hookState.needed = true;
		hookState.active = true;
		hookState.installTick.store(1'000);
		hookState.callbackTick.store(1'000);
		HookRecovery recovery;
		recovery.sessionPending = true;
		QVERIFY(recovery.poll(hookState, 5'000, true, ForegroundOwner::External, RecoveryDevice::Keyboard, [] {
			advanceNs(200 * MS);
			return uint64_t(5'200);
		}));

		// Foreground escalation path.
		gFake.foreground = reinterpret_cast<HWND>(uintptr_t(0x1111));
		gFake.setForegroundResults = {FALSE, TRUE};
		gFake.attachDelayNs = 500 * MS;
		gFake.detachDelayNs = 100 * MS;
		QVERIFY(qs::windows::requestForegroundWindow(
		    reinterpret_cast<HWND>(uintptr_t(0x2222)),
		    qs::windows::ActivationSource::Hook
		));
		QCOMPARE(gFake.attachCalls, 1);
		QCOMPARE(gFake.detachCalls, 1);

		// GUI heartbeat monitor must stay inert and create no timer.
		timing::GuiHeartbeatMonitor heartbeat(50);
		QVERIFY(!heartbeat.start());
		QVERIFY(!heartbeat.isActive());
		advanceNs(1'000 * MS);
		heartbeat.tick();

		const auto snap = timing::snapshot();
		QCOMPARE(snap.totalWritten, 0ULL);
		QCOMPARE(snap.overwritten, 0ULL);
		QCOMPARE(snap.dropped, 0ULL);
		QVERIFY(snap.records.empty());

		const auto summary = timing::summarizeCurrent();
		QCOMPARE(summary.totalWritten, 0ULL);
		QCOMPARE(summary.retainedCount, 0ULL);
		QVERIFY(summary.recentStalls.empty());
		for (const auto& bucket: summary.buckets) {
			QCOMPARE(bucket.count, 0ULL);
			QCOMPARE(bucket.stallCount, 0ULL);
			QCOMPARE(bucket.maxNs, 0ULL);
		}
	}

	void hookProcSeparatesUpstreamOwnedAndDownstreamStalls() {
		resetAll(true);
		KeyboardHook::setEscapeFilter(&fakeEscapeFilter);

		// 1. Upstream arrival stall (850 ms before hookProc entry), tiny owned & downstream.
		gFakeTickMs.store(50'000U);
		gFake.escapeFilterDelayNs = 0;
		gFake.escapeFilterClaims = false;
		gFake.nextHookDelayNs = 200'000ULL; // 0.2 ms
		gFake.nextHookResult = 77;
		KBDLLHOOKSTRUCT upstreamKey {};
		upstreamKey.vkCode = 'A';
		upstreamKey.time = 49'150U;
		QCOMPARE(hookProc(HC_ACTION, WM_KEYDOWN, reinterpret_cast<LPARAM>(&upstreamKey)), LRESULT(77));

		// 2. Caelestia owned processing stall (920 ms inside escape filter), 0 ms arrival, tiny downstream.
		gFake.escapeFilterDelayNs = 920 * MS;
		gFake.escapeFilterClaims = false;
		gFake.nextHookDelayNs = 300'000ULL; // 0.3 ms
		gFake.nextHookResult = 0;
		KBDLLHOOKSTRUCT ownedKey {};
		ownedKey.vkCode = VK_ESCAPE;
		ownedKey.time = 50'000U;
		QCOMPARE(hookProc(HC_ACTION, WM_KEYDOWN, reinterpret_cast<LPARAM>(&ownedKey)), LRESULT(0));

		// 3. Downstream CallNextHookEx stall (1050 ms), 0 ms arrival, 0 ms owned.
		gFake.escapeFilterDelayNs = 0;
		gFake.escapeFilterClaims = false;
		gFake.nextHookDelayNs = 1'050 * MS;
		gFake.nextHookResult = 123;
		KBDLLHOOKSTRUCT downstreamKey {};
		downstreamKey.vkCode = 'B';
		downstreamKey.time = 50'000U;
		QCOMPARE(hookProc(HC_ACTION, WM_KEYDOWN, reinterpret_cast<LPARAM>(&downstreamKey)), LRESULT(123));

		// 4. Swallowed keystroke: records HookOwnedProcessing with FlagHookSwallowed and no HookNextHook.
		gFake.escapeFilterDelayNs = 12 * MS;
		gFake.escapeFilterClaims = true;
		gFake.nextHookDelayNs = 500 * MS;
		KBDLLHOOKSTRUCT swallowedKey {};
		swallowedKey.vkCode = VK_ESCAPE;
		swallowedKey.time = 50'000U;
		QCOMPARE(hookProc(HC_ACTION, WM_KEYDOWN, reinterpret_cast<LPARAM>(&swallowedKey)), LRESULT(1));
		// Release the claimed Escape so state is clean.
		swallowedKey.flags = LLKHF_UP;
		QCOMPARE(hookProc(HC_ACTION, WM_KEYUP, reinterpret_cast<LPARAM>(&swallowedKey)), LRESULT(1));

		// 5. Implausible >60s arrival age is ignored rather than skewing upstream stats.
		gFakeTickMs.store(200'000U);
		gFake.nextHookDelayNs = 100'000ULL;
		gFake.nextHookResult = 0;
		KBDLLHOOKSTRUCT uncalibratedKey {};
		uncalibratedKey.vkCode = 'C';
		uncalibratedKey.time = 0U;
		QCOMPARE(hookProc(HC_ACTION, WM_KEYDOWN, reinterpret_cast<LPARAM>(&uncalibratedKey)), LRESULT(0));

		const auto snap = timing::snapshot();

		// Verify event 1 (opId = 1): upstream 850 ms, owned 0, downstream 0.2 ms.
		const auto* op1Arrival = findRecord(snap.records, 1, timing::TimingKind::HookArrivalAge);
		const auto* op1Owned = findRecord(snap.records, 1, timing::TimingKind::HookOwnedProcessing);
		const auto* op1Next = findRecord(snap.records, 1, timing::TimingKind::HookNextHook);
		QVERIFY(op1Arrival != nullptr);
		QVERIFY(op1Owned != nullptr);
		QVERIFY(op1Next != nullptr);
		QCOMPARE(op1Arrival->durationNs, 850 * MS);
		QCOMPARE(op1Owned->durationNs, 0ULL);
		QCOMPARE(op1Next->durationNs, 200'000ULL);
		QCOMPARE(op1Next->resultCode, int64_t(77));

		// Verify event 2 (opId = 2): upstream 0 ms, owned 920 ms, downstream 0.3 ms.
		const auto* op2Arrival = findRecord(snap.records, 2, timing::TimingKind::HookArrivalAge);
		const auto* op2Owned = findRecord(snap.records, 2, timing::TimingKind::HookOwnedProcessing);
		const auto* op2Next = findRecord(snap.records, 2, timing::TimingKind::HookNextHook);
		QVERIFY(op2Arrival != nullptr);
		QVERIFY(op2Owned != nullptr);
		QVERIFY(op2Next != nullptr);
		QCOMPARE(op2Arrival->durationNs, 0ULL);
		QCOMPARE(op2Owned->durationNs, 920 * MS);
		QCOMPARE(op2Next->durationNs, 300'000ULL);

		// Verify event 3 (opId = 3): upstream 0 ms, owned 0 ms, downstream 1050 ms.
		const auto* op3Arrival = findRecord(snap.records, 3, timing::TimingKind::HookArrivalAge);
		const auto* op3Owned = findRecord(snap.records, 3, timing::TimingKind::HookOwnedProcessing);
		const auto* op3Next = findRecord(snap.records, 3, timing::TimingKind::HookNextHook);
		QVERIFY(op3Arrival != nullptr);
		QVERIFY(op3Owned != nullptr);
		QVERIFY(op3Next != nullptr);
		QCOMPARE(op3Arrival->durationNs, 0ULL);
		QCOMPARE(op3Owned->durationNs, 0ULL);
		QCOMPARE(op3Next->durationNs, 1'050 * MS);
		QCOMPARE(op3Next->resultCode, int64_t(123));

		// Verify event 4 (opId = 4): swallowed key has FlagHookSwallowed and no HookNextHook.
		const auto* op4Owned = findRecord(snap.records, 4, timing::TimingKind::HookOwnedProcessing);
		const auto* op4Next = findRecord(snap.records, 4, timing::TimingKind::HookNextHook);
		QVERIFY(op4Owned != nullptr);
		QVERIFY(op4Next == nullptr);
		QCOMPARE(op4Owned->durationNs, 12 * MS);
		QCOMPARE(op4Owned->resultCode, int64_t(1));
		QVERIFY((op4Owned->flags & timing::FlagHookSwallowed) != 0);

		// Verify event 6 (opId = 6): implausible >60s arrival age skipped.
		QVERIFY(findRecord(snap.records, 6, timing::TimingKind::HookArrivalAge) == nullptr);
		QVERIFY(findRecord(snap.records, 6, timing::TimingKind::HookNextHook) != nullptr);

		// Summary attributes exactly one stall to each of the three hook buckets.
		const auto summary = timing::summarizeCurrent(50 * MS, 64);
		const auto& arrivalStats =
		    summary.buckets[static_cast<size_t>(timing::TimingKind::HookArrivalAge)];
		const auto& ownedStats =
		    summary.buckets[static_cast<size_t>(timing::TimingKind::HookOwnedProcessing)];
		const auto& nextStats =
		    summary.buckets[static_cast<size_t>(timing::TimingKind::HookNextHook)];
		QCOMPARE(arrivalStats.stallCount, 1ULL);
		QCOMPARE(arrivalStats.maxNs, 850 * MS);
		QCOMPARE(ownedStats.stallCount, 1ULL);
		QCOMPARE(ownedStats.maxNs, 920 * MS);
		QCOMPARE(nextStats.stallCount, 1ULL);
		QCOMPARE(nextStats.maxNs, 1'050 * MS);
	}

	void hookWatchdogRecordsRecoveryAndEviction() {
		resetAll(true);

		hookwatch::detail::HookState hookState {};
		hookState.needed = true;
		hookState.active = true;
		hookState.installTick.store(1'000);
		hookState.callbackTick.store(1'000);

		HookRecovery recovery;
		// 1. Unmatched eviction: needs grace window before firing.
		const auto external = ForegroundOwner::External;
		const auto keyboard = RecoveryDevice::Keyboard;
		recovery.noteRawInput(3'000, external);
		QVERIFY(!recovery.poll(hookState, 3'500, true, external, keyboard, [] { return uint64_t(3'500); }));
		QVERIFY(recovery.poll(hookState, 6'000, true, external, keyboard, [] {
			advanceNs(180 * MS);
			return uint64_t(6'180);
		}));

		// 2. Session recovery.
		recovery.sessionPending = true;
		QVERIFY(recovery.poll(hookState, 10'000, true, external, keyboard, [] {
			advanceNs(310 * MS);
			return uint64_t(10'310);
		}));

		const auto snap = timing::snapshot();
		const auto watchdogs = filterByKind(snap.records, timing::TimingKind::HookWatchdog);
		QCOMPARE(watchdogs.size(), size_t(2));
		QCOMPARE(watchdogs[0].durationNs, 180 * MS);
		QCOMPARE(watchdogs[0].flags, static_cast<uint32_t>(timing::WatchdogEvent::UnmatchedEviction));
		QCOMPARE(watchdogs[0].resultCode, int64_t(1));
		QCOMPARE(watchdogs[1].durationNs, 310 * MS);
		QCOMPARE(watchdogs[1].flags, static_cast<uint32_t>(timing::WatchdogEvent::SessionRecovery));
		QCOMPARE(watchdogs[1].resultCode, int64_t(1));
	}

	void keyboardWatchdogRearmsOnlyOnceForOwnWindowBypass() {
		resetAll(false);
		hookwatch::detail::HookState hook {};
		hook.needed = hook.active = true;
		hook.installTick.store(1'000);
		hook.callbackTick.store(1'000);

		HookRecovery recovery;
		int attempts = 0;
		const auto poll = [&](uint64_t now, ForegroundOwner owner) {
			return recovery.poll(hook, now, true, owner, RecoveryDevice::Keyboard, [&] {
				attempts++;
				return now;
			});
		};

		gFake.foreground = reinterpret_cast<HWND>(0x1000);
		gFake.foregroundPid = gFake.ownPid;
		const auto own = foregroundOwner(identifyForeground(gFake.foreground));
		QCOMPARE(own, ForegroundOwner::OwnWindow);
		recovery.noteRawInput(3'999, own);
		QVERIFY(!poll(4'000, own));
		QVERIFY(poll(6'000, own));
		QCOMPARE(attempts, 1);

		QVERIFY(recovery.ownRearmAttempted);

		// A quiet watchdog poll is not proof that the bypass is gone, so it
		// must not restore the one-shot budget.
		QVERIFY(!poll(8'000, own));
		QVERIFY(recovery.ownRearmAttempted);

		// A successful reinstall gets one chance to restore delivery. If input
		// still bypasses it, do not enter a reinstall loop while focus stays here.
		for (uint64_t now = 10'000; now <= 20'000; now += HOOK_WATCHDOG_INTERVAL_MS) {
			recovery.noteRawInput(now - 1, own);
			QVERIFY(!poll(now, own));
		}
		QCOMPARE(attempts, 1);

		gFake.foregroundPid++;
		const auto external = foregroundOwner(identifyForeground(gFake.foreground));
		QCOMPARE(external, ForegroundOwner::External);
		// Own-window input is not evidence of an external bypass.
		QVERIFY(!poll(22'000, external));
		recovery.noteRawInput(23'000, external);
		QVERIFY(!poll(24'000, external));
		QVERIFY(poll(26'000, external));
		QCOMPARE(attempts, 2);

		// The one-shot limit applies only to suspected eviction. Explicit
		// session recovery and failed-install retries still work here.
		recovery.sessionPending = true;
		QVERIFY(poll(28'000, own));
		hook.active = false;
		QVERIFY(poll(32'000, own));
		QCOMPARE(attempts, 4);
	}

	void delayedRawInputAfterOwnWindowRearmKeepsTheBudgetSpent() {
		resetAll(false);
		hookwatch::detail::HookState hook {};
		hook.needed = hook.active = true;
		hook.installTick.store(6'000);
		hook.callbackTick.store(6'000);

		HookRecovery recovery;
		recovery.ownRearmAttempted = true;
		int attempts = 0;
		const auto poll = [&](uint64_t now, ForegroundOwner owner) {
			return recovery.poll(hook, now, true, owner, RecoveryDevice::Keyboard, [&] {
				attempts++;
				return now;
			});
		};

		gFake.foreground = reinterpret_cast<HWND>(0x1000);
		gFake.foregroundPid = gFake.ownPid;
		const auto own = foregroundOwner(identifyForeground(gFake.foreground));
		QCOMPARE(own, ForegroundOwner::OwnWindow);

		// This input occurred just before the synchronous re-arm finished, but
		// Raw Input delivered it afterward with its original timestamp. It is not
		// evidence of a callback from the replacement hook.
		recovery.noteRawInput(5'990, own);
		QVERIFY(!poll(8'000, own));
		QVERIFY(recovery.ownRearmAttempted);

		// Because the budget stays spent, later bypass evidence in the same
		// owned-foreground episode still cannot start a reinstall loop.
		recovery.noteRawInput(9'500, own);
		QVERIFY(!poll(9'500, own));
		QVERIFY(!poll(11'499, own));
		QVERIFY(!poll(11'500, own));
		QCOMPARE(attempts, 0);

		// A real callback after this installation is still proof that delivery
		// recovered, so it restores the budget for a later episode.
		hook.installCallbackSerial.store(1);
		hook.callbackSerial.store(2);
		recovery.ownRearmAttempted = true;
		recovery.noteRawInput(5'990, own);
		QVERIFY(!poll(12'000, own));
		QVERIFY(!recovery.ownRearmAttempted);
	}

	void winDecisionsAreExportedEvenWithoutStalls() {
		resetAll(true);
		gFake.foreground = reinterpret_cast<HWND>(0x1000);
		KBDLLHOOKSTRUCT info {.vkCode = VK_LWIN, .time = 50'000};
		auto data = reinterpret_cast<LPARAM>(&info);
		QCOMPARE(hookProc(HC_ACTION, WM_KEYDOWN, data), LRESULT(0)); // Unverified foreground.
		gFake.keyDown[VK_LWIN] = true; // Windows applies the passed-through down after the callback.
		info.flags = LLKHF_UP;
		QCOMPARE(hookProc(HC_ACTION, WM_KEYUP, data), LRESULT(0));
		gFake.keyDown[VK_LWIN] = false;

		gForegroundIntegrity.publish(
		    gForegroundEpoch.load(),
		    {.window = identifyForeground(gFake.foreground), .integrity = ForegroundIntegrity::KnownBlocked}
		);
		QCOMPARE(hookProc(HC_ACTION, WM_KEYUP, data), LRESULT(0)); // Untracked release, refused foreground.

		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers.push_back({.kind = HookTrigger::Tap, .combo = {.lone = ModSuper}});
		KeyboardHook::setSnapshot(snapshot);
		gFake.foregroundPid = gFake.ownPid;
		gFake.keyDown[VK_LWIN] = true;
		QCOMPARE(hookProc(HC_ACTION, WM_KEYUP, data), LRESULT(1)); // Untracked release, masked on own window.

		const auto now = timing::nowNs();
		timing::record(
		    timing::TimingKind::HookWatchdog, now, now, 0, 1, 0,
		    static_cast<uint32_t>(timing::WatchdogEvent::Rearm)
		); // A generic retry does not count as a keyboard rearm.
		timing::record(
		    timing::TimingKind::HookWatchdog, now, now, 0, 1, 2,
		    static_cast<uint32_t>(timing::WatchdogEvent::Rearm)
		);

		const auto summary = timing::summarizeCurrent();
		QVERIFY(summary.recentStalls.empty());
		const auto wins = timing::summaryToJson(summary).value(QStringLiteral("winDecisions")).toObject();
		QCOMPARE(wins.value(QStringLiteral("passThrough")).toInt(), 3);
		QCOMPARE(wins.value(QStringLiteral("ownershipLost")).toInt(), 2);
		QCOMPARE(wins.value(QStringLiteral("unknownForeground")).toInt(), 2);
		QCOMPARE(wins.value(QStringLiteral("integrityRefusal")).toInt(), 1);
		QCOMPARE(wins.value(QStringLiteral("unhookedReleaseMasked")).toInt(), 1);
		QCOMPARE(wins.value(QStringLiteral("keyboardWatchdogRearm")).toInt(), 1);
	}

	void foregroundRequestAttributesAttachAndDetach() {
		resetAll(true);

		const auto fgHwnd = reinterpret_cast<HWND>(uintptr_t(0x1111'AAAA));
		const auto targetHwnd = reinterpret_cast<HWND>(uintptr_t(0x2222'BBBB));
		gFake.foreground = fgHwnd;
		gFake.foregroundThreadId = 77'777;
		gFake.setForegroundResults = {FALSE, TRUE};
		gFake.setForegroundDelayNs = 2 * MS;
		gFake.attachResult = TRUE;
		gFake.attachDelayNs = 740 * MS;
		gFake.detachResult = TRUE;
		gFake.detachDelayNs = 190 * MS;

		QVERIFY(qs::windows::requestForegroundWindow(targetHwnd, qs::windows::ActivationSource::Hook));

		auto snap = timing::snapshot();
		const auto requests = filterByKind(snap.records, timing::TimingKind::ForegroundRequest);
		const auto attaches = filterByKind(snap.records, timing::TimingKind::ForegroundAttach);
		const auto detaches = filterByKind(snap.records, timing::TimingKind::ForegroundDetach);
		QCOMPARE(requests.size(), size_t(1));
		QCOMPARE(attaches.size(), size_t(1));
		QCOMPARE(detaches.size(), size_t(1));

		const uint64_t opId = requests[0].operationId;
		QVERIFY(opId != 0);
		QCOMPARE(attaches[0].operationId, opId);
		QCOMPARE(detaches[0].operationId, opId);

		QCOMPARE(attaches[0].durationNs, 740 * MS);
		QCOMPARE(attaches[0].resultCode, int64_t(1));
		QCOMPARE(detaches[0].durationNs, 190 * MS);
		QCOMPARE(detaches[0].resultCode, int64_t(1));
		QCOMPARE(detaches[0].flags, 1u);
		QCOMPARE(requests[0].durationNs, (2 + 740 + 2 + 190) * MS);
		QCOMPARE(requests[0].resultCode, int64_t(1));
		QCOMPARE(requests[0].flags, static_cast<uint32_t>(qs::windows::ActivationSource::Hook));

		// Tokens must be non-zero salted values, never raw handles or thread IDs.
		QVERIFY(requests[0].token != 0);
		QVERIFY(requests[0].token != reinterpret_cast<uintptr_t>(targetHwnd));
		QVERIFY(attaches[0].token != 0);
		QVERIFY(attaches[0].token != gFake.foregroundThreadId);
		QCOMPARE(attaches[0].token, detaches[0].token);

		// Attach failure records ForegroundAttach resultCode=0 and skips detach.
		timing::reset();
		gFake.setForegroundResults = {FALSE};
		gFake.setForegroundDelayNs = 1 * MS;
		gFake.attachResult = FALSE;
		gFake.attachDelayNs = 600 * MS;
		QVERIFY(!qs::windows::requestForegroundWindow(targetHwnd, qs::windows::ActivationSource::Hook));

		snap = timing::snapshot();
		QCOMPARE(filterByKind(snap.records, timing::TimingKind::ForegroundAttach).size(), size_t(1));
		QCOMPARE(filterByKind(snap.records, timing::TimingKind::ForegroundAttach)[0].resultCode, int64_t(0));
		QCOMPARE(filterByKind(snap.records, timing::TimingKind::ForegroundAttach)[0].durationNs, 600 * MS);
		QVERIFY(filterByKind(snap.records, timing::TimingKind::ForegroundDetach).empty());
		QCOMPARE(filterByKind(snap.records, timing::TimingKind::ForegroundRequest)[0].resultCode, int64_t(0));

		// Click activation never escalates to AttachThreadInput.
		timing::reset();
		gFake.setForegroundResults = {FALSE};
		gFake.setForegroundDelayNs = 1 * MS;
		gFake.attachResult = TRUE;
		QVERIFY(!qs::windows::requestForegroundWindow(targetHwnd, qs::windows::ActivationSource::Click));
		snap = timing::snapshot();
		QCOMPARE(filterByKind(snap.records, timing::TimingKind::ForegroundRequest).size(), size_t(1));
		QVERIFY(filterByKind(snap.records, timing::TimingKind::ForegroundAttach).empty());
		QVERIFY(filterByKind(snap.records, timing::TimingKind::ForegroundDetach).empty());
	}

	void guiHeartbeatRecordsGaps() {
		resetAll(true);

		timing::GuiHeartbeatMonitor monitor(50);
		QVERIFY(monitor.start());
		QVERIFY(monitor.isActive());

		// On-time beat (50 ms -> 0 ms gap).
		advanceNs(50 * MS);
		monitor.tick();

		// Slight jitter (52 ms -> 2 ms gap).
		advanceNs(52 * MS);
		monitor.tick();

		// 1-second GUI thread stall (1020 ms -> 970 ms gap).
		advanceNs(1'020 * MS);
		monitor.tick();

		monitor.stop();
		QVERIFY(!monitor.isActive());

		const auto snap = timing::snapshot();
		const auto beats = filterByKind(snap.records, timing::TimingKind::GuiHeartbeatGap);
		QCOMPARE(beats.size(), size_t(3));
		QCOMPARE(beats[0].durationNs, 0ULL);
		QCOMPARE(beats[0].resultCode, static_cast<int64_t>(50 * MS));
		QCOMPARE(beats[0].flags, 50u);
		QCOMPARE(beats[1].durationNs, 2 * MS);
		QCOMPARE(beats[1].resultCode, static_cast<int64_t>(52 * MS));
		QCOMPARE(beats[2].durationNs, 970 * MS);
		QCOMPARE(beats[2].resultCode, static_cast<int64_t>(1'020 * MS));

		const auto summary = timing::summarizeCurrent(50 * MS, 64);
		const auto& stats = summary.buckets[static_cast<size_t>(timing::TimingKind::GuiHeartbeatGap)];
		QCOMPARE(stats.count, 3ULL);
		QCOMPARE(stats.stallCount, 1ULL);
		QCOMPARE(stats.maxNs, 970 * MS);
	}

	void summaryPercentilesAndRecentStallCap() {
		resetAll(true);

		// Insert 100 samples: 1 ms .. 100 ms in reverse order to verify sorting.
		for (uint64_t ms = 100; ms >= 1; --ms) {
			const uint64_t start = ms * 10 * MS;
			timing::record(timing::TimingKind::HookOwnedProcessing, start, start + ms * MS, ms);
		}

		const auto summary = timing::summarizeCurrent(50 * MS, 10);
		const auto& bucket =
		    summary.buckets[static_cast<size_t>(timing::TimingKind::HookOwnedProcessing)];
		QCOMPARE(bucket.count, 100ULL);
		QCOMPARE(bucket.stallCount, 51ULL); // 50..100 ms inclusive
		QCOMPARE(bucket.minNs, 1 * MS);
		QCOMPARE(bucket.p50Ns, 50 * MS);
		QCOMPARE(bucket.p95Ns, 95 * MS);
		QCOMPARE(bucket.p99Ns, 99 * MS);
		QCOMPARE(bucket.maxNs, 100 * MS);

		// Recent stalls must be capped to 10 and contain the 10 newest stalls in sequence order.
		QCOMPARE(summary.recentStalls.size(), size_t(10));
		for (size_t i = 0; i < summary.recentStalls.size(); ++i) {
			if (i > 0) {
				QVERIFY(summary.recentStalls[i - 1].sequence < summary.recentStalls[i].sequence);
			}
			// Reverse insertion order means the last 10 stalls (>=50 ms) are 59 ms down to 50 ms.
			QCOMPARE(summary.recentStalls[i].durationNs, (59ULL - i) * MS);
		}
	}

	void ringBufferWraparoundAndConcurrentSnapshots() {
		resetAll(true);

		constexpr uint64_t TOTAL = timing::DEFAULT_RING_CAPACITY + 904; // 5000
		for (uint64_t i = 1; i <= TOTAL; ++i) {
			const uint64_t start = i * 1'000ULL;
			const uint64_t duration = (i % 100) * 1'000ULL;
			timing::record(timing::TimingKind::HookNextHook, start, start + duration, i, static_cast<int64_t>(i));
		}

		const auto snap = timing::snapshot();
		QCOMPARE(snap.capacity, timing::DEFAULT_RING_CAPACITY);
		QCOMPARE(snap.totalWritten, TOTAL);
		QCOMPARE(snap.overwritten, TOTAL - timing::DEFAULT_RING_CAPACITY);
		QCOMPARE(snap.dropped, 0ULL);
		QCOMPARE(snap.records.size(), timing::DEFAULT_RING_CAPACITY);
		QCOMPARE(snap.records.front().sequence, TOTAL - timing::DEFAULT_RING_CAPACITY + 1);
		QCOMPARE(snap.records.back().sequence, TOTAL);

		for (size_t i = 0; i < snap.records.size(); ++i) {
			const uint64_t expectedSeq = TOTAL - timing::DEFAULT_RING_CAPACITY + 1 + i;
			QCOMPARE(snap.records[i].sequence, expectedSeq);
			QCOMPARE(snap.records[i].operationId, expectedSeq);
			QCOMPARE(snap.records[i].durationNs, (expectedSeq % 100) * 1'000ULL);
		}

		// Concurrent multi-producer + concurrent reader snapshot tear-freedom check.
		timing::reset();
		constexpr int THREADS = 3;
		constexpr int PER_THREAD = 2500;
		std::atomic<bool> done {false};
		std::atomic<int> snapshotsTaken {0};
		std::atomic<bool> tornRead {false};

		std::thread reader([&] {
			while (!done.load(std::memory_order_acquire)) {
				const auto s = timing::snapshot();
				uint64_t prevSeq = 0;
				for (const auto& rec: s.records) {
					if (rec.sequence <= prevSeq || rec.endNs < rec.startNs
					    || rec.durationNs != (rec.endNs - rec.startNs)
					    || static_cast<size_t>(rec.kind) >= timing::TIMING_KIND_COUNT)
					{
						tornRead.store(true, std::memory_order_release);
						return;
					}
					prevSeq = rec.sequence;
				}
				snapshotsTaken.fetch_add(1, std::memory_order_relaxed);
			}
		});

		std::vector<std::thread> writers;
		writers.reserve(THREADS);
		for (int t = 0; t < THREADS; ++t) {
			writers.emplace_back([t] {
				for (int i = 1; i <= PER_THREAD; ++i) {
					const uint64_t start = static_cast<uint64_t>(t * 100'000 + i) * 1'000ULL;
					const uint64_t dur = static_cast<uint64_t>(i % 200) * 1'000ULL;
					timing::record(
					    static_cast<timing::TimingKind>(t % 3),
					    start,
					    start + dur,
					    static_cast<uint64_t>(t * 10'000 + i),
					    t
					);
				}
			});
		}

		for (auto& w: writers) w.join();
		done.store(true, std::memory_order_release);
		reader.join();

		QVERIFY(!tornRead.load());
		const auto finalSnap = timing::snapshot();
		QCOMPARE(finalSnap.totalWritten, static_cast<uint64_t>(THREADS * PER_THREAD));
		QVERIFY(finalSnap.records.size() <= timing::DEFAULT_RING_CAPACITY);
		QVERIFY(finalSnap.overwritten == finalSnap.totalWritten - timing::DEFAULT_RING_CAPACITY);
	}

	void jsonExportIsContentFreeAndRoundTrips() {
		resetAll(true);

		constexpr uintptr_t CANARY_HWND = 0x1234ABCDULL;
		constexpr DWORD CANARY_TID = 0x55AA77U;
		gFake.foreground = reinterpret_cast<HWND>(uintptr_t(0x99887766ULL));
		gFake.foregroundThreadId = CANARY_TID;
		gFake.setForegroundResults = {FALSE, TRUE};
		gFake.attachDelayNs = 800 * MS;
		gFake.detachDelayNs = 120 * MS;
		QVERIFY(qs::windows::requestForegroundWindow(
		    reinterpret_cast<HWND>(CANARY_HWND),
		    qs::windows::ActivationSource::Hook
		));

		gFake.nextHookDelayNs = 900 * MS;
		KBDLLHOOKSTRUCT secretKey {};
		secretKey.vkCode = 'S';
		secretKey.scanCode = 0x1F;
		secretKey.time = 50'000U;
		QCOMPARE(hookProc(HC_ACTION, WM_KEYDOWN, reinterpret_cast<LPARAM>(&secretKey)), LRESULT(0));

		QTemporaryDir dir;
		QVERIFY(dir.isValid());
		const QString exportPath = dir.filePath(QStringLiteral("timing-summary.json"));
		QVERIFY(timing::exportSummaryToFile(exportPath, 50 * MS, 64));

		QFile file(exportPath);
		QVERIFY(file.open(QIODevice::ReadOnly));
		const QByteArray raw = file.readAll();
		const QString text = QString::fromUtf8(raw).toLower();

		// Must never contain raw handles, thread IDs, key fields, window titles, or clipboard fields.
		for (const auto* forbidden: {
		         "vkcode",
		         "virtualkey",
		         "scancode",
		         "character",
		         "windowtitle",
		         "title",
		         "clipboard",
		         "cmdline",
		         "commandline",
		         "1234abcd",
		         "99887766",
		         "55aa77",
		     })
		{
			QVERIFY2(
			    !text.contains(QLatin1String(forbidden)),
			    qPrintable(QStringLiteral("Unexpected sensitive token in export: %1").arg(QLatin1String(forbidden)))
			);
		}

		QJsonParseError err {};
		const auto doc = QJsonDocument::fromJson(raw, &err);
		QCOMPARE(err.error, QJsonParseError::NoError);
		QVERIFY(doc.isObject());
		const auto root = doc.object();
		QCOMPARE(root.value(QStringLiteral("schemaVersion")).toInt(), 1);
		QCOMPARE(root.value(QStringLiteral("ringCapacity")).toInteger(), static_cast<qint64>(timing::DEFAULT_RING_CAPACITY));

		const auto buckets = root.value(QStringLiteral("buckets")).toObject();
		for (size_t i = 0; i < timing::TIMING_KIND_COUNT; ++i) {
			const auto key = QString::fromLatin1(timing::kindName(static_cast<timing::TimingKind>(i)));
			QVERIFY2(buckets.contains(key), qPrintable(key));
			const auto b = buckets.value(key).toObject();
			for (const auto* statKey: {"count", "stallCount", "minNs", "p50Ns", "p95Ns", "p99Ns", "maxNs"}) {
				QVERIFY(b.contains(QLatin1String(statKey)));
			}
		}

		const auto stalls = root.value(QStringLiteral("recentStalls")).toArray();
		QVERIFY(stalls.size() >= 4); // attach, detach, request, nextHook
	}
};

QTEST_GUILESS_MAIN(TestInputTiming)
#include "input_timing_test.moc"
