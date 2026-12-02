#include <optional>

#include <qt_windows.h>
#include <shellapi.h>

#include <QtGui/QGuiApplication>
#include <QtGui/QScreen>
#include <QtQuick/QQuickWindow>
#include <QtTest>

#include "../appbar_exclusion.hpp"
#include "../appbar.hpp"

using qs::windows::AppBarExclusion;
using qs::windows::AppBarOwner;
using qs::windows::WinAppBar;

namespace {
struct ShellCalls {
	QList<DWORD> messages;
	QList<RECT> positioned;
	HWND lastHwnd = nullptr;
};

ShellCalls* shellCalls = nullptr;

std::optional<UINT_PTR> fakeShell(DWORD message, APPBARDATA& data) {
	shellCalls->messages.append(message);
	shellCalls->lastHwnd = data.hWnd;
	if (message == ABM_SETPOS) shellCalls->positioned.append(data.rc);
	return 1;
}

bool anyQuickWindow() {
	for (auto* window: QGuiApplication::allWindows()) {
		if (qobject_cast<QQuickWindow*>(window) != nullptr) return true;
	}
	return false;
}

AppBarExclusion::MonitorSnapshot testMonitor() {
	AppBarExclusion::MonitorSnapshot snapshot;
	snapshot.monitor = reinterpret_cast<HMONITOR>(0x2001);
	snapshot.geometry = QRect(0, 0, 1920, 1080);
	snapshot.devicePixelRatio = 1.5;
	snapshot.valid = true;
	return snapshot;
}
} // namespace

class AppBarExclusionTest: public QObject {
	Q_OBJECT

private slots:
	void cleanup() {
		WinAppBar::setBoundedMessageHookForTesting({});
		AppBarExclusion::setMonitorProviderForTesting({});
		AppBarExclusion::setExplorerProviderForTesting({});
		shellCalls = nullptr;
	}

	void registersAndRemovesWithoutQuickWindow() {
		ShellCalls calls;
		shellCalls = &calls;
		WinAppBar::setBoundedMessageHookForTesting(fakeShell);
		AppBarExclusion::setMonitorProviderForTesting([](QScreen*) {
			AppBarExclusion::MonitorSnapshot snapshot;
			snapshot.monitor = reinterpret_cast<HMONITOR>(0x2001);
			snapshot.geometry = QRect(0, 0, 1920, 1080);
			snapshot.devicePixelRatio = 1.5;
			snapshot.valid = true;
			return snapshot;
		});

		QVERIFY(!anyQuickWindow());
		HWND hwnd = nullptr;
		QuickshellScreenInfo screenInfo(nullptr, QGuiApplication::primaryScreen());
		{
			AppBarExclusion exclusion;
			hwnd = exclusion.hwndForTesting();
			QVERIFY(hwnd != nullptr);
			QVERIFY(IsWindow(hwnd));
			QVERIFY(!exclusion.registeredForTesting());

			exclusion.setScreen(&screenInfo);
			exclusion.setEdge(Qt::TopEdge);
			exclusion.setExclusiveZone(40);

			QVERIFY(exclusion.registeredForTesting());
			QVERIFY(calls.messages.contains(ABM_NEW));
			QVERIFY(calls.messages.contains(ABM_QUERYPOS));
			QVERIFY(calls.messages.contains(ABM_SETPOS));
			QCOMPARE(calls.lastHwnd, hwnd);
			QVERIFY(!calls.positioned.isEmpty());
			const auto rc = calls.positioned.constLast();
			QCOMPARE(rc.bottom - rc.top, 60);
			QVERIFY(!anyQuickWindow());

			const auto queriesBeforeDpi = calls.messages.count(ABM_QUERYPOS);
			SendMessageW(hwnd, WM_DPICHANGED, MAKELPARAM(192, 192), 0);
			QTRY_VERIFY_WITH_TIMEOUT(calls.messages.count(ABM_QUERYPOS) > queriesBeforeDpi, 500);
			QCOMPARE(exclusion.reservedRectForTesting().height(), 60);

			const auto removalsBeforeDisable = calls.messages.count(ABM_REMOVE);
			exclusion.setEnabled(false);
			QVERIFY(!exclusion.registeredForTesting());
			QCOMPARE(calls.messages.count(ABM_REMOVE), removalsBeforeDisable + 1);

			exclusion.setEnabled(true);
			QVERIFY(exclusion.registeredForTesting());
			calls.messages.clear();
		}

		QVERIFY(calls.messages.contains(ABM_REMOVE));
		QVERIFY(!IsWindow(hwnd));
		QVERIFY(!anyQuickWindow());
	}

