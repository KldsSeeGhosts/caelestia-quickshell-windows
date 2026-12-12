#include <qtest.h>

#include "../hyprland/dispatcher_tiling.hpp"
#include "../window_decorations.hpp"

namespace qs::windows {

namespace route = qs::hyprland::ipc::directional;
using qs::hyprland::ipc::dispatchFullscreen;

class DispatcherTilingTest: public QObject {
	Q_OBJECT;

	WindowTracker* tracker = WindowTracker::instance();
	TilingManager* manager = nullptr;
	QList<HWND> activations;
	QList<WORD> shortcuts;
	bool refreshRequested = false;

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
		refreshRequested = false;
		fakeDesktop.refreshRequested = &refreshRequested;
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

		dispatchFullscreen(subject, {}, 1);
		QCOMPARE(native.maximizeRequests, QList<bool> {true});
		native.maximized = true;
		native.frame = fakeDesktop.monitors.front().work;
		emit subject->maximizedChanged();
		manager->sync();
		QCOMPARE(manager->classifyInteractive(subject), TilingManager::InteractiveTarget::Protected);
		QVERIFY(!manager->canFocusCandidate(subject));
		QVERIFY(!manager->resizeTiled(subject, 80, 0));
		const auto moves = native.moves;
		QVERIFY(moveRight());
		QCOMPARE(native.moves, moves);
		QVERIFY(shortcuts.isEmpty());
		dispatchFullscreen(subject, {}, 1);
		QCOMPARE(native.maximizeRequests, (QList<bool> {true, false}));
	}

	void scrollingTogglesColumnOnly() {
		auto* subject = add(1, "editor");
		fakeDesktop.active = fakeDesktop.foreground = subject->hwnd();
		manager->setLayout("scrolling");
		manager->setEnabled(true);
		manager->sync();
		TilingManager::Layout* layout = nullptr;
		auto* scroll = manager->scrollingFor(subject, &layout);
		QVERIFY(scroll);
		const auto width = scroll->columnWidth(0);
		QVERIFY(width < 1.0);
		dispatchFullscreen(subject, {}, 1);
		QCOMPARE(scroll->columnWidth(0), 1.0);
		dispatchFullscreen(subject, {}, 1);
		QCOMPARE(scroll->columnWidth(0), width);
		QVERIFY(fakeWindow(subject->hwnd()).maximizeRequests.isEmpty());
	}

