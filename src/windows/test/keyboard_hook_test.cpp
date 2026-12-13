#include <algorithm>
#include <array>
#include <deque>
#include <map>
#include <semaphore>
#include <span>
#include <vector>

#include <qcoreapplication.h>
#include <qtest.h>
#include <windows.h>

namespace {
UINT WINAPI fakeSendInput(UINT count, LPINPUT inputs, int size);
SHORT WINAPI fakeGetAsyncKeyState(int vk);
SHORT WINAPI fakeGetKeyState(int vk);
LONG WINAPI fakeGetMessageTime();
LPARAM WINAPI fakeGetMessageExtraInfo();
LRESULT WINAPI fakeCallNextHookEx(HHOOK hook, int code, WPARAM message, LPARAM data);
BOOL WINAPI fakePostMessageW(HWND target, UINT message, WPARAM id, LPARAM serial);
BOOL WINAPI fakePostThreadMessageW(DWORD thread, UINT message, WPARAM id, LPARAM serial);
UINT_PTR WINAPI fakeSetTimer(HWND, UINT_PTR, UINT, TIMERPROC);
BOOL WINAPI fakeKillTimer(HWND, UINT_PTR);
HWND WINAPI fakeGetForegroundWindow();
DWORD WINAPI fakeGetWindowThreadProcessId(HWND hwnd, LPDWORD processId);
HDESK WINAPI fakeOpenInputDesktop(DWORD flags, BOOL inherit, ACCESS_MASK access);
BOOL WINAPI fakeCloseDesktop(HDESK desktopHandle);
HANDLE WINAPI fakeOpenProcess(DWORD access, BOOL inherit, DWORD pid);
BOOL WINAPI fakeOpenProcessToken(HANDLE process, DWORD access, PHANDLE token);
BOOL WINAPI fakeGetTokenInformation(HANDLE token, TOKEN_INFORMATION_CLASS kind, LPVOID buffer, DWORD size, PDWORD needed);
} // namespace

// Exercise the actual callbacks and replay path, without installing a hook,
// posting to a real window, querying live keys or injecting desktop input.
#define SendInput fakeSendInput
#define GetAsyncKeyState fakeGetAsyncKeyState
#define GetKeyState fakeGetKeyState
#define GetMessageTime fakeGetMessageTime
#define GetMessageExtraInfo fakeGetMessageExtraInfo
#define CallNextHookEx fakeCallNextHookEx
#define PostMessageW fakePostMessageW
#define PostThreadMessageW fakePostThreadMessageW
#define SetTimer fakeSetTimer
#define KillTimer fakeKillTimer
#define GetForegroundWindow fakeGetForegroundWindow
#define GetWindowThreadProcessId fakeGetWindowThreadProcessId
#define OpenInputDesktop fakeOpenInputDesktop
#define CloseDesktop fakeCloseDesktop
#define OpenProcess fakeOpenProcess
#define OpenProcessToken fakeOpenProcessToken
#define GetTokenInformation fakeGetTokenInformation
#include "../keyboard_hook.cpp"
#include "../input_mask.cpp"
#include "../super_drag_input.hpp"
#undef SendInput
#undef GetAsyncKeyState
#undef GetKeyState
#undef GetMessageTime
#undef GetMessageExtraInfo
#undef CallNextHookEx
#undef PostMessageW
#undef PostThreadMessageW
#undef SetTimer
#undef KillTimer
#undef GetForegroundWindow
#undef GetWindowThreadProcessId
#undef OpenInputDesktop
#undef CloseDesktop
#undef OpenProcess
#undef OpenProcessToken
#undef GetTokenInformation

namespace {
bool fakeRelayConnected = false;
}

namespace qs::windows::elevated_helper {
bool relayConnected() { return fakeRelayConnected; }
} // namespace qs::windows::elevated_helper

namespace qs::windows {
void prioritizeInputThread(int) {}
HWND hwndOf(const QWindow*) { return nullptr; }
void setExStyleBits(HWND, LONG_PTR, bool) {}
bool SuperDragManager::onMouseHook(WPARAM, const MSLLHOOKSTRUCT*) { return false; }
void SuperDragManager::onHookStopped() {}
void DesktopDropManager::onMouseHook(WPARAM, const MSLLHOOKSTRUCT*) {}
} // namespace qs::windows

namespace {
using namespace qs::windows::hotkeys;

struct ObserverPost {
	UINT message = 0;
	WPARAM wParam = 0;
	LPARAM lParam = 0;
};

struct FakeProcess {
	std::shared_ptr<void> life;
	DWORD integrity;
};

struct FakeDesktop {
	std::array<bool, 256> down {};
	std::deque<INPUT> injected;
	std::vector<KBDLLHOOKSTRUCT> delivered;
	std::vector<HookEvent> posted;
	std::vector<ObserverPost> hookPosts;
	std::vector<ObserverPost> observerPosts;
	std::vector<UINT> threadPosts;
	bool discardMasks = false;
	bool filterBeforeUs = false;
	bool mutateMasks = false;
	bool captureWin = false;
	bool discardInjected = false;
	bool failInjection = false;
	UINT maxInjection = UINT_MAX;
	int injections = 0;
	int hotkeys = 0;
	int registeredVk = 0;
	bool winUsed = false;
	bool startOpened = false;
	bool inMouseHook = false;
	int maskChainCalls = 0;
	int otherChainCalls = 0;
	int timersArmed = 0;
	int timersKilled = 0;
	HWND foreground = nullptr;
	DWORD foregroundPid = 0;
	std::deque<HWND> foregroundReads;
	std::map<HWND, DWORD> windowPids;
	std::map<DWORD, FakeProcess> processes;
	std::map<HANDLE, DWORD> processLevels;
	std::map<HANDLE, DWORD> tokenLevels;
	int processQueries = 0;
	int tokenQueries = 0;
	bool foreignDesktop = false;
	int missingPanelKey = 0;
	DWORD messageTime = 0;
	LPARAM messageExtraInfo = 0;
};

FakeDesktop desktop;

UINT_PTR WINAPI fakeSetTimer(HWND, UINT_PTR, UINT interval, TIMERPROC) {
	desktop.timersArmed++;
	Q_ASSERT(interval == 1000);
	return 42;
}
BOOL WINAPI fakeKillTimer(HWND, UINT_PTR timer) {
	desktop.timersKilled++;
	Q_ASSERT(timer == 42);
	return TRUE;
}

HWND WINAPI fakeGetForegroundWindow() {
	if (desktop.foregroundReads.empty()) return desktop.foreground;
	auto* foreground = desktop.foregroundReads.front();
	desktop.foregroundReads.pop_front();
	return foreground;
}

DWORD WINAPI fakeGetWindowThreadProcessId(HWND hwnd, LPDWORD processId) {
	auto entry = desktop.windowPids.find(hwnd);
	if (processId != nullptr) *processId = entry == desktop.windowPids.end() ? desktop.foregroundPid
	                                                                      : entry->second;
	return 1;
}

HDESK WINAPI fakeOpenInputDesktop(DWORD, BOOL, ACCESS_MASK) {
	return desktop.foreignDesktop ? nullptr : GetThreadDesktop(GetCurrentThreadId());
}

BOOL WINAPI fakeCloseDesktop(HDESK) { return TRUE; }

HANDLE WINAPI fakeOpenProcess(DWORD access, BOOL, DWORD pid) {
	desktop.processQueries++;
	const auto it = desktop.processes.find(pid);
	if (it == desktop.processes.end() || (access & SYNCHRONIZE) == 0) return nullptr;
	HANDLE handle = nullptr;
	if (!DuplicateHandle(
	        GetCurrentProcess(), it->second.life.get(), GetCurrentProcess(), &handle, 0, FALSE,
	        DUPLICATE_SAME_ACCESS
	    ))
		return nullptr;
	desktop.processLevels[handle] = it->second.integrity;
	return handle;
}

BOOL WINAPI fakeOpenProcessToken(HANDLE process, DWORD, PHANDLE token) {
	desktop.tokenQueries++;
	const auto it = desktop.processLevels.find(process);
	const auto level = process == GetCurrentProcess() ? DWORD(SECURITY_MANDATORY_MEDIUM_RID)
	                   : it != desktop.processLevels.end() ? it->second : 0;
	if (level == 0) return FALSE;
	*token = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (*token == nullptr) return FALSE;
	desktop.tokenLevels[*token] = level;
	return TRUE;
}

BOOL WINAPI fakeGetTokenInformation(HANDLE token, TOKEN_INFORMATION_CLASS kind, LPVOID buffer, DWORD size, PDWORD needed) {
	const auto it = desktop.tokenLevels.find(token);
	if (kind != TokenIntegrityLevel || it == desktop.tokenLevels.end()) return FALSE;
	*needed = sizeof(TOKEN_MANDATORY_LABEL) + GetSidLengthRequired(1);
	if (buffer == nullptr || size < *needed) return FALSE;
	auto* label = static_cast<TOKEN_MANDATORY_LABEL*>(buffer);
	auto* sid = static_cast<void*>(label + 1);
	SID_IDENTIFIER_AUTHORITY authority = SECURITY_MANDATORY_LABEL_AUTHORITY;
	if (!InitializeSid(sid, &authority, 1)) return FALSE;
	*GetSidSubAuthority(sid, 0) = it->second;
	label->Label = {.Sid = sid, .Attributes = SE_GROUP_INTEGRITY};
	return TRUE;
}

void addProcess(DWORD pid, DWORD integrity = SECURITY_MANDATORY_MEDIUM_RID) {
	auto life = std::shared_ptr<void>(CreateEventW(nullptr, TRUE, FALSE, nullptr), [](HANDLE handle) {
		if (handle != nullptr) CloseHandle(handle);
	});
	Q_ASSERT(life != nullptr);
	desktop.processes[pid] = {.life = std::move(life), .integrity = integrity};
}

void sampleWindow(HWND hwnd) {
	foregroundChanged(nullptr, EVENT_SYSTEM_FOREGROUND, hwnd, OBJID_WINDOW, 0, 0, 0);
}

const auto foregroundA = reinterpret_cast<HWND>(0x1000);
const auto foregroundB = reinterpret_cast<HWND>(0x2000);
constexpr DWORD PID_A = 100;
constexpr DWORD PID_B = 200;

void setBlockedForeground() {
	desktop.foreground = foregroundB;
	desktop.windowPids[foregroundB] = PID_B;
	sampleWindow(foregroundB);
}

UINT WINAPI fakeSendInput(UINT count, LPINPUT inputs, int size) {
	desktop.injections++;
	if (size != sizeof(INPUT) || desktop.failInjection) return 0;
	count = std::min(count, desktop.maxInjection);
	for (UINT i = 0; i < count; i++) desktop.injected.push_back(inputs[i]);
	return count;
}

SHORT WINAPI fakeGetAsyncKeyState(int vk) {
	if (vk == VK_CONTROL) return (desktop.down[VK_LCONTROL] || desktop.down[VK_RCONTROL]) ? SHORT(0x8000) : 0;
	if (vk == VK_SHIFT) return (desktop.down[VK_LSHIFT] || desktop.down[VK_RSHIFT]) ? SHORT(0x8000) : 0;
	return desktop.down.at(vk) ? SHORT(0x8000) : 0;
}

SHORT WINAPI fakeGetKeyState(int vk) {
	return vk == desktop.missingPanelKey ? 0 : fakeGetAsyncKeyState(vk);
}

LONG WINAPI fakeGetMessageTime() { return static_cast<LONG>(desktop.messageTime); }
LPARAM WINAPI fakeGetMessageExtraInfo() { return desktop.messageExtraInfo; }

LRESULT WINAPI fakeCallNextHookEx(HHOOK, int, WPARAM, LPARAM data) {
	if (desktop.inMouseHook) return 0;

	auto* info = reinterpret_cast<const KBDLLHOOKSTRUCT*>(data);
	if (info->vkCode == KeyboardHook::MASK_KEY) {
		desktop.maskChainCalls++;
		return desktop.discardMasks ? 1 : 0;
	}
	desktop.otherChainCalls++;
	return 0;
}

BOOL WINAPI fakePostMessageW(HWND, UINT message, WPARAM wParam, LPARAM lParam) {
	if (message >= WM_APP && message < WM_APP + HookEventCount) {
		desktop.posted.push_back(static_cast<HookEvent>(message - WM_APP));
		desktop.hookPosts.push_back({.message = message, .wParam = wParam, .lParam = lParam});
	} else {
		desktop.observerPosts.push_back({.message = message, .wParam = wParam, .lParam = lParam});
	}
	return TRUE;
}

BOOL WINAPI fakePostThreadMessageW(DWORD thread, UINT message, WPARAM wParam, LPARAM lParam) {
	// Worker lifetime tests use real fixture threads, but panel tests use ID 1.
	if (thread != 1) return PostThreadMessageW(thread, message, wParam, lParam);
	desktop.threadPosts.push_back(message);
	return TRUE;
}

void deliverToSystem(const KBDLLHOOKSTRUCT& info) {
	auto up = (info.flags & LLKHF_UP) != 0;
	// Model the system after the hook chain: only a delivered key can mask
	// the Win sequence. SendInput accepting an event is not proof of delivery.
	auto win = info.vkCode == VK_LWIN || info.vkCode == VK_RWIN;
	auto winDown = desktop.down[VK_LWIN] || desktop.down[VK_RWIN];
	if (info.vkCode == desktop.registeredVk && !up && winDown) {
		desktop.hotkeys++;
		return; // RegisterHotKey consumes this key, not an ordinary key mask.
	}
	if (win && !up && !winDown) desktop.winUsed = false;
	if (!win && !up && winDown) desktop.winUsed = true;
	if (win && up && winDown && !desktop.winUsed) desktop.startOpened = true;
	desktop.down.at(info.vkCode) = !up;
	desktop.delivered.push_back(info);
}

void dispatch(KBDLLHOOKSTRUCT info) {
	// A newer hook runs BEFORE ours, including for our SendInput events.
	// Returning zero without CallNextHookEx cannot bypass this filter.
	if (desktop.filterBeforeUs) {
		if (desktop.discardInjected && (info.flags & LLKHF_INJECTED)) return;
		if (desktop.captureWin && (info.vkCode == VK_LWIN || info.vkCode == VK_RWIN)) return;
		if ((info.flags & LLKHF_INJECTED) && info.vkCode == KeyboardHook::MASK_KEY) {
			desktop.maskChainCalls++;
			if (desktop.discardMasks) return;
			if (desktop.mutateMasks) info.flags |= LLKHF_UP;
		}
	}
	auto message = (info.flags & LLKHF_UP) != 0 ? WM_KEYUP : WM_KEYDOWN;
	if (hookProc(HC_ACTION, message, reinterpret_cast<LPARAM>(&info)) == 0) deliverToSystem(info);
}

void drainInput() {
	while (!desktop.injected.empty()) {
		auto input = desktop.injected.front().ki;
		desktop.injected.pop_front();
		dispatch(
		    KBDLLHOOKSTRUCT {
		        .vkCode = input.wVk,
		        .scanCode = input.wScan,
		        .flags = static_cast<DWORD>(
		            LLKHF_INJECTED | ((input.dwFlags & KEYEVENTF_KEYUP) ? LLKHF_UP : 0)
		            | ((input.dwFlags & KEYEVENTF_EXTENDEDKEY) ? LLKHF_EXTENDED : 0)
		        ),
		        .time = input.time != 0 ? input.time : 200,
		        .dwExtraInfo = input.dwExtraInfo,
		    }
		);
	}
}

void physical(DWORD vk, bool up, DWORD time) {
	dispatch(KBDLLHOOKSTRUCT {.vkCode = vk, .flags = up ? DWORD(LLKHF_UP) : 0, .time = time});
	drainInput();
}

void mouse(WPARAM message, DWORD time) {
	MSLLHOOKSTRUCT info {};
	info.pt = POINT {.x = 640, .y = 360};
	info.time = time;
	desktop.inMouseHook = true;
	qs::windows::InputMaskTracker::dispatchMouseHookForTesting(
	    HC_ACTION,
	    message,
	    reinterpret_cast<LPARAM>(&info) // NOLINT(performance-no-int-to-ptr)
	);
	desktop.inMouseHook = false;
}

int taps() {
	return static_cast<int>(std::count(desktop.posted.begin(), desktop.posted.end(), HookTapped));
}

void enablePanelGuard() {
	gThreadId.store(1);
	keyboardHookState.active = true;
}

bool panelMessage(
    ForegroundWinGuard& guard, UINT message, WPARAM key, DWORD time = 0, LPARAM lParam = 0
) {
	desktop.messageTime = time;
	MSG msg {};
	msg.hwnd = foregroundA;
	msg.message = message;
	msg.wParam = key;
	msg.lParam = lParam;
	return guard.handleMessage(msg);
}

bool panelEvent(ForegroundWinGuard& guard, const KBDLLHOOKSTRUCT& info) {
	desktop.messageExtraInfo = static_cast<LPARAM>(info.dwExtraInfo);
	const auto message = (info.flags & LLKHF_UP) != 0 ? WM_KEYUP : WM_KEYDOWN;
	return panelMessage(guard, message, info.vkCode, info.time);
}
} // namespace

