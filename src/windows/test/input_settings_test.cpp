#include <string_view>

#include <dwmapi.h>
#include <qsignalspy.h>
#include <qtest.h>
#include <windows.h>

#include "../input_mask.hpp"
#include "../services/message_window.hpp"
#include "../system/input_settings.hpp"
#include "../util.hpp"

namespace {

HWND window(int id) { return reinterpret_cast<HWND>(static_cast<INT_PTR>(id)); }
int windowId(HWND hwnd) { return static_cast<int>(reinterpret_cast<INT_PTR>(hwnd)); }

constexpr int FirstApp = 1;
constexpr int SecondApp = 2;
constexpr int ThirdApp = 3;
constexpr int Desktop = 4;
constexpr int Shell = 5;
constexpr int Panel = 6;

struct FakeDesktop {
	POINT cursor {};
	HWND target = window(FirstApp);
	HWND foreground = window(FirstApp);
	HWND capture = nullptr;
	DWORD guiFlags = 0;
	std::wstring_view targetClass = L"TestApp";
	std::wstring_view targetImage = L"C:\\fixtures\\TestApp.exe";
	std::wstring_view foregroundClass = L"TestApp";
	std::wstring_view foregroundImage = L"C:\\fixtures\\TestApp.exe";
	LONG_PTR targetStyle = 0;
	DWORD targetIntegrity = SECURITY_MANDATORY_MEDIUM_RID;
	DWORD processError = ERROR_SUCCESS;
	DWORD tokenError = ERROR_SUCCESS;
	DWORD cloaked = 0;
	bool targetVisible = true;
	bool rejectForeground = false;
	bool nativeTracking = false;
	bool nativeRaise = false;
	DWORD nativeDelay = 500;
	bool buttonDown = false;
	bool swallowHookButtons = false;
	bool persistedSetting = false;
	int trackingSets = 0;
	int nativeRaiseOrDelaySets = 0;
	int hitTests = 0;
	int guiChecks = 0;
	int targetProcessQueries = 0;
	int foregroundProcessQueries = 0;
	int foregroundRequests = 0;
	int restacks = 0;
	UINT restackFlags = 0;
} g;

BOOL WINAPI fakeParameters(UINT action, UINT, PVOID param, UINT flags) {
	switch (action) {
	case SPI_GETACTIVEWINDOWTRACKING: *static_cast<BOOL*>(param) = g.nativeTracking; return TRUE;
	case SPI_SETACTIVEWINDOWTRACKING:
		g.trackingSets++;
		g.persistedSetting |= flags != 0;
		g.nativeTracking = param != nullptr;
		return TRUE;
	case SPI_GETACTIVEWNDTRKZORDER: *static_cast<BOOL*>(param) = g.nativeRaise; return TRUE;
	case SPI_GETACTIVEWNDTRKTIMEOUT: *static_cast<DWORD*>(param) = g.nativeDelay; return TRUE;
	case SPI_SETACTIVEWNDTRKZORDER:
	case SPI_SETACTIVEWNDTRKTIMEOUT: g.nativeRaiseOrDelaySets++; return TRUE;
	default: return FALSE;
	}
}

HWND WINAPI fakeCreateWindow(
    DWORD,
    LPCWSTR,
    LPCWSTR,
    DWORD,
    int,
    int,
    int,
    int,
    HWND,
    HMENU,
    HINSTANCE,
    LPVOID
) {
	return nullptr; // Keep the tracker in its real cursor polling fallback.
}
ATOM WINAPI fakeRegisterClass(const WNDCLASSW*) { return 0; }
BOOL WINAPI fakeCursor(LPPOINT point) {
	*point = g.cursor;
	return TRUE;
}
HWND WINAPI fakeWindowFromPoint(POINT) {
	g.hitTests++;
	return g.target;
}
HWND WINAPI fakeGetAncestor(HWND hwnd, UINT) { return hwnd; }
HWND WINAPI fakeForeground() { return g.foreground; }
HWND WINAPI fakeDesktop() { return window(Desktop); }
HWND WINAPI fakeShell() { return window(Shell); }
BOOL WINAPI fakeGuiInfo(DWORD, PGUITHREADINFO info) {
	g.guiChecks++;
	info->hwndCapture = g.capture;
	info->flags = g.guiFlags;
	return TRUE;
}
BOOL WINAPI fakeVisible(HWND hwnd) { return hwnd != g.target || g.targetVisible; }
BOOL WINAPI fakeTrueWindow(HWND) { return TRUE; }
BOOL WINAPI fakeFalseWindow(HWND) { return FALSE; }
LONG_PTR WINAPI fakeWindowStyle(HWND hwnd, int) { return hwnd == g.target ? g.targetStyle : 0; }
int WINAPI fakeWindowClass(HWND hwnd, LPWSTR name, int size) {
	auto windowClass = hwnd == g.foreground ? g.foregroundClass : g.targetClass;
	return static_cast<int>(windowClass.copy(name, static_cast<size_t>(size)));
}
HRESULT WINAPI fakeDwmAttribute(HWND, DWORD, PVOID value, DWORD) {
	*static_cast<DWORD*>(value) = g.cloaked;
	return S_OK;
}
DWORD WINAPI fakeThreadProcess(HWND hwnd, LPDWORD pid) {
	const int id = windowId(hwnd);
	if (pid != nullptr) *pid = id == Panel ? GetCurrentProcessId() : static_cast<DWORD>(id);
	return static_cast<DWORD>(id);
}
HANDLE WINAPI fakeOpenProcess(DWORD, BOOL, DWORD pid) {
	auto* process = window(static_cast<int>(pid));
	if (process == g.foreground) {
		g.foregroundProcessQueries++;
	} else {
		g.targetProcessQueries++;
		if (g.processError != ERROR_SUCCESS) {
			SetLastError(g.processError);
			return nullptr;
		}
	}
	return process;
}
BOOL WINAPI fakeProcessToken(HANDLE process, DWORD, PHANDLE token) {
	if (process != GetCurrentProcess() && g.tokenError != ERROR_SUCCESS) {
		SetLastError(g.tokenError);
		return FALSE;
	}
	*token = process;
	return TRUE;
}
BOOL WINAPI fakeTokenInformation(
    HANDLE token,
    TOKEN_INFORMATION_CLASS kind,
    LPVOID buffer,
    DWORD size,
    PDWORD required
) {
	const auto sidSize = GetSidLengthRequired(1);
	*required = sizeof(TOKEN_MANDATORY_LABEL) + sidSize;
	if (kind != TokenIntegrityLevel || size < *required) return FALSE;

	auto* label = static_cast<TOKEN_MANDATORY_LABEL*>(buffer);
	label->Label.Sid = label + 1;
	SID_IDENTIFIER_AUTHORITY authority = SECURITY_MANDATORY_LABEL_AUTHORITY;
	InitializeSid(label->Label.Sid, &authority, 1);
	*GetSidSubAuthority(label->Label.Sid, 0) =
	    token == GetCurrentProcess() ? SECURITY_MANDATORY_MEDIUM_RID : g.targetIntegrity;
	return TRUE;
}
BOOL WINAPI fakeCloseHandle(HANDLE) { return TRUE; }
BOOL WINAPI fakeProcessImage(HANDLE process, DWORD, LPWSTR name, PDWORD size) {
	auto image = process == g.foreground ? g.foregroundImage : g.targetImage;
	if (*size <= image.size()) return FALSE;
	*size = static_cast<DWORD>(image.copy(name, *size));
	name[*size] = L'\0';
	return TRUE;
}
HWND WINAPI fakeGetWindow(HWND, UINT) { return window(FirstApp); }
BOOL WINAPI fakeSetForeground(HWND hwnd) {
	g.foregroundRequests++;
	if (g.rejectForeground) return FALSE;
	g.foreground = hwnd;
	return TRUE;
}
BOOL WINAPI fakeSetWindowPos(HWND, HWND, int, int, int, int, UINT flags) {
	g.restacks++;
	g.restackFlags = flags;
	return TRUE;
}
SHORT WINAPI fakeKeyState(int vk) {
	return vk == VK_LBUTTON && g.buttonDown ? static_cast<SHORT>(0x8000) : 0;
}
LRESULT WINAPI fakeNextHook(HHOOK, int, WPARAM, LPARAM) { return 0; }

} // namespace

