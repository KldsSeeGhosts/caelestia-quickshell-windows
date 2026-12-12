#include <qtest.h>

#include "../hyprland/dispatcher_tiling.hpp"
#include "../window_decorations.hpp"

namespace qs::windows {

namespace route = qs::hyprland::ipc::directional;

class DispatcherTilingTest: public QObject {
	Q_OBJECT;

	WindowTracker* tracker = WindowTracker::instance();
	TilingManager* manager = nullptr;
	QList<HWND> activations;
	QList<WORD> shortcuts;

	TrackedWindow* add(quintptr id, const QString& app) {
		auto* window = new TrackedWindow(id);
		tracker->fixtures.append(window);
		fakeDesktop.windows.insert(window->hwnd(), FakeWindow {.appId = app});
		return window;
	}

	bool moveRight() {
		return route::moveWindow("r", [this](WORD key) { shortcuts.append(key); });
	}

private slots:
	void init() {
		fakeDesktop = {};
		activations.clear();
		shortcuts.clear();
		fakeDesktop.activations = &activations;
		DecorationManager::instance();
		manager = new TilingManager(QStringLiteral("Local\\QuickshellTiling-fixture"));
	}

	void cleanup() {
		delete manager;
		delete DecorationManager::instance();
		qDeleteAll(tracker->fixtures);
		tracker->fixtures.clear();
		fakeDesktop = {};
	}

	void maximizeThenRestore_data() {
		QTest::addColumn<QString>("layout");
		QTest::addColumn<bool>("floating");
		QTest::newRow("dwindle") << QStringLiteral("dwindle") << false;
		QTest::newRow("master") << QStringLiteral("master") << false;
		QTest::newRow("floating") << QStringLiteral("scrolling") << true;
	}

	void maximizeThenRestore() {
		QFETCH(QString, layout);
		QFETCH(bool, floating);
		auto* subject = add(1, "editor");
		auto& native = fakeWindow(subject->hwnd());
		fakeDesktop.active = fakeDesktop.foreground = subject->hwnd();
		manager->setLayout(layout);
		manager->setEnabled(true);
		manager->sync();
		if (floating) {
			QVERIFY(manager->setFloating(subject, true, false));
			manager->sync();
		}

		qs::hyprland::ipc::dispatchFullscreen(tracker, subject, 1);
		QCOMPARE(native.maximizeRequests, QList<bool> {true});
		native.maximized = true;
		native.frame = fakeDesktop.monitors.front().work;
		emit subject->maximizedChanged();
		manager->sync();
		QCOMPARE(manager->classifyInteractive(subject), TilingManager::InteractiveTarget::Protected);
		qs::hyprland::ipc::dispatchFullscreen(tracker, subject, 1);
		QCOMPARE(native.maximizeRequests, (QList<bool> {true, false}));
	}

	void protectedForeground_data() {
		QTest::addColumn<QString>("kind");
		for (auto name: {"fullscreen", "borderless", "excluded", "unmanaged", "suspended", "untracked"})
			QTest::newRow(name) << QString::fromLatin1(name);
	}

	void protectedForeground() {
		QFETCH(QString, kind);
		auto* peer = add(1, "editor");
		auto* subject = add(2, "game");
		auto& native = fakeWindow(subject->hwnd());
		if (kind == "excluded") manager->setExcluded({"game"});
		if (kind == "borderless") {
			native.frame = fakeDesktop.monitors.front().monitor;
			native.style = 0;
		}
		manager->setEnabled(true);
		manager->sync();
		if (kind == "fullscreen") native.fullscreen = true;
		if (kind == "suspended") native.maximized = true;
		if (kind == "unmanaged" || kind == "untracked") manager->unmanage(subject);
		fakeDesktop.active = subject->hwnd();
		if (kind == "untracked") {
			fakeDesktop.active = peer->hwnd();
			fakeDesktop.foreground = subject->hwnd();
			tracker->fixtures.removeOne(subject);
			subject->setParent(this);
		}

		const auto moves = native.moves;
		const auto peerMoves = fakeWindow(peer->hwnd()).moves;
		QVERIFY(route::moveFocus(tracker, "r"));
		QVERIFY(route::moveFocus(tracker, "l"));
		QVERIFY(moveRight());
		QCOMPARE(native.moves, moves);
		QCOMPARE(fakeWindow(peer->hwnd()).moves, peerMoves);
		QVERIFY(activations.isEmpty());
		QVERIFY(shortcuts.isEmpty());
	}

	void floatingFallbackSkipsExcludedNeighbor() {
		auto* tiled = add(1, "editor");
		auto* excluded = add(2, "game");
		auto* floating = add(3, "notes");
		manager->setExcluded({"game"});
		manager->setEnabled(true);
		manager->sync();
		QVERIFY(manager->setFloating(floating, true, false));
		manager->sync();
		fakeWindow(tiled->hwnd()).frame = QRect(0, 0, 400, 400);
		fakeWindow(excluded->hwnd()).frame = QRect(500, 0, 400, 400);
		fakeWindow(floating->hwnd()).frame = QRect(1000, 0, 400, 400);
		fakeDesktop.active = tiled->hwnd();
		QVERIFY(moveRight());
		QVERIFY(route::moveFocus(tracker, "r"));
		QCOMPARE(activations, QList<HWND> {floating->hwnd()});
		fakeDesktop.active = floating->hwnd();
		QVERIFY(route::moveFocus(tracker, "l"));
		QCOMPARE(activations.last(), tiled->hwnd());
		QVERIFY(moveRight());
		QVERIFY(fakeWindow(floating->hwnd()).frame.left() > 1000);
		QVERIFY(shortcuts.isEmpty());
	}

	void nativeFallbackOnlyWithoutTiler() {
		auto* left = add(1, "editor");
		auto* right = add(2, "notes");
		fakeWindow(right->hwnd()).frame.moveLeft(900);
		fakeDesktop.active = left->hwnd();
		QVERIFY(moveRight());
		QCOMPARE(shortcuts, QList<WORD> {VK_RIGHT});
		QVERIFY(route::moveFocus(tracker, "r"));
		QCOMPARE(activations, QList<HWND> {right->hwnd()});
	}
};

} // namespace qs::windows

QTEST_MAIN(qs::windows::DispatcherTilingTest)
#include "dispatcher_tiling_test.moc"