class KeyboardHookTest: public QObject {
	Q_OBJECT;

private slots:
	void taskbarSwitchRoutesThroughTheExistingHook_data() {
		QTest::addColumn<bool>("deferred");
		QTest::addColumn<bool>("fail");
		QTest::newRow("forwarded") << false << false;
		QTest::newRow("deferred") << true << false;
		QTest::newRow("failed-mask-release") << false << true;
	}

	void taskbarSwitchRoutesThroughTheExistingHook() {
		QFETCH(bool, deferred);
		QFETCH(bool, fail);
		if (!deferred) KeyboardHook::setSnapshot(nullptr);
		physical(VK_LWIN, false, 100);
		physical('B', false, 110);
		physical('B', false, 120);
		physical('B', true, 130);
		desktop.failInjection = fail;
		physical(VK_LWIN, true, 140);
		QVERIFY(!desktop.down[VK_LWIN]);
		auto deliveredB =
		    std::count_if(desktop.delivered.begin(), desktop.delivered.end(), [](const auto& info) {
			    return info.vkCode == 'B';
		    });
		QCOMPARE(deliveredB, taskbarShortcutFilterEnabled() ? 0 : 3);
		QVERIFY(!desktop.startOpened || fail);
		if (taskbarShortcutFilterEnabled() && !deferred) {
			QCOMPARE(desktop.injections, 1);
		}
	}

	void taskbarHookBindHasPriority() {
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers.push_back(
		    {.kind = HookTrigger::Combo, .combo = {.mods = ModSuper, .vk = 'B'}, .id = 25}
		);
		KeyboardHook::setSnapshot(snapshot);
		physical(VK_LWIN, false, 100);
		physical('B', false, 110);
		physical('B', true, 120);
		physical(VK_LWIN, true, 130);
		QCOMPARE(desktop.posted, (std::vector<HookEvent> {HookPressed, HookReleased}));
		QCOMPARE(desktop.hookPosts.front().wParam, hookEventWParam(25, gHookGeneration.load()));
		QVERIFY(desktop.delivered.empty());
		QVERIFY(!desktop.startOpened);
	}

	void taskbarFiltersNativeWinWithoutRoutingShellBinds_data() {
		QTest::addColumn<bool>("hookSawDown");
		QTest::addColumn<bool>("allowedAtChord");
		QTest::newRow("bypassed-then-allowed") << true << true;
		QTest::newRow("missed-win-down") << false << true;
		QTest::newRow("foreground-still-elevated") << true << false;
	}

	void taskbarFiltersNativeWinWithoutRoutingShellBinds() {
		QFETCH(bool, hookSawDown);
		QFETCH(bool, allowedAtChord);
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->nativeSuperTap = true; // Isolate release masking to the taskbar filter.
		snapshot->triggers = {
		    {.kind = HookTrigger::Combo, .combo = {.mods = ModSuper, .vk = '1'}, .id = 25},
		    {.kind = HookTrigger::Combo, .combo = {.vk = '1'}, .id = 26},
		};
		KeyboardHook::setSnapshot(snapshot);
		if (hookSawDown) {
			addProcess(PID_B, SECURITY_MANDATORY_HIGH_RID);
			setBlockedForeground();
			physical(VK_LWIN, false, 100);
			QVERIFY(gWin[0].bypassed);
		} else {
			deliverToSystem({.vkCode = VK_LWIN, .time = 100});
		}
		QVERIFY(desktop.down[VK_LWIN]);
		QVERIFY(!KeyboardHook::superDown());
		if (allowedAtChord) desktop.foreground = foregroundA;

		physical('1', false, 110);
		// A native repeat must keep the release mask pending. Leave the
		// missed-down case untracked all the way through the release.
		if (hookSawDown) physical(VK_LWIN, false, 115);
		physical('1', false, 120);
		physical('1', true, 130);
		physical(VK_LWIN, true, 140);

		const auto filtered = allowedAtChord && taskbarShortcutFilterEnabled();
		const auto deliveredDigit = std::ranges::count(desktop.delivered, DWORD('1'), &KBDLLHOOKSTRUCT::vkCode);
		QCOMPARE(deliveredDigit, filtered ? 0 : 3);
		QVERIFY(desktop.posted.empty());
		QVERIFY(!desktop.down[VK_LWIN]);
		QVERIFY(!desktop.startOpened);
		QCOMPARE(desktop.injections, int(filtered));
	}

	void taskbarMaskedReleasePreservesMetadataAndFailureFallback_data() {
		QTest::addColumn<int>("limit");
		for (int limit = 0; limit <= 3; limit++) {
			QTest::newRow(qPrintable(QString::number(limit))) << limit;
		}
	}

	void taskbarMaskedReleasePreservesMetadataAndFailureFallback() {
		QFETCH(int, limit);
		TaskbarShortcutFilter filter;
		filter.handle(VK_RWIN, false, false, 0, false);
		QVERIFY(filter.handle('T', false, false, ModSuper, false).swallow);
		auto decision = filter.handle(VK_RWIN, true, false, 0, false);
		QVERIFY(decision.maskedRelease);
		KBDLLHOOKSTRUCT up {
		    .vkCode = VK_RWIN,
		    .scanCode = 0x5C,
		    .flags = LLKHF_UP | LLKHF_EXTENDED,
		    .time = 200,
		    .dwExtraInfo = 0
		};
		desktop.maxInjection = limit;
		// Taskbar opted into masking the release of a known native chord.
		gWin[1].down = true;
		QCOMPARE(onWin(gNoRouting, &up, true, foregroundIntegrity(), decision.maskedRelease).swallow, limit == 3);
		QCOMPARE(desktop.injections, 1);
		QCOMPARE(desktop.injected.size(), size_t(limit));
		if (limit == 3) {
			auto replay = desktop.injected.back().ki;
			QCOMPARE(replay.wVk, WORD(VK_RWIN));
			QCOMPARE(replay.wScan, WORD(0x5C));
			QCOMPARE(replay.dwFlags, DWORD(KEYEVENTF_KEYUP | KEYEVENTF_EXTENDEDKEY));
			QCOMPARE(replay.dwExtraInfo, KeyboardHook::INJECTION_MARKER);
		}
	}

	void taskbarPolicyExactDecisionTable() {
		// Every modifier combination, all ten digits, and unrelated Win
		// chords from the supervisor's policy contract.
		for (int mods = 0; mods < 16; mods++) {
			for (int vk = 0; vk < 256; vk++) {
				bool win = (mods & ModSuper) != 0;
				bool shift = (mods & ModShift) != 0;
				bool ctrl = (mods & ModCtrl) != 0;
				bool alt = (mods & ModAlt) != 0;
				bool expected = win
				             && ((vk == 'T' && !ctrl && !alt) || (vk == 'B' && !shift && !ctrl && !alt)
				                 || (vk == VK_RETURN && alt && !shift && !ctrl)
				                 || (vk >= '0' && vk <= '9' && (alt ? !shift && !ctrl : !(shift && ctrl))));
				TaskbarShortcutFilter filter;
				QCOMPARE(filter.handle(vk, false, false, mods, false).swallow, expected);
			}
		}
	}

	void taskbarRepeatsAndKeyUpRemainOwnedAfterModifiersChange() {
		TaskbarShortcutFilter filter;
		QVERIFY(filter.handle('T', false, false, ModSuper, false).swallow);
		QVERIFY(filter.handle('T', false, false, ModCtrl, false).swallow);
		QVERIFY(filter.handle('T', true, false, 0, false).swallow);
		QVERIFY(!filter.handle('T', true, false, 0, false).swallow);
		auto release = filter.handle(VK_LWIN, true, false, 0, false);
		QVERIFY(release.maskedRelease);
		QVERIFY(!filter.handle(VK_LWIN, true, false, 0, false).maskedRelease);
	}

	void taskbarWaitsForLastWinAndIgnoresOwnInjections() {
		TaskbarShortcutFilter filter;
		filter.handle(VK_LWIN, false, false, 0, false);
		filter.handle(VK_RWIN, false, false, ModSuper, true);
		QVERIFY(!filter.handle('T', false, true, ModSuper, true).swallow);
		QVERIFY(filter.handle('T', false, false, ModSuper, true).swallow);
		QVERIFY(!filter.handle(VK_LWIN, true, false, 0, true).maskedRelease);
		QVERIFY(filter.handle(VK_RWIN, true, false, 0, false).maskedRelease);
	}

	void taskbarNewSequenceAndResetClearPendingMask() {
		TaskbarShortcutFilter filter;
		filter.handle(VK_LWIN, false, false, 0, false);
		filter.handle('1', false, false, ModSuper, false);
		// Repeats preserve the pending mask.
		filter.handle(VK_LWIN, false, false, ModSuper, false);
		QVERIFY(filter.handle(VK_LWIN, true, false, 0, false).maskedRelease);
		filter.handle(VK_LWIN, false, false, 0, false);
		filter.handle('2', false, false, ModSuper, false);
		// Only our injected up was seen, then a new physical sequence.
		filter.handle(VK_LWIN, true, true, 0, false);
		filter.handle(VK_LWIN, false, false, 0, false);
		QVERIFY(!filter.handle(VK_LWIN, true, false, 0, false).maskedRelease);
		filter.reset();
		QVERIFY(!filter.handle('2', true, false, 0, false).swallow);
		QVERIFY(!filter.handle(-1, false, false, ModSuper, false).swallow);
		QVERIFY(!filter.handle(256, false, false, ModSuper, false).swallow);
	}

	void taskbarBindsWinWithoutClaimingTheirRelease() {
		TaskbarShortcutFilter filter;
		QVERIFY(!filter.handle('B', false, false, ModSuper, false, true).swallow);
		QVERIFY(!filter.handle(VK_LWIN, true, false, 0, false).maskedRelease);
	}

	void winLeaseTimerOnlyRunsDuringTrackedHolds() {
		physical('A', false, 100);
		QCOMPARE(desktop.timersArmed, 0);
		physical(VK_LWIN, false, 110);
		QCOMPARE(desktop.timersArmed, 1);
		physical(VK_RWIN, false, 120);
		physical(VK_LWIN, true, 130);
		QCOMPARE(desktop.timersArmed, 1);
		QCOMPARE(desktop.timersKilled, 0);
		physical(VK_RWIN, true, 140);
		QCOMPARE(desktop.timersKilled, 1);
		physical(VK_LWIN, false, 200);
		expireWin(200 + WIN_LEASE_MS, routingSnapshot().get());
		drainInput();
		QCOMPARE(desktop.timersArmed, 2);
		QCOMPARE(desktop.timersKilled, 2);
		QVERIFY(!KeyboardHook::superDown());
	}

	// Routing stopping must not strand physical state: the Super down the hook
	// swallowed still has to clear on its release, or ordinary clicks become
	// Super drags forever.
	void stoppingRoutingKeepsPhysicalSuperStateTracking() {
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers.push_back(
		    {.kind = HookTrigger::Combo, .combo = {.mods = ModSuper, .vk = 'O'}, .id = 1}
		);
		KeyboardHook::setSnapshot(snapshot);
		physical(VK_LWIN, false, 100);
		physical('O', false, 110);
		QVERIFY(KeyboardHook::superDown());

		// A feature still owns the physical hook when unregisterAll removes
		// the routing snapshot.
		gOwnership.hold();
		KeyboardHook::setSnapshot(nullptr);
		KeyboardHook::stop();

		physical('O', true, 120);
		physical(VK_LWIN, true, 130);
		gOwnership.drop();
		QVERIFY(!KeyboardHook::superDown());
	}

	// A key the old binds held is dropped with the routing: its release passes
	// and a restarted map must not see it as the old bind's repeat.
	void restartedRoutingDoesNotMatchAKeyHeldBeforeTheStop() {
		auto first = std::make_shared<HookSnapshot>();
		first->triggers.push_back(
		    {.kind = HookTrigger::Combo, .combo = {.mods = ModSuper, .vk = 'O'}, .id = 1}
		);
		KeyboardHook::setSnapshot(first);
		physical(VK_LWIN, false, 100);
		physical('O', false, 110);
		gOwnership.hold();
		KeyboardHook::setSnapshot(nullptr);
		KeyboardHook::stop();
		physical('O', true, 120);
		physical(VK_LWIN, true, 130);

		auto second = std::make_shared<HookSnapshot>();
		second->triggers.push_back(
		    {.kind = HookTrigger::Combo, .combo = {.mods = ModSuper, .vk = 'E'}, .id = 2}
		);
		KeyboardHook::setSnapshot(second);

		desktop.delivered.clear();
		physical('O', false, 200);

		auto delivered = std::ranges::any_of(desktop.delivered, [](const KBDLLHOOKSTRUCT& info) {
			return info.vkCode == 'O' && (info.flags & LLKHF_UP) == 0;
		});
		gOwnership.drop();
		QVERIFY2(delivered, "an unbound O after restart was consumed as the old bind's repeat");

		physical('O', true, 210);
		KeyboardHook::setSnapshot(nullptr);
	}

	// Esc cancelling a Super drag must not depend on configured keybinds. The
	// hook is shared: the hotkey manager's routing and a feature's holder are
	// both needs, and the hook runs while either is set.
	void hookOwnershipKeepsTheHookForAHolder() {
		HookOwnership ownership;

		QVERIFY(!ownership.needed());
		ownership.hold();
		QVERIFY(ownership.needed());
		ownership.drop();
		QVERIFY(!ownership.needed());
	}

	void hookOwnershipIgnoresUnpairedDrops() {
		HookOwnership ownership;

		// A spurious release must not take the hook from another owner.
		ownership.drop();
		QCOMPARE(ownership.holders(), 0);
		QVERIFY(!ownership.needed());

		ownership.hold();
		ownership.hold();
		ownership.drop();
		QVERIFY(ownership.needed());
		ownership.drop();
		QVERIFY(!ownership.needed());
	}

	void hookOwnershipKeepsTheHookWhileRoutingEnds() {
		HookOwnership ownership;

		ownership.setRouting(true);
		ownership.hold();
		QVERIFY(ownership.needed());

		// No hook-backed bind is left, but the holder still needs the hook.
		ownership.setRouting(false);
		QVERIFY(ownership.needed());
		ownership.drop();
		QVERIFY(!ownership.needed());

		// Routing alone keeps it too, so a stop after an unpaired start is safe.
		ownership.setRouting(true);
		QVERIFY(ownership.needed());
		ownership.setRouting(false);
		QVERIFY(!ownership.needed());
	}

	void submapShutdownReleasesForwardedWinAfterSnapshotRemoval() {
		physical(VK_LWIN, false, 100);
		physical('E', false, 110); // Native chord forwards the deferred Win-down.
		QVERIFY(desktop.down[VK_LWIN]);
		KeyboardHook::setSnapshot(nullptr); // unregisterAll precedes stop/reload.
		resetPhysicalState();
		drainInput();
		QVERIFY(!desktop.down[VK_LWIN]);
		QVERIFY(!KeyboardHook::superDown());
	}