// Use the actual GUI timer, tracker and foreground checks without changing
// focus, Windows settings or installing a native hook on the test desktop.
#define SystemParametersInfoW fakeParameters
#define CreateWindowExW fakeCreateWindow
#define RegisterClassW fakeRegisterClass
#define GetCursorPos fakeCursor
#define WindowFromPoint fakeWindowFromPoint
#define GetAncestor fakeGetAncestor
#define GetForegroundWindow fakeForeground
#define GetDesktopWindow fakeDesktop
#define GetShellWindow fakeShell
#define GetGUIThreadInfo fakeGuiInfo
#define IsWindowVisible fakeVisible
#define IsWindowEnabled fakeTrueWindow
#define IsWindow fakeTrueWindow
#define IsIconic fakeFalseWindow
#define IsHungAppWindow fakeFalseWindow
#define GetWindowLongPtrW fakeWindowStyle
#define GetClassNameW fakeWindowClass
#define DwmGetWindowAttribute fakeDwmAttribute
#define GetWindowThreadProcessId fakeThreadProcess
#define OpenProcess fakeOpenProcess
#define OpenProcessToken fakeProcessToken
#define GetTokenInformation fakeTokenInformation
#define QueryFullProcessImageNameW fakeProcessImage
#define CloseHandle fakeCloseHandle
#define GetWindow fakeGetWindow
#define SetForegroundWindow fakeSetForeground
#define SetWindowPos fakeSetWindowPos
#define GetAsyncKeyState fakeKeyState
#define CallNextHookEx fakeNextHook
#include "../input_mask.cpp"
#include "../system/input_settings.cpp"
#include "../system_surface.cpp"
#include "../util.cpp"
#undef SystemParametersInfoW
#undef CreateWindowExW
#undef RegisterClassW
#undef GetCursorPos
#undef WindowFromPoint
#undef GetAncestor
#undef GetForegroundWindow
#undef GetDesktopWindow
#undef GetShellWindow
#undef GetGUIThreadInfo
#undef IsWindowVisible
#undef IsWindowEnabled
#undef IsWindow
#undef IsIconic
#undef IsHungAppWindow
#undef GetWindowLongPtrW
#undef GetClassNameW
#undef DwmGetWindowAttribute
#undef GetWindowThreadProcessId
#undef OpenProcess
#undef OpenProcessToken
#undef GetTokenInformation
#undef QueryFullProcessImageNameW
#undef CloseHandle
#undef GetWindow
#undef SetForegroundWindow
#undef SetWindowPos
#undef GetAsyncKeyState
#undef CallNextHookEx