	// Policy presets at the fake boundary: gated unless tiling is enabled
	// with an effective Scrolling layout. Ordinary routes keep their
	// existing tiling, Snap, focus, and maximize behavior in each state.
	void presetGateRequiresEffectiveScrolling() {
		auto* a = add(1, "editor");
		auto* b = add(2, "notes");
		auto& nativeA = fakeWindow(a->hwnd());
		auto& nativeB = fakeWindow(b->hwnd());
		nativeA.frame = QRect(0, 0, 400, 400);
		nativeB.frame = QRect(500, 0, 400, 400);
		const auto resetCounters = [&] {
			activations.clear();
			shortcuts.clear();
			nativeA.maximizeRequests.clear();
			nativeA.maximized = false;
		};

		// Disabled with Scrolling configured: presets drop with no fallback.
		fakeDesktop.active = fakeDesktop.foreground = a->hwnd();
		manager->setLayout("scrolling");
		QVERIFY(!TilingManager::effectiveScrollingActive());
		QVERIFY(route::moveWindowPreset("r", [this](WORD key) { shortcuts.append(key); }));
		QVERIFY(route::moveFocusPreset(tracker, "r"));
		qs::hyprland::ipc::dispatchFullscreenPreset(a, {}, 1);
		QVERIFY(shortcuts.isEmpty());
		QVERIFY(activations.isEmpty());
		QVERIFY(nativeA.maximizeRequests.isEmpty());
		// Ordinary dispatch still snaps, focuses, and maximizes.
		QVERIFY(moveRight());
		QCOMPARE(shortcuts, QList<WORD> {VK_RIGHT});
		QVERIFY(route::moveFocus(tracker, "r"));
		QCOMPARE(activations, QList<HWND> {b->hwnd()});
		dispatchFullscreen(a, {}, 1);
		QCOMPARE(nativeA.maximizeRequests, QList<bool> {true});

		// Enabled Dwindle: presets still drop; ordinary tiling routes act.
		resetCounters();
		fakeDesktop.active = fakeDesktop.foreground = a->hwnd();
		manager->setLayout("dwindle");
		manager->setEnabled(true);
		manager->sync();
		QVERIFY(!TilingManager::effectiveScrollingActive());
		const auto movesBeforeDwindle = nativeA.moves;
		QVERIFY(route::moveWindowPreset("r", [this](WORD key) { shortcuts.append(key); }));
		QVERIFY(route::moveFocusPreset(tracker, "r"));
		qs::hyprland::ipc::dispatchFullscreenPreset(a, {}, 1);
		manager->sync();
		QCOMPARE(nativeA.moves, movesBeforeDwindle);
		QVERIFY(shortcuts.isEmpty());
		QVERIFY(activations.isEmpty());
		QVERIFY(nativeA.maximizeRequests.isEmpty());
		QVERIFY(moveRight());
		manager->sync();
		QVERIFY(nativeA.moves > movesBeforeDwindle);
		QVERIFY(shortcuts.isEmpty());

		// Disabled again: presets drop and ordinary Snap fallback returns.
		resetCounters();
		manager->setEnabled(false);
		QVERIFY(!TilingManager::effectiveScrollingActive());
		QVERIFY(route::moveWindowPreset("r", [this](WORD key) { shortcuts.append(key); }));
		QVERIFY(route::moveFocusPreset(tracker, "r"));
		qs::hyprland::ipc::dispatchFullscreenPreset(a, {}, 1);
		QVERIFY(shortcuts.isEmpty());
		QVERIFY(activations.isEmpty());
		QVERIFY(nativeA.maximizeRequests.isEmpty());
		QVERIFY(moveRight());
		QCOMPARE(shortcuts, QList<WORD> {VK_RIGHT});
	}

	// Valid enabled route in a fresh Scrolling layout: presets execute
	// through the tiling routes with no Snap or maximize fallback.
	void presetGateExecutesInScrolling() {
		auto* a = add(1, "editor");
		auto* b = add(2, "notes");
		auto& nativeA = fakeWindow(a->hwnd());
		auto& nativeB = fakeWindow(b->hwnd());
		nativeA.frame = QRect(0, 0, 400, 400);
		nativeB.frame = QRect(500, 0, 400, 400);

		fakeDesktop.active = fakeDesktop.foreground = a->hwnd();
		manager->setLayout("scrolling");
		manager->setEnabled(true);
		manager->sync();
		QVERIFY(TilingManager::effectiveScrollingActive());

		QVERIFY(route::moveFocusPreset(tracker, "r"));
		QCOMPARE(activations, QList<HWND> {b->hwnd()});

		fakeDesktop.active = fakeDesktop.foreground = b->hwnd();
		const auto movesBefore = nativeA.moves + nativeB.moves;
		QVERIFY(route::moveWindowPreset("l", [this](WORD key) { shortcuts.append(key); }));
		manager->sync();
		QVERIFY(nativeA.moves + nativeB.moves > movesBefore);
		QVERIFY(shortcuts.isEmpty());
		QVERIFY(nativeB.maximizeRequests.isEmpty());

		TilingManager::Layout* layout = nullptr;
		auto* scroll = manager->scrollingFor(b, &layout);
		QVERIFY(scroll);
		const auto focusedColumn = scroll->columnOf(TilingManager::idOf(b));
		QVERIFY(focusedColumn >= 0);
		QVERIFY(scroll->columnWidth(focusedColumn) < 1.0);
		qs::hyprland::ipc::dispatchFullscreenPreset(b, {}, 1);
		QCOMPARE(scroll->columnWidth(focusedColumn), 1.0);
		QVERIFY(nativeB.maximizeRequests.isEmpty());
	}