	void submapModifierTapsPostTheSelectedTrigger_data() {
		QTest::addColumn<int>("vk");
		QTest::addColumn<int>("modifier");
		QTest::newRow("ctrl") << int(VK_LCONTROL) << int(ModCtrl);
		QTest::newRow("shift") << int(VK_LSHIFT) << int(ModShift);
		QTest::newRow("alt") << int(VK_LMENU) << int(ModAlt);
		QTest::newRow("super") << int(VK_LWIN) << int(ModSuper);
	}

	void submapModifierTapsPostTheSelectedTrigger() {
		QFETCH(int, vk);
		QFETCH(int, modifier);
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->serial = 613;
		snapshot->triggers.push_back({
		    .kind = HookTrigger::Tap,
		    .combo = {.lone = static_cast<uint8_t>(modifier)},
		    .id = 27,
		});
		KeyboardHook::setSnapshot(snapshot);
		physical(vk, false, 100);
		physical(vk, true, 200);
		QCOMPARE(taps(), 1);
		QCOMPARE(desktop.hookPosts.size(), size_t(1));
		QCOMPARE(desktop.hookPosts[0].message, UINT(WM_APP + HookTapped));
		QCOMPARE(desktop.hookPosts[0].wParam, hookEventWParam(27, gHookGeneration.load()));
		QCOMPARE(hookEventSerial(desktop.hookPosts[0].lParam), uint32_t(613));
		QVERIFY(!desktop.down.at(vk));
	}

	void submapAltTapAfterSuperDragPostsEvenWhenInjectionFails() {
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->serial = 614;
		snapshot->triggers = {
		    {.kind = HookTrigger::Tap, .combo = {.lone = ModSuper}, .id = 1},
		    {.kind = HookTrigger::Tap, .combo = {.lone = ModAlt}, .id = 2},
		};
		KeyboardHook::setSnapshot(snapshot);
		physical(VK_LWIN, false, 100);
		KeyboardHook::noteSuperChord();
		physical(VK_LWIN, true, 200);
		desktop.failInjection = true;
		physical(VK_LMENU, false, 300);
		physical(VK_LMENU, true, 400);
		QCOMPARE(taps(), 1);
		QCOMPARE(desktop.hookPosts.back().wParam, hookEventWParam(2, gHookGeneration.load()));
		QCOMPARE(hookEventSerial(desktop.hookPosts.back().lParam), uint32_t(614));
		QVERIFY(!desktop.down[VK_LWIN]);
		QVERIFY(!desktop.down[VK_LMENU]); // Failed injection passes physical Alt-up.
	}

	void submapSwitchKeepsConsumedKeyUpsAndNativeChordsIntact() {
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->serial = 615;
		snapshot->triggers.push_back({
		    .kind = HookTrigger::Combo, .combo = {.mods = ModSuper, .vk = 'R'}, .id = 7});
		KeyboardHook::setSnapshot(snapshot);
		physical(VK_LWIN, false, 100);
		physical('R', false, 110);
		auto submap = std::make_shared<HookSnapshot>();
		submap->serial = 616;
		submap->triggers.push_back({
		    .kind = HookTrigger::Combo, .combo = {.vk = 'H'}, .id = 8});
		KeyboardHook::setSnapshot(submap);
		physical('R', true, 120);
		physical(VK_LWIN, true, 130);
		QCOMPARE(desktop.posted, (std::vector<HookEvent>{HookPressed, HookReleased}));
		QCOMPARE(desktop.hookPosts.back().wParam, hookEventWParam(7, gHookGeneration.load()));
		QCOMPARE(hookEventSerial(desktop.hookPosts.back().lParam), uint32_t(615));
		QVERIFY(desktop.delivered.empty());
		QVERIFY(!desktop.down[VK_LWIN]);
		physical(VK_LWIN, false, 200);
		physical('E', false, 210);
		physical('E', true, 220);
		physical(VK_LWIN, true, 230);
		QCOMPARE(desktop.delivered.size(), size_t(4)); // Native Win+E passes.
		QCOMPARE(desktop.posted.size(), size_t(2));
		QVERIFY(!desktop.down[VK_LWIN]);
	}

	void submapSnapshotSwitchCancelsTheOldModifierTap() {
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->serial = 10;
		snapshot->triggers.push_back({.kind = HookTrigger::Tap, .combo = {.lone = ModCtrl}});
		KeyboardHook::setSnapshot(snapshot);
		physical(VK_LCONTROL, false, 100);
		auto next = std::make_shared<HookSnapshot>(*snapshot);
		next->serial = 11;
		KeyboardHook::setSnapshot(next);
		physical(VK_LCONTROL, true, 200);
		QCOMPARE(taps(), 0); // A press in the old map is not a tap in the new one.
		QVERIFY(!desktop.down[VK_LCONTROL]);
	}

	void watchdogTimestampsCrossThe32BitZeroWithoutWrapping() {
		constexpr uint64_t zero = 1ULL << 32;
		constexpr auto install = zero - 1000;
		QVERIFY(!hookMissedInput(0, install, install));
		QVERIFY(!hookMissedInput(install - 1, install, install));
		QVERIFY(!hookMissedInput(zero, install, install));
		QVERIFY(!hookMissedInput(install + HOOK_STALE_INPUT_MS, install, install));
		QVERIFY(hookMissedInput(install + HOOK_STALE_INPUT_MS + 1, install, install));
		QVERIFY(!hookMissedInput(zero + 501, zero + 502, install));
		QVERIFY(!hookMissedInput(zero + 501, install, zero + 502));
	}

	void rawInputMessageTimeCrossesZeroWithoutBecomingNewer() {
		constexpr uint64_t zero = 1ULL << 32;
		constexpr DWORD beforeZero = 0xffffff00; // 256 ms before the 32-bit zero.
		QCOMPARE(tick64FromMessageTime(beforeZero, zero + 100), zero - 256);
		QCOMPARE(tick64FromMessageTime(100, zero - 256), zero + 100);
	}

	void unmatchedRawInputNeedsAGraceWindowBeforeRearming() {
		hookwatch::detail::HookState hook;
		hook.active = hook.needed = true;
		hook.installTick.store(100);
		hook.callbackTick.store(100);
		auto recovery = HookRecovery {.rawTick = 2000};
		auto attempts = 0;
		auto attempt = [&] {
			attempts++;
			return 4000;
		};
		QVERIFY(!recovery.poll(hook, 2000, true, ForegroundOwner::External, RecoveryDevice::Keyboard, attempt));
		QCOMPARE(recovery.unmatchedSince, uint64_t(2000));
		QVERIFY(!recovery.poll(hook, 3999, true, ForegroundOwner::External, RecoveryDevice::Keyboard, attempt));
		QVERIFY(recovery.poll(hook, 4000, true, ForegroundOwner::External, RecoveryDevice::Keyboard, attempt));
		QCOMPARE(attempts, 1);
	}

	void unmatchedOwnWindowKeyboardInputRearmsAfterGrace() {
		hookwatch::detail::HookState hook;
		hook.active = hook.needed = true;
		hook.installTick.store(100);
		hook.callbackTick.store(100);
		auto recovery = HookRecovery {.rawTick = 2000, .rawOwner = ForegroundOwner::OwnWindow};
		auto attempts = 0;
		auto attempt = [&] {
			attempts++;
			return 4000;
		};
		const auto owner = ForegroundOwner::OwnWindow;
		QVERIFY(!recovery.poll(hook, 2000, true, owner, RecoveryDevice::Keyboard, attempt));
		QCOMPARE(recovery.unmatchedSince, uint64_t(2000));
		QVERIFY(!recovery.poll(hook, 3999, true, owner, RecoveryDevice::Keyboard, attempt));
		QVERIFY(recovery.poll(hook, 4000, true, owner, RecoveryDevice::Keyboard, attempt));
		QCOMPARE(attempts, 1);
	}

	void unsafePollClearsTheUnmatchedGraceWindow() {
		hookwatch::detail::HookState hook;
		hook.active = hook.needed = true;
		hook.installTick.store(100);
		hook.callbackTick.store(100);
		auto recovery = HookRecovery {.rawTick = 2000};
		auto attempts = 0;
		auto attempt = [&] {
			attempts++;
			return 4000;
		};
		QVERIFY(!recovery.poll(hook, 2000, true, ForegroundOwner::External, RecoveryDevice::Keyboard, attempt));
		QCOMPARE(recovery.unmatchedSince, uint64_t(2000));
		QVERIFY(!recovery.poll(hook, 2100, false, ForegroundOwner::External, RecoveryDevice::Keyboard, attempt));
		QCOMPARE(recovery.unmatchedSince, uint64_t(0));
		QCOMPARE(recovery.unmatchedCallbackTick, uint64_t(0));

		// Later unmatched input starts a new grace window instead of inheriting
		// the expired one from before the unsafe poll.
		recovery.rawTick = 2101;
		QVERIFY(!recovery.poll(hook, 2101, true, ForegroundOwner::External, RecoveryDevice::Keyboard, attempt));
		QCOMPARE(recovery.unmatchedSince, uint64_t(2101));
		QCOMPARE(attempts, 0);
	}

	void hookCallbackSupersedingEvidenceRestartsTheGraceWindow() {
		hookwatch::detail::HookState hook;
		hook.active = hook.needed = true;
		hook.installTick.store(100);
		hook.callbackTick.store(100);
		auto recovery = HookRecovery {.rawTick = 2000};
		auto attempts = 0;
		auto attempt = [&] {
			attempts++;
			return 6100;
		};
		QVERIFY(!recovery.poll(hook, 2000, true, ForegroundOwner::External, RecoveryDevice::Keyboard, attempt));
		QCOMPARE(recovery.unmatchedSince, uint64_t(2000));

		// The hook later saw input at 2100, superseding the original evidence.
		// Input at 4100 is the first evidence unmatched after that callback.
		hook.callbackTick.store(2100);
		recovery.rawTick = 4100;
		QVERIFY(!recovery.poll(hook, 4100, true, ForegroundOwner::External, RecoveryDevice::Keyboard, attempt));
		QCOMPARE(recovery.unmatchedSince, uint64_t(4100));
		QVERIFY(!recovery.poll(hook, 6099, true, ForegroundOwner::External, RecoveryDevice::Keyboard, attempt));
		QVERIFY(recovery.poll(hook, 6100, true, ForegroundOwner::External, RecoveryDevice::Keyboard, attempt));
		QCOMPARE(attempts, 1);
	}

	void delayedRawInputMatchingAHookCallbackDoesNotRearm() {
		constexpr uint64_t zero = 1ULL << 32;
		constexpr auto queued = zero - 100;
		constexpr auto delivered = zero + 3000;
		const auto original = tick64FromMessageTime(static_cast<DWORD>(queued), delivered);
		hookwatch::detail::HookState hook;
		hook.active = hook.needed = true;
		hook.installTick.store(zero - 1000);
		hook.callbackTick.store(original + 1); // The healthy hook saw it before delivery.
		auto recovery = HookRecovery {.rawTick = original, .unmatchedSince = delivered - HOOK_UNMATCHED_GRACE_MS};
		auto attempts = 0;
		auto attempt = [&] {
			attempts++;
			return delivered;
		};
		QVERIFY(!recovery.poll(hook, delivered, true, ForegroundOwner::External, RecoveryDevice::Keyboard, attempt));
		QCOMPARE(attempts, 0);
		QCOMPARE(recovery.unmatchedSince, uint64_t(0));
	}

	void watchdogFindsAnEvictedDeviceWithoutTheOtherHook_data() {
		QTest::addColumn<bool>("keyboardStale");
		QTest::addColumn<bool>("otherActive");
		QTest::newRow("keyboard alone") << true << false;
		QTest::newRow("mouse alone") << false << false;
		QTest::newRow("keyboard while mouse is active") << true << true;
		QTest::newRow("mouse while keyboard is active") << false << true;
	}

	void watchdogFindsAnEvictedDeviceWithoutTheOtherHook() {
		QFETCH(bool, keyboardStale);
		QFETCH(bool, otherActive);
		hookwatch::detail::HookState keyboardState;
		hookwatch::detail::HookState mouseState;
		auto& stale = keyboardStale ? keyboardState : mouseState;
		auto& other = keyboardStale ? mouseState : keyboardState;
		stale.active = stale.needed = true;
		stale.callbackTick.store(100);
		stale.installTick.store(100);
		other.active = other.needed = otherActive;
		other.callbackTick.store(2200);
		auto keyboardRecovery = HookRecovery {.rawTick = 2200};
		auto mouseRecovery = HookRecovery {.rawTick = 2200};
		auto& staleRecovery = keyboardStale ? keyboardRecovery : mouseRecovery;
		// No device-specific evidence of an evicted hook, despite activity
		// on the other device. The missing callback alone is not evidence.
		staleRecovery.rawTick = 100;
		auto attempt = [] { return 2200; };
		const auto owner = ForegroundOwner::External;
		const auto keyboard = RecoveryDevice::Keyboard;
		const auto mouse = RecoveryDevice::Mouse;
		QVERIFY(!staleRecovery.poll(stale, 2200, true, owner, keyboardStale ? keyboard : mouse, attempt));
		staleRecovery.rawTick = 2201;
		// First tick only starts the unmatched-input grace window.
		QVERIFY(!keyboardRecovery.poll(keyboardState, 2201, true, owner, keyboard, attempt));
		QVERIFY(!mouseRecovery.poll(mouseState, 2201, true, owner, mouse, attempt));
		const auto afterGrace = 2201 + HOOK_UNMATCHED_GRACE_MS;
		QCOMPARE(keyboardRecovery.poll(keyboardState, afterGrace, true, owner, keyboard, attempt), keyboardStale);
		QCOMPARE(mouseRecovery.poll(mouseState, afterGrace, true, owner, mouse, attempt), !keyboardStale);
	}

	void watchdogBacksOffAfterFailedRearmerUntilOwnerLeaves() {
		hookwatch::detail::HookState hook;
		hook.active = hook.needed = true;
		auto recovery = HookRecovery {.rawTick = 3000, .unmatchedSince = 1000};
		uint64_t now = 3000;
		auto attempts = 0;
		auto attempt = [&] {
			attempts++;
			hook.active = false; // Re-arm failed; the owner still needs it.
			return now;
		};
		const auto owner = ForegroundOwner::External;
		const auto keyboard = RecoveryDevice::Keyboard;
		QVERIFY(recovery.poll(hook, now, true, owner, keyboard, attempt));
		for (uint64_t delay: {2000, 4000, 8000, 16000, 16000}) {
			now += delay - 1;
			QVERIFY(!recovery.poll(hook, now, true, owner, keyboard, attempt));
			QVERIFY(recovery.poll(hook, ++now, true, owner, keyboard, attempt));
		}
		QCOMPARE(attempts, 6);
		QVERIFY(hook.needed);
		hook.active = true; // A successful install restores the base delay.
		QVERIFY(!recovery.poll(hook, ++now, true, owner, keyboard, attempt));
		recovery.sessionPending = true;
		QVERIFY(recovery.poll(hook, ++now, true, owner, keyboard, attempt));
		QCOMPARE(recovery.nextAttempt, now + 2000);
		hook.needed = false;
		QVERIFY(!recovery.poll(hook, now + 16000, true, owner, keyboard, attempt));
		QCOMPARE(recovery.nextAttempt, uint64_t(0));
	}

	void sessionRecoveryCoalescesAndWaitsPastProtectedForeground() {
		SessionRecovery recovery;
		QVERIFY(recovery.resume(1000, true)); // Automatic resume.
		QVERIFY(!recovery.resume(1100, false)); // User-present resume.
		QVERIFY(!recovery.request(1200)); // Unlock or reconnect.
		QVERIFY(!recovery.take(1499, true));
		QVERIFY(!recovery.take(1500, false));
		QVERIFY(!recovery.take(10000, false));
		QVERIFY(recovery.take(12000, true));
		QVERIFY(!recovery.take(12000, true));
		QVERIFY(!recovery.request(12100));
		QVERIFY(!recovery.resume(20000, false)); // Late user-present broadcast.
		QVERIFY(recovery.resume(21000, true)); // A new automatic resume, even if suspend was missed.
		QVERIFY(recovery.take(21500, true));
		QVERIFY(recovery.request(25000)); // Standalone reconnect.
		QVERIFY(recovery.take(25500, true));
	}