	void allEdgesAndEdgeSwitching() {
		ShellCalls calls;
		shellCalls = &calls;
		WinAppBar::setBoundedMessageHookForTesting(fakeShell);
		AppBarExclusion::setMonitorProviderForTesting([](QScreen*) { return testMonitor(); });
		QuickshellScreenInfo screenInfo(nullptr, QGuiApplication::primaryScreen());
		AppBarExclusion exclusion;
		exclusion.setScreen(&screenInfo);
		exclusion.setExclusiveZone(20);

		const auto verifyEdge = [&](Qt::Edge edge) {
			exclusion.setEdge(edge);
			QVERIFY(exclusion.registeredForTesting());
			QVERIFY(!calls.positioned.isEmpty());
			const auto rc = calls.positioned.constLast();
			QCOMPARE(rc.bottom - rc.top, edge == Qt::TopEdge || edge == Qt::BottomEdge ? 30 : 1080);
			QCOMPARE(rc.right - rc.left, edge == Qt::LeftEdge || edge == Qt::RightEdge ? 30 : 1920);
			switch (edge) {
			case Qt::TopEdge: QCOMPARE(rc.top, 0); break;
			case Qt::BottomEdge: QCOMPARE(rc.bottom, 1080); break;
			case Qt::LeftEdge: QCOMPARE(rc.left, 0); break;
			case Qt::RightEdge: QCOMPARE(rc.right, 1920); break;
			default: QFAIL("unexpected edge");
			}
		};

		verifyEdge(Qt::TopEdge);
		verifyEdge(Qt::LeftEdge);
		verifyEdge(Qt::BottomEdge);
		verifyEdge(Qt::RightEdge);
	}

	void appbarCallbacksAreQueuedWithoutReenteringShellCalls() {
		ShellCalls calls;
		shellCalls = &calls;
		auto depth = 0;
		auto maxDepth = 0;
		auto notified = false;
		HWND callbackHwnd = nullptr;
		WinAppBar::setBoundedMessageHookForTesting([&](DWORD message, APPBARDATA& data) -> std::optional<UINT_PTR> {
			++depth;
			maxDepth = qMax(maxDepth, depth);
			auto result = fakeShell(message, data);
			callbackHwnd = data.hWnd;
			if (message == ABM_SETPOS && !notified) {
				notified = true;
				SendMessageW(data.hWnd, WinAppBar::callbackMessage(), ABN_POSCHANGED, 0);
			}
			--depth;
			return result;
		});
		AppBarExclusion::setMonitorProviderForTesting([](QScreen*) { return testMonitor(); });
		QuickshellScreenInfo screenInfo(nullptr, QGuiApplication::primaryScreen());
		AppBarExclusion exclusion;
		exclusion.setScreen(&screenInfo);
		exclusion.setEdge(Qt::TopEdge);
		exclusion.setExclusiveZone(20);

		QCOMPARE(maxDepth, 1);
		QVERIFY(notified);
		const auto queriesBeforeCallback = calls.messages.count(ABM_QUERYPOS);
		QCoreApplication::processEvents();
		QCOMPARE(maxDepth, 1);
		QVERIFY(calls.messages.count(ABM_QUERYPOS) > queriesBeforeCallback);
		QVERIFY(IsWindow(callbackHwnd));
	}