	void explicitSelectorDoesNotFollowForeground() {
		auto* cached = add(1, "editor");
		auto* current = add(2, "notes");
		auto& editor = fakeWindow(cached->hwnd());
		auto& notes = fakeWindow(current->hwnd());
		editor.maximized = notes.maximized = true;
		manager->setEnabled(true);
		manager->sync();
		fakeDesktop.active = cached->hwnd();
		fakeDesktop.foreground = current->hwnd();

		dispatchFullscreen(nullptr, u"address:dead", 1);
		dispatchFullscreen(cached, u"address:1", 1);
		QCOMPARE(editor.maximizeRequests, QList<bool> {false});
		QVERIFY(notes.maximizeRequests.isEmpty());
		QVERIFY(!refreshRequested);
		dispatchFullscreen(tracker->activeWindow(), u" activewindow ", 1);
		QVERIFY(refreshRequested);
		QCOMPARE(notes.maximizeRequests, QList<bool> {false});
		QCOMPARE(editor.maximizeRequests.size(), 1);

		// An untracked foreground must not fall back to the cached maximized editor.
		manager->unmanage(current);
		tracker->fixtures.removeOne(current);
		current->setParent(this);
		dispatchFullscreen(tracker->activeWindow(), {}, 1);
		QCOMPARE(editor.maximizeRequests.size(), 1);
		QCOMPARE(notes.maximizeRequests.size(), 1);
	}

	void refusesUnsafeRestore_data() {
		QTest::addColumn<QString>("kind");
		for (auto name: {"owner-changed", "invisible", "cloaked", "invalid-desktop", "native-restored",
		                 "native-maximized", "fullscreen-suspended", "fullscreen-recovery"})
			QTest::newRow(name) << QString::fromLatin1(name);
	}

	void refusesUnsafeRestore() {
		QFETCH(QString, kind);
		auto* subject = add(1, "editor");
		auto& native = fakeWindow(subject->hwnd());
		fakeDesktop.active = fakeDesktop.foreground = subject->hwnd();
		manager->setEnabled(true);
		manager->sync();
		auto& managed = manager->managed.at(subject);
		native.maximized = kind != "native-maximized";
		if (kind == "owner-changed") native.currentOwner = false;
		if (kind == "invisible") native.visible = false;
		if (kind == "cloaked") native.cloak = FakeWindow::Cloak::App;
		if (kind == "invalid-desktop") native.desktop = -1;
		if (kind == "native-restored") native.nativeZoomed = false;
		if (kind == "native-maximized") native.nativeZoomed = true;
		if (kind == "fullscreen-suspended") managed.fullscreenSuspended = true;
		if (kind == "fullscreen-recovery") managed.fullscreenRecoveryUntil = fakeDesktop.now + 100;
		dispatchFullscreen(subject, {}, 1);
		QVERIFY(native.maximizeRequests.isEmpty());
	}

	void disabledTilerAndRealFullscreen() {
		auto* subject = add(1, "editor");
		auto& native = fakeWindow(subject->hwnd());
		fakeDesktop.active = subject->hwnd();
		dispatchFullscreen(subject, {}, 1);
		native.maximized = true;
		dispatchFullscreen(subject, {}, 1);
		QCOMPARE(native.maximizeRequests, (QList<bool> {true, false}));
		manager->setEnabled(true);
		manager->sync();
		dispatchFullscreen(subject, {}, 0);
		QVERIFY(native.fullscreen);
		dispatchFullscreen(subject, {}, 0);
		QVERIFY(!native.fullscreen);
		QCOMPARE(native.maximizeRequests.size(), 2);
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