namespace qs::windows {
bool SuperDragManager::onMouseHook(WPARAM, const MSLLHOOKSTRUCT*) { return g.swallowHookButtons; }
void SuperDragManager::onHookStopped() {}
void DesktopDropManager::onMouseHook(WPARAM, const MSLLHOOKSTRUCT*) {}
bool hotkeys::KeyboardHook::superDown() { return false; }
void hotkeys::KeyboardHook::noteSuperChord() {}

namespace services {
ServiceMessageWindow::ServiceMessageWindow() = default;
ServiceMessageWindow::~ServiceMessageWindow() = default;
ServiceMessageWindow* ServiceMessageWindow::instance() {
	static ServiceMessageWindow service;
	return &service;
}
void ServiceMessageWindow::addHandler(UINT, QObject*, Handler) {}
} // namespace services
} // namespace qs::windows

namespace {

using qs::windows::focusFollowsMouseEnabled;
using qs::windows::InputMaskTracker;
using qs::windows::sys::InputSettings;

void moveOver(int id) {
	g.cursor.x++;
	g.target = window(id);
	emit InputMaskTracker::instance() -> cursorMoved(QPoint(g.cursor.x, g.cursor.y));
}

void hookButton(WPARAM message, DWORD data = 0) {
	// The fixture uses the cursor polling fallback. Simulate delivery from a
	// running hook without starting its native thread.
	const auto stopped = qs::windows::hookStopRequested.exchange(false);
	MSLLHOOKSTRUCT info {};
	info.pt = g.cursor;
	info.mouseData = data;
	info.time = GetTickCount();
	InputMaskTracker::dispatchMouseHookForTesting(
	    HC_ACTION,
	    message,
	    reinterpret_cast<LPARAM>(&info)
	);
	qs::windows::hookStopRequested.store(stopped);
}

class TestInputSettings: public QObject {
	Q_OBJECT

private slots:
	void init() { g = {}; }

	void focusAfterDelay_data() {
		QTest::addColumn<bool>("raise");
		QTest::newRow("keep-stacking") << false;
		QTest::newRow("raise") << true;
	}