	void taskbarCreatedIgnoresSameExplorerAndReregistersNewExplorer() {
		ShellCalls calls;
		shellCalls = &calls;
		WinAppBar::setBoundedMessageHookForTesting(fakeShell);
		AppBarExclusion::setMonitorProviderForTesting([](QScreen*) { return testMonitor(); });
		AppBarOwner owner {reinterpret_cast<HWND>(static_cast<LONG_PTR>(0x3101)), 100, 200};
		AppBarExclusion::setExplorerProviderForTesting([&] { return owner; });
		QuickshellScreenInfo screenInfo(nullptr, QGuiApplication::primaryScreen());
		AppBarExclusion exclusion;
		exclusion.setScreen(&screenInfo);
		exclusion.setEdge(Qt::TopEdge);
		exclusion.setExclusiveZone(20);
		QVERIFY(exclusion.registeredForTesting());

		calls.messages.clear();
		SendMessageW(exclusion.hwndForTesting(), WinAppBar::taskbarCreatedMessage(), 0, 0);
		QCoreApplication::processEvents();
		QVERIFY(calls.messages.isEmpty());
		QVERIFY(exclusion.registeredForTesting());

		owner = {reinterpret_cast<HWND>(static_cast<LONG_PTR>(0x3102)), 100, 201};
		SendMessageW(exclusion.hwndForTesting(), WinAppBar::taskbarCreatedMessage(), 0, 0);
		QVERIFY(!exclusion.registeredForTesting());
		QTRY_VERIFY_WITH_TIMEOUT(exclusion.registeredForTesting(), 500);
		QVERIFY(calls.messages.contains(ABM_NEW));
	}

	void timedOutRemoveIsRetainedAndRetried() {
		ShellCalls calls;
		shellCalls = &calls;
		auto failRemove = true;
		WinAppBar::setBoundedMessageHookForTesting([&](DWORD message, APPBARDATA& data) -> std::optional<UINT_PTR> {
			if (message == ABM_REMOVE && failRemove) {
				calls.messages.append(message);
				return std::nullopt;
			}
			return fakeShell(message, data);
		});
		AppBarExclusion::setMonitorProviderForTesting([](QScreen*) { return testMonitor(); });
		QuickshellScreenInfo screenInfo(nullptr, QGuiApplication::primaryScreen());
		AppBarExclusion exclusion;
		exclusion.setScreen(&screenInfo);
		exclusion.setEdge(Qt::TopEdge);
		exclusion.setExclusiveZone(20);
		QVERIFY(exclusion.registeredForTesting());

		exclusion.setEnabled(false);
		QVERIFY(exclusion.registeredForTesting());
		QCOMPARE(calls.messages.count(ABM_REMOVE), 1);
		failRemove = false;
		QTRY_VERIFY_WITH_TIMEOUT(!exclusion.registeredForTesting(), 2500);
		QCOMPARE(calls.messages.count(ABM_REMOVE), 2);
	}
	void timedOutRemoveReenableReconcilesRegistration() {
		ShellCalls calls;
		shellCalls = &calls;
		auto failRemove = true;
		WinAppBar::setBoundedMessageHookForTesting([&](DWORD message, APPBARDATA& data) -> std::optional<UINT_PTR> {
			if (message == ABM_REMOVE && failRemove) {
				calls.messages.append(message);
				return std::nullopt;
			}
			return fakeShell(message, data);
		});
		AppBarExclusion::setMonitorProviderForTesting([](QScreen*) { return testMonitor(); });
		QuickshellScreenInfo screenInfo(nullptr, QGuiApplication::primaryScreen());
		AppBarExclusion exclusion;
		exclusion.setScreen(&screenInfo);
		exclusion.setEdge(Qt::TopEdge);
		exclusion.setExclusiveZone(20);
		QVERIFY(exclusion.registeredForTesting());
		QCOMPARE(calls.messages.count(ABM_NEW), 1);

		exclusion.setEnabled(false);
		QVERIFY(exclusion.registeredForTesting());
		QCOMPARE(calls.messages.count(ABM_REMOVE), 1);

		failRemove = false;
		exclusion.setEnabled(true);
		QVERIFY(exclusion.registeredForTesting());
		QCOMPARE(calls.messages.count(ABM_REMOVE), 2);
		QCOMPARE(calls.messages.count(ABM_NEW), 2);
	}

};

int main(int argc, char** argv) {
	QGuiApplication app(argc, argv);
	AppBarExclusionTest test;
	return QTest::qExec(&test, argc, argv);
}

#include "appbar_exclusion_test.moc"
