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
} // namespace

class AppBarExclusionTest: public QObject {
	Q_OBJECT

private slots:
	void cleanup() {
		WinAppBar::setBoundedMessageHookForTesting({});
		AppBarExclusion::setMonitorProviderForTesting({});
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
};

int main(int argc, char** argv) {
	QGuiApplication app(argc, argv);
	AppBarExclusionTest test;
	return QTest::qExec(&test, argc, argv);
}

#include "appbar_exclusion_test.moc"