	void focusAfterDelay() {
		QFETCH(bool, raise);
		InputSettings settings;
		settings.setFocusFollowsMouseDelayMs(35);
		settings.setRaiseOnFocus(raise);
		settings.setFocusFollowsMouse(true);
		moveOver(SecondApp);
		QCOMPARE(g.targetProcessQueries, 0);
		QCOMPARE(g.foreground, window(FirstApp));
		QTest::qWait(10);
		QCOMPARE(g.foregroundRequests, 0);
		QTRY_COMPARE(g.foreground, window(SecondApp));
		QCOMPARE(g.foregroundRequests, 1);
		QCOMPARE(g.restacks, raise ? 0 : 1);
		if (!raise) QVERIFY(g.restackFlags & SWP_NOACTIVATE);
	}

	void unsuitableIntegrity_data() {
		QTest::addColumn<DWORD>("level");
		QTest::addColumn<DWORD>("processError");
		QTest::addColumn<DWORD>("tokenError");
		QTest::newRow("high") << DWORD(SECURITY_MANDATORY_HIGH_RID) << DWORD(0) << DWORD(0);
		QTest::newRow("system") << DWORD(SECURITY_MANDATORY_SYSTEM_RID) << DWORD(0) << DWORD(0);
		QTest::newRow("access-denied") << DWORD(0) << DWORD(ERROR_ACCESS_DENIED) << DWORD(0);
		QTest::newRow("token-denied") << DWORD(0) << DWORD(0) << DWORD(ERROR_ACCESS_DENIED);
		QTest::newRow("unknown") << DWORD(0) << DWORD(0) << DWORD(0);
	}

	void unsuitableIntegrity() {
		QFETCH(DWORD, level);
		QFETCH(DWORD, processError);
		QFETCH(DWORD, tokenError);
		g.targetIntegrity = level;
		g.processError = processError;
		g.tokenError = tokenError;
		InputSettings settings;
		settings.setFocusFollowsMouseDelayMs(0);
		settings.setFocusFollowsMouse(true);
		moveOver(SecondApp);
		QTRY_COMPARE(g.targetProcessQueries, 1);
		QCOMPARE(g.foregroundRequests, 0);
		QCOMPARE(g.foreground, window(FirstApp));
	}

	void unsuitableWindow_data() {
		QTest::addColumn<int>("target");
		QTest::addColumn<QString>("name");
		QTest::addColumn<DWORD>("style");
		QTest::addColumn<bool>("cloaked");
		QTest::newRow("own-panel") << Panel << QString("Panel") << DWORD(0) << false;
		QTest::newRow("desktop") << Desktop << QString("Desktop") << DWORD(0) << false;
		QTest::newRow("shell") << Shell << QString("Shell") << DWORD(0) << false;
		QTest::newRow("worker") << SecondApp << QString("WorkerW") << DWORD(0) << false;
		QTest::newRow("taskbar") << SecondApp << QString("Shell_TrayWnd") << DWORD(0) << false;
		QTest::newRow("secondary-taskbar")
		    << SecondApp << QString("Shell_SecondaryTrayWnd") << DWORD(0) << false;
		QTest::newRow("task-switcher") << SecondApp << QString("TaskSwitcherWnd") << DWORD(0) << false;
		QTest::newRow("no-activate") << SecondApp << QString("App") << DWORD(WS_EX_NOACTIVATE) << false;
		QTest::newRow("tool") << SecondApp << QString("App") << DWORD(WS_EX_TOOLWINDOW) << false;
		QTest::newRow("cloaked") << SecondApp << QString("App") << DWORD(0) << true;
	}

	void unsuitableWindow() {
		QFETCH(int, target);
		QFETCH(QString, name);
		QFETCH(DWORD, style);
		QFETCH(bool, cloaked);
		const auto windowClass = name.toStdWString();
		g.targetClass = windowClass;
		g.targetStyle = style;
		g.cloaked = cloaked;
		InputSettings settings;
		settings.setFocusFollowsMouseDelayMs(0);
		settings.setFocusFollowsMouse(true);
		moveOver(target);
		QTRY_COMPARE(g.hitTests, 1);
		QCOMPARE(g.targetProcessQueries, 0);
		QCOMPARE(g.foregroundRequests, 0);
	}

