#include <qcoreapplication.h>
#include <qtest.h>

#include "../window_decorations.hpp"
#include "tiling_fake_desktop.hpp"

namespace qs::windows {

class WindowDecorationsTest: public QObject {
	Q_OBJECT;

	DecorationManager* manager = nullptr;
	QList<TrackedWindow*> windows;

	TrackedWindow* add(DWM_WINDOW_CORNER_PREFERENCE corner, bool fullscreen = false) {
		auto* window = new TrackedWindow(windows.size() + 1);
		windows.append(window);
		auto& native = fakeDesktop.windows[window->hwnd()];
		native.cornerPreference = corner;
		native.fullscreen = fullscreen;
		auto* tracker = WindowTracker::instance();
		tracker->fixtures.append(window);
		emit tracker->windowAdded(window);
		return window;
	}

	static void setFullscreen(TrackedWindow* window, bool fullscreen) {
		fakeWindow(window->hwnd()).fullscreen = fullscreen;
		emit window->fullscreenChanged();
	}

private slots:
	void init() { fakeDesktop = {}; }

	void cleanup() {
		delete manager;
		manager = nullptr;
		WindowTracker::instance()->fixtures.clear();
		qDeleteAll(windows);
		windows.clear();
	}

	void restoresEachEpisodesNativeCorner() {
		auto* window = add(DWMWCP_ROUND);
		manager = DecorationManager::instance();
		auto& native = fakeWindow(window->hwnd());
		QCOMPARE(native.borderWrites, 0);
		QCOMPARE(native.cornerWrites, 0);

		for (auto original: {DWMWCP_ROUND, DWMWCP_ROUNDSMALL}) {
			native.cornerPreference = original;
			setFullscreen(window, true);
			QCOMPARE(native.borderColour, COLORREF(DWMWA_COLOR_NONE));
			QCOMPARE(native.cornerPreference, DWMWCP_DONOTROUND);
			setFullscreen(window, false);
			QCOMPARE(native.borderColour, COLORREF(DWMWA_COLOR_DEFAULT));
			QCOMPARE(native.cornerPreference, original);
		}
	}

	void defaultsWhenCornerReadFails() {
		manager = DecorationManager::instance();
		auto* window = add(DWMWCP_ROUND);
		auto& native = fakeWindow(window->hwnd());
		native.refuseCornerRead = true;
		setFullscreen(window, true);
		QCOMPARE(native.cornerPreference, DWMWCP_DONOTROUND);
		setFullscreen(window, false);
		QCOMPARE(native.cornerPreference, DWMWCP_DEFAULT);
		QCOMPARE(native.borderColour, COLORREF(DWMWA_COLOR_DEFAULT));
	}

	void returnsToDecorationPolicies() {
		manager = DecorationManager::instance();
		auto* window = add(DWMWCP_ROUNDSMALL);
		auto& native = fakeWindow(window->hwnd());
		manager->setCorners(QStringLiteral("round"));
		manager->setInactiveColor(QColor("#112233"));
		manager->setBorders(QStringLiteral("colors"));
		QCOMPARE(native.cornerPreference, DWMWCP_ROUND);
		QCOMPARE(native.borderColour, COLORREF(RGB(17, 34, 51)));

		setFullscreen(window, true);
		manager->setCorners(QStringLiteral("roundSmall"));
		manager->setActiveColor(QColor("#445566"));
		WindowTracker::instance()->deliverForegroundEvent(window->hwnd());
		QCOMPARE(native.cornerPreference, DWMWCP_DONOTROUND);
		QCOMPARE(native.borderColour, COLORREF(DWMWA_COLOR_NONE));

		setFullscreen(window, false);
		QCOMPARE(native.cornerPreference, DWMWCP_ROUNDSMALL);
		QCOMPARE(native.borderColour, COLORREF(RGB(68, 85, 102)));

		manager->setCorners(QStringLiteral("round"));
		setFullscreen(window, true);
		manager->setCorners(QStringLiteral("default"));
		manager->setBorders(QStringLiteral("system"));
		setFullscreen(window, false);
		QCOMPARE(native.cornerPreference, DWMWCP_ROUNDSMALL);
		QCOMPARE(native.borderColour, COLORREF(DWMWA_COLOR_DEFAULT));
	}

	void restoresOnCleanup_data() {
		QTest::addColumn<QString>("event");
		QTest::newRow("removed") << QStringLiteral("removed");
		QTest::newRow("quit") << QStringLiteral("quit");
		QTest::newRow("crash") << QStringLiteral("crash");
	}

	void restoresOnCleanup() {
		QFETCH(QString, event);
		auto* tracker = WindowTracker::instance();
		auto* window = add(DWMWCP_ROUND, true);
		manager = DecorationManager::instance();
		auto& native = fakeWindow(window->hwnd());
		QCOMPARE(native.borderColour, COLORREF(DWMWA_COLOR_NONE));
		QCOMPARE(native.cornerPreference, DWMWCP_DONOTROUND);

		if (event == QStringLiteral("removed")) {
			tracker->fixtures.removeAll(window);
			emit tracker->windowRemoved(window);
			emit window->fullscreenChanged(); // No longer watched, even before deletion.
			DecorationManager::restoreForCrash(); // The removal cleared the slot.
			QCOMPARE(native.cornerWrites, 2);
			QCOMPARE(native.borderWrites, 2);
		} else if (event == QStringLiteral("quit")) {
			QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit", Qt::DirectConnection));
			emit window->fullscreenChanged();
		} else {
			DecorationManager::restoreForCrash();
		}

		QCOMPARE(native.borderColour, COLORREF(DWMWA_COLOR_DEFAULT));
		QCOMPARE(native.cornerPreference, DWMWCP_ROUND);
	}

	void skipsUndecoratableWindows_data() {
		QTest::addColumn<bool>("own");
		QTest::addColumn<bool>("hung");
		QTest::addColumn<bool>("exists");
		QTest::addColumn<bool>("windows11");
		QTest::newRow("own process") << true << false << true << true;
		QTest::newRow("hung") << false << true << true << true;
		QTest::newRow("unreachable") << false << false << false << true;
		QTest::newRow("Windows 10") << false << false << true << false;
	}

	void skipsUndecoratableWindows() {
		QFETCH(bool, own);
		QFETCH(bool, hung);
		QFETCH(bool, exists);
		QFETCH(bool, windows11);
		fakeDesktop.borderSupported = windows11;
		manager = DecorationManager::instance();
		auto* window = add(DWMWCP_ROUND);
		auto& native = fakeWindow(window->hwnd());
		native.own = own;
		native.hung = hung;
		native.exists = exists;
		setFullscreen(window, true);
		QCOMPARE(native.borderWrites, 0);
		QCOMPARE(native.cornerWrites, 0);
	}
};

} // namespace qs::windows

QTEST_MAIN(qs::windows::WindowDecorationsTest)
#include "window_decorations_test.moc"