	void rearmInvalidatesTheHookGenerationBeforePostingReset() {
		gHookGenerationLive.store(true);
		const auto before = gHookGeneration.load();
		auto snapshot = routingSnapshot();
		stopHookThread(true);
		const auto active = gHookGeneration.load();
		QCOMPARE(active, before + 1);
		QVERIFY(!desktop.hookPosts.empty());
		const auto& reset = desktop.hookPosts.front();
		QCOMPARE(reset.message, UINT(WM_APP + HookReset));
		QCOMPARE(hookEventGeneration(reset.wParam, reset.lParam), active);
		QCOMPARE(hookEventSerial(reset.lParam), snapshot->serial);

		// A key event queued by the old generation is distinguishable from the
		// reset and from every event posted by the next hook generation.
		const auto stale = hookEventWParam(12, before);
		QVERIFY(hookEventGeneration(stale, hookEventLParam(0, before)) != active);
		QCOMPARE(hookEventTriggerId(stale), uint32_t(12));

		constexpr uint64_t highGeneration = 0x123456789abcdef0;
		QCOMPARE(
		    hookEventGeneration(
		        hookEventWParam(12, highGeneration),
		        hookEventLParam(99, highGeneration)
		    ),
		    highGeneration
		);
		QCOMPARE(hookEventSerial(hookEventLParam(99, highGeneration)), uint32_t(99));
	}

	void sessionInfoExSnapshotCarriesConnectAndLockState() {
		WTSINFOEX_LEVEL1_W info {};
		info.SessionState = WTSActive;
		info.SessionFlags = WTS_SESSIONSTATE_UNLOCK;
		auto snapshot = sessionSnapshotFromInfoEx(info);
		QVERIFY(snapshot.connected);
		QVERIFY(!snapshot.locked);
		QVERIFY(snapshot.lockKnown);

		info.SessionState = WTSDisconnected;
		info.SessionFlags = WTS_SESSIONSTATE_LOCK;
		snapshot = sessionSnapshotFromInfoEx(info);
		QVERIFY(!snapshot.connected);
		QVERIFY(snapshot.locked);
		QVERIFY(snapshot.lockKnown);

		info.SessionState = WTSActive;
		info.SessionFlags = static_cast<LONG>(WTS_SESSIONSTATE_UNKNOWN);
		snapshot = sessionSnapshotFromInfoEx(info);
		QVERIFY(snapshot.connected);
		QVERIFY(snapshot.locked);
		QVERIFY(!snapshot.lockKnown);
	}

	void wtsRegistrationRetriesAndImmediatelyRequeriesSessionState() {
		SessionNotificationState state;
		auto registrationAttempts = 0;
		auto queries = 0;
		auto tryRegister = [&] {
			++registrationAttempts;
			return registrationAttempts >= 2;
		};
		auto querySnapshot = [&](SessionSnapshot& snapshot) {
			++queries;
			snapshot.connected = queries >= 2;
			snapshot.locked = queries < 2;
			snapshot.lockKnown = true;
			return true;
		};

		QVERIFY(!state.poll(tryRegister, querySnapshot));
		QVERIFY(!state.registered);
		QCOMPARE(registrationAttempts, 1);
		QCOMPARE(queries, 1);
		QVERIFY(!state.safe());

		// The next watchdog tick retries registration. A successful registration
		// is followed immediately by a fresh snapshot, and the prior disconnected
		// snapshot still counts as transition evidence.
		QVERIFY(state.poll(tryRegister, querySnapshot));
		QVERIFY(state.registered);
		QCOMPARE(registrationAttempts, 2);
		QCOMPARE(queries, 2);
		QVERIFY(state.safe());

		QVERIFY(!state.poll(tryRegister, querySnapshot));
		QCOMPARE(registrationAttempts, 2);
		QCOMPARE(queries, 2);
	}

	void polledSessionSnapshotSchedulesRecoveryWhenSessionBecomesUsable() {
		SessionNotificationState state;
		SessionRecovery recovery;
		const std::array snapshots {
		    std::pair {false, true},  // disconnected and locked
		    std::pair {true, true},   // reconnected but still locked
		    std::pair {true, false},  // unlocked and usable
		};
		auto queries = 0;
		auto registrationAttempts = 0;
		auto registrationStillFails = [&] {
			++registrationAttempts;
			return false;
		};
		auto querySnapshot = [&](SessionSnapshot& snapshot) {
			const auto index = std::min<size_t>(queries, snapshots.size() - 1);
			++queries;
			snapshot.connected = snapshots[index].first;
			snapshot.locked = snapshots[index].second;
			snapshot.lockKnown = true;
			return true;
		};

		QVERIFY(!state.poll(registrationStillFails, querySnapshot));
		QVERIFY(!state.safe());
		QVERIFY(!state.poll(registrationStillFails, querySnapshot));
		QVERIFY(!state.safe());
		QCOMPARE(recovery.pendingAt, uint64_t(0));

		constexpr uint64_t now = 1000;
		QVERIFY(state.poll(registrationStillFails, querySnapshot));
		QVERIFY(state.safe());
		QVERIFY(recovery.request(now));
		QCOMPARE(recovery.pendingAt, now + SESSION_SETTLE_MS);
		QVERIFY(recovery.take(now + SESSION_SETTLE_MS, state.safe()));
		QCOMPARE(registrationAttempts, 3);
		QCOMPARE(queries, 3);
	}

	void unknownLockStateKeepsPollingUntilAnUnlockedSnapshot() {
		SessionNotificationState state;
		SessionRecovery recovery;
		auto registrationAttempts = 0;
		auto queries = 0;
		auto tryRegister = [&] {
			++registrationAttempts;
			return true;
		};
		auto querySnapshot = [&](SessionSnapshot& snapshot) {
			++queries;
			WTSINFOEX_LEVEL1_W info {};
			info.SessionState = WTSActive;
			info.SessionFlags = queries == 1 ? static_cast<LONG>(WTS_SESSIONSTATE_UNKNOWN)
			                                 : static_cast<LONG>(WTS_SESSIONSTATE_UNLOCK);
			snapshot = sessionSnapshotFromInfoEx(info);
			return true;
		};

		QVERIFY(!state.poll(tryRegister, querySnapshot));
		QVERIFY(state.registered);
		QCOMPARE(registrationAttempts, 1);
		QCOMPARE(queries, 1);
		QVERIFY(!state.safe());
		QVERIFY(!state.complete());
		QVERIFY(!state.lockKnown);

		// Registration alone does not stop polling while the lock flag is
		// unknown. The next unlocked snapshot is a transition even if Windows
		// never sends WTS_SESSION_UNLOCK.
		QVERIFY(state.poll(tryRegister, querySnapshot));
		QCOMPARE(registrationAttempts, 1);
		QCOMPARE(queries, 2);
		QVERIFY(state.safe());
		QVERIFY(state.complete());
		constexpr uint64_t now = 1000;
		QVERIFY(recovery.request(now));
		QCOMPARE(recovery.pendingAt, now + SESSION_SETTLE_MS);

		QVERIFY(!state.poll(tryRegister, querySnapshot));
		QCOMPARE(queries, 2);
	}

	void recoveryTriggerWhileSessionStateIsUnknownSurvivesUntilSnapshot_data() {
		QTest::addColumn<quintptr>("event");
		QTest::newRow("unlock") << quintptr(WTS_SESSION_UNLOCK);
		QTest::newRow("console reconnect") << quintptr(WTS_CONSOLE_CONNECT);
		QTest::newRow("remote reconnect") << quintptr(WTS_REMOTE_CONNECT);
	}

	void recoveryTriggerWhileSessionStateIsUnknownSurvivesUntilSnapshot() {
		QFETCH(quintptr, event);
		SessionNotificationState state;
		SessionRecovery recovery;
		auto queries = 0;
		auto tryRegister = [] { return true; };
		auto querySnapshot = [&](SessionSnapshot& snapshot) {
			++queries;
			if (queries == 1) return false;
			WTSINFOEX_LEVEL1_W info {};
			info.SessionState = WTSActive;
			info.SessionFlags = queries == 2 ? static_cast<LONG>(WTS_SESSIONSTATE_UNKNOWN)
			                                 : static_cast<LONG>(WTS_SESSIONSTATE_UNLOCK);
			snapshot = sessionSnapshotFromInfoEx(info);
			return true;
		};

		QVERIFY(!state.poll(tryRegister, querySnapshot));
		QVERIFY(state.registered);
		QCOMPARE(queries, 1);
		QVERIFY(!state.complete());
		QVERIFY(!state.applyEvent(event));
		QVERIFY(!state.safe());
		QVERIFY(state.recoveryTriggerPending);

		// Even an active session and a later unlock notification cannot
		// consume the latch while the queried lock state is unknown.
		QVERIFY(!state.poll(tryRegister, querySnapshot));
		QCOMPARE(queries, 2);
		QVERIFY(!state.applyEvent(WTS_SESSION_UNLOCK));
		QVERIFY(!state.safe());
		QVERIFY(state.recoveryTriggerPending);

		QVERIFY(state.poll(tryRegister, querySnapshot));
		QCOMPARE(queries, 3);
		QVERIFY(state.safe());
		QVERIFY(!state.recoveryTriggerPending);
		constexpr uint64_t now = 1000;
		QVERIFY(recovery.request(now));
		QCOMPARE(recovery.pendingAt, now + SESSION_SETTLE_MS);
		QVERIFY(!state.poll(tryRegister, querySnapshot));
		QCOMPARE(queries, 3);
	}

	void disconnectedSessionKeepsRecoveryPendingUntilReconnect() {
		auto connected = true;
		auto locked = false;
		SessionRecovery recovery;
		QVERIFY(recovery.resume(1000, true));
		connected = sessionConnectedAfterEvent(connected, WTS_REMOTE_DISCONNECT);
		QVERIFY(!connected);
		QVERIFY(!recovery.take(2000, connected && !locked));
		QVERIFY(!recovery.take(60000, connected && !locked));
		connected = sessionConnectedAfterEvent(connected, WTS_REMOTE_CONNECT);
		QVERIFY(connected);
		QVERIFY(recovery.take(60000, connected && !locked));

		// A reconnect while the session is still locked is not enough. Only the
		// later unlock makes the pending recovery safe to execute.
		QVERIFY(recovery.request(70000));
		connected = sessionConnectedAfterEvent(connected, WTS_REMOTE_DISCONNECT);
		locked = sessionLockedAfterEvent(locked, WTS_SESSION_LOCK);
		connected = sessionConnectedAfterEvent(connected, WTS_REMOTE_CONNECT);
		QVERIFY(connected);
		QVERIFY(locked);
		QVERIFY(!recovery.take(70500, connected && !locked));
		QVERIFY(!recovery.take(90000, connected && !locked));
		locked = sessionLockedAfterEvent(locked, WTS_SESSION_UNLOCK);
		QVERIFY(recovery.take(90000, connected && !locked));
	}

	void keyboardRearmResetsRoutingAndObserverBeforeDetaching() {
		keyboardHookState.active = true;
		gInputObserver.store(reinterpret_cast<HWND>(2));
		constexpr auto observerReset = WM_APP + 32;
		gInputObserverResetMessage.store(observerReset);
		auto* routingTarget = gTarget.load();
		stopHookThread(true);
		QVERIFY(!keyboardHookState.active);
		QVERIFY(gInputObserver.load() == nullptr);
		QCOMPARE(gTarget.load(), routingTarget);
		QCOMPARE(desktop.hookPosts.front().message, UINT(WM_APP + HookReset));
		QCOMPARE(desktop.observerPosts.size(), size_t(1));
		QCOMPARE(desktop.observerPosts.front().message, UINT(observerReset));
	}