	void shellHostProcess() {
		g.targetClass = L"Windows.UI.Core.CoreWindow";
		g.targetImage = L"C:\\Windows\\SystemApps\\StartMenuExperienceHost.exe";
		InputSettings settings;
		settings.setFocusFollowsMouseDelayMs(0);
		settings.setFocusFollowsMouse(true);
		moveOver(SecondApp);
		QTRY_COMPARE(g.targetProcessQueries, 1);
		QCOMPARE(g.foregroundRequests, 0);
	}

	void shellSurfaceInForeground_data() {
		QTest::addColumn<QString>("imagePath");
		QTest::newRow("start") << QString("C:\\Windows\\SystemApps\\StartMenuExperienceHost.exe");
		QTest::newRow("search") << QString("C:\\Windows\\SystemApps\\SearchHost.exe");
	}

	void shellSurfaceInForeground() {
		QFETCH(QString, imagePath);
		const auto image = imagePath.toStdWString();
		g.foreground = window(ThirdApp);
		g.foregroundClass = L"Windows.UI.Core.CoreWindow";
		g.foregroundImage = image;
		InputSettings settings;
		settings.setFocusFollowsMouseDelayMs(0);
		settings.setFocusFollowsMouse(true);
		moveOver(SecondApp);
		QTRY_COMPARE(g.foregroundProcessQueries, 1);
		QCOMPARE(g.hitTests, 0);
		QCOMPARE(g.foregroundRequests, 0);
		QCOMPARE(g.foreground, window(ThirdApp));
	}

	void inputInProgress() {
		InputSettings settings;
		settings.setFocusFollowsMouseDelayMs(15);
		settings.setFocusFollowsMouse(true);
		g.buttonDown = true;
		moveOver(SecondApp);
		QTest::qWait(25);
		QCOMPARE(g.guiChecks, 0);
		g.buttonDown = false;

		moveOver(SecondApp);
		g.swallowHookButtons = true;
		hookButton(WM_LBUTTONDOWN);
		QTest::qWait(25);
		hookButton(WM_LBUTTONUP);
		QCOMPARE(g.guiChecks, 0);

		g.guiFlags = GUI_INMOVESIZE;
		moveOver(SecondApp);
		QTRY_COMPARE(g.guiChecks, 1);
		g.guiFlags = 0;
		g.capture = window(FirstApp);
		moveOver(SecondApp);
		QTRY_COMPARE(g.guiChecks, 2);

		g.capture = nullptr;
		g.foreground = window(Panel);
		moveOver(SecondApp);
		QTest::qWait(25);
		QCOMPARE(g.hitTests, 0);
		QCOMPARE(g.foregroundRequests, 0);
	}

	void managedSetting_data() {
		QTest::addColumn<bool>("nativeTracking");
		QTest::newRow("initially-off") << false;
		QTest::newRow("initially-on") << true;
	}

	void managedSetting() {
		QFETCH(bool, nativeTracking);
		g.nativeTracking = nativeTracking;
		QCOMPARE(focusFollowsMouseEnabled(), nativeTracking);
		InputSettings settings;
		QVERIFY(settings.property("managedFocusFollowsMouseSupported").toBool());
		QSignalSpy focusChanges(&settings, &InputSettings::focusFollowsMouseChanged);
		QSignalSpy raiseChanges(&settings, &InputSettings::raiseOnFocusChanged);
		QSignalSpy delayChanges(&settings, &InputSettings::focusFollowsMouseDelayMsChanged);
		settings.setFocusFollowsMouse(true);
		settings.setRaiseOnFocus(true);
		settings.setFocusFollowsMouseDelayMs(15);
		settings.refresh();
		QVERIFY(settings.focusFollowsMouse());
		QVERIFY(focusFollowsMouseEnabled());
		QVERIFY(!g.nativeTracking);
		QCOMPARE(g.trackingSets, nativeTracking ? 1 : 0);
		QCOMPARE(g.nativeRaiseOrDelaySets, 0);
		QCOMPARE(raiseChanges.count(), 1);
		QCOMPARE(delayChanges.count(), 1);
		QVERIFY(settings.raiseOnFocus());
		QCOMPARE(settings.focusFollowsMouseDelayMs(), 15);

		moveOver(SecondApp);
		settings.setFocusFollowsMouse(false);
		QTest::qWait(25);
		QCOMPARE(g.foregroundRequests, 0);
		QCOMPARE(focusChanges.count(), 2);
		QCOMPARE(focusFollowsMouseEnabled(), nativeTracking);
		QCOMPARE(g.nativeTracking, nativeTracking);
		QCOMPARE(g.trackingSets, nativeTracking ? 2 : 0);
		QVERIFY(!g.persistedSetting);
	}

	void externalNativeTrackingEnable_data() {
		QTest::addColumn<bool>("disableExplicitly");
		QTest::newRow("disable") << true;
		QTest::newRow("teardown") << false;
	}

	void externalNativeTrackingEnable() {
		QFETCH(bool, disableExplicitly);
		{
			InputSettings settings;
			settings.setFocusFollowsMouse(true);
			QVERIFY(!g.nativeTracking);

			g.nativeTracking = true;
			settings.refresh();
			QVERIFY(settings.focusFollowsMouse());
			QVERIFY(!g.nativeTracking);
			QCOMPARE(g.trackingSets, 1);

			if (disableExplicitly) {
				settings.setFocusFollowsMouse(false);
				QVERIFY(g.nativeTracking);
			}
		}
		QVERIFY(g.nativeTracking);
		QCOMPARE(g.trackingSets, 2);
		QVERIFY(!g.persistedSetting);
	}

	void reloadAndTeardown() {
		g.nativeTracking = true;
		{
			InputSettings newer;
			{
				InputSettings older;
				older.setFocusFollowsMouseDelayMs(0);
				older.setFocusFollowsMouse(true);
				moveOver(SecondApp);
				newer.setFocusFollowsMouseDelayMs(15);
				newer.setFocusFollowsMouse(true);
			}
			QVERIFY(!g.nativeTracking);
			QVERIFY(focusFollowsMouseEnabled());
			QCOMPARE(g.trackingSets, 1);
			moveOver(ThirdApp);
		}
		QTest::qWait(25);
		QCOMPARE(g.foregroundRequests, 0);
		QVERIFY(g.nativeTracking);
		QCOMPARE(g.trackingSets, 2);
	}

	void rapidMovementRestartsDebounce() {
		InputSettings settings;
		settings.setFocusFollowsMouseDelayMs(50);
		settings.setFocusFollowsMouse(true);
		moveOver(SecondApp);
		QTest::qWait(10);
		moveOver(FirstApp);
		QTest::qWait(10);
		moveOver(ThirdApp);
		QCOMPARE(g.foregroundRequests, 0);
		QTRY_COMPARE(g.foreground, window(ThirdApp));
		QCOMPARE(g.foregroundRequests, 1);
	}

	void foregroundRefusalDoesNotRetry() {
		g.rejectForeground = true;
		InputSettings settings;
		settings.setFocusFollowsMouseDelayMs(0);
		settings.setFocusFollowsMouse(true);
		moveOver(SecondApp);
		QTRY_COMPARE(g.foregroundRequests, 1);
		QTest::qWait(20);
		QCOMPARE(g.foreground, window(FirstApp));
		QCOMPARE(g.foregroundRequests, 1);
		QCOMPARE(g.restacks, 0);
	}

	void hookTracksSwallowedButtons() {
		g.swallowHookButtons = true;
		QVERIFY(!InputMaskTracker::mouseButtonsDown());
		hookButton(WM_LBUTTONDOWN);
		hookButton(WM_XBUTTONDOWN, MAKEWPARAM(0, XBUTTON2));
		QVERIFY(InputMaskTracker::mouseButtonsDown());
		hookButton(WM_LBUTTONUP);
		QVERIFY(InputMaskTracker::mouseButtonsDown());
		hookButton(WM_XBUTTONUP, MAKEWPARAM(0, XBUTTON2));
		QVERIFY(!InputMaskTracker::mouseButtonsDown());
	}

	void hookRecoversFromMissingButtonUp() {
		InputSettings settings;
		settings.setFocusFollowsMouseDelayMs(0);
		settings.setFocusFollowsMouse(true);

		g.buttonDown = true;
		hookButton(WM_LBUTTONDOWN);
		QVERIFY(InputMaskTracker::mouseButtonsDown());
		moveOver(SecondApp);
		QTest::qWait(25);
		QCOMPARE(g.foreground, window(FirstApp));

		// The release inside an elevated window never reaches the hook.
		g.buttonDown = false;
		QVERIFY(!InputMaskTracker::mouseButtonsDown());
		moveOver(SecondApp);
		QTRY_COMPARE(g.foreground, window(SecondApp));
	}
};

} // namespace

QTEST_GUILESS_MAIN(TestInputSettings)
#include "input_settings_test.moc"