	void foregroundWorkerStopsBeforeItsMessageQueueExists() {
		std::binary_semaphore creatingQueue(0);
		std::binary_semaphore createQueue(0);
		gForegroundStopRequested.store(false);
		gForegroundExitEvent.store(CreateEventW(nullptr, TRUE, FALSE, nullptr));
		gForegroundReadyEvent.store(CreateEventW(nullptr, TRUE, FALSE, nullptr));
		gForegroundThread = new std::thread([&] {
			runForegroundIntegrityWorker([&](MSG* msg) {
				creatingQueue.release();
				createQueue.acquire();
				PeekMessageW(msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
			});
		});
		creatingQueue.acquire();
		stopForegroundIntegrityWorker(0);
		auto acceptedStoppingWorker = startForegroundIntegrityWorker();
		auto queueId = gForegroundThreadId.load();
		createQueue.release();
		auto exitedWithoutAnotherStop = WaitForSingleObject(gForegroundExitEvent.load(), 1000);
		stopForegroundIntegrityWorker(INFINITE);
		QCOMPARE(queueId, DWORD(0));
		QCOMPARE(exitedWithoutAnotherStop, DWORD(WAIT_OBJECT_0));
		QVERIFY(!acceptedStoppingWorker);
		QVERIFY(!gForegroundRunning.load());
		QVERIFY(gForegroundThread == nullptr);
	}

	void rapidTapsFollowFocusAcrossValidatedProcesses_data() {
		QTest::addColumn<bool>("newWindow");
		QTest::newRow("cached HWND") << false;
		QTest::newRow("new HWND in known process") << true;
	}

	void rapidTapsFollowFocusAcrossValidatedProcesses() {
		QFETCH(bool, newWindow);
		const auto launcher = reinterpret_cast<HWND>(0x3000);
		const auto secondB = reinterpret_cast<HWND>(0x4000);
		desktop.windowPids = {
		    {foregroundA, PID_A},
		    {foregroundB, PID_B},
		    {secondB, PID_B},
		    {launcher, GetCurrentProcessId()},
		};
		addProcess(PID_A);
		addProcess(PID_B);
		desktop.foreground = foregroundA;
		sampleWindow(foregroundB); // A later focus change already overtook this event.
		sampleWindow(foregroundA);
		const auto processQueries = desktop.processQueries;
		const auto tokenQueries = desktop.tokenQueries;
		DWORD now = 100;
		for (int pair = 0; pair < 100; ++pair) {
			const auto gap = DWORD(50 + (pair * 53) % 251);
			const auto first = pair % 2 == 0 ? VK_LWIN : VK_RWIN;
			const auto second = pair % 2 == 0 ? VK_RWIN : VK_LWIN;
			desktop.foreground = pair == 0 ? foregroundA : (newWindow ? secondB : foregroundB);
			physical(first, false, now);
			physical(first, false, now + 10); // Typematic must not start a new tap.
			physical(first, true, now + 20);
			QCOMPARE(taps(), 2 * pair + 1);
			desktop.foreground = launcher;
			now += 20 + gap;
			physical(second, false, now);
			// Focus can return to another app before the hook receives key-up.
			desktop.foreground = newWindow ? secondB : foregroundB;
			physical(second, true, now + 20);
			QCOMPARE(taps(), 2 * pair + 2);
			physical('X', false, now + 25);
			physical('X', true, now + 26);
			now += 20 + gap;
		}
		QVERIFY(!desktop.startOpened);
		QVERIFY(!KeyboardHook::superDown());
		QCOMPARE(desktop.delivered.size(), size_t(200)); // Only the text reached Windows.
		QCOMPARE(desktop.injections, 0);
		QCOMPARE(desktop.processQueries, processQueries);
		QCOMPARE(desktop.tokenQueries, tokenQueries);
	}

	void unverifiedDownPassesUpEvenAfterValidation() {
		desktop.windowPids = {{foregroundA, PID_A}, {foregroundB, PID_B}};
		addProcess(PID_A);
		addProcess(PID_B);
		sampleWindow(foregroundA);
		desktop.foreground = foregroundB;
		QCOMPARE(foregroundIntegrity(), ForegroundIntegrity::Unknown);
		physical(VK_LWIN, false, 20);
		physical(VK_LWIN, true, 40);
		QCOMPARE(taps(), 0);
		QCOMPARE(desktop.delivered.size(), size_t(2));
		QVERIFY(desktop.startOpened);
		desktop.delivered.clear();
		desktop.startOpened = false;

		physical(VK_RWIN, false, 100);
		sampleWindow(foregroundB);
		QCOMPARE(foregroundIntegrity(), ForegroundIntegrity::KnownAllowed);
		physical(VK_RWIN, false, 2000); // Even a late repeat cannot change ownership.
		physical(VK_RWIN, true, 2010);
		QCOMPARE(taps(), 0);
		QVERIFY(desktop.startOpened); // Native Win is deliberately available before validation.
		QCOMPARE(desktop.delivered.size(), size_t(3));
		QCOMPARE(desktop.injections, 0);
		QVERIFY(!KeyboardHook::superDown());
		desktop.startOpened = false;
		physical(VK_RWIN, false, 2060);
		physical(VK_RWIN, true, 2080);
		QCOMPARE(taps(), 1);
		QVERIFY(!desktop.startOpened);
	}

	void protectedAndElevatedProcessesNeverClaimTap_data() {
		QTest::addColumn<DWORD>("level");
		QTest::newRow("cannot open process") << DWORD(0);
		QTest::newRow("elevated token") << DWORD(SECURITY_MANDATORY_HIGH_RID);
	}

	void protectedAndElevatedProcessesNeverClaimTap() {
		QFETCH(DWORD, level);
		desktop.windowPids = {{foregroundA, PID_A}, {foregroundB, PID_B}};
		addProcess(PID_A);
		if (level != 0) addProcess(PID_B, level);
		sampleWindow(foregroundA);
		setBlockedForeground();
		QCOMPARE(foregroundIntegrity(), ForegroundIntegrity::KnownBlocked);
		physical(VK_LWIN, false, 100);
		desktop.foreground = foregroundA;
		physical(VK_LWIN, true, 150);
		QCOMPARE(taps(), 0);
		QCOMPARE(desktop.delivered.size(), size_t(2));
		QCOMPARE(desktop.injections, 0);
		QVERIFY(!KeyboardHook::superDown());
	}

	void reusedWindowAndProcessIdsDoNotInheritValidation() {
		desktop.windowPids = {{foregroundA, PID_A}};
		addProcess(PID_A);
		desktop.foreground = foregroundA;
		sampleWindow(foregroundA);
		QCOMPARE(foregroundIntegrity(), ForegroundIntegrity::KnownAllowed);
		desktop.windowPids[foregroundA] = PID_B;
		QCOMPARE(foregroundIntegrity(), ForegroundIntegrity::Unknown);
		physical(VK_LWIN, false, 100);
		physical(VK_LWIN, true, 130);
		QCOMPARE(taps(), 0);
		QCOMPARE(desktop.delivered.size(), size_t(2));

		// A dead process object must never authorize a new process even if
		// the fixture presents the same HWND and numeric PID again.
		QVERIFY(SetEvent(desktop.processes.at(PID_A).life.get()));
		addProcess(PID_A, SECURITY_MANDATORY_HIGH_RID);
		desktop.windowPids[foregroundA] = PID_A;
		QCOMPARE(foregroundIntegrity(), ForegroundIntegrity::Unknown);
		sampleWindow(foregroundA);
		QCOMPARE(foregroundIntegrity(), ForegroundIntegrity::KnownBlocked);
	}

	void foregroundValidationCacheIsBounded() {
		for (DWORD i = 0; i <= ForegroundIntegrityPublication::CAPACITY; ++i) {
			const auto hwnd = reinterpret_cast<HWND>(uintptr_t(0x1000 + i));
			desktop.windowPids[hwnd] = PID_A + i;
			addProcess(PID_A + i);
			sampleWindow(hwnd);
			desktop.foreground = hwnd;
			QCOMPARE(foregroundIntegrity(), ForegroundIntegrity::KnownAllowed);
		}
		desktop.foreground = foregroundA;
		QCOMPARE(foregroundIntegrity(), ForegroundIntegrity::Unknown);
	}

	void reloadAndDesktopSwitchCancelInterruptedTapWithoutReplay() {
		desktop.foreground = foregroundA;
		desktop.windowPids = {{foregroundA, PID_A}};
		addProcess(PID_A);
		sampleWindow(foregroundA);
		physical(VK_LWIN, false, 100);
		auto fresh = std::make_shared<HookSnapshot>(*routingSnapshot());
		fresh->serial++;
		KeyboardHook::setSnapshot(fresh);
		physical(VK_LWIN, true, 120);
		QCOMPARE(taps(), 0);
		QVERIFY(desktop.delivered.empty());

		physical(VK_RWIN, false, 170);
		desktop.foreignDesktop = true;
		inputDesktopChanged(nullptr, EVENT_SYSTEM_DESKTOPSWITCH, nullptr, 0, 0, 0, 0);
		sampleWindow(foregroundA); // No validation on a secure desktop.
		QCOMPARE(foregroundIntegrity(), ForegroundIntegrity::Unknown);
		QVERIFY(!KeyboardHook::superDown());
		desktop.foreignDesktop = false;
		inputDesktopChanged(nullptr, EVENT_SYSTEM_DESKTOPSWITCH, nullptr, 0, 0, 0, 0);
		sampleWindow(foregroundA);
		physical(VK_RWIN, true, 200); // The previous hook-owned down cannot start a tap.
		QCOMPARE(taps(), 0);
		physical(VK_RWIN, false, 250);
		physical(VK_RWIN, true, 280);
		QCOMPARE(taps(), 1);
		QCOMPARE(desktop.injections, 0);
		QVERIFY(!desktop.startOpened);
	}

	void elevatedForegroundPassesForwardedWinReleaseThrough() {
		physical(VK_LWIN, false, 100);
		physical('E', false, 120);
		physical('E', true, 150);
		QVERIFY(desktop.down[VK_LWIN]);

		setBlockedForeground();
		const auto injections = desktop.injections;
		physical(VK_LWIN, true, 200);

		QCOMPARE(desktop.injections, injections);
		QVERIFY(!desktop.down[VK_LWIN]);
		QVERIFY(!KeyboardHook::superDown());
		QVERIFY(!gWin[0].down);
		QCOMPARE(desktop.delivered.back().vkCode, DWORD(VK_LWIN));
		QVERIFY((desktop.delivered.back().flags & LLKHF_UP) != 0);
		QVERIFY((desktop.delivered.back().flags & LLKHF_INJECTED) == 0);
	}

	void elevatedForegroundDoesNotMaskAnUntrackedWinRelease() {
		setBlockedForeground();
		KBDLLHOOKSTRUCT up {
			.vkCode = VK_LWIN,
			.flags = LLKHF_UP,
			.time = 100,
		};
		QVERIFY(!onWin(gNoRouting, &up, true, foregroundIntegrity(), true).swallow);
		QCOMPARE(desktop.injections, 0);
	}

	void elevatedForegroundPassesAltTapReleaseThrough() {
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers.push_back({.kind = HookTrigger::Tap, .combo = {.lone = ModAlt}, .id = 31});
		KeyboardHook::setSnapshot(snapshot);

		physical(VK_LMENU, false, 100);
		setBlockedForeground();
		const auto injections = desktop.injections;
		physical(VK_LMENU, true, 200);

		QCOMPARE(desktop.injections, injections);
		QCOMPARE(taps(), 0);
		QCOMPARE(gTapCandidate, uint8_t(0));
		QVERIFY(!desktop.down[VK_LMENU]);
		QCOMPARE(desktop.delivered.size(), size_t(2));
	}

	void foregroundChangesBetweenReleaseDecisionAndReplay_data() {
		QTest::addColumn<bool>("win");
		QTest::addColumn<bool>("nullForeground");
		QTest::newRow("Win to unknown window") << true << false;
		QTest::newRow("Alt to unknown window") << false << false;
		QTest::newRow("Win to no foreground") << true << true;
		QTest::newRow("Alt to no foreground") << false << true;
	}

	void foregroundChangesBetweenReleaseDecisionAndReplay() {
		QFETCH(bool, win);
		QFETCH(bool, nullForeground);
		auto bit = win ? ModSuper : ModAlt;
		auto vk = win ? VK_LWIN : VK_LMENU;
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers.push_back({.kind = HookTrigger::Tap, .combo = {.lone = bit}, .id = 31});
		snapshot->triggers.push_back({.kind = HookTrigger::Hold, .combo = {.lone = bit}, .id = 32});
		KeyboardHook::setSnapshot(snapshot);
		physical(vk, false, 100);
		if (win) {
			physical('E', false, 120);
			physical('E', true, 150);
		}
		QVERIFY(desktop.down[vk]);
		desktop.foreground = nullForeground ? nullptr : foregroundB;
		desktop.foregroundPid = 12345;
		desktop.windowPids[foregroundA] = GetCurrentProcessId();
		desktop.foregroundReads = win ? std::deque {foregroundA} : std::deque {foregroundA, foregroundA};
		auto injections = desktop.injections;
		physical(vk, true, 200);
		QVERIFY(desktop.foregroundReads.empty());
		QCOMPARE(desktop.injections, injections);
		QCOMPARE(taps(), 0);
		QVERIFY(!desktop.down[vk]);
		QVERIFY((desktop.delivered.back().flags & LLKHF_INJECTED) == 0);
		QCOMPARE(std::ranges::count(desktop.posted, HookReleased), 1);
	}

	void holdRoutingWithElevatedRelay_data() {
		QTest::addColumn<int>("integrity");
		QTest::addColumn<bool>("bypassedSuper");
		QTest::addColumn<bool>("relayReady");
		QTest::addColumn<bool>("postsHold");
		QTest::newRow("medium") << int(ForegroundIntegrity::KnownAllowed) << false << true << true;
		QTest::newRow("medium-with-bypassed-super")
		    << int(ForegroundIntegrity::KnownAllowed) << true << true << true;
		QTest::newRow("unknown") << int(ForegroundIntegrity::Unknown) << false << true << true;
		QTest::newRow("high-with-relay") << int(ForegroundIntegrity::KnownBlocked) << false << true << false;
		QTest::newRow("high-without-relay") << int(ForegroundIntegrity::KnownBlocked) << false << false << true;
	}

	void holdRoutingWithElevatedRelay() {
		QFETCH(int, integrity);
		QFETCH(bool, bypassedSuper);
		QFETCH(bool, relayReady);
		QFETCH(bool, postsHold);
		fakeRelayConnected = relayReady;
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers.push_back({.kind = HookTrigger::Hold, .combo = {.lone = ModCtrl}, .id = 32});
		KeyboardHook::setSnapshot(snapshot);
		if (bypassedSuper) {
			desktop.foreground = nullptr;
			physical(VK_LWIN, false, 100);
			QVERIFY(gWin[0].bypassed);
			desktop.foreground = foregroundA;
		}
		if (integrity != int(ForegroundIntegrity::KnownAllowed)) {
			desktop.foreground = foregroundB;
			desktop.windowPids[foregroundB] = PID_B;
			if (integrity == int(ForegroundIntegrity::KnownBlocked)) {
				addProcess(PID_B, SECURITY_MANDATORY_HIGH_RID);
				sampleWindow(foregroundB);
			}
		}
		QCOMPARE(int(foregroundIntegrity()), integrity);
		physical(VK_LCONTROL, false, 110);
		physical(VK_LCONTROL, true, 120);
		QCOMPARE(std::ranges::count(desktop.posted, HookPressed), int(postsHold));
		QCOMPARE(std::ranges::count(desktop.posted, HookReleased), int(postsHold));
	}

	void init() {
		desktop = {};
		fakeRelayConnected = false;
		desktop.foreground = foregroundA;
		desktop.foregroundPid = GetCurrentProcessId();
		gTaskbarFilter.reset();
		for (auto& stamp: gWinHistory) stamp.store(0);
		gWinLeaseTimer = 0;
		gHeld.fill({});
		for (auto& masked: gMaskHeld) masked = false;
		for (auto& replayed: gReplayed) replayed = false;
		gTapCandidate = gHoldActive = 0;
		gSuperChordConsumed = false;
		gEscapeClaimed = false;
		gEscapeFilter.store(nullptr);
		gWin = {};
		for (auto& press: gWinPress) press.store(0);
		gWinGapTick.store(0);
		gAppliedWinGap = 0;
		gSuppressLoneSuperTap.store(false);
		const auto epoch = gForegroundEpoch.fetch_add(1) + 1;
		gForegroundIntegrity.publish(epoch);
		gForegroundIntegrity.publish(epoch);
		gThreadId.store(0);
		gStopRequested.store(false);
		gHookGeneration.store(1);
		gHookGenerationLive.store(false);
		gOwnership = {};
		keyboardHookState.active = false;
		gThread = nullptr;
		gFailed.store(false);
		for (auto& down: gPhysicalDown) down.store(false);
		for (auto& swallowed: gPhysicalSwallowed) swallowed = false;
		gInputObserver.store(nullptr);
		gInputObserverMessage.store(0);
		gInputObserverResetMessage.store(0);
		gTarget.store(reinterpret_cast<HWND>(1));
		gMessageBase.store(WM_APP);
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers.push_back({.kind = HookTrigger::Tap, .combo = {.lone = ModSuper}});
		KeyboardHook::setSnapshot(snapshot);
	}

	void claimedEscapeConsumesRepeatsAndRelease() {
		KeyboardHook::setEscapeFilter(+[] { return true; });
		physical(VK_ESCAPE, false, 100);
		KeyboardHook::setEscapeFilter(nullptr);
		physical(VK_ESCAPE, false, 110);
		physical(VK_ESCAPE, true, 120);
		QVERIFY(desktop.delivered.empty());
		QVERIFY(!gEscapeClaimed);
		physical(VK_ESCAPE, false, 200);
		physical(VK_ESCAPE, true, 210);
		QCOMPARE(desktop.delivered.size(), size_t(2));
		QCOMPARE(desktop.injections, 0);
	}

	void inputResetClearsClaimedEscape_data() {
		QTest::addColumn<bool>("desktopSwitch");
		QTest::newRow("hook-reset") << false;
		QTest::newRow("desktop-switch") << true;
	}

	void inputResetClearsClaimedEscape() {
		QFETCH(bool, desktopSwitch);
		KeyboardHook::setEscapeFilter(+[] { return true; });
		physical(VK_ESCAPE, false, 100);
		QVERIFY(gEscapeClaimed);
		QVERIFY(desktop.delivered.empty());

		// The release happens on another desktop or while the hook is stopped.
		if (desktopSwitch) {
			inputDesktopChanged(nullptr, EVENT_SYSTEM_DESKTOPSWITCH, nullptr, 0, 0, 0, 0);
		} else {
			resetPhysicalState();
		}
		KeyboardHook::setEscapeFilter(nullptr);
		QVERIFY(!gEscapeClaimed);
		physical(VK_ESCAPE, false, 200);
		physical(VK_ESCAPE, true, 210);
		QCOMPARE(desktop.delivered.size(), size_t(2));
		QVERIFY(!desktop.down[VK_ESCAPE]);
		QCOMPARE(desktop.injections, 0);
	}

	void bareWinSurvivesAMaskDiscardingHook_data() {
		QTest::addColumn<int>("vk");
		QTest::newRow("left") << int(VK_LWIN);
		QTest::newRow("right") << int(VK_RWIN);
	}

	void bareWinSurvivesAMaskDiscardingHook() {
		QFETCH(int, vk);
		desktop.discardMasks = true;
		physical(vk, false, 100);
		physical(vk, true, 200);
		QCOMPARE(taps(), 1);
		QVERIFY(!desktop.startOpened);
		QVERIFY(!desktop.down.at(vk));
		QCOMPARE(desktop.maskChainCalls, 0);
		QCOMPARE(desktop.otherChainCalls, 0);
		QCOMPARE(desktop.injections, 0);
	}

	void unboundWinChordStillPassesThrough_data() {
		QTest::addColumn<int>("vk");
		QTest::newRow("Explorer shortcut") << int('E');
		QTest::newRow("lock shortcut") << int('L');
		QTest::newRow("input language shortcut") << int(VK_SPACE);
	}

	void unboundWinChordStillPassesThrough() {
		QFETCH(int, vk);
		desktop.windowPids = {{foregroundA, PID_A}, {foregroundB, PID_B}};
		addProcess(PID_A);
		addProcess(PID_B);
		sampleWindow(foregroundB);
		sampleWindow(foregroundA);
		physical(VK_LWIN, false, 100);
		desktop.foreground = foregroundB;
		physical(vk, false, 120);
		physical(vk, true, 150);
		physical(VK_LWIN, true, 200);
		QCOMPARE(taps(), 0);
		QVERIFY(!desktop.startOpened);
		QCOMPARE(desktop.delivered.size(), size_t(4));
		QCOMPARE(desktop.delivered[0].vkCode, DWORD(VK_LWIN));
		QCOMPARE(desktop.delivered[1].vkCode, DWORD(vk));
		QCOMPARE(desktop.delivered[2].vkCode, DWORD(vk));
		QCOMPARE(desktop.delivered[3].vkCode, DWORD(VK_LWIN));
		QCOMPARE(desktop.otherChainCalls, 4);
	}

	void releasedStartAndNotificationsStayNativeWithWidgetsOff() {
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->serial = 21;
		snapshot->nativeSuperTap = true;
		snapshot->triggers.push_back({.kind = HookTrigger::Combo, .combo = {.mods = ModSuper, .vk = 'W'}});
		KeyboardHook::setSnapshot(snapshot);

		physical(VK_LWIN, false, 100);
		QVERIFY(desktop.down[VK_LWIN]);
		physical(VK_LWIN, true, 150);
		QVERIFY(desktop.startOpened);
		QVERIFY(!desktop.down[VK_LWIN]);
		QCOMPARE(desktop.injections, 0);
		QVERIFY(desktop.posted.empty());

		desktop.startOpened = false;
		desktop.delivered.clear();
		physical(VK_LWIN, false, 200);
		physical('N', false, 210);
		physical('N', true, 220);
		physical(VK_LWIN, true, 230);
		QCOMPARE(desktop.delivered.size(), size_t(4));
		QVERIFY(!desktop.startOpened);
		QVERIFY(desktop.posted.empty());

		desktop.delivered.clear();
		physical(VK_LWIN, false, 300);
		physical('W', false, 310);
		physical('W', true, 320);
		physical(VK_LWIN, true, 330);
		QCOMPARE(desktop.posted, (std::vector<HookEvent>{HookPressed, HookReleased}));
		QVERIFY(!desktop.startOpened);
		QVERIFY(!desktop.down[VK_LWIN]);
		QVERIFY(std::ranges::none_of(desktop.delivered, [](const auto& event) { return event.vkCode == 'W'; }));
	}

	void unhookedWinReleaseFollowsForegroundAndSuperPolicy_data() {
		QTest::addColumn<int>("vk");
		QTest::addColumn<bool>("nativeStart");
		QTest::addColumn<bool>("external");
		QTest::addColumn<bool>("systemDown");
		QTest::addColumn<uint>("inputLimit");
		QTest::newRow("own-left") << VK_LWIN << false << false << true << 3u;
		QTest::newRow("own-right") << VK_RWIN << false << false << true << 3u;
		QTest::newRow("native-start") << VK_LWIN << true << false << true << 3u;
		QTest::newRow("external-allowed") << VK_LWIN << false << true << true << 3u;
		QTest::newRow("send-input-failed") << VK_LWIN << false << false << true << 0u;
		QTest::newRow("only-mask-sent") << VK_LWIN << false << false << true << 2u;
		QTest::newRow("already-up") << VK_LWIN << false << false << false << 3u;
	}

	void unhookedWinReleaseFollowsForegroundAndSuperPolicy() {
		QFETCH(int, vk);
		QFETCH(bool, nativeStart);
		QFETCH(bool, external);
		QFETCH(bool, systemDown);
		QFETCH(uint, inputLimit);
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->nativeSuperTap = nativeStart;
		snapshot->triggers.push_back({.kind = HookTrigger::Tap, .combo = {.lone = ModSuper}});
		KeyboardHook::setSnapshot(snapshot);
		if (external) {
			desktop.foreground = foregroundB;
			desktop.windowPids[foregroundB] = PID_B;
			addProcess(PID_B);
			sampleWindow(foregroundB);
		}
		QCOMPARE(foregroundIntegrity(), ForegroundIntegrity::KnownAllowed);
		desktop.maxInjection = inputLimit;
		if (systemDown) deliverToSystem({.vkCode = DWORD(vk), .time = 100});

		dispatch({.vkCode = DWORD(vk), .scanCode = 0x5b, .flags = LLKHF_EXTENDED | LLKHF_UP, .time = 150});
		const auto attempt = systemDown && !nativeStart && !external;
		const auto masked = attempt && inputLimit == 3;
		QCOMPARE(desktop.injections, int(attempt));
		QCOMPARE(desktop.injected.size(), size_t(attempt ? inputLimit : 0));
		QCOMPARE(desktop.down[vk], masked); // The raw release passes unless replay succeeded.
		if (masked) {
			const auto& replay = desktop.injected.back().ki;
			QCOMPARE(replay.wVk, WORD(vk));
			QCOMPARE(replay.wScan, WORD(0x5b));
			QCOMPARE(replay.dwFlags, DWORD(KEYEVENTF_KEYUP | KEYEVENTF_EXTENDEDKEY));
			QCOMPARE(replay.time, DWORD(150));
			QCOMPARE(desktop.injected[0].ki.wVk, WORD(KeyboardHook::MASK_KEY));
			QCOMPARE(desktop.injected[0].ki.dwFlags, DWORD(0));
			QCOMPARE(desktop.injected[1].ki.wVk, WORD(KeyboardHook::MASK_KEY));
			QCOMPARE(desktop.injected[1].ki.dwFlags, DWORD(KEYEVENTF_KEYUP));
			for (const auto& input: desktop.injected)
				QCOMPARE(input.ki.dwExtraInfo, KeyboardHook::INJECTION_MARKER);
		}
		drainInput();
		QVERIFY(!desktop.down[vk]);
		QCOMPARE(desktop.startOpened, systemDown && !masked);
		QCOMPARE(taps(), 0); // Only a panel that saw the down may route the tap.
	}

	void foregroundPanelGuardFollowsSuperPolicy() {
		ForegroundWinGuard guard;
		desktop.down[VK_LWIN] = true;
		QVERIFY(!KeyboardHook::ownsLoneSuperTap());
		QVERIFY(!panelMessage(guard, WM_KEYDOWN, VK_LWIN, 90));

		enablePanelGuard();
		QVERIFY(KeyboardHook::ownsLoneSuperTap());
		QVERIFY(!panelMessage(guard, WM_SYSCOMMAND, SC_TASKLIST));

		desktop.foreground = foregroundB;
		QVERIFY(!panelMessage(guard, WM_KEYDOWN, VK_LWIN, 100));
		desktop.foreground = foregroundA;

		auto native = std::make_shared<HookSnapshot>();
		native->nativeSuperTap = true;
		native->triggers.push_back({.kind = HookTrigger::Combo, .combo = {.mods = ModSuper, .vk = 'W'}});
		KeyboardHook::setSnapshot(native);
		QVERIFY(!KeyboardHook::ownsLoneSuperTap());
		QVERIFY(!panelMessage(guard, WM_KEYDOWN, VK_LWIN, 200));
		QVERIFY(!panelMessage(guard, WM_KEYUP, VK_LWIN, 220));
		QCOMPARE(taps(), 0);
		QCOMPARE(desktop.injections, 0);
	}

	void foregroundPanelTapsWhenHookMissesBothEdges_data() {
		QTest::addColumn<int>("vk");
		QTest::newRow("left-win") << VK_LWIN;
		QTest::newRow("right-win") << VK_RWIN;
	}

	void foregroundPanelTapsWhenHookMissesBothEdges() {
		QFETCH(int, vk);
		enablePanelGuard();
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->serial = 21;
		snapshot->triggers.push_back({.kind = HookTrigger::Tap, .combo = {.lone = ModSuper}, .id = 42});
		KeyboardHook::setSnapshot(snapshot);

		ForegroundWinGuard guard;
		deliverToSystem({.vkCode = DWORD(vk), .time = 100});
		QVERIFY(panelEvent(guard, desktop.delivered.front()));
		QVERIFY(panelMessage(guard, WM_KEYDOWN, vk, 120, LPARAM(KF_REPEAT) << 16));
		QCOMPARE(desktop.injections, 1);
		QCOMPARE(desktop.injected.size(), size_t(2));
		drainInput();
		for (const auto& event: std::span(desktop.delivered).subspan(1)) {
			QCOMPARE(event.vkCode, DWORD(KeyboardHook::MASK_KEY));
			QCOMPARE(event.dwExtraInfo, KeyboardHook::INJECTION_MARKER);
			QVERIFY(!panelEvent(guard, event));
		}
		QCOMPARE(taps(), 0);
		deliverToSystem({.vkCode = DWORD(vk), .flags = LLKHF_UP, .time = 250});
		QVERIFY(!desktop.startOpened);
		QVERIFY(panelEvent(guard, desktop.delivered.back()));
		QVERIFY(panelMessage(guard, WM_KEYUP, vk, 251));
		QCOMPARE(taps(), 1);
		QCOMPARE(desktop.hookPosts.size(), size_t(1));
		const auto& post = desktop.hookPosts.front();
		QCOMPARE(hookEventTriggerId(post.wParam), 42u);
		QCOMPARE(hookEventSerial(post.lParam), snapshot->serial);
		QCOMPARE(hookEventGeneration(post.wParam, post.lParam), KeyboardHook::activeHookGeneration());
	}

	void foregroundPanelCompletesSecondTapWithMaskedRelease() {
		enablePanelGuard();
		ForegroundWinGuard guard;
		physical(VK_LWIN, false, 100);
		physical(VK_LWIN, true, 150);
		QCOMPARE(taps(), 1);

		deliverToSystem({.vkCode = VK_LWIN, .time = 300});
		QVERIFY(panelEvent(guard, desktop.delivered.front()));
		// Leave the backup mask queued, so the hook must handle the release.
		physical(VK_LWIN, true, 350);
		QVERIFY(!desktop.startOpened);
		QCOMPARE(desktop.injections, 2);
		QCOMPARE(taps(), 1);
		QCOMPARE(desktop.delivered.size(), size_t(6));
		for (const auto& event: std::span(desktop.delivered).subspan(1, 4))
			QVERIFY(!panelEvent(guard, event));
		const auto& replay = desktop.delivered.back();
		QVERIFY(panelEvent(guard, replay));
		QCOMPARE(taps(), 2);
		QVERIFY(panelEvent(guard, replay)); // No candidate remains after the replay.
		desktop.messageExtraInfo = 0;
		QVERIFY(panelMessage(guard, WM_KEYUP, VK_LWIN, 360));
		QCOMPARE(taps(), 2);
	}

	void foregroundPanelDeduplicatesHookEdges_data() {
		QTest::addColumn<bool>("hookDown");
		QTest::addColumn<bool>("hookUp");
		QTest::newRow("both") << true << true;
		QTest::newRow("down-only") << true << false;
		QTest::newRow("up-only") << false << true;
	}

	void foregroundPanelDeduplicatesHookEdges() {
		QFETCH(bool, hookDown);
		QFETCH(bool, hookUp);
		enablePanelGuard();
		if (hookDown) physical(VK_LWIN, false, 100);
		if (hookUp) physical(VK_LWIN, true, 150);
		const auto hookTaps = hookDown && hookUp ? 1 : 0;
		QCOMPARE(taps(), hookTaps);

		// A newer callback must not overwrite the match for a queued edge.
		if (hookDown && hookUp) physical(VK_LWIN, false, 200);
		ForegroundWinGuard guard;
		if (hookDown) desktop.down[VK_LWIN] = true; // A backed-up down would inject if not deduplicated.
		QCOMPARE(panelMessage(guard, WM_KEYDOWN, VK_LWIN, 100), !hookDown);
		QCOMPARE(panelMessage(guard, WM_KEYUP, VK_LWIN, 150), !hookUp);
		QCOMPARE(taps(), hookTaps);
		QCOMPARE(desktop.injections, 0);
	}

	void foregroundPanelCancelsTap_data() {
		QTest::addColumn<UINT>("interruption");
		QTest::addColumn<qulonglong>("key");
		QTest::newRow("win-e") << UINT(WM_KEYDOWN) << qulonglong('E');
		QTest::newRow("focus-loss") << UINT(WM_KILLFOCUS) << qulonglong(0);
		QTest::newRow("deactivation") << UINT(WM_ACTIVATE) << qulonglong(WA_INACTIVE);
	}

	void foregroundPanelCancelsTap() {
		QFETCH(UINT, interruption);
		QFETCH(qulonglong, key);
		enablePanelGuard();
		ForegroundWinGuard guard;
		QVERIFY(panelMessage(guard, WM_KEYDOWN, VK_RWIN, 100));
		QVERIFY(!panelMessage(guard, interruption, static_cast<WPARAM>(key), 120));
		QVERIFY(panelMessage(guard, WM_KEYDOWN, VK_RWIN, 130, LPARAM(KF_REPEAT) << 16));
		QVERIFY(panelMessage(guard, WM_KEYUP, VK_RWIN, 150));
		QCOMPARE(taps(), 0);
	}

	void foregroundPanelCancelsTapForUndeliveredChord_data() {
		QTest::addColumn<bool>("registered");
		QTest::newRow("hook-consumed") << false;
		QTest::newRow("registered") << true;
	}

	void foregroundPanelCancelsTapForUndeliveredChord() {
		QFETCH(bool, registered);
		enablePanelGuard();
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers.push_back({.kind = HookTrigger::Tap, .combo = {.lone = ModSuper}});
		const KeyCombo chord {.mods = ModSuper, .vk = 'E'};
		if (registered) {
			snapshot->masks.push_back(chord);
			desktop.registeredVk = chord.vk;
		} else {
			snapshot->triggers.push_back({.kind = HookTrigger::Combo, .combo = chord});
		}
		KeyboardHook::setSnapshot(snapshot);
		ForegroundWinGuard guard;
		desktop.down[VK_LWIN] = true;
		QVERIFY(panelMessage(guard, WM_KEYDOWN, VK_LWIN, 100));
		physical('E', false, 120);
		QCOMPARE(desktop.hotkeys, registered ? 1 : 0);
		QVERIFY(desktop.posted.empty());
		QCOMPARE(
		    std::ranges::none_of(desktop.delivered, [](const auto& event) { return event.vkCode == 'E'; }),
		    registered
		);
		desktop.down[VK_LWIN] = false;
		QVERIFY(panelMessage(guard, WM_KEYUP, VK_LWIN, 150));
		QCOMPARE(taps(), 0);
	}

	void foregroundPanelLeavesOwnReplaysAlone() {
		enablePanelGuard();
		ForegroundWinGuard guard;
		desktop.messageExtraInfo = KeyboardHook::INJECTION_MARKER;
		QVERIFY(!panelMessage(guard, WM_KEYDOWN, VK_LWIN, 100));
		QVERIFY(!panelMessage(guard, WM_KEYUP, VK_LWIN, 150));
		QCOMPARE(taps(), 0);
	}

	void foregroundPanelRejectsWinTapWhileOtherNativeWinIsHeld() {
		enablePanelGuard();
		setBlockedForeground();
		physical(VK_LWIN, false, 100);
		QVERIFY(gWin[0].bypassed);
		desktop.foreground = foregroundA;
		desktop.missingPanelKey = VK_LWIN; // Its down went to another window.

		ForegroundWinGuard guard;
		deliverToSystem({.vkCode = VK_RWIN, .time = 110});
		QVERIFY(panelEvent(guard, desktop.delivered.back()));
		drainInput();
		deliverToSystem({.vkCode = VK_RWIN, .flags = LLKHF_UP, .time = 120});
		QVERIFY(panelEvent(guard, desktop.delivered.back()));
		QCOMPARE(taps(), 0);
	}

	void missedNativeWinDownPreventsLoneModifierTap() {
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers.push_back({.kind = HookTrigger::Tap, .combo = {.lone = ModCtrl}});
		KeyboardHook::setSnapshot(snapshot);
		deliverToSystem({.vkCode = VK_LWIN, .time = 100});
		physical(VK_LCONTROL, false, 110);
		physical(VK_LCONTROL, true, 120);
		QCOMPARE(taps(), 0);
	}

	void bypassedNativeWinCanStartDragOnlyWhileConfirmedAndAllowed() {
		addProcess(PID_B, SECURITY_MANDATORY_HIGH_RID);
		setBlockedForeground();
		physical(VK_LWIN, false, 100);
		QVERIFY(gWin[0].bypassed);
		QVERIFY(desktop.down[VK_LWIN]);
		QVERIFY(!KeyboardHook::superDownForDrag());

		desktop.foreground = foregroundA;
		QVERIFY(!KeyboardHook::superDown());
		QVERIFY(KeyboardHook::superDownForDrag());

		// Windows saw a release that the hook missed.
		deliverToSystem({.vkCode = VK_LWIN, .flags = LLKHF_UP, .time = 110});
		QVERIFY(!KeyboardHook::superDownForDrag());
		setBlockedForeground();
		physical(VK_RWIN, false, 120);
		QVERIFY(gWin[1].bypassed);
		desktop.foreground = foregroundA;
		QVERIFY(KeyboardHook::superDownForDrag());
		noteWinInputGap(tick64FromMessageTime(130, GetTickCount64()));
		QVERIFY(!KeyboardHook::superDownForDrag());
	}

	void missedPanelWinUpRevokesADeferredChordBeforeRearm() {
		enablePanelGuard();
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers = {
		    {.kind = HookTrigger::Hold, .combo = {.lone = ModSuper}, .id = 1},
		    {.kind = HookTrigger::Combo, .combo = {.mods = ModSuper, .vk = 'V'}, .id = 2},
		};
		KeyboardHook::setSnapshot(snapshot);
		physical(VK_LWIN, false, 100);
		physical('V', false, 110);
		QVERIFY(!desktop.down[VK_LWIN]);
		QVERIFY(qs::windows::SuperDragHookState::canStart(WM_LBUTTONDOWN, KeyboardHook::superDownForDrag(), false));

		ForegroundWinGuard guard;
		// The keyboard callback did not run for this release. Windows was
		// already reporting Win-up because the hook deferred its down.
		QVERIFY(panelMessage(guard, WM_KEYUP, VK_LWIN, 120));
		QVERIFY(!qs::windows::SuperDragHookState::canStart(WM_LBUTTONDOWN, KeyboardHook::superDownForDrag(), false));
		QCOMPARE(desktop.posted, (std::vector {HookPressed, HookPressed}));
		QCOMPARE(desktop.threadPosts, (std::vector {WM_QS_RECONCILE_WIN}));

		physical('V', false, 130);
		QCOMPARE(desktop.posted, (std::vector {HookPressed, HookPressed, HookReleased, HookReleased}));
		QCOMPARE(desktop.delivered.back().vkCode, DWORD('V'));
		QVERIFY(!gPhysicalDown[VK_LWIN].load());
		QCOMPARE(desktop.injections, 0);
	}

	void missedPanelWinDownIsResampledButNotClaimed() {
		enablePanelGuard();
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->nativeSuperTap = true;
		snapshot->triggers.push_back({.kind = HookTrigger::Combo, .combo = {.mods = ModSuper, .vk = 'V'}});
		KeyboardHook::setSnapshot(snapshot);

		ForegroundWinGuard guard;
		deliverToSystem({.vkCode = VK_RWIN, .time = 100});
		QVERIFY(!panelMessage(guard, WM_KEYDOWN, VK_RWIN, 100)); // Native Start policy.
		QVERIFY(!KeyboardHook::superDown());
		QVERIFY(!KeyboardHook::superDownForDrag());
		physical('V', false, 110);
		QVERIFY(gPhysicalDown[VK_RWIN].load());
		QVERIFY(desktop.posted.empty());
		physical('V', true, 120);
		physical(VK_RWIN, true, 130);
		QVERIFY(!gPhysicalDown[VK_RWIN].load());
		QVERIFY(!desktop.down[VK_RWIN]);
		QCOMPARE(desktop.injections, 0);

		physical(VK_RWIN, false, 140);
		physical('V', false, 150);
		QCOMPARE(desktop.posted, (std::vector {HookPressed}));
	}

	void oldUnmatchedPanelUpDoesNotInvalidateANewerPress() {
		enablePanelGuard();
		physical(VK_LWIN, false, 100);
		physical(VK_LWIN, true, 110);
		physical(VK_LWIN, false, 150);
		ForegroundWinGuard guard;
		QVERIFY(panelMessage(guard, WM_KEYUP, VK_LWIN, 120));
		QVERIFY(KeyboardHook::superDown());
		physical(VK_LWIN, true, 160);
		QCOMPARE(taps(), 2);
		QCOMPARE(desktop.injections, 0);
	}

	void rearmMidChordDropsOwnershipBeforeSeeding() {
		enablePanelGuard();
		gHookGenerationLive.store(true);
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers.push_back({.kind = HookTrigger::Combo, .combo = {.mods = ModSuper, .vk = 'V'}});
		KeyboardHook::setSnapshot(snapshot);
		physical(VK_LWIN, false, 100);
		physical('V', false, 110);
		QVERIFY(KeyboardHook::superDown());
		const auto generation = KeyboardHook::activeHookGeneration();

		stopHookThread(true);
		QVERIFY(!KeyboardHook::superDown());
		QVERIFY(KeyboardHook::activeHookGeneration() != generation);
		resetPhysicalState();
		deliverToSystem({.vkCode = VK_RWIN, .time = 120}); // Down during the gap.
		seedPhysicalState(130);
		gStopRequested.store(false);
		QVERIFY(gPhysicalDown[VK_RWIN].load());
		QVERIFY(!qs::windows::SuperDragHookState::canStart(WM_RBUTTONDOWN, KeyboardHook::superDownForDrag(), false));

		physical('V', false, 140);
		QCOMPARE(std::ranges::count(desktop.posted, HookPressed), 1);
		physical('V', true, 150);
		physical(VK_RWIN, true, 160);
		QVERIFY(!desktop.down[VK_RWIN]);
		QCOMPARE(desktop.injections, 0);
	}

	void nativeWinAndMouseStateDoNotKeepMissedReleases() {
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->nativeSuperTap = true;
		KeyboardHook::setSnapshot(snapshot);
		physical(VK_LWIN, false, 100);
		QVERIFY(KeyboardHook::superDown());
		deliverToSystem({.vkCode = VK_LWIN, .flags = LLKHF_UP, .time = 110});
		QVERIFY(!KeyboardHook::superDown()); // No panel or watchdog notification yet.
		physical('V', false, 120);
		QVERIFY(!gPhysicalDown[VK_LWIN].load());

		using qs::windows::InputMaskTracker;
		qs::windows::noteSwallowedMouseButton(WM_LBUTTONDOWN, 0, true);
		QVERIFY(InputMaskTracker::mouseButtonsDown());
		// The new down proves the end of the swallowed drag button sequence.
		qs::windows::noteSwallowedMouseButton(WM_LBUTTONDOWN, 0, false);
		QVERIFY(!InputMaskTracker::mouseButtonsDown());
		desktop.down[VK_LBUTTON] = true;
		QVERIFY(InputMaskTracker::mouseButtonsDown());
		QVERIFY(!qs::windows::SuperDragHookState::canStart(WM_LBUTTONDOWN, true, true));
	}

	void policySwapsKeepTheOwnerOfAnInFlightChord() {
		auto shell = std::make_shared<HookSnapshot>();
		shell->serial = 31;
		shell->triggers.push_back({.kind = HookTrigger::Combo, .combo = {.mods = ModSuper, .vk = 'N'}});
		auto native = std::make_shared<HookSnapshot>();
		native->serial = 32;
		native->nativeSuperTap = true;

		KeyboardHook::setSnapshot(shell);
		physical(VK_LWIN, false, 100);
		physical('N', false, 110);
		KeyboardHook::setSnapshot(native);
		physical('N', false, 120);
		physical('N', true, 130);
		physical(VK_LWIN, true, 140);
		QCOMPARE(desktop.posted, (std::vector<HookEvent>{HookPressed, HookRepeated, HookReleased}));
		QVERIFY(desktop.delivered.empty());
		QVERIFY(!KeyboardHook::anyTrackedKeyDown());

		desktop.posted.clear();
		physical(VK_RWIN, false, 200);
		physical('N', false, 210);
		KeyboardHook::setSnapshot(shell);
		physical('N', false, 220);
		physical('N', true, 230);
		physical(VK_RWIN, true, 240);
		QVERIFY(desktop.posted.empty());
		QCOMPARE(desktop.delivered.size(), size_t(5));
		QVERIFY(!desktop.down['N']);
		QVERIFY(!desktop.down[VK_RWIN]);
		QVERIFY(!desktop.startOpened);
		QVERIFY(!KeyboardHook::anyTrackedKeyDown());

		// A native Start press cannot turn into a shell tap on key-up.
		KeyboardHook::setSnapshot(native);
		physical(VK_LWIN, false, 300);
		shell = std::make_shared<HookSnapshot>();
		shell->serial = 33;
		shell->triggers.push_back({.kind = HookTrigger::Tap, .combo = {.lone = ModSuper}});
		KeyboardHook::setSnapshot(shell);
		physical(VK_LWIN, true, 310);
		QVERIFY(desktop.startOpened);
		QVERIFY(!desktop.down[VK_LWIN]);
		QVERIFY(desktop.posted.empty());
	}

	void newerHookCannotBreakBareWin_data() {
		QTest::addColumn<int>("vk");
		QTest::addColumn<bool>("mutate");
		QTest::newRow("left-eats-mask") << int(VK_LWIN) << false;
		QTest::newRow("right-eats-mask") << int(VK_RWIN) << false;
		QTest::newRow("left-rewrites-mask-down-to-up") << int(VK_LWIN) << true;
		QTest::newRow("right-rewrites-mask-down-to-up") << int(VK_RWIN) << true;
	}

	void newerHookCannotBreakBareWin() {
		QFETCH(int, vk);
		QFETCH(bool, mutate);
		desktop.filterBeforeUs = true;
		desktop.discardMasks = !mutate;
		desktop.mutateMasks = mutate;
		physical(vk, false, 100);
		physical(vk, true, 200);
		QCOMPARE(taps(), 1);
		QVERIFY(!desktop.startOpened);
		QVERIFY(!desktop.down[VK_LWIN]);
		// A bare tap must not depend on ANY injected input reaching Windows.
		QVERIFY(desktop.delivered.empty());
		QCOMPARE(desktop.maskChainCalls, 0);
	}

	void swallowedWinChordNeverExposesWin() {
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers.push_back(
		    {.kind = HookTrigger::Combo, .combo = {.mods = ModSuper, .vk = 'V'}}
		);
		KeyboardHook::setSnapshot(snapshot);
		desktop.discardMasks = true;
		physical(VK_LWIN, false, 100);
		physical('V', false, 120);
		physical('V', true, 150);
		physical(VK_LWIN, true, 200);
		QVERIFY(!desktop.startOpened);
		QVERIFY(!desktop.down[VK_LWIN]);
		QCOMPARE(taps(), 0);
		QCOMPARE(desktop.maskChainCalls, 0);
		QCOMPARE(desktop.injections, 0);
		QVERIFY(std::none_of(desktop.delivered.begin(), desktop.delivered.end(), [](const auto& info) {
			return info.vkCode == 'V';
		}));
	}

	void foreignMasksAndOrdinaryInjectionsStillChain() {
		desktop.discardMasks = true;
		dispatch(
		    KBDLLHOOKSTRUCT {
		        .vkCode = KeyboardHook::MASK_KEY,
		        .flags = LLKHF_INJECTED,
		        .dwExtraInfo = 123,
		    }
		);
		dispatch(
		    KBDLLHOOKSTRUCT {
		        .vkCode = 'A',
		        .flags = LLKHF_INJECTED,
		        .dwExtraInfo = KeyboardHook::INJECTION_MARKER,
		    }
		);
		QCOMPARE(desktop.maskChainCalls, 1);
		QCOMPARE(desktop.otherChainCalls, 1);
	}

	void blockedForegroundKeepsThePrivilegeBoundary() {
		setBlockedForeground();
		physical(VK_LWIN, false, 100);
		physical(VK_LWIN, true, 200);
		QCOMPARE(taps(), 0);
		QVERIFY(desktop.startOpened);
		QCOMPARE(desktop.delivered.size(), size_t(2));
	}

	void failedInjectionNeverLeavesWinDown() {
		desktop.failInjection = true;
		physical(VK_LWIN, false, 100);
		physical(VK_LWIN, true, 200);
		QVERIFY(!desktop.down[VK_LWIN]);
		QVERIFY(!desktop.startOpened);
		QCOMPARE(taps(), 1);
		QCOMPARE(desktop.injections, 0);
	}

	void newerHookCannotBreakShellChord() {
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers.push_back({.kind = HookTrigger::Combo, .combo = {.mods = ModSuper, .vk = 'V'}});
		KeyboardHook::setSnapshot(snapshot);
		desktop.filterBeforeUs = desktop.discardInjected = true;
		physical(VK_LWIN, false, 100);
		physical('V', false, 120);
		physical('V', false, 140);
		physical('V', true, 150);
		physical(VK_LWIN, true, 200);
		QVERIFY(!desktop.startOpened);
		QVERIFY(desktop.delivered.empty());
		QCOMPARE(desktop.injections, 0);
		QCOMPARE(desktop.posted, (std::vector<HookEvent>{HookPressed, HookRepeated, HookReleased}));
	}

	void repeatDoesNotRestartTapOrHold() {
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers = {
		    {.kind = HookTrigger::Tap, .combo = {.lone = ModSuper}},
		    {.kind = HookTrigger::Hold, .combo = {.lone = ModSuper}},
		};
		KeyboardHook::setSnapshot(snapshot);
		physical(VK_LWIN, false, 100);
		QVERIFY(KeyboardHook::superDown());
		QVERIFY(!desktop.down[VK_LWIN]);
		physical(VK_LWIN, false, 900);
		physical(VK_LWIN, false, 1600);
		physical(VK_LWIN, true, 1700);
		QCOMPARE(taps(), 0); // Timeout is measured from the first down.
		QCOMPARE(desktop.posted, (std::vector<HookEvent>{HookPressed, HookReleased}));
		QVERIFY(!KeyboardHook::superDown());
		QVERIFY(!desktop.startOpened);
	}

	void twoWinKeysDoNotCreateATap() {
		physical(VK_LWIN, false, 100);
		physical(VK_RWIN, false, 120);
		physical(VK_LWIN, true, 150);
		QVERIFY(KeyboardHook::superDown());
		physical(VK_RWIN, true, 200);
		QVERIFY(!KeyboardHook::superDown());
		QCOMPARE(taps(), 0);
		QVERIFY(desktop.delivered.empty());
	}

	void shiftSuperChordUsesThePhysicalHold() {
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers.push_back({.kind = HookTrigger::Combo, .combo = {.mods = ModSuper | ModShift, .vk = 'S'}});
		KeyboardHook::setSnapshot(snapshot);
		physical(VK_LWIN, false, 100);
		physical(VK_LSHIFT, false, 110);
		physical('S', false, 120);
		physical('S', true, 130);
		physical(VK_LSHIFT, true, 150);
		physical(VK_LWIN, true, 200);
		QCOMPARE(desktop.posted, (std::vector<HookEvent>{HookPressed, HookReleased}));
		QVERIFY(!desktop.startOpened);
		QCOMPARE(desktop.delivered.size(), size_t(2)); // Shift only.
	}

	void dragSuppressesTheTapWithoutExposingWin() {
		physical(VK_LWIN, false, 100);
		KeyboardHook::noteSuperChord();
		physical(VK_LWIN, true, 200);
		QCOMPARE(taps(), 0);
		QVERIFY(desktop.delivered.empty());
	}

	void superTapWithoutMouseUseIsDelivered() {
		physical(VK_LWIN, false, 100);
		physical(VK_LWIN, true, 200);
		QCOMPARE(taps(), 1);
	}

	void superDragConsumesThePendingTap() {
		physical(VK_LWIN, false, 100);
		mouse(WM_LBUTTONDOWN, 110);
		mouse(WM_MOUSEMOVE, 120);
		mouse(WM_MOUSEMOVE, 130);
		mouse(WM_LBUTTONUP, 140);
		physical(VK_LWIN, true, 200);
		QCOMPARE(taps(), 0);
	}

	void superClickConsumesThePendingTap() {
		physical(VK_LWIN, false, 100);
		mouse(WM_LBUTTONDOWN, 110);
		mouse(WM_LBUTTONUP, 120);
		physical(VK_LWIN, true, 200);
		QCOMPARE(taps(), 0);
	}

	void everyMouseButtonConsumesThePendingTap_data() {
		QTest::addColumn<int>("down");
		QTest::addColumn<int>("up");
		QTest::newRow("left") << int(WM_LBUTTONDOWN) << int(WM_LBUTTONUP);
		QTest::newRow("right") << int(WM_RBUTTONDOWN) << int(WM_RBUTTONUP);
		QTest::newRow("middle") << int(WM_MBUTTONDOWN) << int(WM_MBUTTONUP);
		QTest::newRow("x") << int(WM_XBUTTONDOWN) << int(WM_XBUTTONUP);
	}

	void everyMouseButtonConsumesThePendingTap() {
		QFETCH(int, down);
		QFETCH(int, up);
		physical(VK_LWIN, false, 100);
		mouse(static_cast<WPARAM>(down), 110);
		mouse(static_cast<WPARAM>(up), 120);
		physical(VK_LWIN, true, 200);
		QCOMPARE(taps(), 0);
	}

	void pointerMotionAloneKeepsThePendingTap() {
		physical(VK_LWIN, false, 100);
		mouse(WM_MOUSEMOVE, 110);
		physical(VK_LWIN, true, 200);
		QCOMPARE(taps(), 1);
	}

	void pointerUseBeforeSuperDownKeepsThePendingTap() {
		mouse(WM_LBUTTONDOWN, 90);
		mouse(WM_LBUTTONUP, 95);
		physical(VK_LWIN, false, 100);
		physical(VK_LWIN, true, 200);
		QCOMPARE(taps(), 1);
	}

	void registeredChordStillReachesWindows_data() {
		QTest::addColumn<int>("vk");
		QTest::newRow("ordinary") << int('I');
		QTest::newRow("taskbar-policy") << int('B');
	}

	void registeredChordStillReachesWindows() {
		QFETCH(int, vk);
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->masks.push_back({.mods = ModSuper, .vk = static_cast<uint8_t>(vk)});
		KeyboardHook::setSnapshot(snapshot);
		desktop.registeredVk = vk;
		physical(VK_LWIN, false, 100);
		physical(vk, false, 120);
		physical(vk, true, 150);
		physical(VK_LWIN, true, 200);
		QCOMPARE(desktop.hotkeys, 1);
		QVERIFY(!desktop.startOpened);
		QVERIFY(!desktop.down[VK_LWIN]);
	}

	void replayFailureDoesNotStrandTheModifier_data() {
		QTest::addColumn<int>("limit");
		QTest::newRow("nothing-inserted") << 0;
		QTest::newRow("only-win-inserted") << 1;
	}

	void replayFailureDoesNotStrandTheModifier() {
		QFETCH(int, limit);
		desktop.maxInjection = limit;
		physical(VK_LWIN, false, 100);
		physical('E', false, 120);
		physical('E', true, 150);
		physical(VK_LWIN, true, 200);
		QVERIFY(!desktop.down[VK_LWIN]);
		QVERIFY(!KeyboardHook::superDown());
		QCOMPARE(taps(), 0);
	}

	void queuedReleaseFollowsTheReplay() {
		physical(VK_LWIN, false, 100);
		dispatch({.vkCode = 'E', .time = 120});
		dispatch({.vkCode = 'E', .time = 125}); // Queued auto-repeat.
		dispatch({.vkCode = 'E', .flags = LLKHF_UP, .time = 128});
		dispatch({.vkCode = VK_LWIN, .flags = LLKHF_UP, .time = 130});
		drainInput();
		QCOMPARE(desktop.delivered.size(), size_t(5));
		QCOMPARE(desktop.delivered[0].vkCode, DWORD(VK_LWIN));
		QCOMPARE(desktop.delivered[1].vkCode, DWORD('E'));
		QCOMPARE(desktop.delivered[4].vkCode, DWORD(VK_LWIN));
		QVERIFY(!desktop.down[VK_LWIN]);
		QVERIFY(!desktop.down['E']);
		QVERIFY(!desktop.startOpened);
	}

	void remoteCaptureDoesNotBecomeALocalTap() {
		desktop.filterBeforeUs = desktop.captureWin = true;
		physical(VK_LWIN, false, 100);
		physical(VK_LWIN, true, 200);
		QVERIFY(!KeyboardHook::superDown());
		QCOMPARE(taps(), 0);
		QVERIFY(!desktop.startOpened);
		desktop.captureWin = false;
		physical(VK_LWIN, false, 300);
		physical(VK_LWIN, true, 400);
		QCOMPARE(taps(), 1);
	}

	void lostReleaseExpiresWithoutATap() {
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers = {
		    {.kind = HookTrigger::Tap, .combo = {.lone = ModSuper}},
		    {.kind = HookTrigger::Hold, .combo = {.lone = ModSuper}},
		};
		KeyboardHook::setSnapshot(snapshot);
		physical(VK_LWIN, false, 100);
		desktop.filterBeforeUs = desktop.captureWin = true;
		physical(VK_LWIN, true, 200);
		expireWin(100 + WIN_LEASE_MS, routingSnapshot().get());
		drainInput();
		QVERIFY(!KeyboardHook::superDown());
		QCOMPARE(taps(), 0);
		QCOMPARE(desktop.posted, (std::vector<HookEvent>{HookPressed, HookReleased}));
		QVERIFY(!desktop.startOpened);
		desktop.captureWin = false;
		physical('A', false, 100 + WIN_LEASE_MS + 10);
		QVERIFY(!desktop.down[VK_LWIN]);
		QCOMPARE(desktop.delivered.back().vkCode, DWORD('A'));
	}

	void foregroundBecomingBlockedStillClosesTheOwnedSequence() {
		physical(VK_LWIN, false, 100);
		setBlockedForeground();
		physical(VK_LWIN, true, 200);
		QCOMPARE(taps(), 0);
		QVERIFY(!desktop.startOpened);
		QVERIFY(!KeyboardHook::superDown());
	}

	void freshPressRecoversBeforeTheLeaseExpires() {
		physical(VK_LWIN, false, 100);
		desktop.filterBeforeUs = desktop.captureWin = true;
		physical(VK_LWIN, true, 200);
		desktop.captureWin = false;
		physical(VK_LWIN, false, 2000);
		physical(VK_LWIN, true, 2100);
		QCOMPARE(taps(), 1);
		QVERIFY(!KeyboardHook::superDown());
		QVERIFY(!desktop.startOpened);
	}

	void armingCapturesAndSubscribesInOneStep() {
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers.push_back(
		    {.kind = HookTrigger::Combo, .combo = {.mods = ModSuper, .vk = 'O'}}
		);
		KeyboardHook::setSnapshot(snapshot);

		physical(VK_LWIN, false, 100);
		physical('O', false, 110);

		InputObserverRequest request {
		    .target = reinterpret_cast<HWND>(2),
		    .keyMessage = WM_APP + 50,
		    .resetMessage = WM_APP + 51,
		    .done = nullptr,
		    .keys = {},
		};
		armObserver(request);

		// The hook swallowed Win and O, so neither is in the fake system
		// state; the captured set still has both.
		QCOMPARE(request.keys.size(), size_t(2));
		QVERIFY(std::find(request.keys.begin(), request.keys.end(), VK_LWIN) != request.keys.end());
		QVERIFY(std::find(request.keys.begin(), request.keys.end(), 'O') != request.keys.end());
		QCOMPARE(gInputObserver.load(), reinterpret_cast<HWND>(2));

		// The subscription is already in place, so the next release reaches
		// the observer instead of being lost between snapshot and subscribe.
		physical('O', true, 120);
		QCOMPARE(desktop.observerPosts.size(), size_t(1));
		QCOMPARE(desktop.observerPosts[0].message, UINT(WM_APP + 50));
		QCOMPARE(inputObserverKey(desktop.observerPosts[0].wParam), uint8_t('O'));
		QVERIFY(inputObserverUp(desktop.observerPosts[0].wParam));
		QCOMPARE(
		    hookEventGeneration(desktop.observerPosts[0].wParam, desktop.observerPosts[0].lParam),
		    gHookGeneration.load()
		);
	}

	void rearmDropsAReleaseTheHookMissed() {
		physical('A', false, 100);
		QVERIFY(gPhysicalDown['A'].load());

		// Windows saw the release; the hook did not. Rearming reconciles the
		// non-swallowed key against the system instead of keeping it down.
		desktop.down['A'] = false;

		InputObserverRequest request {
		    .target = reinterpret_cast<HWND>(2),
		    .keyMessage = WM_APP + 50,
		    .resetMessage = WM_APP + 51,
		    .done = nullptr,
		    .keys = {},
		};
		armObserver(request);
		QCOMPARE(request.keys.size(), size_t(0));
	}

	void rearmKeepsASwallowedHold() {
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers.push_back(
		    {.kind = HookTrigger::Combo, .combo = {.mods = ModSuper, .vk = 'O'}}
		);
		KeyboardHook::setSnapshot(snapshot);
		physical(VK_LWIN, false, 100);
		QVERIFY(!desktop.down[VK_LWIN]);

		InputObserverRequest request {
		    .target = reinterpret_cast<HWND>(2),
		    .keyMessage = WM_APP + 50,
		    .resetMessage = WM_APP + 51,
		    .done = nullptr,
		    .keys = {},
		};
		armObserver(request);

		// GetAsyncKeyState cannot see the swallowed down, so reconciliation
		// must keep the hook's own hold.
		QVERIFY(std::find(request.keys.begin(), request.keys.end(), VK_LWIN) != request.keys.end());
	}

	void startingSeedsKeysAlreadyDown() {
		desktop.down['A'] = true;
		seedPhysicalState(100);
		QVERIFY(gPhysicalDown['A'].load());
		QVERIFY(!gPhysicalSwallowed['A']);
	}

	void rearmDoesNotClaimANativeWinAlreadyDown() {
		auto snapshot = std::make_shared<HookSnapshot>(*routingSnapshot());
		snapshot->triggers.push_back({.kind = HookTrigger::Combo, .combo = {.mods = ModSuper, .vk = 'V'}});
		KeyboardHook::setSnapshot(snapshot);

		desktop.down[VK_LWIN] = true; // Windows received this down before rearm.
		seedPhysicalState(100);
		const auto now = 100 + WIN_LEASE_MS;
		QVERIFY(!expireWin(now, snapshot.get()));
		physical('V', false, now + 20);
		physical('V', true, now + 30);
		physical(VK_LWIN, true, now + 40);
		QCOMPARE(desktop.delivered.size(), size_t(3));
		QVERIFY(desktop.posted.empty());
		QVERIFY(!KeyboardHook::superDown());

		physical(VK_LWIN, false, now + 90);
		physical(VK_LWIN, true, now + 120);
		QCOMPARE(taps(), 1);
		QCOMPARE(desktop.injections, 0);
		QVERIFY(!desktop.startOpened);
	}

	void inputDesktopChangeDropsHoldsAndNotifies() {
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers.push_back(
		    {.kind = HookTrigger::Combo, .combo = {.mods = ModSuper, .vk = 'O'}}
		);
		KeyboardHook::setSnapshot(snapshot);
		physical(VK_LWIN, false, 100);
		physical('O', false, 110);

		InputObserverRequest request {
		    .target = reinterpret_cast<HWND>(2),
		    .keyMessage = WM_APP + 50,
		    .resetMessage = WM_APP + 51,
		    .done = nullptr,
		    .keys = {},
		};
		armObserver(request);
		QCOMPARE(request.keys.size(), size_t(2));

		// Lock screen, UAC or switch user takes the keys without a release.
		inputDesktopChanged(nullptr, EVENT_SYSTEM_DESKTOPSWITCH, nullptr, 0, 0, 0, 0);

		QVERIFY(!gPhysicalDown[VK_LWIN].load());
		QVERIFY(!gPhysicalDown['O'].load());
		QVERIFY(!gWin[0].down);
		QCOMPARE(desktop.observerPosts.size(), size_t(1));
		QCOMPARE(desktop.observerPosts[0].message, UINT(WM_APP + 51));
		QCOMPARE(gInputObserver.load(), reinterpret_cast<HWND>(2));
		QCOMPARE(desktop.hookPosts.back().message, UINT(WM_APP + HookReset));
		QCOMPARE(hookEventSerial(desktop.hookPosts.back().lParam), snapshot->serial);
	}

	void nonSuperSnapshotDoesNotClaimWin() {
		auto snapshot = std::make_shared<HookSnapshot>();
		snapshot->triggers.push_back({.kind = HookTrigger::Tap, .combo = {.lone = ModCtrl}});
		KeyboardHook::setSnapshot(snapshot);
		physical(VK_LWIN, false, 100);
		physical(VK_LWIN, true, 200);
		QVERIFY(desktop.startOpened);
		QCOMPARE(taps(), 0);
		QCOMPARE(desktop.delivered.size(), size_t(2));
	}

	// The late-input report is armed by late hook input, not by a timer: input
	// that arrives on time counts nothing and opens no window, one window posts
	// a single wakeup however many late events land in it, and the counts stay
	// for the report when the wakeup finds no tracker to arm.
	void lateInputReportOnlyRunsWhileSomethingIsLate() {
		// Settle any wakeup an earlier case posted.
		qs::windows::InputMaskTracker::dispatchLateReportForTesting();
		const auto before = qs::windows::InputMaskTracker::lateReportStateForTesting();
		QVERIFY(!before.armed);

		// Hook input that arrives on time is neither counted nor armed.
		physical('A', false, GetTickCount());
		physical('A', true, GetTickCount());
		mouse(WM_MOUSEMOVE, GetTickCount());
		const auto onTime = qs::windows::InputMaskTracker::lateReportStateForTesting();
		QCOMPARE(onTime.keys, before.keys);
		QCOMPARE(onTime.mouse, before.mouse);
		QVERIFY(!onTime.armed);

		// The first late event opens the report window.
		qs::windows::lateReportTarget.store(reinterpret_cast<HWND>(3));
		physical('B', false, GetTickCount() - 500);
		const auto armed = qs::windows::InputMaskTracker::lateReportStateForTesting();
		QCOMPARE(armed.keys, before.keys + 1);
		QVERIFY(armed.armed);
		QCOMPARE(desktop.observerPosts.back().message, qs::windows::WM_QS_LATE_INPUT);

		// A storm inside one window adds counts but no second wakeup.
		mouse(WM_LBUTTONDOWN, GetTickCount() - 500);
		mouse(WM_MOUSEMOVE, GetTickCount() - 500);
		const auto storm = qs::windows::InputMaskTracker::lateReportStateForTesting();
		QCOMPARE(storm.mouse, before.mouse + 2);
		QCOMPARE(storm.keys, before.keys + 1);
		QVERIFY(storm.armed);
		QCOMPARE(desktop.observerPosts.size(), size_t(1));

		// This fixture never instantiates the tracker, so the wakeup has nothing
		// to arm: the mark clears and the counts wait for the next report.
		qs::windows::lateReportTarget.store(nullptr);
		qs::windows::InputMaskTracker::dispatchLateReportForTesting();
		const auto drained = qs::windows::InputMaskTracker::lateReportStateForTesting();
		QVERIFY(!drained.armed);
		QCOMPARE(drained.mouse, before.mouse + 2);
		QCOMPARE(drained.keys, before.keys + 1);
	}
};

int main(int argc, char** argv) {
	QCoreApplication app(argc, argv);
	KeyboardHookTest test;
	return QTest::qExec(&test, argc, argv);
}

#include "keyboard_hook_test.moc"
