#include <cstddef>

#include <qguiapplication.h>
#include <qloggingcategory.h>
#include <qpa/qplatformscreen.h>
#include <qpa/qwindowsysteminterface.h>
#include <qsignalspy.h>
#include <qscopeguard.h>
#include <qtest.h>
#include <qtemporarydir.h>

#include "../fullscreen_geometry.hpp"
#include "../hyprland/dispatcher_tiling.hpp"
#include "../hyprland/pin_support.hpp"
#include "../tiling.hpp"
#include "../tiling_scope.hpp"
#include "../window_decorations.hpp"
#include "tiling_fake_desktop.hpp"

namespace qs::windows {

namespace {
QStringList completionLogs;
void captureCompletion(QtMsgType, const QMessageLogContext&, const QString& message) {
	if (message.startsWith(QStringLiteral("Completed placement"))) completionLogs.append(message);
}

class FakeScreen: public QPlatformScreen {
public:
	explicit FakeScreen(QRect geometry): rect(geometry) {}
	QRect geometry() const override { return this->rect; }
	int depth() const override { return 32; }
	QImage::Format format() const override { return QImage::Format_RGB32; }
	QString name() const override { return screenName; }
	QString screenName = QStringLiteral("fixture-secondary");
	qreal devicePixelRatio() const override { return 1.0; }
	QDpi logicalDpi() const override { return {96, 96}; }

private:
	QRect rect;
};
} // namespace

class TilingManagerTest: public QObject {
	Q_OBJECT;

	TilingManager* manager = nullptr;
	DecorationManager* decorations = nullptr;
	QList<TrackedWindow*> windows;

	TrackedWindow* add(quintptr id, QString app = QStringLiteral("editor")) {
		auto* window = new TrackedWindow(id);
		fakeDesktop.windows.insert(window->hwnd(), FakeWindow {});
		fakeWindow(window->hwnd()).appId = app;
		windows.append(window);
		WindowTracker::instance()->fixtures.append(window);
		return window;
	}

	void enable() {
		manager->setEnabled(true);
		manager->sync();
	}
	void drain() { QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall); }
	// The scheduled look at a window that is waiting to settle.
	void recheck(TrackedWindow* window) {
		manager->markWindow(window);
		manager->sync();
	}
	void finishSnap() {
		fakeDesktop.now += 200;
		manager->stepSnaps();
	}
	// Run verification, easing, settle re-checks and deadlines for a few
	// seconds of fake time, as the manager's timers would.
	void drive(const QList<TrackedWindow*>& list, int steps = 12) {
		for (int i = 0; i < steps; i++) {
			fakeDesktop.now += 300;
			for (auto* window: list) {
				if (manager->managed.contains(window)) manager->onRectChanged(window);
			}
			manager->verify();
			manager->stepSnaps();
			manager->onDeadline();
			manager->sync();
		}
	}
	void close(TrackedWindow* window) {
		fakeWindow(window->hwnd()).exists = false;
		manager->unmanage(window);
		WindowTracker::instance()->fixtures.removeAll(window);
		manager->sync();
	}
	// A second 1920x1080 monitor to the left of the primary one.
	FakeScreen* addLeftMonitor() {
		auto* platform = new FakeScreen(QRect(-1920, 0, 1920, 1080));
		QWindowSystemInterface::handleScreenAdded(platform);
		QWindowSystemInterface::flushWindowSystemEvents();
		fakeDesktop.monitors = {
		    {{0, 0, 1920, 1080}, {0, 0, 1920, 1080}, true},
		    {{-1920, 0, 1920, 1080}, {-1920, 0, 1920, 1080}, true}};
		fakeDesktop.screens = {QGuiApplication::primaryScreen(), platform->screen()};
		return platform;
	}
	void removeMonitor(FakeScreen* platform) {
		manager->setEnabled(false);
		QWindowSystemInterface::handleScreenRemoved(platform);
		QWindowSystemInterface::flushWindowSystemEvents();
	}

private slots:
	void directionalMoveStopsAtAdjacentMonitor_data() {
		QTest::addColumn<bool>("excluded");
		QTest::newRow("empty") << false;
		QTest::newRow("excluded") << true;
	}

	void directionalMoveStopsAtAdjacentMonitor() {
		QFETCH(bool, excluded);
		auto* middle = addLeftMonitor();
		const auto cleanupMiddle = qScopeGuard([&] { removeMonitor(middle); });
		auto* outer = new FakeScreen(QRect(-3840, 0, 1920, 1080));
		outer->screenName = QStringLiteral("fixture-far");
		QWindowSystemInterface::handleScreenAdded(outer);
		QWindowSystemInterface::flushWindowSystemEvents();
		const auto cleanupFar = qScopeGuard([&] { removeMonitor(outer); });
		fakeDesktop.monitors.append({outer->geometry(), outer->geometry(), true});
		fakeDesktop.screens.append(outer->screen());

		if (excluded) manager->setExcluded({QStringLiteral("screen:fixture-secondary")});
		auto* source = add(1);
		auto* distant = add(2);
		fakeWindow(distant->hwnd()).monitor = 2;
		enable();
		QVERIFY(manager->isTiled(source));
		QVERIFY(manager->isTiled(distant));
		QCOMPARE(manager->managed.at(distant).layout->screen.data(), outer->screen());
		fakeDesktop.active = source->hwnd();
		QVERIFY(manager->moveDirection(TilingManager::Edge::Left));
		QCOMPARE(manager->managed.at(source).layout->screen.data(),
		         excluded ? QGuiApplication::primaryScreen() : middle->screen());
		QCOMPARE(manager->managed.at(distant).layout->screen.data(), outer->screen());
		QCOMPARE(fakeDesktop.active, source->hwnd());
	}

	void snapshotCanonicalizesPendingScrollingWithoutPlacement() {
		manager->setLayout(QStringLiteral("scrolling"));
		auto* a = add(1);
		auto* b = add(2);
		enable();
		auto* layout = manager->managed.at(a).layout;
		layout->tree->swap(TilingManager::idOf(a), TilingManager::idOf(b));
		layout->tree->splitRatio(TilingManager::idOf(a), 1.4, true);
		manager->markLayout(layout);
		auto moves = fakeWindow(a->hwnd()).moves + fakeWindow(b->hwnd()).moves;
		manager->persistLayout(); // Deliberately before the pending sync.
		QCOMPARE(fakeWindow(a->hwnd()).moves + fakeWindow(b->hwnd()).moves, moves);
		QVERIFY(!manager->snapshot.layouts.isEmpty());
		const auto state = manager->snapshot.layouts.first().tree;
		auto restored = tiling::LayoutEngine::restoreState(
		    tiling::Kind::Scrolling, state,
		    {{1, TilingManager::idOf(a)}, {2, TilingManager::idOf(b)}}
		);
		manager->computeTree(*restored, layout->screen);
		QCOMPARE(restored->saveState({
		    {TilingManager::idOf(a), 1}, {TilingManager::idOf(b), 2},
		}), state);
	}

	void restorationMovesToSavedDesktop_data() {
		QTest::addColumn<bool>("refused");
		QTest::newRow("restored") << false;
		QTest::newRow("provider-refuses") << true;
	}

	void restorationMovesToSavedDesktop() {
		QFETCH(bool, refused);
		auto& desktops = WindowTracker::instance()->fakeDesktops;
		VirtualDesktops::Desktop second;
		second.id.Data1 = 1;
		desktops.fixtures.append(second);
		auto* a = add(1);
		fakeWindow(a->hwnd()).desktop = 1;
		enable();
		QCOMPARE(manager->managed.at(a).layout->desktop.Data1, DWORD(1));
		manager->setEnabled(false);
		fakeWindow(a->hwnd()).desktop = 0;
		desktops.refuseMoves = refused;
		enable();
		QCOMPARE(a->desktop(), refused ? 0 : 1);
		QVERIFY(manager->managed.at(a).layout != nullptr);
		QCOMPARE(manager->managed.at(a).layout->desktop.Data1, DWORD(refused ? 0 : 1));
	}

	void explicitlyAppliedLayoutOptionsWinOverTheSnapshot() {
		manager->snapshotLoaded = true;
		manager->snapshot.options = {{"layout", "master"}, {"masterOrientation", "top"}};
		// These are explicit config writes even though both equal defaults.
		manager->setLayout(QStringLiteral("dwindle"));
		manager->setMasterOrientation(QStringLiteral("left"));
		auto* a = add(1);
		enable();
		QCOMPARE(manager->layout(), QStringLiteral("dwindle"));
		QCOMPARE(manager->masterOrientation(), QStringLiteral("left"));
		QCOMPARE(manager->managed.at(a).layout->tree->kind(), tiling::Kind::Dwindle);
	}

	void restorationEvaluatesScopeOnTheSavedMonitor() {
		auto* left = addLeftMonitor();
		auto* a = add(1);
		auto* b = add(2);
		fakeWindow(a->hwnd()).monitor = 1;
		fakeWindow(b->hwnd()).monitor = 1;
		manager->setIncluded({QStringLiteral("screen:fixture-secondary")});
		enable();
		QVERIFY(manager->managed.at(a).layout != nullptr);
		manager->setEnabled(false);
		fakeWindow(a->hwnd()).monitor = 0;
		fakeWindow(b->hwnd()).monitor = 0;
		enable();
		QVERIFY(manager->managed.at(a).layout != nullptr);
		QCOMPARE(manager->managed.at(a).layout->screen.data(), left->screen());
		QCOMPARE(manager->managed.at(a).layout, manager->managed.at(b).layout);
		removeMonitor(left);
	}

	void processRestartRestoresDiskSnapshotBeforeNewWindows_data() {
		QTest::addColumn<QString>("layoutName");
		QTest::newRow("dwindle") << QStringLiteral("dwindle");
		QTest::newRow("master") << QStringLiteral("master");
		QTest::newRow("scrolling") << QStringLiteral("scrolling");
	}

	void processRestartRestoresDiskSnapshotBeforeNewWindows() {
		QFETCH(QString, layoutName);
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		auto path = directory.filePath("state/tiling-layout.json");
		manager->snapshotPath = path;
		manager->setLayout(layoutName);
		manager->setMasterOrientation(QStringLiteral("top"));
		manager->setMasterFactor(0.62);
		auto* left = addLeftMonitor();
		auto* a = add(1);
		auto* b = add(2);
		auto* c = add(3);
		fakeWindow(a->hwnd()).monitor = 1;
		fakeWindow(b->hwnd()).monitor = 1;
		enable();
		auto* layout = manager->managed.at(a).layout;
		QVERIFY(layout != nullptr);
		layout->tree->swap(TilingManager::idOf(a), TilingManager::idOf(b));
		layout->tree->splitRatio(TilingManager::idOf(a), 1.4, true);
		manager->markLayout(layout);
		manager->setFloating(c, true, false);
		manager->sync();
		auto before = layout->tree->saveState({
		    {TilingManager::idOf(a), 1}, {TilingManager::idOf(b), 2},
		});
		// The periodic callback saves without relying on clean shutdown.
		QVERIFY(QMetaObject::invokeMethod(&manager->snapshotTimer, "timeout", Qt::DirectConnection));
		QVERIFY(!tiling::readSnapshot(path).layouts.isEmpty());
		manager->setEnabled(false);
		delete manager;
		manager = nullptr;
		qDeleteAll(windows);
		windows.clear();
		WindowTracker::instance()->fixtures.clear();
		// A new manager and new TrackedWindows have no in-memory state. Also
		// put the old HWNDs back on the primary monitor before adoption.
		auto* newB = add(2);
		auto* newC = add(3);
		auto* newA = add(1);
		fakeWindow(newA->hwnd()).monitor = 0;
		fakeWindow(newB->hwnd()).monitor = 0;
		// Production delays its first scan until the first shell frame.
		// Enabling must explicitly enumerate before planning adoption.
		WindowTracker::instance()->pendingDiscovery = WindowTracker::instance()->fixtures;
		WindowTracker::instance()->fixtures.clear();
		manager = new TilingManager(QStringLiteral("Local\\QuickshellTiling-fixture"));
		manager->snapshotPath = path;
		enable();
		QCOMPARE(manager->layout(), layoutName);
		QCOMPARE(manager->masterOrientation(), QStringLiteral("top"));
		QCOMPARE(manager->masterFactor(), 0.62);
		auto* restored = manager->managed.at(newA).layout;
		QVERIFY(restored != nullptr);
		QCOMPARE(restored->screen.data(), left->screen());
		QCOMPARE(manager->managed.at(newB).layout, restored);
		QCOMPARE(restored->tree->saveState({
		    {TilingManager::idOf(newA), 1}, {TilingManager::idOf(newB), 2},
		}), before);
		QVERIFY(manager->managed.at(newC).layout == nullptr);
		auto* fresh = add(4);
		manager->manage(fresh);
		QVERIFY(manager->managed.at(fresh).layout != nullptr);
		// A new arrival cannot displace a saved window onto its own monitor.
		QCOMPARE(manager->managed.at(newA).layout, restored);
		removeMonitor(left);
	}

	void acceptedPlacementNeedsAnObservation() {
		auto* window = add(1);
		fakeWindow(window->hwnd()).ignoreMoves = true;
		QSignalSpy reported(manager->telemetry(), &tiling::TilingTelemetry::placementReported);
		enable();
		drain();
		QCOMPARE(reported.count(), 1);
		const auto accepted = qvariant_cast<tiling::PlacementOutcome>(reported.first().first());
		QCOMPARE(accepted.disposition, tiling::PlacementDisposition::Accepted);
		QCOMPARE(accepted.identity.window, quintptr(1));
		QVERIFY(accepted.identity.lifetime != 0);
		QVERIFY(accepted.identity.layoutGeneration != 0);
		QVERIFY(accepted.frame != accepted.target);

		manager->onRectChanged(window);
		manager->verify();
		drain();
		QCOMPARE(reported.count(), 1);
		fakeWindow(window->hwnd()).frame = accepted.target;
		manager->onRectChanged(window);
		manager->verify();
		drain();
		QCOMPARE(reported.count(), 2);
		const auto observed = qvariant_cast<tiling::PlacementOutcome>(reported.last().first());
		QCOMPARE(observed.disposition, tiling::PlacementDisposition::Landed);
		QCOMPARE(observed.identity, accepted.identity);
		QCOMPARE(observed.frame, accepted.target);
		manager->onRectChanged(window);
		manager->verify();
		drain();
		QCOMPARE(reported.count(), 2);
	}

	void newLayoutSupersedesQueuedObservation_data() {
		QTest::addColumn<int>("callback");
		QTest::newRow("verification") << 0;
		QTest::newRow("deadline") << 1;
		QTest::newRow("animation") << 2;
	}

	void newLayoutSupersedesQueuedObservation() {
		QFETCH(int, callback);
		auto* window = add(1);
		QSignalSpy reported(manager->telemetry(), &tiling::TilingTelemetry::placementReported);
		enable();
		manager->onRectChanged(window);
		manager->setSingleWindowGapsOut(50);
		switch (callback) {
		case 0: manager->verify(); break;
		case 1:
			fakeDesktop.now += 2000;
			manager->onDeadline();
			break;
		case 2: manager->stepSnaps(); break;
		}
		drain();
		QCOMPARE(reported.count(), 3);
		const auto first = qvariant_cast<tiling::PlacementOutcome>(reported.at(0).first());
		const auto superseded = qvariant_cast<tiling::PlacementOutcome>(reported.at(1).first());
		const auto replacement = qvariant_cast<tiling::PlacementOutcome>(reported.at(2).first());
		QCOMPARE(first.disposition, tiling::PlacementDisposition::Accepted);
		QCOMPARE(superseded.disposition, tiling::PlacementDisposition::Superseded);
		QCOMPARE(superseded.identity, first.identity);
		QCOMPARE(replacement.disposition, tiling::PlacementDisposition::Accepted);
		QCOMPARE(replacement.identity.lifetime, first.identity.lifetime);
		QVERIFY(replacement.identity.layoutGeneration > first.identity.layoutGeneration);
		QCOMPARE(replacement.target, QRect(50, 50, 1820, 980));
		QCOMPARE(fakeWindow(window->hwnd()).frame, replacement.target);
		manager->onRectChanged(window);
		manager->verify();
		drain();
		QCOMPARE(reported.count(), 4);
		const auto observed = qvariant_cast<tiling::PlacementOutcome>(reported.last().first());
		QCOMPARE(observed.disposition, tiling::PlacementDisposition::Landed);
		QCOMPARE(observed.identity, replacement.identity);
		QCOMPARE(observed.frame, replacement.target);
		QCOMPARE(manager->telemetry()->failedCount(), 0);
	}

	void selfResizeStartsNewPlacementEpisode_data() {
		QTest::addColumn<bool>("newTile");
		QTest::newRow("correction-lands") << false;
		QTest::newRow("settle-superseded") << true;
	}

	void selfResizeStartsNewPlacementEpisode() {
		QFETCH(bool, newTile);
		auto* window = add(1);
		QSignalSpy reported(manager->telemetry(), &tiling::TilingTelemetry::placementReported);
		enable();
		manager->onRectChanged(window);
		manager->verify();
		drain();
		QCOMPARE(reported.count(), 2);
		auto previous = qvariant_cast<tiling::PlacementOutcome>(reported.last().first());
		QCOMPARE(previous.disposition, tiling::PlacementDisposition::Landed);

		for (int episode = 0; episode < 2; episode++) {
			reported.clear();
			fakeWindow(window->hwnd()).frame = QRect(40, 60, 600 + episode, 400);
			manager->onRectChanged(window);
			manager->verify();
			if (newTile) {
				manager->setSingleWindowGapsOut(50 + 10 * episode);
				manager->sync();
			} else {
				fakeDesktop.now += 250;
				recheck(window);
				finishSnap();
			}
			manager->onRectChanged(window);
			manager->verify();
			drain();
			QCOMPARE(reported.count(), newTile ? 3 : 2);
			const auto first = qvariant_cast<tiling::PlacementOutcome>(reported.first().first());
			QCOMPARE(first.disposition, newTile ? tiling::PlacementDisposition::Superseded
			                                  : tiling::PlacementDisposition::Accepted);
			QCOMPARE(first.identity.lifetime, previous.identity.lifetime);
			QVERIFY(first.identity.layoutGeneration > previous.identity.layoutGeneration);
			QCOMPARE(first.target, previous.target);
			const auto accepted = qvariant_cast<tiling::PlacementOutcome>(reported.at(newTile ? 1 : 0).first());
			QCOMPARE(accepted.disposition, tiling::PlacementDisposition::Accepted);
			if (newTile) QVERIFY(accepted.identity.layoutGeneration > first.identity.layoutGeneration);
			const auto landed = qvariant_cast<tiling::PlacementOutcome>(reported.last().first());
			QCOMPARE(landed.disposition, tiling::PlacementDisposition::Landed);
			QCOMPARE(landed.identity, accepted.identity);
			QCOMPARE(landed.frame, landed.target);
			previous = landed;
		}
	}

	void newTileReportsSupersededSnap() {
		auto* window = add(1);
		QSignalSpy reported(manager->telemetry(), &tiling::TilingTelemetry::placementReported);
		enable();
		manager->onRectChanged(window);
		manager->verify();
		drain();
		QCOMPARE(reported.count(), 2);
		const auto initial = qvariant_cast<tiling::PlacementOutcome>(reported.last().first());
		QCOMPARE(initial.disposition, tiling::PlacementDisposition::Landed);
		reported.clear();

		const auto resized = QRect(40, 60, 600, 400);
		fakeWindow(window->hwnd()).frame = resized;
		manager->onRectChanged(window);
		manager->verify();
		fakeDesktop.now += 250;
		recheck(window);
		fakeDesktop.now += 30;
		manager->stepSnaps();
		QVERIFY(fakeWindow(window->hwnd()).frame != resized);
		QVERIFY(fakeWindow(window->hwnd()).frame != initial.target);
		drain();
		QCOMPARE(reported.count(), 0);

		manager->setSingleWindowGapsOut(50);
		manager->sync();
		manager->onRectChanged(window);
		manager->verify();
		drain();
		QCOMPARE(reported.count(), 3);
		const auto superseded = qvariant_cast<tiling::PlacementOutcome>(reported.at(0).first());
		const auto accepted = qvariant_cast<tiling::PlacementOutcome>(reported.at(1).first());
		const auto landed = qvariant_cast<tiling::PlacementOutcome>(reported.at(2).first());
		QCOMPARE(superseded.disposition, tiling::PlacementDisposition::Superseded);
		QCOMPARE(superseded.identity.lifetime, initial.identity.lifetime);
		QVERIFY(superseded.identity.layoutGeneration > initial.identity.layoutGeneration);
		QCOMPARE(superseded.target, initial.target);
		QCOMPARE(accepted.disposition, tiling::PlacementDisposition::Accepted);
		QVERIFY(accepted.identity.layoutGeneration > superseded.identity.layoutGeneration);
		QCOMPARE(accepted.target, QRect(50, 50, 1820, 980));
		QCOMPARE(landed.disposition, tiling::PlacementDisposition::Landed);
		QCOMPARE(landed.identity, accepted.identity);
		QCOMPARE(landed.frame, accepted.target);
	}

	void slowSelfResizeCannotRenewItsCorrectionBudget() {
		auto* window = add(1);
		auto& native = fakeWindow(window->hwnd());
		enable();
		manager->onRectChanged(window);
		manager->verify();
		native.ignoreMoves = true;
		const auto moves = native.moves;
		for (int i = 0; i < 20; i++) {
			fakeDesktop.now += 1700;
			native.frame = QRect(40, 60, 2400 + i, 1400);
			manager->onRectChanged(window);
			manager->verify();
			finishSnap();
		}
		QCOMPARE(manager->telemetry()->failedCount(), 1);
		// It grew itself away from its slot's corner: off target, it floats.
		QCOMPARE(manager->managed.at(window).disposition, tiling::PlacementDisposition::OffTarget);
		QVERIFY(!manager->isTiled(window));
		// Two easings, two corrections, one floating restore.
		QVERIFY(native.moves - moves <= 5);
	}

	void reusedHandleCannotCompleteTheOldLifetime() {
		auto* old = add(1);
		QSignalSpy reported(manager->telemetry(), &tiling::TilingTelemetry::placementReported);
		enable();
		manager->onRectChanged(old);
		fakeWindow(old->hwnd()).exists = false; // Destruction, not a live eligibility change.
		manager->unmanage(old);
		WindowTracker::instance()->fixtures.removeAll(old);
		auto* replacement = add(1);
		manager->manage(replacement);
		manager->verify();
		manager->onRectChanged(replacement);
		manager->verify();
		drain();
		QCOMPARE(reported.count(), 4);
		const auto initial = qvariant_cast<tiling::PlacementOutcome>(reported.at(0).first());
		const auto vanished = qvariant_cast<tiling::PlacementOutcome>(reported.at(1).first());
		const auto accepted = qvariant_cast<tiling::PlacementOutcome>(reported.at(2).first());
		const auto observed = qvariant_cast<tiling::PlacementOutcome>(reported.at(3).first());
		QCOMPARE(vanished.disposition, tiling::PlacementDisposition::Vanished);
		QCOMPARE(vanished.identity, initial.identity);
		QCOMPARE(accepted.disposition, tiling::PlacementDisposition::Accepted);
		QVERIFY(accepted.identity.lifetime != initial.identity.lifetime);
		QCOMPARE(observed.disposition, tiling::PlacementDisposition::Landed);
		QCOMPARE(observed.identity, accepted.identity);
	}

	void refusedPlacementIsReportedImmediately_data() {
		QTest::addColumn<quint32>("error");
		QTest::addColumn<QString>("reason");
		QTest::newRow("access-denied") << quint32(ERROR_ACCESS_DENIED) << QStringLiteral("placement-denied");
		QTest::newRow("api-failure") << quint32(ERROR_NOT_ENOUGH_MEMORY) << QStringLiteral("placement-failed");
	}

	void refusedPlacementReflowsNeighbours_data() {
		QTest::addColumn<quint32>("error");
		QTest::addColumn<bool>("easing");
		QTest::newRow("denied-direct") << quint32(ERROR_ACCESS_DENIED) << false;
		QTest::newRow("failed-direct") << quint32(ERROR_NOT_ENOUGH_MEMORY) << false;
		QTest::newRow("denied-easing") << quint32(ERROR_ACCESS_DENIED) << true;
		QTest::newRow("failed-easing") << quint32(ERROR_NOT_ENOUGH_MEMORY) << true;
	}

	void refusedPlacementReflowsNeighbours() {
		QFETCH(quint32, error);
		QFETCH(bool, easing);
		auto* neighbour = add(1);
		auto* refused = add(2);
		if (!easing) fakeWindow(refused->hwnd()).moveError = error;
		enable();
		if (easing) {
			manager->onRectChanged(refused);
			manager->verify();
			fakeWindow(refused->hwnd()).frame = QRect(40, 60, 600, 400);
			manager->onRectChanged(refused);
			manager->verify();
			fakeDesktop.now += 250;
			recheck(refused);
			fakeWindow(refused->hwnd()).moveError = error;
			fakeDesktop.now += 30;
			manager->stepSnaps();
		}
		manager->sync();
		QVERIFY(!manager->isTiled(refused));
		QVERIFY(manager->isTiled(neighbour));
		QCOMPARE(fakeWindow(neighbour->hwnd()).frame, QRect(20, 20, 1880, 1040));
		QCOMPARE(manager->telemetry()->managedCount(), 1);
		QCOMPARE(manager->telemetry()->failedCount(), 1);
	}

	void refusedPlacementIsReportedImmediately() {
		QFETCH(quint32, error);
		QFETCH(QString, reason);
		auto* window = add(1);
		auto& native = fakeWindow(window->hwnd());
		const auto original = native.frame;
		native.moveError = error;
		QSignalSpy failed(manager->telemetry(), &tiling::TilingTelemetry::windowTilingFailed);
		QSignalSpy reported(manager->telemetry(), &tiling::TilingTelemetry::placementReported);
		enable();
		QCOMPARE(manager->telemetry()->failedCount(), 1);
		QCOMPARE(native.frame, original);
		for (int i = 0; i < 8; i++) {
			manager->onRectChanged(window);
			manager->verify();
			fakeDesktop.now += 2000;
			manager->onDeadline();
		}
		QCOMPARE(native.moves, 2); // The refused placement and one floating restore.
		drain();
		QCOMPARE(failed.count(), 1);
		QCOMPARE(failed.first().at(1).toString(), reason);
		QCOMPARE(reported.count(), 1);
		const auto outcome = qvariant_cast<tiling::PlacementOutcome>(reported.first().first());
		QCOMPARE(outcome.disposition, error == ERROR_ACCESS_DENIED
		                                  ? tiling::PlacementDisposition::Denied
		                                  : tiling::PlacementDisposition::Failed);
		QCOMPARE(outcome.nativeError, error);
	}

	void hungPlacementHasAFiniteDeadline() {
		auto* window = add(1);
		auto& native = fakeWindow(window->hwnd());
		native.ignoreMoves = true;
		native.hung = true;
		QSignalSpy failed(manager->telemetry(), &tiling::TilingTelemetry::windowTilingFailed);
		enable();
		fakeDesktop.now += 2000;
		manager->onDeadline();
		QCOMPARE(manager->telemetry()->failedCount(), 1);
		manager->sync();
		// The deadline is telemetry: no floating restore, the window keeps its slot.
		QCOMPARE(native.moves, 1);
		QVERIFY(manager->isTiled(window));
		for (int i = 0; i < 8; i++) {
			fakeDesktop.now += 2000;
			manager->onDeadline();
		}
		QCOMPARE(native.moves, 1);
		QVERIFY(manager->isTiled(window));
		drain();
		QCOMPARE(failed.count(), 1);
		QCOMPARE(failed.first().at(1).toString(), QStringLiteral("unresponsive"));
		QCOMPARE(manager->managed.at(window).disposition, tiling::PlacementDisposition::Deadline);
	}

	void closingPlacementReportsFailureWithoutCorrection() {
		auto* window = add(1);
		auto& native = fakeWindow(window->hwnd());
		native.ignoreMoves = true;
		QSignalSpy failed(manager->telemetry(), &tiling::TilingTelemetry::windowTilingFailed);
		enable();
		native.exists = false;
		manager->onRectChanged(window);
		manager->verify();
		QCOMPARE(manager->telemetry()->failedCount(), 1);
		fakeDesktop.now += 4000;
		manager->onDeadline();
		QCOMPARE(native.moves, 1);
		drain();
		QCOMPARE(failed.count(), 1);
		QCOMPARE(failed.first().at(1).toString(), QStringLiteral("target-vanished"));
		QCOMPARE(manager->managed.at(window).disposition, tiling::PlacementDisposition::Vanished);
	}

	void backgroundConsoleDoesNotReflowLayout() {
		auto* existing = add(1);
		fakeWindow(existing->hwnd()).className = QStringLiteral("ConsoleWindowClass");
		enable();
		QVERIFY(manager->isTiled(existing)); // Enabling adopts existing windows.
		auto& neighbour = fakeWindow(existing->hwnd());
		auto original = neighbour.frame;
		auto moves = neighbour.moves;

		auto* console = add(2, QStringLiteral("conhost.exe"));
		auto& native = fakeWindow(console->hwnd());
		native.className = QStringLiteral("ConsoleWindowClass");
		emit WindowTracker::instance()->windowAdded(console);
		manager->sync();
		QVERIFY(!manager->isTiled(console));
		QCOMPARE(native.moves, 0);
		close(console);
		QCOMPARE(neighbour.frame, original);
		QCOMPARE(neighbour.moves, moves);
		QCOMPARE(manager->telemetry()->failedCount(), 0);
	}

	void consoleCanTileAfterFocusOrExplicitRequest_data() {
		QTest::addColumn<bool>("explicitTile");
		QTest::newRow("foreground") << false;
		QTest::newRow("explicit-tile") << true;
	}

	void consoleCanTileAfterFocusOrExplicitRequest() {
		QFETCH(bool, explicitTile);
		enable();
		auto* console = add(1, QStringLiteral("conhost.exe"));
		fakeWindow(console->hwnd()).className = QStringLiteral("ConsoleWindowClass");
		auto* tracker = WindowTracker::instance();
		emit tracker->windowAdded(console);
		QVERIFY(!manager->isTiled(console));

		if (explicitTile) {
			QVERIFY(manager->setFloating(console, false, false));
		} else {
			tracker->deliverForegroundEvent(console->hwnd());
		}
		manager->sync();
		QVERIFY(manager->isTiled(console));
		QCOMPARE(fakeWindow(console->hwnd()).moves, 1);

		auto* terminal = add(2, QStringLiteral("WindowsTerminal.exe"));
		fakeWindow(terminal->hwnd()).className = QStringLiteral("CASCADIA_HOSTING_WINDOW_CLASS");
		emit tracker->windowAdded(terminal);
		// A live terminal dwells before automatic tiling admits it.
		QVERIFY(!manager->isTiled(terminal));
		fakeDesktop.now += 300;
		manager->onDeadline();
		manager->sync();
		QVERIFY(manager->isTiled(terminal));
	}

	void terminalAdmissionDwellsBeforeTiling_data() {
		QTest::addColumn<bool>("focused");
		QTest::newRow("foreground") << true;
		QTest::newRow("unfocused") << false;
	}

	void terminalAdmissionDwellsBeforeTiling() {
		QFETCH(bool, focused);
		auto* existing = add(1);
		enable();
		QVERIFY(manager->isTiled(existing));
		const auto original = fakeWindow(existing->hwnd()).frame;
		const auto moves = fakeWindow(existing->hwnd()).moves;

		auto* terminal = add(2, QStringLiteral("WindowsTerminal.exe"));
		auto& native = fakeWindow(terminal->hwnd());
		native.className = QStringLiteral("CASCADIA_HOSTING_WINDOW_CLASS");
		emit WindowTracker::instance()->windowAdded(terminal);
		manager->sync();

		// While pending the window stays out of the layout: no slot, no
		// geometry write, no reflow and no placement failure.
		auto& pending = manager->managed.at(terminal);
		QVERIFY(pending.pendingTerminalAdmission);
		QVERIFY(pending.terminalAdmissionAt > fakeDesktop.now);
		QVERIFY(!manager->isTiled(terminal));
		QCOMPARE(native.moves, 0);
		QCOMPARE(fakeWindow(existing->hwnd()).frame, original);
		QCOMPARE(fakeWindow(existing->hwnd()).moves, moves);
		QCOMPARE(manager->telemetry()->failedCount(), 0);

		if (focused) WindowTracker::instance()->deliverForegroundEvent(terminal->hwnd());
		fakeDesktop.now += 299;
		manager->onDeadline();
		manager->sync();
		// Focus is not part of the admission rule.
		QVERIFY(!manager->isTiled(terminal));
		QCOMPARE(native.moves, 0);

		fakeDesktop.now += 1;
		manager->onDeadline();
		QVERIFY(manager->isTiled(terminal));
		QCOMPARE(native.moves, 1);
		QVERIFY(!manager->managed.at(terminal).pendingTerminalAdmission);

		// Admission fires exactly once; the dwell cannot re-arm.
		fakeDesktop.now += 1000;
		manager->onDeadline();
		manager->sync();
		QCOMPARE(native.moves, 1);
	}

	void transientTerminalLeavesNeighboursUntouched() {
		auto* existing = add(1);
		enable();
		const auto original = fakeWindow(existing->hwnd()).frame;
		const auto moves = fakeWindow(existing->hwnd()).moves;

		auto* terminal = add(2, QStringLiteral("WindowsTerminal.exe"));
		fakeWindow(terminal->hwnd()).className = QStringLiteral("CASCADIA_HOSTING_WINDOW_CLASS");
		emit WindowTracker::instance()->windowAdded(terminal);
		manager->sync();

		// The transient the dwell exists for dies well inside it.
		fakeDesktop.now += 137;
		close(terminal);
		fakeDesktop.now += 500;
		manager->onDeadline();
		manager->sync();

		QCOMPARE(fakeWindow(existing->hwnd()).frame, original);
		QCOMPARE(fakeWindow(existing->hwnd()).moves, moves);
		QCOMPARE(fakeWindow(terminal->hwnd()).moves, 0);
		QCOMPARE(manager->telemetry()->failedCount(), 0);

		// A new window on the recycled handle gets its own dwell, not the
		// stale admission's outcome.
		auto* reuse = add(2, QStringLiteral("WindowsTerminal.exe"));
		fakeWindow(reuse->hwnd()).className = QStringLiteral("CASCADIA_HOSTING_WINDOW_CLASS");
		emit WindowTracker::instance()->windowAdded(reuse);
		manager->sync();
		QVERIFY(manager->managed.at(reuse).pendingTerminalAdmission);
		QVERIFY(!manager->isTiled(reuse));
		QCOMPARE(fakeWindow(reuse->hwnd()).moves, 0);
		QCOMPARE(fakeWindow(existing->hwnd()).moves, moves);
	}

	void terminalAdmissionRechecksNativeWindow_data() {
		QTest::addColumn<QString>("change");
		for (const auto* change: {"hidden", "destroyed", "new-owner", "reused-pid"})
			QTest::newRow(change) << QString::fromLatin1(change);
	}

	void terminalAdmissionRechecksNativeWindow() {
		QFETCH(QString, change);
		auto* existing = add(1);
		enable();
		const auto original = fakeWindow(existing->hwnd()).frame;
		const auto moves = fakeWindow(existing->hwnd()).moves;

		auto* terminal = add(2, QStringLiteral("WindowsTerminal.exe"));
		auto& native = fakeWindow(terminal->hwnd());
		native.className = QStringLiteral("CASCADIA_HOSTING_WINDOW_CLASS");
		emit WindowTracker::instance()->windowAdded(terminal);
		QVERIFY(!manager->isTiled(terminal));

		// WinEvents have not reached the tracker when the deadline fires.
		if (change == "hidden") native.visible = false;
		if (change == "destroyed") native.exists = false;
		if (change == "new-owner") native.pid++;
		if (change == "reused-pid") native.started++;
		fakeDesktop.now += 300;
		manager->onDeadline();

		QVERIFY(!manager->isTiled(terminal));
		QCOMPARE(manager->managed.at(terminal).terminalAdmissionAt, qint64(0));
		QCOMPARE(native.moves, 0);
		QCOMPARE(fakeWindow(existing->hwnd()).frame, original);
		QCOMPARE(fakeWindow(existing->hwnd()).moves, moves);
		QCOMPARE(manager->telemetry()->failedCount(), 0);
	}

	void terminalDwellRestartsOnCoalescedMinimizeAndRestore() {
		enable();
		auto* terminal = add(1, QStringLiteral("WindowsTerminal.exe"));
		auto& native = fakeWindow(terminal->hwnd());
		native.className = QStringLiteral("CASCADIA_HOSTING_WINDOW_CLASS");
		emit WindowTracker::instance()->windowAdded(terminal);

		fakeDesktop.now += 200;
		native.minimized = true;
		emit terminal->minimizedChanged();
		native.minimized = false;
		emit terminal->minimizedChanged();
		manager->sync();

		fakeDesktop.now += 100; // The original deadline must not admit it.
		manager->onDeadline();
		QVERIFY(!manager->isTiled(terminal));
		QCOMPARE(native.moves, 0);

		fakeDesktop.now += 200;
		manager->onDeadline();
		QVERIFY(manager->isTiled(terminal));
		QCOMPARE(native.moves, 1);
	}

	void terminalDwellRestartsWhileHidden_data() {
		QTest::addColumn<QString>("how");
		QTest::newRow("minimized") << QStringLiteral("minimized");
		QTest::newRow("app-cloaked") << QStringLiteral("app-cloaked");
		QTest::newRow("untracked") << QStringLiteral("untracked");
	}

	void terminalDwellRestartsWhileHidden() {
		QFETCH(QString, how);
		enable();
		auto* terminal = add(1, QStringLiteral("WindowsTerminal.exe"));
		auto& native = fakeWindow(terminal->hwnd());
		native.className = QStringLiteral("CASCADIA_HOSTING_WINDOW_CLASS");
		emit WindowTracker::instance()->windowAdded(terminal);
		manager->sync();
		QVERIFY(manager->managed.at(terminal).pendingTerminalAdmission);

		fakeDesktop.now += 200;
		if (how == "minimized") {
			native.minimized = true;
			emit terminal->minimizedChanged();
		} else if (how == "app-cloaked") {
			native.cloak = FakeWindow::Cloak::App;
			emit terminal->appCloakedChanged();
		} else {
			// A plain hide drops the window from the tracker entirely.
			emit WindowTracker::instance()->windowRemoved(terminal);
			WindowTracker::instance()->fixtures.removeAll(terminal);
			native.visible = false;
		}
		manager->sync();
		if (how != "untracked") QCOMPARE(manager->managed.at(terminal).terminalAdmissionAt, qint64(0));

		// The armed deadline must not admit a window that is hidden at expiry.
		fakeDesktop.now += 500;
		manager->onDeadline();
		manager->sync();
		QVERIFY(!manager->isTiled(terminal));
		QCOMPARE(native.moves, 0);

		// Reshowing restarts the full dwell, not the remainder.
		if (how == "minimized") {
			native.minimized = false;
			emit terminal->minimizedChanged();
		} else if (how == "app-cloaked") {
			native.cloak = FakeWindow::Cloak::None;
			emit terminal->appCloakedChanged();
		} else {
			native.visible = true;
			WindowTracker::instance()->fixtures.append(terminal);
			emit WindowTracker::instance()->windowAdded(terminal);
		}
		manager->sync();
		QVERIFY(!manager->isTiled(terminal));

		fakeDesktop.now += 299;
		manager->onDeadline();
		manager->sync();
		QVERIFY(!manager->isTiled(terminal));
		QCOMPARE(native.moves, 0);

		fakeDesktop.now += 1;
		manager->onDeadline();
		manager->sync();
		QVERIFY(manager->isTiled(terminal));
		QCOMPARE(native.moves, 1);
	}

	void explicitTileAdmitsTerminalImmediately() {
		enable();
		auto* terminal = add(1, QStringLiteral("WindowsTerminal.exe"));
		fakeWindow(terminal->hwnd()).className = QStringLiteral("CASCADIA_HOSTING_WINDOW_CLASS");
		emit WindowTracker::instance()->windowAdded(terminal);
		manager->sync();
		QVERIFY(!manager->isTiled(terminal));

		QVERIFY(manager->setFloating(terminal, false, false));
		manager->sync();
		QVERIFY(manager->isTiled(terminal));
		QCOMPARE(fakeWindow(terminal->hwnd()).moves, 1);
		QVERIFY(!manager->managed.at(terminal).pendingTerminalAdmission);

		// The invalidated dwell cannot fire afterwards.
		fakeDesktop.now += 500;
		manager->onDeadline();
		manager->sync();
		QCOMPARE(fakeWindow(terminal->hwnd()).moves, 1);
	}

	void adoptionAndNormalArrivalSkipTheTerminalDwell() {
		auto* terminal = add(1, QStringLiteral("WindowsTerminal.exe"));
		fakeWindow(terminal->hwnd()).className = QStringLiteral("CASCADIA_HOSTING_WINDOW_CLASS");
		enable();
		// Present before the tiler started: adoption is not a new arrival.
		QVERIFY(manager->isTiled(terminal));
		QVERIFY(!manager->managed.at(terminal).pendingTerminalAdmission);

		// An ordinary window still tiles on first show.
		auto* normal = add(2);
		emit WindowTracker::instance()->windowAdded(normal);
		QVERIFY(manager->isTiled(normal));
	}

	void pendingTerminalCannotBeAdmittedAfterRemovalOrStop_data() {
		QTest::addColumn<QString>("how");
		QTest::newRow("removed") << QStringLiteral("removed");
		QTest::newRow("stopped") << QStringLiteral("stopped");
	}

	void pendingTerminalCannotBeAdmittedAfterRemovalOrStop() {
		QFETCH(QString, how);
		enable();
		auto* terminal = add(1, QStringLiteral("WindowsTerminal.exe"));
		auto& native = fakeWindow(terminal->hwnd());
		native.className = QStringLiteral("CASCADIA_HOSTING_WINDOW_CLASS");
		emit WindowTracker::instance()->windowAdded(terminal);
		manager->sync();
		QVERIFY(manager->managed.at(terminal).pendingTerminalAdmission);

		if (how == "removed") {
			// A tracker drop for a still-live window erases the pending
			// admission with it.
			emit WindowTracker::instance()->windowRemoved(terminal);
			WindowTracker::instance()->fixtures.removeAll(terminal);
			manager->sync();
		} else {
			manager->setEnabled(false);
		}
		QCOMPARE(manager->managed.count(terminal), std::size_t(0));

		fakeDesktop.now += 500;
		manager->onDeadline();
		manager->sync();
		QCOMPARE(native.moves, 0);
		QVERIFY(!manager->isTiled(terminal));
		QCOMPARE(manager->telemetry()->failedCount(), 0);
	}

	void terminalDwellKeepsTheArrivalMonitor() {
		auto* left = addLeftMonitor();
		auto* existing = add(1);
		enable();
		QVERIFY(manager->isTiled(existing));
		auto* screenB = left->screen();
		QVERIFY(fakeDesktop.focus.activeWindow(screenB));

		auto* terminal = add(2, QStringLiteral("WindowsTerminal.exe"));
		fakeWindow(terminal->hwnd()).className = QStringLiteral("CASCADIA_HOSTING_WINDOW_CLASS");
		emit WindowTracker::instance()->windowAdded(terminal);
		manager->sync();
		QVERIFY(!manager->isTiled(terminal));

		// Monitor focus moves back while the terminal is still dwelling; the
		// arrival decision must not be recomputed from the later focus.
		QVERIFY(fakeDesktop.focus.activeWindow(QGuiApplication::primaryScreen()));
		fakeDesktop.now += 400;
		manager->onDeadline();
		manager->sync();

		QVERIFY(manager->isTiled(terminal));
		QCOMPARE(manager->managed.at(terminal).layout->screen.data(), screenB);
		removeMonitor(left);
	}

	void nativeVisibilityChangeCancelsPendingPlacement_data() {
		QTest::addColumn<QString>("change");
		QTest::addColumn<bool>("deadline");
		for (const auto* change: {"hidden", "minimized", "app-cloaked", "shell-cloaked", "untracked-live"})
			QTest::newRow(change) << QString::fromLatin1(change) << true;
		QTest::newRow("hidden-before-verdict") << QStringLiteral("hidden") << false;
	}

	void nativeVisibilityChangeCancelsPendingPlacement() {
		QFETCH(QString, change);
		QFETCH(bool, deadline);
		auto* window = add(1);
		auto& native = fakeWindow(window->hwnd());
		native.ignoreMoves = true;
		QSignalSpy reported(manager->telemetry(), &tiling::TilingTelemetry::placementReported);
		QSignalSpy failed(manager->telemetry(), &tiling::TilingTelemetry::windowTilingFailed);
		enable();

		if (change == "hidden") native.visible = false;
		if (change == "minimized") native.minimized = true;
		if (change == "app-cloaked") native.cloak = FakeWindow::Cloak::App;
		if (change == "shell-cloaked") native.cloak = FakeWindow::Cloak::Shell;
		if (change == "untracked-live") {
			// Eligibility can change while the HWND is still visible and alive.
			emit WindowTracker::instance()->windowRemoved(window);
			WindowTracker::instance()->fixtures.removeAll(window);
		}

		if (deadline) {
			fakeDesktop.now += 2000;
			manager->onDeadline();
		} else {
			manager->giveUp(manager->managed.at(window), QRect(-600, -400, 600, 400));
		}
		drain();
		QCOMPARE(native.moves, 1);
		QCOMPARE(reported.count(), 2);
		auto outcome = qvariant_cast<tiling::PlacementOutcome>(reported.last().first());
		if (change == "shell-cloaked") {
			QCOMPARE(outcome.disposition, tiling::PlacementDisposition::Deadline);
			QCOMPARE(failed.count(), 1);
			QCOMPARE(failed.first().at(1).toString(), QStringLiteral("unresponsive"));
			return;
		}
		QCOMPARE(outcome.disposition, tiling::PlacementDisposition::Superseded);
		QCOMPARE(failed.count(), 0);
		if (change == "untracked-live") return;

		native.visible = true;
		native.minimized = false;
		native.cloak = FakeWindow::Cloak::None;
		native.ignoreMoves = false;
		recheck(window);
		QCOMPARE(native.moves, 2); // Retry even though the slot did not change.
		QCOMPARE(native.frame, manager->managed.at(window).target);
	}

	void nativeMoveErrorCanRaceWithWindowHideOrClose_data() {
		QTest::addColumn<quint32>("error");
		QTest::addColumn<bool>("hides");
		QTest::newRow("hide-on-denial") << quint32(ERROR_ACCESS_DENIED) << true;
		QTest::newRow("hide-on-failure") << quint32(ERROR_NOT_ENOUGH_MEMORY) << true;
		QTest::newRow("invalid-handle") << quint32(ERROR_INVALID_WINDOW_HANDLE) << false;
	}

	void nativeMoveErrorCanRaceWithWindowHideOrClose() {
		QFETCH(quint32, error);
		QFETCH(bool, hides);
		auto* window = add(1);
		auto& native = fakeWindow(window->hwnd());
		native.moveError = error;
		native.hideOnMoveError = hides;
		QSignalSpy failed(manager->telemetry(), &tiling::TilingTelemetry::windowTilingFailed);
		enable();
		drain();
		QCOMPARE(native.moves, 1);
		QVERIFY(manager->isTiled(window)); // Neither outcome should auto-float or restore.
		QCOMPARE(failed.count(), hides ? 0 : 1);
		if (!hides) {
			QCOMPARE(failed.first().at(1).toString(), QStringLiteral("target-vanished"));
			QCOMPARE(manager->managed.at(window).disposition, tiling::PlacementDisposition::Vanished);
		}
	}

	void constrainedPlacementNeverLogsCompletion() {
		auto* window = add(1);
		auto& native = fakeWindow(window->hwnd());
		native.minimumSize = QSize(2400, 1400);
		enable();
		completionLogs.clear();
		QLoggingCategory::setFilterRules(QStringLiteral("quickshell.windows.tiling.debug=true"));
		auto previousHandler = qInstallMessageHandler(captureCompletion);
		const auto restoreLogging = qScopeGuard([&]() {
			qInstallMessageHandler(previousHandler);
			QLoggingCategory::setFilterRules(QString());
		});
		for (int i = 0; i < 30; i++) {
			fakeDesktop.now += 300;
			manager->onRectChanged(window);
			manager->verify();
			manager->stepSnaps();
			manager->onDeadline();
		}
		QCOMPARE(manager->telemetry()->failedCount(), 1);
		QCOMPARE(manager->managed.at(window).disposition, tiling::PlacementDisposition::SizeConstraint);
		QVERIFY(manager->isTiled(window));
		QVERIFY(completionLogs.isEmpty());
		QVERIFY(native.moves <= 5);
	}

	void offTargetGiveUpNeverLogsCompletion() {
		auto* window = add(1);
		auto& native = fakeWindow(window->hwnd());
		native.maximumSize = QSize(1800, 1000);
		enable();
		completionLogs.clear();
		QLoggingCategory::setFilterRules(QStringLiteral("quickshell.windows.tiling.debug=true"));
		auto previousHandler = qInstallMessageHandler(captureCompletion);
		const auto restoreLogging = qScopeGuard([&]() {
			qInstallMessageHandler(previousHandler);
			QLoggingCategory::setFilterRules(QString());
		});
		manager->giveUp(manager->managed.at(window), native.frame);
		QCOMPARE(manager->telemetry()->failedCount(), 1);
		QCOMPARE(manager->managed.at(window).disposition, tiling::PlacementDisposition::CorrectionLimit);
		QVERIFY(completionLogs.isEmpty());
		QVERIFY(native.moves <= 5);
	}

	void dropsInsertBesideTarget_data() {
		QTest::addColumn<bool>("crossMonitor");
		QTest::addColumn<int>("side");
		for (auto cross: {false, true}) {
			for (int side = 0; side < 4; side++) {
				auto name = QByteArray(cross ? "cross-" : "same-") + QByteArray::number(side);
				QTest::newRow(name.constData()) << cross << side;
			}
		}
	}

	void dropsInsertBesideTarget() {
		QFETCH(bool, crossMonitor);
		QFETCH(int, side);
		auto* platform = new FakeScreen(QRect(-1920, 0, 1920, 1080));
		QWindowSystemInterface::handleScreenAdded(platform);
		QWindowSystemInterface::flushWindowSystemEvents();
		const auto cleanupScreen = qScopeGuard([&]() {
			manager->setEnabled(false);
			QWindowSystemInterface::handleScreenRemoved(platform);
			QWindowSystemInterface::flushWindowSystemEvents();
		});
		fakeDesktop.monitors = {
		    {{0, 0, 1920, 1080}, {0, 0, 1920, 1080}, true},
		    {{-1920, 0, 1920, 1080}, {-1920, 0, 1920, 1080}, true}};
		fakeDesktop.screens = {QGuiApplication::primaryScreen(), platform->screen()};
		// A Super drag into an edge band inserts on that side. A title-bar drop
		// swaps instead (titleBarDropOnLandscapeTileSwaps).

		auto* dragged = add(1);
		auto* sourceNeighbour = add(2);
		auto* target = add(3);
		auto* targetNeighbour = add(4);
		fakeWindow(dragged->hwnd()).monitor = 0;
		fakeWindow(sourceNeighbour->hwnd()).monitor = 0;
		fakeWindow(target->hwnd()).monitor = crossMonitor ? 1 : 0;
		fakeWindow(targetNeighbour->hwnd()).monitor = crossMonitor ? 1 : 0;
		enable();
		auto* source = manager->managed.at(dragged).layout;
		auto* destination = manager->managed.at(target).layout;
		const auto untouched = destination->tree->box(manager->idOf(targetNeighbour));
		// Just inside the target's frame; the gap around it is not the tile.
		const auto targetBox = fakeWindow(target->hwnd()).frame;
		auto cursor = targetBox.center();
		switch (side) {
		case 0: cursor.setX(targetBox.left() + 1); break;
		case 1: cursor.setX(targetBox.right() - 1); break;
		case 2: cursor.setY(targetBox.top() + 1); break;
		case 3: cursor.setY(targetBox.bottom() - 1); break;
		}
		manager->onMoveSizeStarted(dragged, MoveSizeOperation::Move);
		QCOMPARE(manager->dragging, dragged);
		fakeDesktop.cursor = cursor;
		fakeWindow(dragged->hwnd()).frame.moveTopLeft(cursor - QPoint(100, 50));
		manager->onMoveSizeEnded(dragged);
		manager->sync();
		finishSnap();
		QCOMPARE(manager->managed.at(dragged).layout, destination);
		QCOMPARE(manager->managed.at(target).layout, destination);
		QCOMPARE(destination->tree->ids().size(), crossMonitor ? 3 : 4);
		if (crossMonitor) {
			QCOMPARE(source->tree->ids(), QList<quintptr> {manager->idOf(sourceNeighbour)});
			QCOMPARE(destination->tree->box(manager->idOf(targetNeighbour)), untouched);
			QCOMPARE(fakeWindow(sourceNeighbour->hwnd()).frame, QRect(20, 20, 1880, 1040));
		}
		auto a = destination->tree->box(manager->idOf(dragged));
		auto b = destination->tree->box(manager->idOf(target));
		switch (side) {
		case 0: QCOMPARE(a.right() + 1, b.left()); QCOMPARE(a.top(), b.top()); break;
		case 1: QCOMPARE(b.right() + 1, a.left()); QCOMPARE(a.top(), b.top()); break;
		case 2: QCOMPARE(a.bottom() + 1, b.top()); QCOMPARE(a.left(), b.left()); break;
		case 3: QCOMPARE(b.bottom() + 1, a.top()); QCOMPARE(a.left(), b.left()); break;
		}
	}

	void dropsOnEmptyMonitorOrOuterGap_data() {
		QTest::addColumn<bool>("empty");
		QTest::newRow("empty-monitor") << true;
		QTest::newRow("outer-gap") << false;
	}

	void dropsOnEmptyMonitorOrOuterGap() {
		QFETCH(bool, empty);
		auto* platform = new FakeScreen(QRect(1920, 0, 1920, 1080));
		QWindowSystemInterface::handleScreenAdded(platform);
		QWindowSystemInterface::flushWindowSystemEvents();
		const auto cleanupScreen = qScopeGuard([&]() {
			manager->setEnabled(false);
			QWindowSystemInterface::handleScreenRemoved(platform);
			QWindowSystemInterface::flushWindowSystemEvents();
		});
		fakeDesktop.monitors = {
		    {{0, 0, 1920, 1080}, {0, 0, 1920, 1080}, true},
		    {{1920, 0, 1920, 1080}, {1920, 0, 1920, 1080}, true}};
		fakeDesktop.screens = {QGuiApplication::primaryScreen(), platform->screen()};
		auto* dragged = add(1);
		auto* neighbour = add(2);
		fakeWindow(dragged->hwnd()).monitor = 0;
		fakeWindow(neighbour->hwnd()).monitor = 0;
		TrackedWindow* target = nullptr;
		if (!empty) {
			target = add(3);
			fakeWindow(target->hwnd()).monitor = 1;
		}
		enable();
		auto* source = manager->managed.at(dragged).layout;
		manager->onMoveSizeStarted(dragged);
		fakeDesktop.cursor = QPoint(1921, 1);
		fakeWindow(dragged->hwnd()).frame.moveTopLeft(QPoint(1821, -11));
		manager->onMoveSizeEnded(dragged);
		manager->sync();
		finishSnap();
		auto* destination = manager->managed.at(dragged).layout;
		QCOMPARE(destination->screen.data(), platform->screen());
		QCOMPARE(destination->tree->ids().size(), empty ? 1 : 2);
		if (empty) {
			QCOMPARE(fakeWindow(neighbour->hwnd()).frame, QRect(20, 20, 1880, 1040));
			QCOMPARE(fakeWindow(dragged->hwnd()).frame, QRect(1940, 20, 1880, 1040));
		} else {
			// The outer gap is not the target's frame: it is that monitor's empty
			// area, so the window moves there instead of swapping.
			QCOMPARE(manager->managed.at(target).layout, destination);
			QCOMPARE(source->tree->ids().size(), 1);
		}
	}

	void framedFullscreenHidesBorderWithoutMoving() {
		auto* browser = add(1, QStringLiteral("dia"));
		emit WindowTracker::instance()->windowAdded(browser);
		fakeDesktop.active = browser->hwnd();
		manager->setActiveBorderColour(QColor("#123456"));
		enable();
		auto& native = fakeWindow(browser->hwnd());
		const auto tile = native.frame;
		const auto moves = native.moves;
		const auto writes = native.borderWrites;
		QCOMPARE(native.borderColour, COLORREF(RGB(18, 52, 86)));
		// F11-style fullscreen can keep native frame styles. It must not
		// retain the tiler's colour just because its layout slot survives.
		native.frame = fakeDesktop.monitors.first().monitor;
		native.fullscreen = true;
		emit browser->fullscreenChanged();
		manager->sync();
		QCOMPARE(native.borderColour, COLORREF(DWMWA_COLOR_NONE));
		QCOMPARE(native.borderWrites, writes + 1);
		for (int i = 0; i < 4; i++) {
			manager->markWindow(browser);
			manager->sync();
		}
		QCOMPARE(native.moves, moves);
		QCOMPARE(native.borderWrites, writes + 1);
		native.frame = tile;
		native.fullscreen = false;
		emit browser->fullscreenChanged();
		manager->sync();
		QCOMPARE(native.borderColour, COLORREF(RGB(18, 52, 86)));
		QCOMPARE(native.borderWrites, writes + 2);
		QCOMPARE(native.moves, moves);
	}

	void diaTransitionReplay_data() {
		QTest::addColumn<bool>("explicitTile");
		QTest::addColumn<bool>("appRestores");
		QTest::newRow("automatic-app-restore") << false << true;
		QTest::newRow("explicit-app-restore") << true << true;
		QTest::newRow("automatic-stale-normal-placement") << false << false;
		QTest::newRow("explicit-stale-normal-placement") << true << false;
	}

	void diaTransitionReplay() {
		QFETCH(bool, explicitTile);
		QFETCH(bool, appRestores);
		// Physical two-monitor coordinates. Only geometry and relative intervals from
		// the trace are used; no titles, handles or browsing data.
		fakeDesktop.monitors = {
		    {{-3840, 0, 3840, 2160}, {-3735, 18, 3717, 2124}, true},
		    {{0, 0, 3840, 2160}, {90, 15, 3735, 2130}, true}};
		auto* browser = add(1, QStringLiteral("dia"));
		auto* other = add(2);
		enable();
		if (explicitTile) {
			QVERIFY(manager->setFloating(browser, false, false));
			manager->sync();
		}
		auto& native = fakeWindow(browser->hwnd());
		auto& m = manager->managed.at(browser);
		const auto tile = native.frame;
		const auto neighbour = fakeWindow(other->hwnd()).frame;
		const auto work = fakeDesktop.monitors.first().work;
		// Initial fullscreen episode, then five complete recorded episodes.
		const int dwellMs[] = {52253, 3120, 4720, 4498, 2309, 2444};
		for (auto dwell: dwellMs) {
			const auto moves = native.moves;
			const auto otherMoves = fakeWindow(other->hwnd()).moves;
			native.style = 0;
			native.frame = fakeDesktop.monitors.first().monitor;
			native.fullscreen = true;
			browser->refreshState();
			emit browser->fullscreenChanged();
			manager->sync();
			fakeDesktop.now += dwell;
			// Repeated AppBar notifications must not cause tiler placements.
			for (int callback = 0; callback < 4; callback++) {
				manager->markLayout(m.layout);
				manager->sync();
				manager->onDeadline();
			}
			QCOMPARE(native.moves, moves);
			QCOMPARE(native.frame, fakeDesktop.monitors.first().monitor);
			QCOMPARE(fakeDesktop.monitors.first().work, work);

			// The observed exit returns frame styles before the raw rectangle.
			native.style = WS_CAPTION | WS_THICKFRAME;
			browser->refreshState();
			manager->sync();
			QCOMPARE(native.moves, moves);
			QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);
			fakeDesktop.now += 119;
			manager->markWindow(browser);
			manager->sync();
			QCOMPARE(native.moves, moves);

			if (appRestores) {
				// Give Dia its own restoration; do not generate a redundant
				// placement when it already restored the exact saved tile.
				native.frame = tile;
				native.fullscreen = false;
				emit browser->fullscreenChanged();
			}
			fakeDesktop.now += 1;
			manager->markWindow(browser); // the production 120 ms recheck
			manager->sync();
			QCOMPARE(native.moves - moves, appRestores ? 0 : 1);
			QCOMPARE(native.frame, tile);
			native.fullscreen = false;
			emit browser->fullscreenChanged();
			manager->sync();
			manager->verify();
			fakeDesktop.now += 300;
			manager->markWindow(browser);
			manager->sync();
			QCOMPARE(native.moves - moves, appRestores ? 0 : 1);
			QCOMPARE(fakeWindow(other->hwnd()).moves, otherMoves);
			QCOMPARE(fakeWindow(other->hwnd()).frame, neighbour);
			QCOMPARE(fakeDesktop.monitors.first().work, work);
			QCOMPARE(manager->stateOf(m), TilingManager::State::Tiled);
		}
	}

	void explicitTileDoesNotPlaceBeforeFullscreenReentryNotification() {
		auto* browser = add(1, QStringLiteral("dia"));
		enable();
		QVERIFY(manager->setFloating(browser, false, false));
		manager->sync();
		auto& native = fakeWindow(browser->hwnd());
		// Native geometry/style already changed; the tracker notification is
		// still queued. A pending layout must not send a tile over that frame.
		native.fullscreen = false;
		native.style = 0;
		native.frame = fakeDesktop.monitors.first().monitor;
		const auto moves = native.moves;
		manager->markWindow(browser);
		manager->sync();
		manager->verify();
		fakeDesktop.now += 2000;
		manager->onDeadline();
		QCOMPARE(native.moves, moves);
		QCOMPARE(native.frame, fakeDesktop.monitors.first().monitor);
		QCOMPARE(manager->stateOf(manager->managed.at(browser)), TilingManager::State::Suspended);
	}

	void c3ReenterBeforePlacement_data() {
		QTest::addColumn<bool>("explicitTile");
		QTest::newRow("automatic") << false;
		QTest::newRow("explicit") << true;
	}

	void c3ReenterBeforePlacement() {
		QFETCH(bool, explicitTile);
		auto* app = add(1, QStringLiteral("dia"));
		auto* other = add(2);
		enable();
		if (explicitTile) {
			QVERIFY(manager->setFloating(app, false, false));
			manager->sync();
		}
		auto& native = fakeWindow(app->hwnd());
		auto& m = manager->managed.at(app);
		const auto otherFrame = fakeWindow(other->hwnd()).frame;
		native.fullscreen = true;
		native.frame = fakeDesktop.monitors.first().monitor;
		native.style = 0;
		app->refreshState();
		emit app->fullscreenChanged();
		manager->sync();
		QVERIFY(m.fullscreenSuspended);

		native.style = WS_CAPTION | WS_THICKFRAME;
		native.exStyle = WS_EX_NOACTIVATE;
		app->refreshState();
		manager->sync();
		QVERIFY(manager->exitedFullscreen(m));
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);

		native.style = 0;
		native.exStyle = 0;
		fakeDesktop.now += 1000;
		const auto moves = native.moves;
		app->refreshState();
		manager->sync();
		QVERIFY(!manager->exitedFullscreen(m));
		QCOMPARE(native.moves, moves);
		QCOMPARE(native.frame, fakeDesktop.monitors.first().monitor);
		QCOMPARE(fakeWindow(other->hwnd()).frame, otherFrame);
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);
	}

	void c3OverrideDuringReentry() {
		auto* app = add(1);
		enable();
		auto& native = fakeWindow(app->hwnd());
		auto& m = manager->managed.at(app);
		native.fullscreen = true;
		native.frame = fakeDesktop.monitors.first().monitor;
		native.style = 0;
		app->refreshState();
		emit app->fullscreenChanged();
		manager->sync();
		native.style = WS_THICKFRAME;
		native.exStyle = WS_EX_NOACTIVATE;
		app->refreshState();
		manager->sync();
		QVERIFY(manager->exitedFullscreen(m));
		native.style = 0;
		native.exStyle = 0;
		fakeDesktop.now += 1000;
		QVERIFY(manager->setFloating(app, false, false));
		const auto moves = native.moves;
		manager->sync();
		QCOMPARE(native.moves, moves);
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);
	}

	void c3StyleOnlyRefreshNeedsWakeup() {
		auto* app = add(1);
		enable();
		auto& native = fakeWindow(app->hwnd());
		auto& m = manager->managed.at(app);
		const auto tile = native.frame;
		native.fullscreen = true;
		native.frame = fakeDesktop.monitors.first().monitor;
		native.style = 0;
		app->refreshState();
		emit app->fullscreenChanged();
		manager->sync();
		QVERIFY(m.fullscreenSuspended);
		QVERIFY(!manager->dirtyWindows.contains(app));
		native.style = WS_THICKFRAME;
		app->refreshState();
		QVERIFY(manager->dirtyWindows.contains(app));
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);
		fakeDesktop.now += 120;
		manager->markWindow(app);
		manager->sync();
		QCOMPARE(native.frame, tile);
		QCOMPARE(manager->stateOf(m), TilingManager::State::Tiled);
	}

	void c3TrackerStyleRefreshSignalsChangesOnly() {
		auto* app = add(1);
		auto& native = fakeWindow(app->hwnd());
		QSignalSpy changed(app, &TrackedWindow::styleChanged);
		app->refreshState();
		app->refreshState();
		QCOMPARE(changed.count(), 0);
		native.exStyle |= WS_EX_TOPMOST;
		app->refreshState();
		QCOMPARE(changed.count(), 1);
		app->refreshState();
		QCOMPARE(changed.count(), 1);
		native.style |= WS_CAPTION;
		app->refreshState();
		QCOMPARE(changed.count(), 2);
	}

	void c3LayoutTransferPreservesFreshEvidence() {
		auto* app = add(1);
		enable();
		auto& native = fakeWindow(app->hwnd());
		auto& m = manager->managed.at(app);
		native.fullscreen = true;
		native.frame = fakeDesktop.monitors.first().monitor;
		native.style = 0;
		app->refreshState();
		emit app->fullscreenChanged();
		manager->sync();
		native.style = WS_THICKFRAME;
		native.exStyle = WS_EX_NOACTIVATE;
		app->refreshState();
		manager->sync();
		QVERIFY(manager->exitedFullscreen(m));
		auto desktop = m.layout->desktop;
		desktop.Data1 += 1;
		auto* destination = manager->layoutAt(desktop, m.layout->screen, true);
		manager->moveToLayout(m, destination, nullptr);
		native.style = 0;
		native.exStyle = 0;
		QVERIFY(!manager->exitedFullscreen(m));
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);
		QCOMPARE(m.layout, destination);
	}

	void init() {
		fakeDesktop = {};
		WindowTracker::instance()->fakeDesktops.fixtures = {VirtualDesktops::Desktop {}};
		WindowTracker::instance()->fakeDesktops.refuseMoves = false;
		decorations = DecorationManager::instance();
		manager = new TilingManager(QStringLiteral("Local\\QuickshellTiling-fixture"));
	}
	void cleanup() {
		manager->setEnabled(false);
		delete manager;
		delete decorations;
		qDeleteAll(windows);
		windows.clear();
		WindowTracker::instance()->fixtures.clear();
	}

	void tilingActiveNotifierFollowsManager() {
		QSignalSpy activeChanges(WindowTracker::instance(), &WindowTracker::tilingActiveChanged);
		QCOMPARE(TilingManager::active(), nullptr);

		manager->setEnabled(true);
		QCOMPARE(TilingManager::active(), manager);
		QCOMPARE(activeChanges.size(), 1);

		manager->setEnabled(false);
		QCOMPARE(TilingManager::active(), nullptr);
		QCOMPARE(activeChanges.size(), 2);
	}

	void enableAppliesInitialLayout() {
		auto* a = add(1);
		auto* b = add(2);
		manager->setEnabled(true);
		QVERIFY(manager->enabled());
		QVERIFY(manager->dirtyLayouts.size() > 0);
		// Drive the real timer connection without waiting on wall-clock time.
		QVERIFY(QMetaObject::invokeMethod(&manager->syncTimer, "timeout", Qt::DirectConnection));
		QVERIFY(fakeWindow(a->hwnd()).moves > 0);
		QVERIFY(fakeWindow(b->hwnd()).moves > 0);
		QVERIFY(fakeWindow(a->hwnd()).frame != fakeWindow(b->hwnd()).frame);
		QCOMPARE(manager->telemetry()->managedCount(), 2);
		QCOMPARE(fakeDesktop.mutexName, QStringLiteral("Local\\QuickshellTiling-fixture"));
		QCOMPARE(fakeDesktop.rescues, 1); // Constructor used the fake rescue boundary.
	}

	void applyDoesNotRequeryGapOwnersForEachPeer_data() {
		QTest::addColumn<QString>("kind");
		for (const auto* name: {"master", "dwindle", "scrolling"})
			QTest::newRow(name) << QString::fromLatin1(name);
	}

	void applyDoesNotRequeryGapOwnersForEachPeer() {
		QFETCH(QString, kind);
		manager->setLayout(kind);
		for (int id = 1; id <= 4; ++id) add(id);
		enable();
		auto* layout = manager->managed.at(windows.first()).layout;
		QVERIFY(layout != nullptr);
		auto peakReads = [&]() {
			for (auto* w: windows) fakeWindow(w->hwnd()).styleReads = 0;
			manager->apply(layout);
			int peak = 0;
			for (auto* w: windows) peak = qMax(peak, fakeWindow(w->hwnd()).styleReads);
			return peak;
		};
		const auto fourWindows = peakReads();
		for (int id = 5; id <= 16; ++id) manager->manage(add(id));
		manager->sync();
		const auto sixteenWindows = peakReads();
		qInfo() << "Peak native style reads per window for layouts of 4 and 16:" << fourWindows << sixteenWindows;
		QVERIFY(fourWindows > 0);
		QVERIFY(sixteenWindows <= fourWindows);
	}

	void singleWindowGapsAndBorderLifecycle() {
		auto* a = add(1);
		fakeDesktop.active = a->hwnd();
		manager->setActiveBorderColour(QColor("#ff8040"));
		manager->setInactiveBorderColour(QColor("#202122"));
		enable();
		QCOMPARE(fakeWindow(a->hwnd()).frame, QRect(20, 20, 1880, 1040));
		QCOMPARE(fakeWindow(a->hwnd()).borderColour, COLORREF(RGB(255, 128, 64)));

		auto* b = add(2);
		manager->manage(b);
		manager->sync();
		QCOMPARE(manager->outerGap(manager->managed.at(a).layout), 10);
		const auto first = fakeWindow(a->hwnd()).frame;
		const auto second = fakeWindow(b->hwnd()).frame;
		QCOMPARE(
		    qAbs(first.center().x() - second.center().x()) - (first.width() + second.width()) / 2,
		    10
		);
		QCOMPARE(fakeWindow(b->hwnd()).borderColour, COLORREF(RGB(32, 33, 34)));

		fakeDesktop.active = b->hwnd();
		manager->onActiveWindowChanged();
		QCOMPARE(fakeWindow(a->hwnd()).borderColour, COLORREF(RGB(32, 33, 34)));
		QCOMPARE(fakeWindow(b->hwnd()).borderColour, COLORREF(RGB(255, 128, 64)));
		manager->setActiveBorderColour(QColor("#123456"));
		QCOMPARE(fakeWindow(b->hwnd()).borderColour, COLORREF(RGB(18, 52, 86)));

		fakeWindow(b->hwnd()).minimized = true;
		manager->markWindow(b);
		manager->sync();
		QCOMPARE(fakeWindow(a->hwnd()).frame, QRect(20, 20, 1880, 1040));
		manager->setSingleWindowGapsOut(30);
		manager->sync();
		QCOMPARE(fakeWindow(a->hwnd()).frame, QRect(30, 30, 1860, 1020));
		manager->setExcluded({QStringLiteral("editor")});
		manager->sync();
		QCOMPARE(fakeWindow(a->hwnd()).borderColour, COLORREF(0xffffffff));
		QCOMPARE(fakeWindow(b->hwnd()).borderColour, COLORREF(0xffffffff));
		manager->setExcluded({});
		manager->sync();
		manager->unmanage(b);
		QCOMPARE(fakeWindow(b->hwnd()).borderColour, COLORREF(0xffffffff));
		manager->setBorderColours(false);
		QCOMPARE(fakeWindow(a->hwnd()).borderColour, COLORREF(0xffffffff));
		manager->setBorderColours(true);
		QVERIFY(fakeWindow(a->hwnd()).borderColour != COLORREF(0xffffffff));
		manager->restoreBorderColours(); // Same cleanup used by aboutToQuit.
		QCOMPARE(fakeWindow(a->hwnd()).borderColour, COLORREF(0xffffffff));
		manager->refreshBorderColours();
		manager->setEnabled(false);
		QCOMPARE(fakeWindow(a->hwnd()).borderColour, COLORREF(0xffffffff));
		fakeDesktop.borderSupported = false;
		const auto writes = fakeWindow(a->hwnd()).borderWrites;
		enable();
		QCOMPARE(fakeWindow(a->hwnd()).borderWrites, writes);
	}

	void fullscreenBorderWinsOverTiling() {
		auto* window = add(1);
		auto* tracker = WindowTracker::instance();
		emit tracker->windowAdded(window);
		auto& native = fakeWindow(window->hwnd());
		fakeDesktop.active = window->hwnd();
		decorations->setActiveColor(QColor("#112233"));
		decorations->setBorders(QStringLiteral("colors"));
		manager->setActiveBorderColour(QColor("#445566"));
		enable();
		QCOMPARE(native.borderColour, COLORREF(RGB(68, 85, 102)));

		const auto tiledFrame = native.frame;
		native.frame = fakeDesktop.monitors.first().monitor;
		native.fullscreen = true;
		emit window->fullscreenChanged();
		QCOMPARE(native.borderColour, COLORREF(DWMWA_COLOR_NONE));

		// Refresh, release and reacquire the tiler's colour while fullscreen.
		const auto writes = native.borderWrites;
		manager->sync();
		manager->setActiveBorderColour(QColor("#778899"));
		manager->setBorderColours(false);
		manager->setBorderColours(true);
		QCOMPARE(native.borderWrites, writes);
		QCOMPARE(native.borderColour, COLORREF(DWMWA_COLOR_NONE));

		native.frame = tiledFrame;
		native.fullscreen = false;
		emit window->fullscreenChanged();
		QCOMPARE(native.borderColour, COLORREF(RGB(119, 136, 153)));
		manager->setBorderColours(false);
		QCOMPARE(native.borderColour, COLORREF(RGB(17, 34, 51)));
	}

	// A foreground event repaints only the window losing focus and the one
	// gaining it; the old code walked every managed window. Assert the cost
	// stays at two windows regardless of how many apps the tiler manages.
	void focusSwitchRepaintsOnlyOldAndNewBorder() {
		manager->setActiveBorderColour(QColor("#123456"));
		manager->setInactiveBorderColour(QColor("#202122"));

		auto resetCounters = [&]() {
			for (auto* w: windows) {
				auto& native = fakeWindow(w->hwnd());
				native.borderWrites = 0;
				native.styleReads = 0;
			}
		};
		auto switchCost = [&]() -> QPair<int, int> {
			resetCounters();
			manager->onActiveWindowChanged();
			int writes = 0;
			int touched = 0;
			for (auto* w: windows) {
				const auto& native = fakeWindow(w->hwnd());
				writes += native.borderWrites;
				if (native.borderWrites > 0 || native.styleReads > 0) touched++;
			}
			return qMakePair(writes, touched);
		};

		// A small layout first, then grow it to a busy one; the per-switch cost
		// must not grow with the managed count.
		for (int id = 1; id <= 4; ++id) add(id);
		fakeDesktop.active = windows.at(0)->hwnd();
		enable();
		auto* first = windows.at(0);
		auto* second = windows.at(1);
		auto* peer = windows.at(2);
		fakeDesktop.active = second->hwnd();
		const QPair<int, int> few = switchCost();
		QCOMPARE(fakeWindow(first->hwnd()).borderColour, COLORREF(RGB(32, 33, 34)));
		QCOMPARE(fakeWindow(second->hwnd()).borderColour, COLORREF(RGB(18, 52, 86)));

		for (int id = 5; id <= 16; ++id) manager->manage(add(id));
		manager->sync();
		QCOMPARE(manager->telemetry()->managedCount(), 16);
		fakeDesktop.active = first->hwnd();
		const QPair<int, int> many = switchCost();
		QCOMPARE(fakeWindow(second->hwnd()).borderColour, COLORREF(RGB(32, 33, 34)));
		QCOMPARE(fakeWindow(first->hwnd()).borderColour, COLORREF(RGB(18, 52, 86)));

		// Each switch writes one border per side and only ever inspects the
		// window losing focus and the one gaining it.
		QVERIFY(few.first > 0);
		QCOMPARE(many.first, few.first);
		QCOMPARE(many.second, 2);
		// An unaffected peer keeps its inactive colour and is untouched.
		QCOMPARE(fakeWindow(peer->hwnd()).borderColour, COLORREF(RGB(32, 33, 34)));
		QCOMPARE(fakeWindow(peer->hwnd()).borderWrites, 0);

		// Focus moving to nothing (e.g. the desktop) still unpaints the old
		// holder without touching peers.
		resetCounters();
		fakeDesktop.active = nullptr;
		manager->onActiveWindowChanged();
		QCOMPARE(fakeWindow(first->hwnd()).borderColour, COLORREF(RGB(32, 33, 34)));
		QCOMPARE(fakeWindow(peer->hwnd()).borderWrites, 0);

		// The pointer survives unmanage and hwnd reuse: closing the focused
		// window and opening another at the same handle must not keep a
		// dangling "last painted" pointer or skip repaints.
		auto* stale = first;
		fakeDesktop.active = stale->hwnd();
		manager->onActiveWindowChanged();
		manager->unmanage(stale);
		WindowTracker::instance()->fixtures.removeAll(stale);
		auto* reused = add(1);
		manager->manage(reused);
		manager->sync();
		QCOMPARE(reused->hwnd(), stale->hwnd());
		QVERIFY(manager->managed.at(reused).layout != nullptr);
		// The reused handle is the foreground window, so it is painted active.
		QCOMPARE(fakeWindow(reused->hwnd()).borderColour, COLORREF(RGB(18, 52, 86)));
		// And focus still tracks it normally afterwards.
		resetCounters();
		fakeDesktop.active = peer->hwnd();
		manager->onActiveWindowChanged();
		QCOMPARE(fakeWindow(reused->hwnd()).borderColour, COLORREF(RGB(32, 33, 34)));
		QCOMPARE(fakeWindow(reused->hwnd()).borderWrites, 1);
		QCOMPARE(fakeWindow(peer->hwnd()).borderColour, COLORREF(RGB(18, 52, 86)));

		fakeWindow(peer->hwnd()).refuseNextBorder = true;
		fakeDesktop.active = second->hwnd();
		manager->onActiveWindowChanged();
		QCOMPARE(fakeWindow(peer->hwnd()).borderColour, COLORREF(RGB(18, 52, 86)));
		fakeDesktop.active = reused->hwnd();
		manager->onActiveWindowChanged();
		QCOMPARE(fakeWindow(peer->hwnd()).borderColour, COLORREF(RGB(32, 33, 34)));

		fakeWindow(peer->hwnd()).refuseNextBorder = true;
		manager->setBorderColours(false);
		QCOMPARE(fakeWindow(peer->hwnd()).borderColour, COLORREF(RGB(32, 33, 34)));
		fakeDesktop.active = second->hwnd();
		manager->onActiveWindowChanged();
		QCOMPARE(fakeWindow(peer->hwnd()).borderColour, COLORREF(0xffffffff));
	}

	// Windows opens a new window on the primary monitor. The tiler must move it
	// to the monitor the Hyprland compatibility layer published as focusedmon,
	// the same focusedMonitor the shell uses, when the window appears.
	void newWindowOpensOnFocusedMonitor() {
		auto* platform = new FakeScreen(QRect(1920, 0, 1920, 1080));
		QWindowSystemInterface::handleScreenAdded(platform);
		QWindowSystemInterface::flushWindowSystemEvents();
		auto* screenA = QGuiApplication::primaryScreen();
		auto* screenB = platform->screen();
		QVERIFY(screenA != nullptr);
		QVERIFY(screenB != nullptr);
		QVERIFY(screenA != screenB);

		fakeDesktop.monitors = {
		    {{0, 0, 1920, 1080}, {0, 0, 1920, 1080}, true},
		    {{1920, 0, 1920, 1080}, {1920, 0, 1920, 1080}, true}};
		fakeDesktop.screens = {screenA, screenB};

		enable();
		QCOMPARE(manager->managed.size(), std::size_t(0));

		// Cursor on A, then the foreground switches to an editor on B. The
		// window Windows opened on A must tile on the editor's monitor.
		QVERIFY(fakeDesktop.focus.activeWindow(screenA));
		QVERIFY(fakeDesktop.focus.activeWindow(screenB));

		auto* calculator = add(1, QStringLiteral("calculator"));
		fakeWindow(calculator->hwnd()).monitor = 0; // Windows opened it on A.
		emit WindowTracker::instance()->windowAdded(calculator);
		QCOMPARE(fakeWindow(calculator->hwnd()).frame, QRect(1940, 20, 1880, 1040));
		// Windows activates the new window on its launch monitor before the
		// tiler settles it; the placement decision was made on appearance.
		QVERIFY(fakeDesktop.focus.activeWindow(screenA));
		manager->sync();

		auto& calc = manager->managed.at(calculator);
		QVERIFY(calc.layout != nullptr);
		QCOMPARE(calc.layout->screen.data(), screenB);
		QCOMPARE(fakeWindow(calculator->hwnd()).frame, QRect(1940, 20, 1880, 1040));

		// With focus-follows-mouse off, crossing onto B does nothing; the
		// foreground window on A keeps focus, so the next window opens on A.
		fakeDesktop.cursor = QPoint(2000, 150);
		QVERIFY(!fakeDesktop.focus.cursorEntered(screenB, false));
		QCOMPARE(fakeDesktop.focus.screen(), screenA);
		auto* viewer = add(2);
		fakeWindow(viewer->hwnd()).monitor = 0;
		emit WindowTracker::instance()->windowAdded(viewer);
		manager->sync();

		auto& view = manager->managed.at(viewer);
		QVERIFY(view.layout != nullptr);
		QCOMPARE(view.layout->screen.data(), screenA);
		QCOMPARE(fakeWindow(viewer->hwnd()).frame, QRect(20, 20, 1880, 1040));

		// The mouse hook's notification hasn't reached the GUI, so cached
		// focus still points to A. Sample the pointer at window admission.
		fakeDesktop.focusFollowsMouse = true;
		QCOMPARE(fakeDesktop.focus.screen(), screenA);
		auto* editor = add(3);
		fakeWindow(editor->hwnd()).monitor = 0;
		emit WindowTracker::instance()->windowAdded(editor);
		manager->sync();
		QCOMPARE(manager->managed.at(editor).layout->screen.data(), screenB);

		// A click always moves focus, even with focus-follows-mouse off.
		fakeDesktop.focusFollowsMouse = false;
		QVERIFY(fakeDesktop.focus.activeWindow(screenB));
		QVERIFY(fakeDesktop.focus.clicked(screenA));
		auto* terminal = add(4);
		fakeWindow(terminal->hwnd()).monitor = 0;
		emit WindowTracker::instance()->windowAdded(terminal);
		manager->sync();
		QCOMPARE(manager->managed.at(terminal).layout->screen.data(), screenA);

		manager->setEnabled(false);
		QWindowSystemInterface::handleScreenRemoved(platform);
		QWindowSystemInterface::flushWindowSystemEvents();
	}

	void focusedMonitorFollowsOnlyRealWindowChanges_data() {
		QTest::addColumn<int>("event");
		QTest::addColumn<bool>("click");
		QTest::addColumn<bool>("switchWindow");
		QTest::newRow("title-after-cursor-crossing") << 0 << false << false;
		QTest::newRow("duplicate-foreground-after-cursor-crossing") << 1 << false << false;
		QTest::newRow("same-app-restored-after-panel") << 1 << true << false;
		QTest::newRow("different-window-activated") << 2 << false << true;
		QTest::newRow("different-app-restored-after-panel") << 2 << true << true;
	}

	// A title notification or a foreground event for the already-active app must
	// not undo a later cursor crossing/click. A real switch, even to another app
	// on the same screen as the previous app, must still move monitor focus and
	// new-window placement.
	void focusedMonitorFollowsOnlyRealWindowChanges() {
		QFETCH(int, event);
		QFETCH(bool, click);
		QFETCH(bool, switchWindow);
		auto* platform = new FakeScreen(QRect(1920, 0, 1920, 1080));
		QWindowSystemInterface::handleScreenAdded(platform);
		QWindowSystemInterface::flushWindowSystemEvents();
		auto* screenA = QGuiApplication::primaryScreen();
		auto* screenB = platform->screen();
		QVERIFY(screenB != nullptr);

		fakeDesktop.monitors = {
		    {{0, 0, 1920, 1080}, {0, 0, 1920, 1080}, true},
		    {{1920, 0, 1920, 1080}, {1920, 0, 1920, 1080}, true}};
		fakeDesktop.screens = {screenA, screenB};

		auto* app = add(1);
		fakeWindow(app->hwnd()).monitor = 1;
		fakeDesktop.active = app->hwnd();
		enable();

		// The same wiring the Hyprland compatibility layer uses.
		QObject scope;
		int activeChanges = 0;
		connect(WindowTracker::instance(), &WindowTracker::activeWindowChanged, &scope, [&]() { activeChanges++; });
		auto follow = [](TrackedWindow* window) {
			(void) fakeDesktop.focus.activeWindow(window->screen());
		};
		followActiveWindow(WindowTracker::instance(), &scope, follow);

		QVERIFY(fakeDesktop.focus.activeWindow(screenB));

		if (click) {
			QVERIFY(fakeDesktop.focus.clicked(screenA));
		} else {
			QVERIFY(fakeDesktop.focus.cursorEntered(screenA, true));
		}
		QCOMPARE(fakeDesktop.focus.screen(), screenA);

		switch (event) {
		case 0: emit app->titleChanged(); break;
		case 1: WindowTracker::instance()->deliverForegroundEvent(app->hwnd()); break;
		case 2: {
			auto* other = add(2);
			fakeWindow(other->hwnd()).monitor = 1;
			WindowTracker::instance()->deliverForegroundEvent(other->hwnd());
			break;
		}
		}
		QCOMPARE(activeChanges, switchWindow ? 1 : 0);
		QCOMPARE(fakeDesktop.focus.screen(), switchWindow ? screenB : screenA);

		auto* next = add(3);
		fakeWindow(next->hwnd()).monitor = 0; // Windows opened it on A.
		emit WindowTracker::instance()->windowAdded(next);
		manager->sync();
		QCOMPARE(manager->managed.at(next).layout->screen.data(), switchWindow ? screenB : screenA);

		manager->setEnabled(false);
		QWindowSystemInterface::handleScreenRemoved(platform);
		QWindowSystemInterface::flushWindowSystemEvents();
	}

	void placeholderDesktopLayoutStaysAliveAcrossSyncs() {
		auto* a = add(1);
		auto* b = add(2);
		enable();

		QCOMPARE(manager->managed.size(), std::size_t(2));
		QCOMPARE(manager->layouts.size(), std::size_t(1));
		auto* layout = manager->managed.at(a).layout;
		QVERIFY(layout != nullptr);
		QVERIFY(IsEqualGUID(layout->desktop, GUID {}));
		QVERIFY(manager->layoutAlive(layout));
		QCOMPARE(manager->managed.at(b).layout, layout);
		QCOMPARE(layout->tree->ids().length(), qsizetype(2));
		QCOMPARE(manager->telemetry()->managedCount(), 2);

		// The initial apply reached the placement seam for both windows.
		auto movesA = fakeWindow(a->hwnd()).moves;
		auto movesB = fakeWindow(b->hwnd()).moves;
		QVERIFY(movesA > 0);
		QVERIFY(movesB > 0);

		// Repeated syncs must not erase the placeholder layout and re-insert the
		// windows into a fresh one every tick.
		for (auto i = 0; i < 5; i++) {
			QVERIFY(QMetaObject::invokeMethod(&manager->syncTimer, "timeout", Qt::DirectConnection));
			QCOMPARE(manager->layouts.size(), std::size_t(1));
			QVERIFY(manager->layoutAlive(layout));
			QCOMPARE(manager->managed.at(a).layout, layout);
			QCOMPARE(manager->managed.at(b).layout, layout);
			QCOMPARE(layout->tree->ids().length(), qsizetype(2));
		}

		// The layout stayed alive, so no extra placements were triggered.
		QCOMPARE(fakeWindow(a->hwnd()).moves, movesA);
		QCOMPARE(fakeWindow(b->hwnd()).moves, movesB);
	}

	void refusalRollsBack() {
		auto* a = add(1);
		fakeDesktop.mutexHeld = true;
		QSignalSpy refused(manager->telemetry(), &tiling::TilingTelemetry::enableRefused);
		QSignalSpy enabled(manager, &TilingManager::enabledChanged);
		bool callbackEnabled = true;
		connect(manager->telemetry(), &tiling::TilingTelemetry::enableRefused, this, [&]() {
			callbackEnabled = manager->enabled();
			manager->setEnabled(false);
		});
		manager->setEnabled(true);
		QVERIFY(!manager->enabled());
		QVERIFY(manager->managed.empty());
		QVERIFY(!fakeDesktop.mutexOpen);
		QCOMPARE(fakeWindow(a->hwnd()).moves, 0);
		QCOMPARE(refused.count(), 0);
		drain();
		QCOMPARE(refused.count(), 1);
		QVERIFY(!callbackEnabled);
		QCOMPARE(enabled.count(), 0);
		fakeDesktop.mutexHeld = false;
		enable();
		QVERIFY(manager->enabled());
		QVERIFY(manager->telemetry()->lastError().isEmpty());
		QVERIFY(fakeWindow(a->hwnd()).moves > 0);
	}

	void overridesRespectHostAndIncluded() {
		auto* host = add(1);
		auto* other = add(2, QStringLiteral("other"));
		auto* editor = add(3);
		fakeWindow(host->hwnd()).own = true;
		manager->setIncluded({QStringLiteral("editor")});
		enable();
		for (auto* window: {host, other}) {
			manager->setFloating(window, false, false); // settiled
			manager->sync();
			QVERIFY(!manager->isTiled(window));
			manager->setFloating(window, false, true); // togglefloating
			manager->sync();
			QVERIFY(!manager->isTiled(window));
			QCOMPARE(fakeWindow(window->hwnd()).moves, 0);
		}
		QVERIFY(manager->isTiled(editor));
	}

	void floatingDetailedDistinguishesScopeExclusionFromNoop() {
		auto* outside = add(1, QStringLiteral("other"));
		auto* inside = add(2);
		manager->setIncluded({QStringLiteral("editor")});
		enable();

		QVERIFY(manager->isTiled(inside));
		QVERIFY(!manager->isTiled(outside));
		QCOMPARE(
		    manager->setFloatingDetailed(outside, false, false), FloatingChangeResult::ScopeExcluded
		);
		QCOMPARE(
		    manager->setFloatingDetailed(outside, false, true), FloatingChangeResult::ScopeExcluded
		);
		QVERIFY(!manager->isTiled(outside));

		QCOMPARE(manager->setFloatingDetailed(inside, true, false), FloatingChangeResult::Changed);
		manager->sync();
		QVERIFY(!manager->isTiled(inside));
		QCOMPARE(manager->setFloatingDetailed(inside, true, false), FloatingChangeResult::Noop);
		QVERIFY(!manager->isTiled(inside));
	}

	void satisfiedTileWhilePlacementIsSuspendedIsNoop_data() {
		QTest::addColumn<QString>("state");
		QTest::newRow("maximized") << QStringLiteral("maximized");
		QTest::newRow("minimized") << QStringLiteral("minimized");
	}

	void satisfiedTileWhilePlacementIsSuspendedIsNoop() {
		QFETCH(QString, state);
		auto* window = add(1);
		enable();
		QCOMPARE(manager->setFloatingDetailed(window, true, false), FloatingChangeResult::Changed);
		manager->sync();
		QCOMPARE(manager->setFloatingDetailed(window, false, false), FloatingChangeResult::Changed);
		manager->sync();
		QVERIFY(manager->isTiled(window));

		auto& native = fakeWindow(window->hwnd());
		if (state == "maximized") {
			native.maximized = true;
			emit window->maximizedChanged();
		} else {
			native.minimized = true;
			emit window->minimizedChanged();
		}
		manager->sync();
		QVERIFY(manager->isTiled(window));

		QCOMPARE(manager->setFloatingDetailed(window, false, false), FloatingChangeResult::Noop);
	}

	void autoTiledWindowSettiledWhileSuspendedIsNotDeferred_data() {
		QTest::addColumn<QString>("state");
		QTest::newRow("maximized") << QStringLiteral("maximized");
		QTest::newRow("minimized") << QStringLiteral("minimized");
	}

	void autoTiledWindowSettiledWhileSuspendedIsNotDeferred() {
		QFETCH(QString, state);
		auto* window = add(1);
		enable();
		QVERIFY(manager->isTiled(window));

		auto& native = fakeWindow(window->hwnd());
		if (state == "maximized") {
			native.maximized = true;
			emit window->maximizedChanged();
		} else {
			native.minimized = true;
			emit window->minimizedChanged();
		}
		manager->sync();
		QVERIFY(manager->isTiled(window));

		QCOMPARE(manager->setFloatingDetailed(window, false, false), FloatingChangeResult::Changed);
		QCOMPARE(manager->setFloatingDetailed(window, false, false), FloatingChangeResult::Noop);
	}

	void tileRequestWithoutDesktopOrMonitorFails_data() {
		QTest::addColumn<QString>("missing");
		QTest::newRow("no desktop") << QStringLiteral("desktop");
		QTest::newRow("out of range desktop") << QStringLiteral("out-of-range-desktop");
		QTest::newRow("no monitor") << QStringLiteral("monitor");
	}

	void tileRequestWithoutDesktopOrMonitorFails() {
		QFETCH(QString, missing);
		auto* window = add(1);
		if (missing == "desktop") {
			fakeWindow(window->hwnd()).desktop = -1;
			enable();
		} else if (missing == "out-of-range-desktop") {
			enable();
			QVERIFY(manager->setFloating(window, true, false));
			manager->sync();
			fakeWindow(window->hwnd()).desktop = manager->desktops->count();
		} else {
			fakeDesktop.screens = {QGuiApplication::primaryScreen(), nullptr};
			fakeWindow(window->hwnd()).monitor = 1;
			enable();
		}
		QVERIFY(!manager->isTiled(window));

		QCOMPARE(manager->setFloatingDetailed(window, false, false), FloatingChangeResult::Failed);
		QCOMPARE(manager->setFloatingDetailed(window, false, true), FloatingChangeResult::Failed);
		QVERIFY(!manager->isTiled(window));
	}

	void deferredTileWhilePlacementIsSuspended_data() {
		QTest::addColumn<QString>("state");
		QTest::newRow("maximized") << QStringLiteral("maximized");
		QTest::newRow("minimized") << QStringLiteral("minimized");
	}

	void deferredTileWhilePlacementIsSuspended() {
		QFETCH(QString, state);
		auto* window = add(1);
		enable();
		QVERIFY(manager->setFloating(window, true, false));
		manager->sync();
		QVERIFY(!manager->isTiled(window));

		auto& native = fakeWindow(window->hwnd());
		if (state == "maximized") {
			native.maximized = true;
			emit window->maximizedChanged();
		} else {
			native.minimized = true;
			emit window->minimizedChanged();
		}
		manager->sync();

		QCOMPARE(
		    manager->setFloatingDetailed(window, false, false), FloatingChangeResult::Deferred
		);
		manager->sync();
		QVERIFY(!manager->isTiled(window));

		if (state == "maximized") {
			native.maximized = false;
			emit window->maximizedChanged();
		} else {
			native.minimized = false;
			emit window->minimizedChanged();
		}
		manager->sync();
		QVERIFY(manager->isTiled(window));
		QCOMPARE(manager->setFloatingDetailed(window, false, false), FloatingChangeResult::Noop);
	}

	void narrowedIncludedRemovesForcedTile() {
		auto* a = add(1);
		auto* b = add(2, QStringLiteral("terminal"));
		auto original = fakeWindow(b->hwnd()).frame;
		enable();
		manager->setFloating(b, false, false);
		manager->sync();
		manager->setIncluded({QStringLiteral("editor")});
		manager->sync();
		QVERIFY(manager->isTiled(a));
		QVERIFY(!manager->isTiled(b));
		QCOMPARE(fakeWindow(b->hwnd()).frame, original);
		QCOMPARE(manager->telemetry()->managedCount(), 1);
	}

	void legacyStyleOverrideAndStagedExclusion() {
		auto* a = add(1);
		fakeWindow(a->hwnd()).style = 0;
		manager->setExcluded({QStringLiteral("editor")});
		enable();
		QVERIFY(!manager->isTiled(a));
		manager->setFloating(a, false, false);
		manager->sync();
		QVERIFY(manager->isTiled(a)); // Legacy explicit style/exclusion override.
		manager->setIncluded({QStringLiteral("*")});
		manager->sync();
		QVERIFY(!manager->isTiled(a)); // Staged exclusions win.
	}

	void browserFullscreenRetainsTile_data() {
		QTest::addColumn<bool>("topmost");
		QTest::newRow("borderless") << false;
		QTest::newRow("borderless-topmost") << true;
	}

	void browserFullscreenRetainsTile() {
		QFETCH(bool, topmost);
		auto* browser = add(1, QStringLiteral("dia"));
		manager->setIncluded({QStringLiteral("exe:*")});
		enable();
		auto& native = fakeWindow(browser->hwnd());
		const auto tile = native.frame;
		auto* layout = manager->managed.at(browser).layout;
		native.frame = fakeDesktop.monitors.first().monitor;
		native.fullscreen = true;
		native.style &= ~WS_THICKFRAME;
		if (topmost) native.exStyle |= WS_EX_TOPMOST;
		const auto fullscreenFrame = native.frame;
		const auto moves = native.moves;
		emit browser->fullscreenChanged();
		emit browser->rectChanged();
		manager->sync();
		manager->verify();
		fakeDesktop.now += 2000;
		manager->onDeadline();
		QCOMPARE(native.frame, fullscreenFrame);
		QCOMPARE(native.moves, moves);
		QCOMPARE(manager->managed.at(browser).layout, layout);
		QCOMPARE(manager->stateOf(manager->managed.at(browser)), TilingManager::State::Suspended);
		// AppBar work-area changes must not resize the fullscreen browser.
		fakeDesktop.monitors.first().work.adjust(60, 10, -10, -10);
		manager->markLayout(layout);
		manager->sync();
		QCOMPARE(native.moves, moves);
		native.style |= WS_THICKFRAME;
		native.exStyle &= ~WS_EX_TOPMOST;
		native.fullscreen = false;
		native.frame = tile;
		emit browser->fullscreenChanged();
		emit browser->rectChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(manager->managed.at(browser)), TilingManager::State::Tiled);
		QCOMPARE(native.frame, QRect(80, 30, 1810, 1020));
	}

	void alreadyFullscreenBrowserIsNotResized() {
		auto* browser = add(1, QStringLiteral("dia"));
		auto& native = fakeWindow(browser->hwnd());
		native.frame = fakeDesktop.monitors.first().monitor;
		native.fullscreen = true;
		native.style = 0;
		enable();
		QCOMPARE(native.moves, 0);
		QVERIFY(!manager->isTiled(browser));
		native.style = WS_THICKFRAME;
		native.fullscreen = false;
		native.frame = QRect(100, 100, 800, 600);
		emit browser->fullscreenChanged();
		manager->sync();
		QVERIFY(manager->isTiled(browser));
		QCOMPARE(native.frame, QRect(20, 20, 1880, 1040));
	}

	void appCloakedWindowReleasesAndRestoresTile() {
		auto* app = add(1, QStringLiteral("dia"));
		auto* other = add(2);
		enable();

		auto& native = fakeWindow(app->hwnd());
		auto& otherNative = fakeWindow(other->hwnd());
		auto& m = manager->managed.at(app);
		const auto tile = native.frame;
		const auto otherTile = otherNative.frame;
		QCOMPARE(manager->stateOf(m), TilingManager::State::Tiled);

		// An app cloak is not a virtual desktop: the window must stop
		// reserving space and leave the workspace/task models, like a minimize.
		native.cloak = FakeWindow::Cloak::App;
		manager->markWindow(app);
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Hidden);
		QVERIFY(app->hidden());
		QVERIFY(app->appCloaked());
		QCOMPARE(native.frame, tile);
		QVERIFY(otherNative.frame != otherTile);

		const auto expanded = otherNative.frame;
		native.cloak = FakeWindow::Cloak::None;
		manager->markWindow(app);
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Tiled);
		QVERIFY(!app->hidden());
		QCOMPARE(native.frame, tile);
		QCOMPARE(otherNative.frame, otherTile);
		QVERIFY(expanded != otherTile);
	}

	void shellCloakedWindowKeepsTile() {
		auto* app = add(1, QStringLiteral("dia"));
		auto* other = add(2);
		enable();

		auto& native = fakeWindow(app->hwnd());
		auto& otherNative = fakeWindow(other->hwnd());
		auto& m = manager->managed.at(app);
		const auto tile = native.frame;
		const auto otherTile = otherNative.frame;

		// A shell cloak legitimately belongs to another virtual desktop and
		// keeps today's mapped/tiled behavior.
		native.cloak = FakeWindow::Cloak::Shell;
		manager->markWindow(app);
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Tiled);
		QVERIFY(app->cloaked());
		QVERIFY(!app->appCloaked());
		QVERIFY(!app->hidden());
		QCOMPARE(native.frame, tile);
		QCOMPARE(otherNative.frame, otherTile);
	}

	void appCloakedBorderlessFullscreenPreservesEpisode() {
		auto* app = add(1, QStringLiteral("dia"));
		enable();
		QVERIFY(manager->setFloating(app, false, false));
		manager->sync();

		auto& native = fakeWindow(app->hwnd());
		auto& m = manager->managed.at(app);
		native.frame = fakeDesktop.monitors.first().monitor;
		native.style = 0;
		app->refreshFullscreenEpisode();
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);
		QVERIFY(m.fullscreenSuspended);

		const auto fullscreenFrame = native.frame;
		const auto moves = native.moves;

		// Hiding a fullscreen window releases its reserved space, but keeps
		// the episode and latch. It is not a fullscreen exit.
		native.cloak = FakeWindow::Cloak::App;
		manager->markWindow(app);
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Hidden);
		QVERIFY(app->fullscreen());
		QVERIFY(app->appCloaked());
		QVERIFY(m.fullscreenSuspended);
		QVERIFY(!manager->exitedFullscreen(m));
		QCOMPARE(native.frame, fullscreenFrame);
		QCOMPARE(native.moves, moves);

		native.cloak = FakeWindow::Cloak::None;
		manager->markWindow(app);
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);
		QVERIFY(m.fullscreenSuspended);
		QCOMPARE(native.frame, fullscreenFrame);
		QCOMPARE(native.moves, moves);
	}

	void appCloakedFrameStyledFullscreenPreservesEpisode() {
		auto* app = add(1, QStringLiteral("dia"));
		enable();

		auto& native = fakeWindow(app->hwnd());
		auto& m = manager->managed.at(app);
		// Auto-tiled and still carrying its frame styles when it goes
		// fullscreen: the style-based exit check must not fire on a cloak.
		native.frame = fakeDesktop.monitors.first().monitor;
		native.exStyle |= WS_EX_TOPMOST;
		app->refreshFullscreenEpisode();
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);
		QVERIFY(m.fullscreenSuspended);

		const auto fullscreenFrame = native.frame;
		const auto moves = native.moves;

		native.cloak = FakeWindow::Cloak::App;
		manager->markWindow(app);
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Hidden);
		QVERIFY(app->fullscreen());
		QVERIFY(m.fullscreenSuspended);
		QVERIFY(!manager->exitedFullscreen(m));
		QCOMPARE(native.frame, fullscreenFrame);
		QCOMPARE(native.moves, moves);

		native.cloak = FakeWindow::Cloak::None;
		manager->markWindow(app);
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);
		QVERIFY(m.fullscreenSuspended);
		QCOMPARE(native.frame, fullscreenFrame);
		QCOMPARE(native.moves, moves);
	}

	void fullscreenExitWaitsForTransientFloatStyle() {
		auto* browser = add(1, QStringLiteral("dia"));
		enable();
		auto& native = fakeWindow(browser->hwnd());
		auto* layout = manager->managed.at(browser).layout;
		const auto tile = native.frame;
		native.fullscreen = true;
		native.frame = fakeDesktop.monitors.first().monitor;
		native.style = 0;
		emit browser->fullscreenChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(manager->managed.at(browser)), TilingManager::State::Suspended);

		// Dia has restored its normal geometry and thick frame, but keeps
		// WS_EX_NOACTIVATE briefly after fullscreenChanged(false).
		native.fullscreen = false;
		native.style = WS_THICKFRAME;
		native.exStyle = WS_EX_NOACTIVATE;
		native.frame = tile.translated(2, -20);
		emit browser->fullscreenChanged();
		manager->sync();
		QCOMPARE(manager->managed.at(browser).layout, layout);
		QCOMPARE(manager->stateOf(manager->managed.at(browser)), TilingManager::State::Suspended);
		native.exStyle = 0;
		fakeDesktop.now += 300;
		manager->markWindow(browser);
		manager->sync();
		QCOMPARE(manager->managed.at(browser).layout, layout);
		QCOMPARE(native.frame, tile);
	}

	void exclusionDuringFullscreenReleasesTile() {
		auto* browser = add(1, QStringLiteral("dia"));
		auto* other = add(2);
		enable();
		auto& native = fakeWindow(browser->hwnd());
		native.fullscreen = true;
		native.frame = fakeDesktop.monitors.first().monitor;
		native.style &= ~WS_THICKFRAME;
		const auto fullscreenFrame = native.frame;
		const auto moves = native.moves;
		emit browser->fullscreenChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(manager->managed.at(browser)), TilingManager::State::Suspended);
		manager->setExcluded({QStringLiteral("dia")});
		manager->sync();
		QVERIFY(!manager->isTiled(browser));
		QVERIFY(manager->isTiled(other));
		QCOMPARE(native.frame, fullscreenFrame);
		QCOMPARE(native.moves, moves);
	}

	void persistentFloatStyleAfterFullscreenStillFloats() {
		auto* browser = add(1, QStringLiteral("dia"));
		enable();
		auto& native = fakeWindow(browser->hwnd());
		native.fullscreen = true;
		native.frame = fakeDesktop.monitors.first().monitor;
		emit browser->fullscreenChanged();
		manager->sync();
		native.fullscreen = false;
		native.exStyle = WS_EX_NOACTIVATE;
		native.frame = QRect(100, 100, 600, 400);
		emit browser->fullscreenChanged();
		manager->sync();
		QVERIFY(manager->isTiled(browser));
		fakeDesktop.now += 300;
		manager->markWindow(browser);
		manager->sync();
		QVERIFY(!manager->isTiled(browser));
	}

	void monitorSizedTileStillRetilesAfterWorkAreaChange() {
		auto* window = add(1);
		manager->setGapsOut(0);
		manager->setSingleWindowGapsOut(0);
		enable();
		auto& native = fakeWindow(window->hwnd());
		QCOMPARE(native.frame, fakeDesktop.monitors.first().monitor);
		// The tracker also calls an ordinary monitor-sized tile fullscreen.
		native.fullscreen = true;
		fakeDesktop.monitors.first().work.adjust(60, 0, 0, 0);
		manager->markLayout(manager->managed.at(window).layout);
		manager->sync();
		QCOMPARE(native.frame, QRect(60, 0, 1860, 1080));
	}

	// A fullscreen window keeps its slot. The neighbour must keep exactly the
	// tile it had before: suspended windows still occupy space, so the layout
	// may not fall back to the single-window gaps and reflow on both edges of
	// the transition. The same relayout also models a virtual-desktop switch,
	// which marks every window and layout dirty without moving any window.
	void fullscreenNeighbourKeepsItsTile() {
		auto* full = add(1, QStringLiteral("dia"));
		auto* other = add(2);
		enable();
		auto& native = fakeWindow(full->hwnd());
		const auto fullTile = native.frame;
		const auto otherTile = fakeWindow(other->hwnd()).frame;
		QVERIFY(fullTile != otherTile);

		native.fullscreen = true;
		native.frame = fakeDesktop.monitors.first().monitor;
		native.style &= ~WS_THICKFRAME;
		const auto fullscreenFrame = native.frame;
		const auto moves = native.moves;
		emit full->fullscreenChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(manager->managed.at(full)), TilingManager::State::Suspended);
		QCOMPARE(native.frame, fullscreenFrame);
		QCOMPARE(native.moves, moves);
		QCOMPARE(fakeWindow(other->hwnd()).frame, otherTile);

		manager->markAll();
		manager->sync();
		QCOMPARE(native.frame, fullscreenFrame);
		QCOMPARE(fakeWindow(other->hwnd()).frame, otherTile);

		native.fullscreen = false;
		native.style |= WS_THICKFRAME;
		native.frame = fullTile;
		emit full->fullscreenChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(manager->managed.at(full)), TilingManager::State::Tiled);
		QCOMPARE(native.frame, fullTile);
		QCOMPARE(fakeWindow(other->hwnd()).frame, otherTile);
	}

	// Maximizing is not fullscreen, but a browser can add WS_EX_TOPMOST or
	// WS_EX_NOACTIVATE to its frame while maximizing. Floating it on that
	// transient style would restore the pre-tiling rectangle over the maximize.
	void maximizedWindowKeepsSlotAgainstTransientFloatStyle() {
		auto* browser = add(1, QStringLiteral("dia"));
		enable();
		auto& native = fakeWindow(browser->hwnd());
		auto& m = manager->managed.at(browser);
		const auto tile = native.frame;
		const auto moves = native.moves;

		native.maximized = true;
		native.exStyle = WS_EX_TOPMOST;
		emit browser->maximizedChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);
		QVERIFY(manager->isTiled(browser));
		QCOMPARE(native.frame, tile);
		QCOMPARE(native.moves, moves);

		native.maximized = false;
		native.exStyle = 0;
		emit browser->maximizedChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Tiled);
		QCOMPARE(native.frame, tile);
	}

	// Reviewer probe: minimizing is not evidence that a fullscreen application
	// exited. The tracker reports fullscreen=false whenever IsIconic is set, so
	// the tiler must keep the suspension and must not resize a borderless
	// application that is restored from the taskbar still in fullscreen.
	void newFullscreenEpisodeRecordsItsOwnStyle_data() {
		QTest::addColumn<bool>("explicitTile");
		QTest::newRow("automatic") << false;
		QTest::newRow("explicit") << true;
	}

	void newFullscreenEpisodeRecordsItsOwnStyle() {
		QFETCH(bool, explicitTile);
		auto* app = add(1);
		auto* neighbour = add(2);
		enable();
		if (explicitTile) {
			QVERIFY(manager->setFloating(app, false, false));
			manager->sync();
		}
		auto& native = fakeWindow(app->hwnd());
		auto& m = manager->managed.at(app);
		const auto otherTile = fakeWindow(neighbour->hwnd()).frame;
		native.fullscreen = true;
		native.frame = fakeDesktop.monitors.first().monitor;
		native.style = 0;
		app->refreshState();
		emit app->fullscreenChanged();
		manager->sync();
		QVERIFY(m.fullscreenStyleValid);
		QVERIFY(m.fullscreenSuspended);

		// A genuine geometry-confirmed exit, held by the Dia-style grace.
		native.fullscreen = false;
		native.frame = QRect(100, 100, 800, 600);
		native.style = WS_CAPTION | WS_THICKFRAME;
		native.exStyle = WS_EX_NOACTIVATE;
		app->refreshState();
		emit app->fullscreenChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);

		// A distinct entry keeps its frame style. It must snapshot this entry,
		// rather than interpreting the previous episode's missing bits as exit.
		native.fullscreen = true;
		native.frame = fakeDesktop.monitors.first().monitor;
		native.exStyle = 0;
		const auto moves = native.moves;
		app->refreshState();
		emit app->fullscreenChanged();
		manager->sync();
		QCOMPARE(native.moves, moves);
		QCOMPARE(native.frame, fakeDesktop.monitors.first().monitor);
		QCOMPARE(fakeWindow(neighbour->hwnd()).frame, otherTile);
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);
	}

	void fullscreenKeepingCaptionAndFrameStaysSuspended() {
		auto* app = add(1);
		enable();
		auto& native = fakeWindow(app->hwnd());
		native.fullscreen = true;
		native.style = WS_CAPTION | WS_THICKFRAME;
		native.frame = fakeDesktop.monitors.first().monitor;
		const auto moves = native.moves;
		app->refreshState();
		emit app->fullscreenChanged();
		manager->sync();
		for (int i = 0; i < 100; i++) {
			app->refreshState();
			manager->sync();
		}
		QCOMPARE(native.moves, moves);
		QCOMPARE(native.frame, fakeDesktop.monitors.first().monitor);
		QCOMPARE(manager->stateOf(manager->managed.at(app)), TilingManager::State::Suspended);
	}

	void styleExitRechecksDoNotRearmGrace() {
		auto* app = add(1);
		enable();
		auto& native = fakeWindow(app->hwnd());
		auto& m = manager->managed.at(app);
		native.fullscreen = true;
		native.style = 0;
		native.frame = fakeDesktop.monitors.first().monitor;
		app->refreshState();
		emit app->fullscreenChanged();
		manager->sync();
		native.style = WS_CAPTION | WS_THICKFRAME;
		native.exStyle = WS_EX_NOACTIVATE;
		app->refreshState();
		manager->sync();
		const auto deadline = m.fullscreenRecoveryUntil;
		QVERIFY(manager->exitedFullscreen(m));
		// Exactly the work done by the scheduled 120 ms recheck.
		for (int i = 0; i < 10; i++) {
			fakeDesktop.now += 120;
			manager->markWindow(app);
			manager->sync();
		}
		QCOMPARE(m.fullscreenRecoveryUntil, deadline);
	}

	void reviewMinimizeDoesNotImplyFullscreenExit() {
		auto* app = add(1);
		enable();
		QVERIFY(manager->setFloating(app, false, false));
		manager->sync();
		auto& native = fakeWindow(app->hwnd());
		const auto monitor = fakeDesktop.monitors.first().monitor;
		native.frame = monitor;
		native.fullscreen = true;
		native.style &= ~WS_THICKFRAME;
		app->refreshState();
		emit app->fullscreenChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(manager->managed.at(app)), TilingManager::State::Suspended);

		native.minimized = true;
		native.fullscreen = false;
		manager->markWindow(app);
		manager->sync();
		QCOMPARE(manager->stateOf(manager->managed.at(app)), TilingManager::State::Hidden);

		// Restored after the grace period, still fullscreen.
		fakeDesktop.now += 1000;
		native.minimized = false;
		native.fullscreen = true;
		const auto moves = native.moves;
		manager->markWindow(app);
		manager->sync();
		QCOMPARE(native.moves, moves);
		QCOMPARE(native.frame, monitor);
		QCOMPARE(manager->stateOf(manager->managed.at(app)), TilingManager::State::Suspended);
	}

	// Reviewer probe (round 2): the original minimize-on-exit regression. The
	// application restores its normal frame style, then minimizes before it
	// restores its rectangle, so Windows later restores the monitor-sized
	// rectangle. Regaining WS_THICKFRAME confirms the exit even though geometry
	// still looks fullscreen, and the window returns to its exact tile.
	void reviewOriginalMonitorSizedExitIntoMinimize() {
		auto* browser = add(1, QStringLiteral("dia"));
		enable();
		auto& native = fakeWindow(browser->hwnd());
		auto& m = manager->managed.at(browser);
		const auto tile = native.frame;

		native.fullscreen = true;
		native.frame = fakeDesktop.monitors.first().monitor;
		native.style &= ~WS_THICKFRAME;
		emit browser->fullscreenChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);

		// Normal style restored, minimized before restoring the rectangle.
		native.fullscreen = false;
		native.minimized = true;
		native.style |= WS_THICKFRAME;
		native.normal = native.frame;
		emit browser->fullscreenChanged();
		emit browser->minimizedChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Hidden);
		QCOMPARE(native.frame, fakeDesktop.monitors.first().monitor);

		// The restore keeps the fullscreen-era rectangle; the frame style is
		// the only evidence that the application left fullscreen.
		native.minimized = false;
		native.fullscreen = true;
		emit browser->minimizedChanged();
		emit browser->fullscreenChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);
		fakeDesktop.now += 120;
		manager->markWindow(browser);
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Tiled);
		QCOMPARE(native.frame, tile);
	}

	// A style-confirmed exit works without a minimize: the rect is still
	// monitor sized, but the application regained its frame.
	void reviewStyleRegainedExitWithMonitorSizedRect() {
		auto* app = add(1);
		enable();
		auto& native = fakeWindow(app->hwnd());
		auto& m = manager->managed.at(app);
		const auto tile = native.frame;

		native.fullscreen = true;
		native.frame = fakeDesktop.monitors.first().monitor;
		native.style &= ~WS_THICKFRAME;
		app->refreshState();
		emit app->fullscreenChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);

		native.style |= WS_THICKFRAME;
		app->refreshState();
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);
		fakeDesktop.now += 120;
		manager->markWindow(app);
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Tiled);
		QCOMPARE(native.frame, tile);
	}

	// A minimize-restore that did not regain the frame bits is still
	// fullscreen: geometry and style both say so, and nothing is resized.
	void reviewMinimizedRestoreStillFullscreenStaysSuspended() {
		auto* app = add(1);
		enable();
		auto& native = fakeWindow(app->hwnd());
		native.fullscreen = true;
		native.frame = fakeDesktop.monitors.first().monitor;
		native.style &= ~WS_THICKFRAME;
		manager->markWindow(app);
		manager->sync();
		QCOMPARE(manager->stateOf(manager->managed.at(app)), TilingManager::State::Suspended);

		native.fullscreen = false;
		native.minimized = true;
		manager->markWindow(app);
		manager->sync();
		QCOMPARE(manager->stateOf(manager->managed.at(app)), TilingManager::State::Hidden);

		fakeDesktop.now += 1000;
		native.minimized = false;
		native.fullscreen = true;
		const auto moves = native.moves;
		manager->markWindow(app);
		manager->sync();
		QCOMPARE(native.moves, moves);
		QCOMPARE(native.frame, fakeDesktop.monitors.first().monitor);
		QCOMPARE(manager->stateOf(manager->managed.at(app)), TilingManager::State::Suspended);
	}

	// A real exit that happens to coincide with a minimize restores a smaller
	// normal rectangle; the window then returns to its exact tile.
	void fullscreenExitIntoMinimizeRetilesOnRestore() {
		auto* browser = add(1, QStringLiteral("dia"));
		enable();
		auto& native = fakeWindow(browser->hwnd());
		auto& m = manager->managed.at(browser);
		const auto tile = native.frame;

		native.fullscreen = true;
		native.frame = fakeDesktop.monitors.first().monitor;
		native.style &= ~WS_THICKFRAME;
		emit browser->fullscreenChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);

		// The application exits fullscreen, restores its normal placement, and
		// minimizes before the next refresh.
		native.fullscreen = false;
		native.minimized = true;
		native.style |= WS_THICKFRAME;
		native.frame = tile.translated(120, 80);
		emit browser->fullscreenChanged();
		emit browser->minimizedChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Hidden);

		native.minimized = false;
		emit browser->minimizedChanged();
		manager->sync();
		QVERIFY(manager->isTiled(browser));
		QCOMPARE(manager->stateOf(m), TilingManager::State::Tiled);
		QCOMPARE(native.frame, tile);
	}

	// A tiled game can enter fullscreen before the tracker's monitor-sized
	// check passes: it may size itself to the work area, or the desktop may
	// already report a different display mode. Its floating style must not
	// float it out and restore the pre-tiling rectangle over it.
	void borderlessWorkAreaSizedGameKeepsTile() {
		fakeDesktop.monitors.first().work = {0, 0, 1920, 1040};
		auto* game = add(1, QStringLiteral("game"));
		enable();
		auto& native = fakeWindow(game->hwnd());
		auto& m = manager->managed.at(game);
		const auto tile = native.frame;
		const auto moves = native.moves;

		native.style &= ~WS_THICKFRAME;
		native.exStyle = WS_EX_TOPMOST;
		native.frame = fakeDesktop.monitors.first().work;
		const auto fullscreenFrame = native.frame;
		QVERIFY(native.fullscreen == false);
		emit game->rectChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);
		QCOMPARE(native.frame, fullscreenFrame);
		QCOMPARE(native.moves, moves);

		native.style |= WS_THICKFRAME;
		native.exStyle = 0;
		native.frame = tile;
		emit game->rectChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Tiled);
		QCOMPARE(native.frame, tile);
	}

	// Negative monitor origins and mixed DPI keep the same physical tile. The
	// DPI scope reads and writes in physical pixels, so a virtualized window's
	// fullscreen frame must never be corrected.
	void fullscreenOnNegativeOriginMixedDpiMonitor() {
		fakeDesktop.monitors.clear();
		fakeDesktop.monitors.append({{-1920, -1080, 1920, 1080}, {-1900, -1060, 1880, 1040}, true});
		auto* full = add(1);
		auto* other = add(2);
		auto& fullNative = fakeWindow(full->hwnd());
		auto& otherNative = fakeWindow(other->hwnd());
		fullNative.frame.moveTopLeft({-1820, -980});
		otherNative.frame.moveTopLeft({-900, -520});
		otherNative.dpiAwareness = DPI_AWARENESS_UNAWARE;
		otherNative.dpiScale = 1.5;
		fakeDesktop.threadAwareness = DPI_AWARENESS_SYSTEM_AWARE;
		enable();
		const auto fullTile = fullNative.frame;
		const auto otherTile = otherNative.frame;
		const auto fullMoves = fullNative.moves;
		const auto otherMoves = otherNative.moves;

		fullNative.fullscreen = true;
		fullNative.frame = fakeDesktop.monitors.first().monitor;
		fullNative.style &= ~WS_THICKFRAME;
		emit full->fullscreenChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(manager->managed.at(full)), TilingManager::State::Suspended);
		QCOMPARE(fullNative.frame, fakeDesktop.monitors.first().monitor);
		QCOMPARE(fullNative.moves, fullMoves);
		QCOMPARE(otherNative.frame, otherTile);
		QCOMPARE(otherNative.moves, otherMoves);

		fullNative.fullscreen = false;
		fullNative.style |= WS_THICKFRAME;
		fullNative.frame = fullTile;
		emit full->fullscreenChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(manager->managed.at(full)), TilingManager::State::Tiled);
		QCOMPARE(fullNative.frame, fullTile);
		QCOMPARE(otherNative.frame, otherTile);
	}

	// Several fullscreen cycles inside the post-exit grace must not consume or
	// extend the deferral incorrectly. Once the style settles the window lands
	// on its old tile and the neighbour never moves.
	void rapidFullscreenCyclesInsideGraceKeepTile() {
		auto* browser = add(1, QStringLiteral("dia"));
		auto* other = add(2);
		enable();
		auto& native = fakeWindow(browser->hwnd());
		auto& m = manager->managed.at(browser);
		const auto tile = native.frame;
		const auto otherTile = fakeWindow(other->hwnd()).frame;

		for (auto i = 0; i < 3; i++) {
			native.fullscreen = true;
			native.frame = fakeDesktop.monitors.first().monitor;
			native.style &= ~WS_THICKFRAME;
			native.exStyle = WS_EX_NOACTIVATE;
			emit browser->fullscreenChanged();
			manager->sync();
			QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);

			native.fullscreen = false;
			native.style |= WS_THICKFRAME;
			native.exStyle = WS_EX_NOACTIVATE; // Transient style after the exit.
			native.frame = tile.translated(2, -20);
			emit browser->fullscreenChanged();
			manager->sync();
			QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);
			QCOMPARE(fakeWindow(other->hwnd()).frame, otherTile);
			fakeDesktop.now += 50;
		}

		native.exStyle = 0;
		native.frame = tile;
		fakeDesktop.now += 300;
		manager->markWindow(browser);
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Tiled);
		QCOMPARE(native.frame, tile);
		QCOMPARE(fakeWindow(other->hwnd()).frame, otherTile);
	}

	// Closing a window while it is fullscreen releases only that slot. A later
	// window that reuses the same HWND starts with no stale fullscreen or
	// layout state.
	void closedFullscreenWindowReleasesOnlyItsSlot() {
		auto* gone = add(1, QStringLiteral("dia"));
		auto* other = add(2);
		enable();
		const auto hwnd = gone->hwnd();
		auto& native = fakeWindow(hwnd);
		native.fullscreen = true;
		native.frame = fakeDesktop.monitors.first().monitor;
		native.style &= ~WS_THICKFRAME;
		emit gone->fullscreenChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(manager->managed.at(gone)), TilingManager::State::Suspended);

		auto* layout = manager->managed.at(other).layout;
		manager->unmanage(gone);
		windows.removeOne(gone);
		delete gone;
		manager->markLayout(layout);
		manager->sync();
		QCOMPARE(fakeWindow(other->hwnd()).frame, QRect(20, 20, 1880, 1040));

		auto* reused = add(1, QStringLiteral("editor"));
		manager->manage(reused);
		manager->sync();
		QCOMPARE(manager->stateOf(manager->managed.at(reused)), TilingManager::State::Tiled);
		QVERIFY(manager->isTiled(reused));
		QCOMPARE(manager->managed.at(reused).layout, layout);
		const auto reusedFrame = fakeWindow(reused->hwnd()).frame;
		QVERIFY(reusedFrame != fakeDesktop.monitors.first().monitor);
		QVERIFY(fakeDesktop.monitors.first().work.contains(reusedFrame));
		QVERIFY(reusedFrame != fakeWindow(other->hwnd()).frame);
		auto& reusedNative = fakeWindow(reused->hwnd());
		QCOMPARE(reusedNative.fullscreen, false);
		QVERIFY(reusedNative.moves > 0);
	}

	// A new display mode changes the monitor rectangle while a window is
	// fullscreen. The window follows the mode, is never corrected, and returns
	// to the tile computed for the new work area.
	void monitorModeChangeWhileFullscreenKeepsTile() {
		auto* game = add(1, QStringLiteral("game"));
		enable();
		auto& native = fakeWindow(game->hwnd());
		auto& m = manager->managed.at(game);
		native.fullscreen = true;
		native.style &= ~WS_THICKFRAME;
		native.exStyle = WS_EX_TOPMOST;
		native.frame = fakeDesktop.monitors.first().monitor;
		emit game->fullscreenChanged();
		manager->sync();

		fakeDesktop.monitors.first() = {{0, 0, 1280, 720}, {0, 0, 1280, 720}, true};
		native.frame = fakeDesktop.monitors.first().monitor;
		const auto moves = native.moves;
		manager->onScreensChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);
		QCOMPARE(native.frame, QRect(0, 0, 1280, 720));
		QCOMPARE(native.moves, moves);

		native.fullscreen = false;
		native.style |= WS_THICKFRAME;
		native.exStyle = 0;
		native.frame = QRect(100, 100, 800, 600);
		emit game->fullscreenChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(m), TilingManager::State::Tiled);
		QCOMPARE(native.frame, QRect(20, 20, 1240, 680));
	}

	// The tracker's detection tolerance and its display-mode latch are a pure
	// seam: a borderless window may sit a pixel or two inside the monitor, and
	// a mode change can report a different monitor size than the window has
	// adopted.
	void fullscreenGeometryData_data() {
		QTest::addColumn<QRect>("frame");
		QTest::addColumn<QRect>("monitor");
		QTest::addColumn<bool>("minimized");
		QTest::addColumn<bool>("maximized");
		QTest::addColumn<QRect>("latchedFrame");
		QTest::addColumn<QRect>("latchedMonitor");
		QTest::addColumn<bool>("expected");

		const auto monitor = QRect(0, 0, 1920, 1080);
		const auto oldMode = QRect(0, 0, 1280, 720);
		QTest::newRow("exact")
		    << monitor << monitor << false << false << QRect() << QRect() << true;
		QTest::newRow("one-pixel-inset")
		    << QRect(1, 1, 1918, 1078) << monitor << false << false << QRect() << QRect() << true;
		QTest::newRow("three-pixel-inset")
		    << QRect(3, 3, 1914, 1074) << monitor << false << false << QRect() << QRect() << false;
		QTest::newRow("oversized")
		    << QRect(-8, -8, 1936, 1096) << monitor << false << false << QRect() << QRect() << true;
		QTest::newRow("minimized")
		    << monitor << monitor << true << false << QRect() << QRect() << false;
		QTest::newRow("maximized")
		    << monitor << monitor << false << true << QRect() << QRect() << false;
		QTest::newRow("negative-origin")
		    << QRect(-1920, -1080, 1920, 1080) << QRect(-1920, -1080, 1920, 1080) << false << false
		    << QRect() << QRect() << true;
		QTest::newRow("smaller-mode")
		    << oldMode << monitor << false << false << QRect() << QRect() << false;
		QTest::newRow("smaller-mode-latched")
		    << oldMode << monitor << false << false << oldMode << oldMode << true;
		QTest::newRow("smaller-mode-latched-changed-frame")
		    << QRect(0, 0, 1600, 900) << monitor << false << false << oldMode << oldMode << false;
		QTest::newRow("normal-rect-not-latched")
		    << QRect(100, 100, 800, 600) << monitor << false << false << oldMode << oldMode << false;
	}

	void fullscreenGeometryData() {
		QFETCH(QRect, frame);
		QFETCH(QRect, monitor);
		QFETCH(bool, minimized);
		QFETCH(bool, maximized);
		QFETCH(QRect, latchedFrame);
		QFETCH(QRect, latchedMonitor);
		QFETCH(bool, expected);

		auto latched = fullscreen_geometry::Latch();
		if (latchedFrame.isValid() && latchedMonitor.isValid()) {
			latched = {.frame = latchedFrame, .monitor = latchedMonitor, .monitorId = 1};
		}

		auto detection =
		    fullscreen_geometry::detect(minimized, maximized, frame, monitor, 1, latched);
		QCOMPARE(detection.fullscreen, expected);
	}

	// Reviewer probe (round 2): a 1280x720 fullscreen frame with a newly
	// reported 1920x1080 monitor is still fullscreen on every repeated refresh.
	// The latch must not be replaced by the uncovered monitor on the first one.
	void reviewModeLatchSurvivesRepeatedRefresh() {
		const auto oldMode = QRect(0, 0, 1280, 720);
		const auto newMode = QRect(0, 0, 1920, 1080);
		auto latch = fullscreen_geometry::Latch {.frame = oldMode, .monitor = oldMode, .monitorId = 1};
		for (auto refresh = 0; refresh < 3; refresh++) {
			auto detection = fullscreen_geometry::detect(false, false, oldMode, newMode, 1, latch);
			latch = detection.latch;
			QVERIFY2(detection.fullscreen, "An unchanged fullscreen frame must survive repeated mode-change refreshes");
			QCOMPARE(latch.frame, oldMode);
			QCOMPARE(latch.monitor, oldMode);
		}

		// Adopting the new mode moves the latch to the current monitor.
		auto adopted = fullscreen_geometry::detect(false, false, oldMode, newMode, 1, latch);
		QVERIFY(adopted.fullscreen);
		auto current = fullscreen_geometry::detect(false, false, newMode, newMode, 1, adopted.latch);
		QVERIFY(current.fullscreen);
		QCOMPARE(current.latch.frame, newMode);
		QCOMPARE(current.latch.monitor, newMode);
	}

	// Reviewer probe (round 2): an exit to a normal rectangle that happens to
	// cover the old fullscreen frame must clear the latch, not keep the window
	// fullscreen forever.
	void reviewLatchClearsOnDifferentNormalRect() {
		const auto oldMode = QRect(0, 0, 1280, 720);
		const auto newMode = QRect(0, 0, 1920, 1080);
		auto latch = fullscreen_geometry::Latch {.frame = oldMode, .monitor = oldMode, .monitorId = 1};
		for (auto i = 0; i < 4; i++) {
			auto detection = fullscreen_geometry::detect(false, false, oldMode, newMode, 1, latch);
			QVERIFY(detection.fullscreen);
			latch = detection.latch;
		}

		const auto normal = QRect(0, 0, 1600, 900);
		for (auto i = 0; i < 10; i++) {
			auto detection = fullscreen_geometry::detect(false, false, normal, newMode, 1, latch);
			QVERIFY2(!detection.fullscreen, "A changed normal rect must not retain the stale mode latch forever");
			QVERIFY(!detection.latch.isValid());
			latch = detection.latch;
		}
	}

	// The latch is tied to the exact frame and monitor: a window that moved to
	// another monitor, a maximized window and a different frame clear it, while
	// a minimize on the same monitor keeps it for the restore.
	void reviewLatchLifecycle() {
		const auto mode = QRect(0, 0, 1280, 720);
		const auto other = QRect(1280, 0, 1920, 1080);
		auto latch = fullscreen_geometry::Latch {.frame = mode, .monitor = mode, .monitorId = 1};

		auto moved = fullscreen_geometry::detect(false, false, QRect(1400, 100, 900, 600), other, 2, latch);
		QVERIFY(!moved.fullscreen);
		QVERIFY(!moved.latch.isValid());

		auto minimizedOther = fullscreen_geometry::detect(true, false, QRect(), other, 2, latch);
		QVERIFY(!minimizedOther.fullscreen);
		QVERIFY(!minimizedOther.latch.isValid());

		auto minimizedSame = fullscreen_geometry::detect(true, false, QRect(), mode, 1, latch);
		QVERIFY(!minimizedSame.fullscreen);
		QCOMPARE(minimizedSame.latch.frame, mode);
		QVERIFY(minimizedSame.latch.monitorId == 1);

		auto maximized = fullscreen_geometry::detect(false, true, mode, mode, 1, latch);
		QVERIFY(!maximized.fullscreen);
		QVERIFY(!maximized.latch.isValid());

		auto fresh = fullscreen_geometry::detect(false, false, mode, other, 2, fullscreen_geometry::Latch());
		QVERIFY(!fresh.fullscreen);
		QVERIFY(!fresh.latch.isValid());
	}

	void emptyIncludedKeepsAutomaticPolicyAndRestore() {
		auto* normal = add(1);
		auto original = fakeWindow(normal->hwnd()).frame;
		auto* tool = add(2);
		fakeWindow(tool->hwnd()).exStyle = WS_EX_TOOLWINDOW;
		auto* fixed = add(3);
		fakeWindow(fixed->hwnd()).style = 0;
		auto* dialog = add(4);
		fakeWindow(dialog->hwnd()).className = QStringLiteral("#32770");
		auto* elevated = add(5);
		fakeWindow(elevated->hwnd()).elevated = true;
		auto* excluded = add(6, QStringLiteral("excluded"));
		auto* minimized = add(7);
		fakeWindow(minimized->hwnd()).minimized = true;
		auto* maximized = add(8);
		fakeWindow(maximized->hwnd()).maximized = true;
		manager->setExcluded({QStringLiteral("excluded.exe")});
		enable();
		QVERIFY(manager->included().isEmpty());
		QVERIFY(manager->isTiled(normal));
		for (auto* window: {tool, fixed, dialog, elevated, excluded, minimized, maximized}) {
			QVERIFY(!manager->isTiled(window));
			QCOMPARE(fakeWindow(window->hwnd()).moves, 0);
		}
		QCOMPARE(fakeWindow(normal->hwnd()).frame, QRect(20, 20, 1880, 1040));
		manager->setEnabled(false);
		QCOMPARE(fakeWindow(normal->hwnd()).frame, original);
	}

	void completionLoggedOnceThroughPlaceAndDeadline() {
		auto* a = add(1);
		enable();
		auto& m = manager->managed.at(a);
		completionLogs.clear();
		QLoggingCategory::setFilterRules(QStringLiteral("quickshell.windows.tiling.debug=true"));
		auto previousHandler = qInstallMessageHandler(captureCompletion);
		manager->place(m, m.target);
		manager->place(m, m.target);
		// A second attempt finishes through the deadline success path.
		manager->send(m, m.target.translated(1, 1));
		fakeDesktop.now += 2000;
		manager->onDeadline();
		manager->onDeadline();
		qInstallMessageHandler(previousHandler);
		QLoggingCategory::setFilterRules(QString());
		QCOMPARE(completionLogs.size(), 2);
		for (const auto& message: completionLogs) {
			QVERIFY(message.contains(QStringLiteral("\"1\"")));
			QVERIFY(message.contains(QStringLiteral("final frame QRect(20,20 1880x1040)")));
			QVERIFY(message.contains(QStringLiteral("after 0 corrections")));
		}
	}

	// A window of a DPI-unaware process on a 150% monitor. Windows reports its
	// rectangle on the window's own scaled 96-DPI grid: reading and writing from
	// that grid never reaches the physical tile, so the old code exhausted its
	// corrections and floated the window as "ignores being moved".
	void virtualizedWindowLandsOnItsPhysicalTile() {
		// Odd work-area edges keep the tile off the 1.5x grid, so the compositor
		// really rounds it and the placement check has to allow that.
		fakeDesktop.monitors[0].work = {2, 2, 1916, 1076};
		auto* a = add(1);
		auto& window = fakeWindow(a->hwnd());
		window.dpiAwareness = DPI_AWARENESS_UNAWARE;
		window.dpiScale = 1.5;
		fakeDesktop.threadAwareness = DPI_AWARENESS_SYSTEM_AWARE;

		enable();
		auto& m = manager->managed.at(a);
		QVERIFY(manager->isTiled(a));
		QVERIFY(!m.autoFloat);
		QVERIFY(tiling::placementLanded(window.frame, m.target, true, 2));
		QCOMPARE(manager->telemetry()->failedCount(), 0);

		fakeDesktop.now += 2000;
		manager->onDeadline();
		QVERIFY(!m.autoFloat);
		QVERIFY(tiling::placementLanded(window.frame, m.target, true, 2));
		QCOMPARE(manager->telemetry()->failedCount(), 0);

		// The physical context is scoped to the call, not left on the thread.
		QVERIFY(fakeDesktop.awarenessSwitches > 0);
		QCOMPARE(fakeDesktop.threadAwareness, quint32(DPI_AWARENESS_SYSTEM_AWARE));

		// One rounding pixel is a landing, not another correction.
		auto moves = window.moves;
		manager->place(m, m.target);
		QCOMPARE(window.moves, moves);
		QVERIFY(!m.autoFloat);
	}

	void awareWindowKeepsExactPixels() {
		auto* a = add(1);
		enable();
		QCOMPARE(fakeDesktop.awarenessSwitches, 0);
		QCOMPARE(fakeWindow(a->hwnd()).frame, manager->managed.at(a).target);
	}

	void autoFloatDoesNotRetryOnWorkAreaOrMonitorSize() {
		auto* a = add(1);
		auto& native = fakeWindow(a->hwnd());
		native.moveError = ERROR_NOT_ENOUGH_MEMORY;
		enable();
		manager->sync();
		auto& m = manager->managed.at(a);
		QVERIFY(m.autoFloat);
		QVERIFY(!manager->isTiled(a));

		// Work-area changes alone, including fullscreen AppBar transitions, and
		// monitor mode changes must not repeatedly retry a window that failed.
		native.moveError = 0;
		const auto moves = native.moves;
		fakeDesktop.monitors[0].work.adjust(0, 0, -50, -50);
		manager->markAll();
		manager->sync();
		QVERIFY(m.autoFloat);
		QVERIFY(!manager->isTiled(a));
		fakeDesktop.monitors[0] = {{0, 0, 2560, 1440}, {0, 0, 2560, 1440}, true};
		manager->onScreensChanged();
		manager->sync();
		QVERIFY(m.autoFloat);
		QVERIFY(!manager->isTiled(a));
		QCOMPARE(native.moves, moves);
	}

	void autoFloatRetryRespectsExplicitFloatAndIsBounded() {
		auto* a = add(1);
		auto& native = fakeWindow(a->hwnd());
		native.moveError = ERROR_NOT_ENOUGH_MEMORY;
		enable();
		manager->sync();
		auto& m = manager->managed.at(a);
		QVERIFY(m.autoFloat);
		QVERIFY(manager->setFloating(a, true, false));
		manager->sync();
		native.moveError = 0;
		emit a->desktopChanged();
		manager->sync();
		QVERIFY(!manager->isTiled(a));
		QCOMPARE(m.override, TilingManager::Override::Float);

		// A fresh automatic failure cannot loop on later notifications.
		m.override = TilingManager::Override::None;
		native.moveError = ERROR_NOT_ENOUGH_MEMORY;
		emit a->desktopChanged();
		manager->sync();
		manager->sync();
		QVERIFY(m.autoFloat);
		QVERIFY(!manager->isTiled(a));
		const auto moves = native.moves;
		manager->markAll();
		manager->sync();
		drive({a});
		QCOMPARE(native.moves, moves);
		QVERIFY(!manager->isTiled(a));
	}

	void minimizedScopeRemovalRestoresNormalPlacement_data() {
		QTest::addColumn<QRect>("monitor");
		QTest::addColumn<QPoint>("offset");
		QTest::addColumn<bool>("tool");
		QTest::newRow("top-work-area") << QRect(0, 0, 1920, 1080) << QPoint(0, 40) << false;
		QTest::newRow("left-work-area") << QRect(0, 0, 1920, 1080) << QPoint(30, 0) << false;
		QTest::newRow("negative-target-monitor")
		    << QRect(-1920, -1080, 1920, 1080) << QPoint(30, 40) << false;
		QTest::newRow("tool-window") << QRect(0, 0, 1920, 1080) << QPoint(30, 40) << true;
	}

	void minimizedScopeRemovalRestoresNormalPlacement() {
		QFETCH(QRect, monitor);
		QFETCH(QPoint, offset);
		QFETCH(bool, tool);
		auto work = monitor.adjusted(offset.x(), offset.y(), 0, 0);
		if (monitor.topLeft() == QPoint()) fakeDesktop.monitors.clear();
		fakeDesktop.monitors.append({monitor, work, true});
		auto* a = add(1);
		fakeWindow(a->hwnd()).frame.moveTopLeft(monitor.topLeft() + QPoint(100, 100));
		auto original = fakeWindow(a->hwnd()).frame;
		enable();
		fakeWindow(a->hwnd()).normal = fakeWindow(a->hwnd()).frame;
		fakeWindow(a->hwnd()).minimized = true;
		// Tool windows can be explicitly tiled, or acquire the style while tiled.
		if (tool) fakeWindow(a->hwnd()).exStyle = WS_EX_TOOLWINDOW;
		manager->setIncluded({QStringLiteral("terminal")});
		manager->sync();
		QVERIFY(!manager->isTiled(a));
		QVERIFY(fakeWindow(a->hwnd()).minimized);
		QCOMPARE(fakeWindow(a->hwnd()).normal, original);
		QCOMPARE(fakeWindow(a->hwnd()).lastPlacement, original.translated(tool ? QPoint() : -offset));
		QCOMPARE(fakeWindow(a->hwnd()).placements, 1);
		manager->setEnabled(false);
		QCOMPARE(fakeWindow(a->hwnd()).placements, 1);
	}

	void unparkRestoresPlacement_data() {
		QTest::addColumn<bool>("tool");
		QTest::addColumn<bool>("maximized");
		QTest::newRow("minimized") << false << false;
		QTest::newRow("maximized") << false << true;
		QTest::newRow("tool-minimized") << true << false;
		QTest::newRow("tool-maximized") << true << true;
	}

	void unparkRestoresPlacement() {
		QFETCH(bool, tool);
		QFETCH(bool, maximized);
		fakeDesktop.monitors[0].work = {30, 40, 1890, 1040};
		auto* a = add(1);
		enable();
		auto& window = fakeWindow(a->hwnd());
		auto& m = manager->managed.at(a);
		auto restore = QRect(100, 100, 600, 400);
		manager->markOffscreen(m, true, restore);
		window.frame = window.normal = QRect(-10000, -10000, 600, 400);
		window.minimized = !maximized;
		window.maximized = maximized;
		if (tool) window.exStyle = WS_EX_TOOLWINDOW;
		manager->unpark(m);
		QCOMPARE(window.normal, restore);
		QCOMPARE(window.lastPlacement, restore.translated(tool ? QPoint() : QPoint(-30, -40)));
		QCOMPARE(window.placements, 1);
		QCOMPARE(window.minimized, !maximized);
		QCOMPARE(window.maximized, maximized);
		QVERIFY(!m.offscreen);
		QVERIFY(window.parked == nullptr);
	}

	void rescueRestoresPlacement_data() {
		QTest::addColumn<bool>("tool");
		QTest::addColumn<bool>("maximized");
		QTest::addColumn<bool>("visibleNormal");
		for (bool tool: {false, true}) {
			for (bool maximized: {false, true}) {
				for (bool visible: {false, true}) {
					auto name =
					    QStringLiteral("tool-%1-max-%2-visible-%3").arg(tool).arg(maximized).arg(visible);
					QTest::newRow(qPrintable(name)) << tool << maximized << visible;
				}
			}
		}
	}

	void rescueRestoresPlacement() {
		QFETCH(bool, tool);
		QFETCH(bool, maximized);
		QFETCH(bool, visibleNormal);
		fakeDesktop.monitors[0].work = {30, 40, 1890, 1040};
		auto* a = add(1);
		enable();
		auto& window = fakeWindow(a->hwnd());
		auto& m = manager->managed.at(a);
		auto restore = QRect(100, 100, 600, 400);
		manager->markOffscreen(m, true, restore);
		// Screen Y=10 is visible; workspace Y=-30 is wholly outside the monitor.
		auto normal = visibleNormal ? QRect(100, 10, 100, 20) : QRect(-10000, -10000, 600, 400);
		window.frame = window.normal = normal;
		window.minimized = !maximized;
		window.maximized = maximized;
		if (tool) window.exStyle = WS_EX_TOOLWINDOW;
		TilingManager::rescueParked();
		QCOMPARE(window.normal, visibleNormal ? normal : restore);
		QCOMPARE(window.placements, visibleNormal ? 0 : 1);
		if (!visibleNormal) {
			QCOMPARE(window.lastPlacement, restore.translated(tool ? QPoint() : QPoint(-30, -40)));
		}
		QCOMPARE(window.minimized, !maximized);
		QCOMPARE(window.maximized, maximized);
		QVERIFY(window.parked == nullptr);
		manager->markOffscreen(m, false, {}); // Clear the process-local crash slot too.
	}

	void failureCallbackDisablesAfterDeadlineTraversal() {
		auto* a = add(0x1a2b);
		auto* b = add(2);
		fakeWindow(a->hwnd()).ignoreMoves = true;
		fakeWindow(b->hwnd()).ignoreMoves = true;
		int callbacks = 0;
		connect(
		    manager->telemetry(),
		    &tiling::TilingTelemetry::windowTilingFailed,
		    this,
		    [&](const QString& address, const QString& reason) {
			    QVERIFY(address == QStringLiteral("1a2b") || address == QStringLiteral("2"));
			    QVERIFY(!address.startsWith(QStringLiteral("0x")));
			    QCOMPARE(reason, QStringLiteral("unresponsive"));
			    callbacks++;
			    manager->setEnabled(false);
		    }
		);
		enable();
		fakeDesktop.now += 2000;
		manager->onDeadline();
		QVERIFY(manager->enabled());
		QCOMPARE(callbacks, 0);
		QCOMPARE(manager->telemetry()->failedCount(), 2);
		drain();
		QCOMPARE(callbacks, 2);
		QVERIFY(!manager->enabled());
		QVERIFY(manager->managed.empty());
	}

	// A remote desktop client grows into fullscreen faster than corrections can
	// land. Fighting it exhausted the budget and floated the window as min-size.
	void selfResizingWindowIsNotFloatedBeforeItsFullscreenSettles() {
		auto* a = add(1);
		enable();
		auto& m = manager->managed.at(a);
		auto& native = fakeWindow(a->hwnd());
		manager->place(m, m.target);
		QCOMPARE(native.frame, m.target);
		const auto moves = native.moves;
		const auto monitor = fakeDesktop.monitors.first().monitor;

		for (auto width: {1000, 1400, 1800}) {
			native.frame = QRect(monitor.topLeft() + QPoint(40, 20), QSize(width, width * 9 / 16));
			manager->place(m, m.target);
			fakeDesktop.now += 160;
		}
		QCOMPARE(native.moves, moves);
		QVERIFY(!m.autoFloat);
		QCOMPARE(manager->telemetry()->failedCount(), 0);

		// Once it lands on the monitor it is fullscreen, not min-size.
		native.frame = monitor;
		a->refreshFullscreenEpisode();
		manager->markWindow(a);
		manager->sync();
		QVERIFY(native.fullscreen);
		QCOMPARE(manager->stateOf(m), TilingManager::State::Suspended);
		QCOMPARE(native.moves, moves);
		QVERIFY(!m.autoFloat);
		QCOMPARE(manager->telemetry()->failedCount(), 0);
	}

	// Growth in steps slower than the verify tick must not release the wait
	// after one unchanged look; the window has to be quiet for a while.
	void steppedGrowthWaitsForTheQuietInterval() {
		auto* a = add(1);
		enable();
		auto& m = manager->managed.at(a);
		auto& native = fakeWindow(a->hwnd());
		manager->place(m, m.target);
		const auto moves = native.moves;

		auto width = 900;
		for (auto step = 0; step < 4; step++) {
			native.frame = QRect(QPoint(40, 20), QSize(width += 100, 600));
			manager->place(m, m.target);
			fakeDesktop.now += 50;
			recheck(a); // The scheduled re-check sees the same frame.
			fakeDesktop.now += 50;
		}
		QCOMPARE(native.moves, moves);
		QVERIFY(!m.snapping);
		QVERIFY(!m.autoFloat);

		// Still oversize after the quiet interval: judged as before, by easing
		// the window back rather than jumping.
		fakeDesktop.now += 150;
		recheck(a);
		QVERIFY(m.snapping);
		QCOMPARE(native.moves, moves);
		finishSnap();
		QCOMPARE(native.frame, m.target);
		QVERIFY(!m.autoFloat);
	}

	// The window eases from where it settled into its tile in several steps,
	// each between the two, and ends exactly on the tile.
	void settledSelfResizeEasesIntoTheTile() {
		auto* a = add(1);
		enable();
		auto& m = manager->managed.at(a);
		auto& native = fakeWindow(a->hwnd());
		manager->place(m, m.target);

		const auto big = QRect(QPoint(0, 0), QSize(3000, 1900));
		native.frame = big;
		manager->place(m, m.target);
		fakeDesktop.now += 200;
		recheck(a);
		QVERIFY(m.snapping);

		auto last = big.width();
		auto steps = 0;
		for (auto tick = 0; tick < 4; tick++) {
			fakeDesktop.now += 30;
			manager->stepSnaps();
			QVERIFY(native.frame.width() < last);
			QVERIFY(native.frame.width() > m.target.width());
			last = native.frame.width();
			steps++;
		}
		QCOMPARE(steps, 4);

		finishSnap();
		QCOMPARE(native.frame, m.target);
		QVERIFY(!m.snapping);
		QVERIFY(!m.autoFloat);
		QCOMPARE(manager->telemetry()->failedCount(), 0);
	}

	// A new tile mid-easing replaces the easing with a direct placement.
	void newTileMidEasingPlacesDirectly() {
		auto* a = add(1);
		enable();
		auto& m = manager->managed.at(a);
		auto& native = fakeWindow(a->hwnd());
		manager->place(m, m.target);

		native.frame = QRect(QPoint(0, 0), QSize(3000, 1900));
		manager->place(m, m.target);
		fakeDesktop.now += 250;
		recheck(a);
		QVERIFY(m.snapping);

		const auto tile = m.target.adjusted(0, 0, -300, 0);
		manager->place(m, tile);
		QVERIFY(!m.snapping);
		QCOMPARE(m.target, tile);
		QCOMPARE(native.frame, tile);
	}

	// The window leaving the tiled state ends the easing.
	void easingStopsWhenTheWindowLeaves() {
		auto* a = add(1);
		enable();
		auto& m = manager->managed.at(a);
		auto& native = fakeWindow(a->hwnd());
		manager->place(m, m.target);

		native.frame = QRect(QPoint(0, 0), QSize(3000, 1900));
		manager->place(m, m.target);
		fakeDesktop.now += 200;
		recheck(a);
		QVERIFY(m.snapping);
		fakeDesktop.now += 30;
		manager->stepSnaps();
		const auto moves = native.moves;

		native.minimized = true;
		manager->stepSnaps();
		QVERIFY(!m.snapping);
		QCOMPARE(native.moves, moves);
	}

	// Waiting is bounded and spent once: a window that never stops changing is
	// corrected, then given up on, instead of being retried every two seconds.
	void selfResizingWindowIsGivenUpOnAfterTheSettleLimit() {
		auto* a = add(1);
		enable();
		auto& m = manager->managed.at(a);
		auto& native = fakeWindow(a->hwnd());
		manager->place(m, m.target);
		const auto moves = native.moves;

		auto width = 900;
		auto grow = [&]() {
			// Taller than the tile, so give-up reads it as min-size.
			native.frame = QRect(QPoint(40, 20), QSize(width += 50, 1200));
			manager->place(m, m.target);
		};
		for (auto step = 0; step < 4; step++) {
			grow();
			fakeDesktop.now += 600;
		}
		QCOMPARE(native.moves, moves);

		// Past the limit each change is acted on, not waited on again: two
		// easings that spend no correction, then the two corrections, then give-up.
		for (auto snap = 0; snap < 2; snap++) {
			grow();
			QVERIFY(m.snapping);
			finishSnap();
		}
		QCOMPARE(m.corrections, 0);
		for (auto correction = 0; correction < 2; correction++) {
			grow();
			QVERIFY(!m.snapping);
			QVERIFY(!m.autoFloat);
		}
		grow();
		// It grew itself away from its slot's corner: off target, it floats.
		QCOMPARE(m.disposition, tiling::PlacementDisposition::OffTarget);
		QVERIFY(m.autoFloat);
	}

	// Growth in steps slower than the check interval and the quiet interval
	// must not float the window: easings do not spend the correction budget.
	void slowSteppedGrowthIsNotFloatedAcrossEasings() {
		auto* a = add(1);
		enable();
		auto& m = manager->managed.at(a);
		auto& native = fakeWindow(a->hwnd());
		manager->place(m, m.target);

		auto advance = [&](int ms) {
			for (auto elapsed = 0; elapsed < ms; elapsed += 50) {
				fakeDesktop.now += 50;
				recheck(a);
				manager->stepSnaps();
			}
		};

		auto width = 2400;
		for (auto step = 0; step < 4; step++) {
			// Taller than the tile, so an exhausted budget would read as min-size.
			native.frame = QRect(QPoint(0, 0), QSize(width += 150, 1500));
			manager->place(m, m.target);
			advance(250);
		}
		QVERIFY(!m.autoFloat);
		QCOMPARE(manager->telemetry()->failedCount(), 0);

		advance(600);
		QCOMPARE(native.frame, m.target);
		QVERIFY(!m.autoFloat);
	}

	void failureCallbackDisablesAfterGiveUp() {
		auto* a = add(0xabcd);
		enable();
		auto& m = manager->managed.at(a);
		auto actual = m.target.adjusted(0, 0, 100, 0);
		fakeWindow(a->hwnd()).frame = actual;
		m.corrections = 2;
		m.snaps = 2;
		m.lastCorrection = fakeDesktop.now;
		int callbacks = 0;
		connect(
		    manager->telemetry(),
		    &tiling::TilingTelemetry::windowTilingFailed,
		    this,
		    [&](const QString& address, const QString& reason) {
			    QCOMPARE(address, QStringLiteral("abcd"));
			    QCOMPARE(reason, QStringLiteral("min-size"));
			    callbacks++;
			    manager->setEnabled(false);
		    }
		);
		// The first sighting of a changed frame waits for it to hold still.
		manager->place(m, m.target);
		QVERIFY(!m.autoFloat);
		fakeDesktop.now += 300;
		manager->place(m, m.target);
		// giveUp completed all mutation before publication.
		QCOMPARE(m.disposition, tiling::PlacementDisposition::SizeConstraint);
		QVERIFY(!m.accepted.isNull());
		QCOMPARE(callbacks, 0);
		drain();
		QCOMPARE(callbacks, 1);
		QVERIFY(!manager->enabled());
	}

	// P1-1. Hyprland keeps a window that cannot shrink to its slot tiled
	// (size_limits_tiled = false); it never floats it for its minimum size.
	void minSizeWindowKeepsItsTile() {
		auto* a = add(1);
		auto* b = add(2);
		fakeWindow(b->hwnd()).minimumSize = QSize(1000, 0);
		enable();
		const auto aTile = manager->managed.at(a).target;
		drive({a, b});
		auto& m = manager->managed.at(b);
		QVERIFY(manager->isTiled(b));
		QVERIFY(!m.autoFloat);
		QCOMPARE(m.disposition, tiling::PlacementDisposition::Landed);
		QCOMPARE(m.minimumFrame, QSize(1000, 0));
		QCOMPARE(manager->telemetry()->failedCount(), 1);
		QCOMPARE(manager->managed.at(a).target, aTile.adjusted(0, 0, -55, 0));
		QCOMPARE(fakeWindow(a->hwnd()).frame, manager->managed.at(a).target);
		QVERIFY(!fakeWindow(a->hwnd()).frame.intersects(fakeWindow(b->hwnd()).frame));
		QVERIFY(fakeDesktop.monitors.first().work.contains(fakeWindow(b->hwnd()).frame));
	}

	void negativeMonitorReflow_data() {
		QTest::addColumn<QString>("kind");
		for (auto kind: {"dwindle", "master", "scrolling"}) QTest::newRow(kind) << QString(kind);
	}

	void negativeMonitorReflow() {
		QFETCH(QString, kind);
		manager->setLayout(kind);
		fakeDesktop.monitors[0].work = QRect(-3752, 21, 3207, 1818);
		auto* a = add(1);
		auto* b = add(2, "JagexLauncher");
		auto& native = fakeWindow(b->hwnd());
		native.className = "SSNSkinWindow";
		fakeWindow(a->hwnd()).frame = QRect(-3742, 31, 1586, 1797);
		native.frame = QRect(-2496, 31, 1941, 1798);
		QCOMPARE(native.frame.intersected(fakeWindow(a->hwnd()).frame).width(), 340);
		// Reproduce the observed width as a fixture response, not an app rule.
		native.minimumSize = QSize(native.frame.width(), 0);
		native.frameInsets = QMargins(8, 1, 8, 8);
		enable();
		drive({a, b}, 30);
		const auto& m = manager->managed.at(b);
		QCOMPARE(m.minimumFrame, QSize(1941, 0));
		QCOMPARE(m.disposition, tiling::PlacementDisposition::Landed);
		QCOMPARE(native.frame, m.target);
		QVERIFY(native.frame.left() < 0);
		QVERIFY(fakeDesktop.monitors[0].work.contains(native.frame));
		QVERIFY(fakeDesktop.monitors[0].work.contains(fakeWindow(a->hwnd()).frame));
		QVERIFY(!fakeWindow(a->hwnd()).frame.intersects(native.frame));
		const auto moves = native.moves + fakeWindow(a->hwnd()).moves;
		manager->markAll();
		drive({a, b}, 30);
		QCOMPARE(native.moves + fakeWindow(a->hwnd()).moves, moves);
	}

	void minimumContextExpires() {
		auto* a = add(1);
		auto* b = add(2);
		auto& native = fakeWindow(b->hwnd());
		native.minimumSize = QSize(1100, 0);
		enable();
		drive({a, b});
		auto& m = manager->managed.at(b);
		QCOMPARE(m.minimumFrame, QSize(1100, 0));
		native.minimumSize = {};
		native.dpiScale = 1.5;
		manager->markAll();
		drive({a, b});
		QVERIFY(m.minimumFrame.isNull());
		QCOMPARE(native.frame.width(), 945);
	}

	void protectedResponseDoesNotTeachMinimum_data() {
		QTest::addColumn<QString>("reason");
		for (auto reason: {"hung", "hidden", "maximized", "dragging", "parked", "stale", "style"})
			QTest::newRow(reason) << QString(reason);
	}

	void protectedResponseDoesNotTeachMinimum() {
		QFETCH(QString, reason);
		add(1);
		auto* b = add(2);
		auto& native = fakeWindow(b->hwnd());
		native.minimumSize = QSize(1100, 0);
		enable();
		auto& m = manager->managed.at(b);
		QCOMPARE(m.disposition, tiling::PlacementDisposition::Accepted);
		if (reason == "hung") native.hung = true;
		if (reason == "hidden") native.visible = false;
		if (reason == "maximized") native.maximized = true;
		if (reason == "dragging") manager->dragging = b;
		if (reason == "parked") m.offscreen = true;
		if (reason == "stale") manager->supersedePlacement(m);
		if (reason == "style") native.style ^= WS_THICKFRAME;
		fakeDesktop.now += 2000;
		manager->onDeadline();
		manager->verify();
		drive({b}, 20);
		QVERIFY(m.minimumFrame.isNull());
		manager->dragging = nullptr;
		m.offscreen = false;
	}

	void bitmapMinimumWithInsets_data() {
		QTest::addColumn<int>("gap");
		QTest::newRow("normal") << 5;
		QTest::newRow("no-gaps") << 0;
	}

	void bitmapMinimumWithInsets() {
		QFETCH(int, gap);
		manager->setGapsIn(gap);
		manager->setGapsOut(gap);
		auto* a = add(1);
		auto* b = add(2);
		auto& native = fakeWindow(b->hwnd());
		native.dpiAwareness = DPI_AWARENESS_SYSTEM_AWARE;
		native.dpiScale = 2.5;
		native.frameInsets = QMargins(9, 2, 9, 7);
		native.minimumSize = QSize(1101, 0);
		enable();
		drive({a, b}, 30);
		const auto& m = manager->managed.at(b);
		QCOMPARE(m.minimumFrame, QSize(1101, 0));
		QCOMPARE(m.target.width(), 1101);
		QCOMPARE(m.disposition, tiling::PlacementDisposition::Landed);
		QVERIFY(!native.frame.intersects(fakeWindow(a->hwnd()).frame));
		const auto moves = native.moves;
		drive({a, b}, 30);
		QCOMPARE(native.moves, moves);
	}

	void minSizeWindowLandsWhenSlotGrows() {
		auto* a = add(1);
		auto* b = add(2);
		fakeWindow(b->hwnd()).minimumSize = QSize(1000, 0);
		enable();
		drive({a, b});
		close(a);
		drive({b});
		QVERIFY(manager->isTiled(b));
		QCOMPARE(fakeWindow(b->hwnd()).frame, QRect(20, 20, 1880, 1040));
		QCOMPARE(manager->managed.at(b).disposition, tiling::PlacementDisposition::Landed);
	}

	// A short-lived second window pushes a real window under its minimum.
	// Once it closes, the real window takes its whole slot again.
	void transientWindowCannotFloatRealWindow() {
		auto* real = add(1);
		auto& native = fakeWindow(real->hwnd());
		native.minimumSize = QSize(1000, 0);
		enable();
		QCOMPARE(native.frame, QRect(20, 20, 1880, 1040));
		auto* transient = add(2, QStringLiteral("fixture"));
		manager->manage(transient);
		manager->sync();
		drive({real, transient});
		QVERIFY(manager->isTiled(real));
		close(transient);
		drive({real});
		QVERIFY(manager->isTiled(real));
		QVERIFY(!manager->managed.at(real).autoFloat);
		QCOMPARE(native.frame, QRect(20, 20, 1880, 1040));
	}

	// The larger frame stays anchored at its slot but inside the work area, and
	// that one write is not repeated by later layout passes.
	void minSizeOverflowStaysOnScreen() {
		auto* a = add(1);
		auto* b = add(2);
		auto& native = fakeWindow(b->hwnd());
		native.minimumSize = QSize(1000, 0);
		enable();
		drive({a, b});
		const auto tile = manager->managed.at(b).target;
		const auto work = fakeDesktop.monitors.first().work;
		QVERIFY(manager->isTiled(b));
		QCOMPARE(native.frame.top(), tile.top());
		QCOMPARE(native.frame.width(), 1000);
		QVERIFY(native.frame.left() + native.frame.width() <= work.left() + work.width());
		const auto moves = native.moves;
		manager->markAll();
		manager->sync();
		drive({a, b});
		QCOMPARE(native.moves, moves);
	}

	// An accepted overflow that is later moved elsewhere left its tile. It is
	// judged off target before size and floats, with no new corrections.
	void movedOverflowWindowFloatsOffTarget() {
		auto* a = add(1);
		auto* b = add(2);
		fakeWindow(b->hwnd()).minimumSize = QSize(1100, 0);
		auto& native = fakeWindow(a->hwnd());
		native.minimumSize = QSize(1100, 400);
		enable();
		drive({a, b});
		auto& m = manager->managed.at(a);
		QCOMPARE(m.target, QRect(10, 10, 945, 1060));
		QCOMPARE(m.disposition, tiling::PlacementDisposition::SizeConstraint);
		QVERIFY(manager->isTiled(a));
		native.frame = QRect(1400, -100, 1100, 700);
		manager->onRectChanged(a);
		manager->verify();
		manager->sync();
		QCOMPARE(m.disposition, tiling::PlacementDisposition::OffTarget);
		QVERIFY(m.autoFloat);
		QVERIFY(!manager->isTiled(a));
	}

	// P1-1. Growth is not a move away: an accepted overflow that keeps growing
	// while anchored at its corner stays tiled and is not written again. The
	// anchor is the slot corner for a left slot and the fitted overflow corner
	// for a right slot, so the later judgement must use the accepted corner.
	void anchoredOverflowCanGrowWithoutFloating_data() {
		QTest::addColumn<bool>("rightSlot");
		QTest::newRow("at-original-slot-corner") << false;
		QTest::newRow("at-fitted-overflow-corner") << true;
	}

	void anchoredOverflowCanGrowWithoutFloating() {
		QFETCH(bool, rightSlot);
		auto* a = add(1);
		auto* b = add(2);
		auto* window = rightSlot ? b : a;
		fakeWindow((rightSlot ? a : b)->hwnd()).minimumSize = QSize(1100, 0);
		auto& native = fakeWindow(window->hwnd());
		native.minimumSize = QSize(1100, 400);
		enable();
		drive({a, b});
		auto& m = manager->managed.at(window);
		QCOMPARE(m.disposition, tiling::PlacementDisposition::SizeConstraint);
		const auto anchor = native.frame.topLeft();
		if (rightSlot) QVERIFY(anchor != m.target.topLeft());
		else QCOMPARE(anchor, m.target.topLeft());
		const auto moves = native.moves;
		for (int i = 0; i < 20; ++i) {
			native.minimumSize.rwidth() += 5;
			native.frame.setWidth(native.frame.width() + 5);
			manager->onRectChanged(window);
			manager->verify();
			manager->sync();
			QVERIFY(manager->isTiled(window));
			QVERIFY(!m.autoFloat);
			QCOMPARE(m.disposition, tiling::PlacementDisposition::SizeConstraint);
			QCOMPARE(native.frame.topLeft(), anchor);
		}
		QCOMPARE(native.moves, moves);
	}

	// A minimum larger than the work area cannot fit. The frame starts at the
	// work area's leading edge, never in the reserved space before it, and
	// overflows past the far edge; the other axis stays inside. At 250% the
	// edge is rounded inward onto the window's grid.
	void infeasibleMinimumAnchorsAtWorkAreaLeadingEdge_data() {
		QTest::addColumn<bool>("vertical");
		QTest::addColumn<quint32>("awareness");
		QTest::addColumn<qreal>("scale");
		QTest::addColumn<QRect>("work");
		QTest::newRow("vertical") << true << quint32(2) << qreal(1.0) << QRect(0, 40, 1920, 1000);
		QTest::newRow("vertical-250") << true << quint32(1) << qreal(2.5) << QRect(0, 41, 1920, 999);
		QTest::newRow("horizontal") << false << quint32(2) << qreal(1.0) << QRect(40, 0, 1000, 1080);
		QTest::newRow("horizontal-250") << false << quint32(1) << qreal(2.5) << QRect(41, 0, 999, 1080);
	}

	void infeasibleMinimumAnchorsAtWorkAreaLeadingEdge() {
		QFETCH(bool, vertical);
		QFETCH(quint32, awareness);
		QFETCH(qreal, scale);
		QFETCH(QRect, work);
		fakeDesktop.monitors[0].work = work;
		auto* a = add(1);
		auto* b = add(2);
		auto& native = fakeWindow(a->hwnd());
		native.dpiAwareness = awareness;
		native.dpiScale = scale;
		native.minimumSize = vertical ? QSize(900, work.height() + 60) : QSize(work.width() + 60, 0);
		enable();
		drive({a, b}, 40);
		QVERIFY(manager->isTiled(a));
		QCOMPARE(manager->managed.at(a).disposition, tiling::PlacementDisposition::SizeConstraint);
		const auto frame = native.frame;
		const auto lead = vertical ? frame.top() - work.top() : frame.left() - work.left();
		QVERIFY2(lead >= 0, "the overflow covers reserved space before the work area");
		QVERIFY(lead <= static_cast<int>(std::ceil(scale)) - 1);
		if (vertical) {
			QVERIFY(frame.left() >= work.left());
			QVERIFY(frame.left() + frame.width() <= work.left() + work.width());
		} else {
			QVERIFY(frame.top() >= work.top());
			QVERIFY(frame.top() + frame.height() <= work.top() + work.height());
		}
	}

	// At 250% the compositor rounds a bitmap-scaled window onto its grid. The
	// clamp to the trailing edge rounds inward, so it never lands in reserved space.
	void overflowClampRoundsInwardAt250Percent() {
		fakeDesktop.monitors[0].work = QRect(0, 0, 1919, 1080);
		auto* a = add(1);
		auto* b = add(2);
		fakeWindow(a->hwnd()).minimumSize = QSize(1100, 0);
		auto& native = fakeWindow(b->hwnd());
		native.dpiAwareness = DPI_AWARENESS_SYSTEM_AWARE;
		native.dpiScale = 2.5;
		native.minimumSize = QSize(1100, 0);
		enable();
		drive({a, b});
		QVERIFY(manager->isTiled(b));
		QCOMPARE(manager->managed.at(b).disposition, tiling::PlacementDisposition::SizeConstraint);
		QVERIFY(fakeDesktop.monitors[0].work.contains(native.frame));
		const auto moves = native.moves + fakeWindow(a->hwnd()).moves;
		drive({a, b}, 40);
		QCOMPARE(native.moves + fakeWindow(a->hwnd()).moves, moves);
	}

	// A busy app whose pre-tiling frame is larger than its slot has not
	// answered yet. It is not judged by that old frame: it keeps its tile.
	void busyAppWithALargerFrameKeepsItsTile() {
		auto* a = add(1);
		auto* b = add(2);
		auto& native = fakeWindow(b->hwnd());
		native.frame = QRect(100, 80, 1600, 900);
		native.ignoreMoves = true;
		enable();
		fakeDesktop.now += 2000;
		manager->onDeadline();
		manager->sync();
		auto& m = manager->managed.at(b);
		QCOMPARE(m.disposition, tiling::PlacementDisposition::Deadline);
		QVERIFY(manager->isTiled(b));
		QVERIFY(!m.autoFloat);
		QCOMPARE(native.moves, 1);
		Q_UNUSED(a);
	}

	// P1-2. The user's explicit tile wins over every automatic float.
	void explicitTileSurvivesAutomaticFailure_data() {
		QTest::addColumn<bool>("refused");
		QTest::newRow("min-size") << false;
		QTest::newRow("failed") << true;
	}

	void explicitTileSurvivesAutomaticFailure() {
		QFETCH(bool, refused);
		auto* a = add(1);
		auto* b = add(2);
		auto& native = fakeWindow(b->hwnd());
		if (refused) native.moveError = ERROR_NOT_ENOUGH_MEMORY;
		else native.minimumSize = QSize(1000, 0);
		enable();
		drive({a, b});
		QVERIFY(manager->setFloating(b, false, false));
		manager->sync();
		drive({a, b});
		QVERIFY(manager->isTiled(b));
		QCOMPARE(manager->managed.at(b).override, TilingManager::Override::Tile);
	}

	// An automatic float gets one fresh attempt when its window changes
	// monitor or desktop, never on a work-area change alone.
	void autoFloatRetriesOnNewMonitorOrDesktop_data() {
		QTest::addColumn<bool>("screen");
		QTest::newRow("screen") << true;
		QTest::newRow("desktop") << false;
	}

	void autoFloatRetriesOnNewMonitorOrDesktop() {
		QFETCH(bool, screen);
		auto* platform = addLeftMonitor();
		const auto cleanupScreen = qScopeGuard([&]() { removeMonitor(platform); });
		auto* a = add(1);
		auto& native = fakeWindow(a->hwnd());
		native.monitor = 0;
		native.moveError = ERROR_NOT_ENOUGH_MEMORY;
		enable();
		manager->sync();
		QVERIFY(!manager->isTiled(a));
		native.moveError = 0;
		fakeDesktop.monitors[0].work.adjust(0, 0, 0, -40);
		manager->markAll();
		manager->sync();
		QVERIFY(!manager->isTiled(a));

		if (screen) {
			native.monitor = 1;
			native.frame.translate(-1920, 0);
			emit a->screenChanged();
		} else {
			emit a->desktopChanged();
		}
		manager->sync();
		QVERIFY(manager->isTiled(a));
		QVERIFY(!manager->managed.at(a).autoFloat);
		QCOMPARE(native.frame, screen ? QRect(-1900, 20, 1880, 1040) : QRect(20, 20, 1880, 1000));
	}

	// A sibling closing frees capacity in the layout the window floated from.
	// That buys one fresh attempt, bounded by the tile's own budget.
	void autoFloatRetriesOnceWhenASiblingCloses_data() {
		QTest::addColumn<bool>("stillRefused");
		QTest::newRow("lands") << false;
		QTest::newRow("refused-again") << true;
	}

	void autoFloatRetriesOnceWhenASiblingCloses() {
		QFETCH(bool, stillRefused);
		auto* a = add(1);
		auto* b = add(2);
		auto& native = fakeWindow(b->hwnd());
		native.moveError = ERROR_NOT_ENOUGH_MEMORY;
		enable();
		manager->sync();
		QVERIFY(!manager->isTiled(b));
		const auto moves = native.moves;
		manager->markAll();
		manager->sync();
		QCOMPARE(native.moves, moves);

		if (!stillRefused) native.moveError = 0;
		close(a);
		manager->sync();
		if (stillRefused) {
			QVERIFY(!manager->isTiled(b));
			QCOMPARE(native.moves, moves + 2); // One placement, one floating restore.
			manager->markAll();
			manager->sync();
			QCOMPARE(native.moves, moves + 2);
		} else {
			QVERIFY(manager->isTiled(b));
			QCOMPARE(native.frame, QRect(20, 20, 1880, 1040));
		}
	}

	// F2. A placement that ended in its slot is judged again when the window
	// later moves, but with the budget it already spent: no new corrections.
	void settledPlacementIsJudgedAgainAfterALaterMove_data() {
		QTest::addColumn<int>("move");
		QTest::newRow("onto-the-tile") << 0;
		QTest::newRow("inside-the-tile") << 1;
		QTest::newRow("off-the-tile") << 2;
	}

	void settledPlacementIsJudgedAgainAfterALaterMove() {
		QFETCH(int, move);
		auto* a = add(1);
		auto* b = add(2);
		enable();
		manager->onRectChanged(a);
		manager->verify();
		auto& m = manager->managed.at(a);
		auto& native = fakeWindow(a->hwnd());
		const auto tile = m.target;
		native.frame = tile.adjusted(0, 0, -100, -50);
		manager->giveUp(m, native.frame);
		QVERIFY(manager->isTiled(a));
		QCOMPARE(m.disposition, tiling::PlacementDisposition::CorrectionLimit);
		const auto moves = native.moves;

		const QRect moved[] = {tile, QRect(200, 300, 400, 300), QRect(1200, 300, 400, 300)};
		native.frame = moved[move];
		manager->onRectChanged(a);
		manager->verify();
		manager->sync();
		switch (move) {
		case 0:
			QCOMPARE(m.disposition, tiling::PlacementDisposition::Landed);
			QVERIFY(manager->isTiled(a));
			QCOMPARE(native.moves, moves);
			break;
		case 1:
			QCOMPARE(m.disposition, tiling::PlacementDisposition::CorrectionLimit);
			QCOMPARE(m.accepted, moved[move]);
			QVERIFY(manager->isTiled(a));
			QCOMPARE(native.moves, moves);
			break;
		case 2:
			// It left its slot: an off-target window floats, as before.
			QCOMPARE(m.disposition, tiling::PlacementDisposition::OffTarget);
			QVERIFY(!manager->isTiled(a));
			QVERIFY(m.autoFloat);
			break;
		}
		Q_UNUSED(b);
	}

	// P1-3. A busy app runs the queued move after the deadline; it keeps its
	// tile, and the late landing completes the placement.
	void busyAppKeepsItsTile() {
		auto* window = add(1);
		auto& native = fakeWindow(window->hwnd());
		native.ignoreMoves = true; // Busy for 2 s, not yet hung (5 s).
		enable();
		auto& m = manager->managed.at(window);
		fakeDesktop.now += 2000;
		manager->onDeadline();
		manager->sync();
		QCOMPARE(m.disposition, tiling::PlacementDisposition::Deadline);
		QVERIFY(manager->isTiled(window));
		QCOMPARE(native.moves, 1);

		native.ignoreMoves = false;
		native.frame = m.target;
		manager->onRectChanged(window);
		manager->verify();
		QVERIFY(manager->isTiled(window));
		QVERIFY(!m.autoFloat);
		QCOMPARE(m.disposition, tiling::PlacementDisposition::Landed);
	}

	// F4. A system-aware window that Windows bitmap-scales by 1.75 lands on
	// whole units of its own grid, one pixel off the tile. That is a landing.
	void systemAwareWindowLandsWithinItsBitmapScale() {
		fakeDesktop.monitors[0].work = {2, 2, 1916, 1076};
		auto* a = add(1);
		auto& native = fakeWindow(a->hwnd());
		native.dpiAwareness = DPI_AWARENESS_SYSTEM_AWARE;
		native.dpiScale = 1.75;
		enable();
		auto& m = manager->managed.at(a);
		manager->onRectChanged(a);
		manager->verify();
		QVERIFY(native.frame != m.target);
		QCOMPARE(m.disposition, tiling::PlacementDisposition::Landed);
		QCOMPARE(native.moves, 1);
		fakeDesktop.now += 2000;
		manager->onDeadline();
		drive({a});
		QCOMPARE(m.disposition, tiling::PlacementDisposition::Landed);
		QCOMPARE(native.moves, 1);
		QCOMPARE(manager->telemetry()->failedCount(), 0);
		QCOMPARE(fakeDesktop.threadAwareness, quint32(DPI_AWARENESS_PER_MONITOR_AWARE));
	}

	// P2-1. A title-bar drag drops with the cursor in the upper half of a
	// landscape target, short of its top band. The tile's shape decides
	// nothing: the centre swaps the two windows, here across monitors.
	void titleBarDropOnLandscapeTileSwaps() {
		auto* platform = addLeftMonitor();
		const auto cleanupScreen = qScopeGuard([&]() { removeMonitor(platform); });
		auto* dragged = add(1);
		auto* neighbour = add(2);
		auto* target = add(3);
		fakeWindow(dragged->hwnd()).monitor = 0;
		fakeWindow(neighbour->hwnd()).monitor = 0;
		fakeWindow(target->hwnd()).monitor = 1;
		enable();
		auto* source = manager->managed.at(dragged).layout;
		auto* destination = manager->managed.at(target).layout;
		const auto from = source->tree->box(manager->idOf(dragged));
		const auto box = destination->tree->box(manager->idOf(target));
		QVERIFY(box.width() > box.height());
		const auto cursor = fakeWindow(target->hwnd()).frame.center();
		manager->onMoveSizeStarted(dragged);
		fakeDesktop.cursor = cursor;
		fakeWindow(dragged->hwnd()).frame.moveTopLeft(cursor - QPoint(100, 15));
		manager->onMoveSizeEnded(dragged);
		manager->sync();
		QCOMPARE(manager->managed.at(dragged).layout, destination);
		QCOMPARE(manager->managed.at(target).layout, source);
		QCOMPARE(destination->tree->box(manager->idOf(dragged)), box);
		QCOMPARE(source->tree->box(manager->idOf(target)), from);
	}

	void countCallbackDisablesAfterStartup() {
		add(1);
		connect(manager->telemetry(), &tiling::TilingTelemetry::managedCountChanged, this, [&]() {
			manager->setEnabled(false);
		});
		enable();
		QVERIFY(manager->enabled());
		drain();
		QVERIFY(!manager->enabled());
		QVERIFY(manager->managed.empty());
	}

	void centersFloatingWindowOnTheWorkArea() {
		auto* window = add(1);
		fakeDesktop.monitors[0].work = QRect(10, 20, 1200, 800);
		fakeWindow(window->hwnd()).frame = QRect(100, 100, 400, 300);

		TilingManager::center(window);

		QCOMPARE(fakeWindow(window->hwnd()).frame, QRect(410, 270, 400, 300));
	}

	void accessorLossNotifiesPinObservers() {
		VirtualDesktops desktops;
		desktops.setPinExports(true, true, true);
		qs::hyprland::ipc::PinSupport pinObserver(&desktops);
		QSignalSpy supported(&pinObserver, &qs::hyprland::ipc::PinSupport::pinSupportedChanged);
		int pinnedRefreshes = 0;
		// The toplevel refresh subscribes to the same accessor transition.
		connect(&desktops, &VirtualDesktops::accessorStateChanged, &pinObserver, [&]() {
			pinnedRefreshes++;
		});
		QVERIFY(!pinObserver.pinSupported());
		desktops.setAccessorLoaded(true);
		drain();
		QVERIFY(pinObserver.pinSupported());
		QCOMPARE(supported.count(), 1);
		desktops.setAccessorLoaded(false);
		drain();
		QVERIFY(!pinObserver.pinSupported());
		QCOMPARE(supported.count(), 2);
		QCOMPARE(pinnedRefreshes, 2);
		auto pin = qs::hyprland::ipc::pinCapability(desktops.pinSupported(), true);
		QVERIFY(!pin.supported);
		QVERIFY(!pin.pinned);
		desktops.setAccessorLoaded(false);
		drain();
		QCOMPARE(supported.count(), 2);
	}

	void interactiveClassificationProtectsIneligibleWindows() {
		auto* secondary = addLeftMonitor();
		const auto cleanupMonitor = qScopeGuard([&] { removeMonitor(secondary); });
		fakeDesktop.monitors[0].work = QRect(0, 0, 1920, 1040);

		manager->setExcluded({QStringLiteral("game"), QStringLiteral("screen:fixture-secondary")});

		auto* tiled = add(1, QStringLiteral("editor"));
		auto* explicitFloat = add(2, QStringLiteral("editor"));
		auto* ruleFloat = add(3, QStringLiteral("dialog"));
		fakeWindow(ruleFloat->hwnd()).style = 0; // non-resizable dialog
		fakeWindow(ruleFloat->hwnd()).frame = QRect(120, 120, 420, 300);

		auto* fullscreenTiled = add(4, QStringLiteral("editor"));
		auto* borderlessMonitor = add(5, QStringLiteral("borderless"));
		fakeWindow(borderlessMonitor->hwnd()).style = 0;
		fakeWindow(borderlessMonitor->hwnd()).frame = QRect(0, 0, 1920, 1080);

		auto* borderlessWork = add(6, QStringLiteral("borderless_work"));
		fakeWindow(borderlessWork->hwnd()).style = 0;
		fakeWindow(borderlessWork->hwnd()).frame = QRect(0, 0, 1920, 1040);

		auto* maximized = add(7, QStringLiteral("editor"));
		fakeWindow(maximized->hwnd()).maximized = true;

		auto* minimized = add(8, QStringLiteral("editor"));
		fakeWindow(minimized->hwnd()).minimized = true;

		auto* excluded = add(9, QStringLiteral("game"));
		auto* disabledMonitor = add(10, QStringLiteral("editor"));
		fakeWindow(disabledMonitor->hwnd()).monitor = 1;

		auto* elevated = add(11, QStringLiteral("editor"));
		fakeWindow(elevated->hwnd()).elevated = true;

		auto* own = add(12, QStringLiteral("editor"));
		fakeWindow(own->hwnd()).own = true;

		auto* unmanaged = add(13, QStringLiteral("editor"));

		enable();
		QCOMPARE(manager->setFloatingDetailed(explicitFloat, true, false), FloatingChangeResult::Changed);
		manager->sync();

		fakeWindow(fullscreenTiled->hwnd()).fullscreen = true;
		fakeWindow(fullscreenTiled->hwnd()).frame = QRect(0, 0, 1920, 1080);
		emit fullscreenTiled->fullscreenChanged();
		manager->sync();

		manager->unmanage(unmanaged);
		manager->sync();

		using Target = TilingManager::InteractiveTarget;
		QCOMPARE(manager->classifyInteractive(tiled), Target::Tiled);
		QCOMPARE(manager->classifyInteractive(explicitFloat), Target::EligibleFloating);
		QCOMPARE(manager->classifyInteractive(ruleFloat), Target::EligibleFloating);
		QCOMPARE(manager->classifyInteractive(fullscreenTiled), Target::Protected);
		QCOMPARE(manager->classifyInteractive(borderlessMonitor), Target::Protected);
		QCOMPARE(manager->classifyInteractive(borderlessWork), Target::Protected);
		QCOMPARE(manager->classifyInteractive(maximized), Target::Protected);
		QCOMPARE(manager->classifyInteractive(minimized), Target::Protected);
		QCOMPARE(manager->classifyInteractive(excluded), Target::Protected);
		QCOMPARE(manager->classifyInteractive(disabledMonitor), Target::Protected);
		QCOMPARE(manager->classifyInteractive(elevated), Target::Protected);
		QCOMPARE(manager->classifyInteractive(own), Target::Protected);
		QCOMPARE(manager->classifyInteractive(unmanaged), Target::Protected);
		QCOMPARE(manager->classifyInteractive(nullptr), Target::None);

		// Screen allowlist also protects windows on monitors outside the allowlist.
		manager->setExcluded({});
		manager->setIncluded({QStringLiteral("screen:fixture-secondary")});
		QCOMPARE(manager->includedRuleCount(), 1);
		manager->sync();
		QCOMPARE(manager->classifyInteractive(tiled), Target::Protected);
		QCOMPARE(manager->classifyInteractive(disabledMonitor), Target::Tiled);
	}

	void foregroundResolutionRejectsUntrackedNonDesktopApps() {
		auto* active = add(1, QStringLiteral("editor"));
		auto* other = add(2, QStringLiteral("browser"));
		auto* untrackedHwnd = reinterpret_cast<HWND>(static_cast<quintptr>(0x9999));

		// Untracked non-desktop foreground window must never fall back to stale active.
		const auto untracked = TilingManager::resolveForeground(
		    untrackedHwnd, nullptr, active, false, false, false, true
		);
		QCOMPARE(untracked.focused, nullptr);
		QVERIFY(untracked.unmanagedForeground);
		QVERIFY(untracked.refreshNeeded);

		// Desktop surface (Progman/WorkerW) means no app is focused, not an unmanaged app.
		const auto desktop = TilingManager::resolveForeground(
		    untrackedHwnd, nullptr, active, false, true, false, true
		);
		QCOMPARE(desktop.focused, nullptr);
		QVERIFY(!desktop.unmanagedForeground);
		QVERIFY(desktop.refreshNeeded);

		// Cloaked foreground falls back to tracked active window.
		const auto cloaked = TilingManager::resolveForeground(
		    untrackedHwnd, nullptr, active, true, false, false, true
		);
		QCOMPARE(cloaked.focused, active);
		QVERIFY(!cloaked.unmanagedForeground);
		QVERIFY(!cloaked.refreshNeeded);

		// Tracked managed foreground ahead of stale active uses foreground and refreshes.
		const auto ahead = TilingManager::resolveForeground(
		    other->hwnd(), other, active, false, false, true, true
		);
		QCOMPARE(ahead.focused, other);
		QVERIFY(!ahead.unmanagedForeground);
		QVERIFY(ahead.refreshNeeded);

		// Tracked unmanaged foreground is flagged unmanaged.
		const auto unmanagedFg = TilingManager::resolveForeground(
		    other->hwnd(), other, active, false, false, false, true
		);
		QCOMPARE(unmanagedFg.focused, other);
		QVERIFY(unmanagedFg.unmanagedForeground);

		// Fake desktop (hwnd == nullptr) with unmanaged active window flags unmanaged.
		const auto fakeUnmanaged = TilingManager::resolveForeground(
		    nullptr, nullptr, active, false, false, false, false
		);
		QCOMPARE(fakeUnmanaged.focused, active);
		QVERIFY(fakeUnmanaged.unmanagedForeground);
	}

	void protectedWindowsRefuseInteractiveOperations_data() {
		QTest::addColumn<QString>("kind");
		QTest::newRow("fullscreen") << QStringLiteral("fullscreen");
		QTest::newRow("borderless_monitor") << QStringLiteral("borderless_monitor");
		QTest::newRow("borderless_workarea") << QStringLiteral("borderless_workarea");
		QTest::newRow("maximized") << QStringLiteral("maximized");
		QTest::newRow("minimized") << QStringLiteral("minimized");
		QTest::newRow("excluded") << QStringLiteral("excluded");
		QTest::newRow("disabled_monitor_included") << QStringLiteral("disabled_monitor_included");
		QTest::newRow("disabled_monitor_excluded") << QStringLiteral("disabled_monitor_excluded");
		QTest::newRow("unmanaged") << QStringLiteral("unmanaged");
		QTest::newRow("own_process") << QStringLiteral("own_process");
		QTest::newRow("elevated") << QStringLiteral("elevated");
	}

	void protectedWindowsRefuseInteractiveOperations() {
		QFETCH(QString, kind);

		FakeScreen* secondary = nullptr;
		const auto cleanupMonitor = qScopeGuard([&] {
			if (secondary != nullptr) removeMonitor(secondary);
		});
		if (kind.startsWith(QStringLiteral("disabled_monitor_"))) {
			secondary = addLeftMonitor();
		}
		fakeDesktop.monitors[0].work = QRect(0, 0, 1920, 1040);

		manager->setLayout(QStringLiteral("scrolling"));
		auto* tiledPeer = add(1, QStringLiteral("editor"));
		auto* subject = add(2, kind == QStringLiteral("excluded") ? QStringLiteral("game")
		                                                          : QStringLiteral("subject"));

		if (kind == QStringLiteral("excluded")) {
			manager->setExcluded({QStringLiteral("game")});
		} else if (kind == QStringLiteral("disabled_monitor_included")) {
			manager->setIncluded({QStringLiteral("screen:fixture-secondary")});
			QCOMPARE(manager->includedRuleCount(), 1);
			fakeWindow(tiledPeer->hwnd()).monitor = 1;
			fakeWindow(tiledPeer->hwnd()).frame = QRect(-1800, 100, 800, 600);
			fakeWindow(subject->hwnd()).monitor = 0;
			fakeWindow(subject->hwnd()).frame = QRect(100, 100, 800, 600);
		} else if (kind == QStringLiteral("disabled_monitor_excluded")) {
			manager->setExcluded({QStringLiteral("screen:fixture-secondary")});
			fakeWindow(subject->hwnd()).monitor = 1;
			fakeWindow(subject->hwnd()).frame = QRect(-1800, 100, 800, 600);
		} else if (kind == QStringLiteral("borderless_monitor")) {
			fakeWindow(subject->hwnd()).style = 0;
			fakeWindow(subject->hwnd()).frame = QRect(0, 0, 1920, 1080);
		} else if (kind == QStringLiteral("borderless_workarea")) {
			fakeWindow(subject->hwnd()).style = 0;
			fakeWindow(subject->hwnd()).frame = QRect(0, 0, 1920, 1040);
		} else if (kind == QStringLiteral("maximized")) {
			fakeWindow(subject->hwnd()).maximized = true;
			fakeWindow(subject->hwnd()).frame = QRect(0, 0, 1920, 1040);
		} else if (kind == QStringLiteral("minimized")) {
			fakeWindow(subject->hwnd()).minimized = true;
		} else if (kind == QStringLiteral("own_process")) {
			fakeWindow(subject->hwnd()).own = true;
		} else if (kind == QStringLiteral("elevated")) {
			fakeWindow(subject->hwnd()).elevated = true;
		}

		enable();

		if (kind == QStringLiteral("fullscreen")) {
			fakeWindow(subject->hwnd()).fullscreen = true;
			fakeWindow(subject->hwnd()).frame = QRect(0, 0, 1920, 1080);
			emit subject->fullscreenChanged();
			manager->sync();
		} else if (kind == QStringLiteral("unmanaged")) {
			manager->unmanage(subject);
			manager->sync();
		}

		fakeDesktop.active = subject->hwnd();
		QCOMPARE(manager->classifyInteractive(subject), TilingManager::InteractiveTarget::Protected);
		QVERIFY(!manager->canFocusCandidate(subject, false));
		QVERIFY(!manager->canFocusCandidate(subject, true));

		const auto beforeFrame = fakeWindow(subject->hwnd()).frame;
		const auto beforeMoves = fakeWindow(subject->hwnd()).moves;
		const auto peerMovesBefore = fakeWindow(tiledPeer->hwnd()).moves;
		using Edge = TilingManager::Edge;

		// Exercise the dispatcher's fallback decisions for every protection
		// reason, including both the monitor allowlist and denylist.
		for (const auto* direction: {"l", "r"}) {
			QVERIFY(qs::hyprland::ipc::directional::moveWindow(direction, [](WORD) {
				QFAIL("A refused move must not send a Windows shortcut");
			}));
			QVERIFY(qs::hyprland::ipc::directional::moveFocus(WindowTracker::instance(), direction));
		}
		QVERIFY(!manager->moveDirection(Edge::Right));
		manager->moveFloating(subject, Edge::Right);
		TilingManager::resizeFloating(subject, 500, 400, true);
		TilingManager::center(subject);
		QVERIFY(!manager->swapDirection(Edge::Right));
		QVERIFY(!manager->focusDirection(Edge::Right));
		QVERIFY(!manager->focusDirection(Edge::Left));
		QVERIFY(!manager->moveIntoColumn(subject, Edge::Right));
		QVERIFY(!manager->scrollColumns(subject, 1));
		QVERIFY(!manager->focusColumn(subject, Edge::Right));
		QVERIFY(!manager->toggleSplit(subject));
		QVERIFY(!manager->swapSplit(subject));
		QVERIFY(!manager->splitRatio(subject, 0.6, true));
		QVERIFY(!manager->resizeTiled(subject, 80, 0));
		QVERIFY(!manager->focusMaster(subject));
		QVERIFY(!manager->swapWithMaster(subject));
		QVERIFY(!manager->toggleFullWidth(subject));

		QCOMPARE(fakeWindow(subject->hwnd()).frame, beforeFrame);
		QCOMPARE(fakeWindow(subject->hwnd()).moves, beforeMoves);
		QCOMPARE(fakeWindow(tiledPeer->hwnd()).moves, peerMovesBefore);
		QCOMPARE(fakeDesktop.active, subject->hwnd());

		// Maximization alone permits restore. It must not override any of
		// the other protections, even for an explicit window selector.
		auto& native = fakeWindow(subject->hwnd());
		native.maximized = true;
		qs::hyprland::ipc::dispatchFullscreen(subject, u"address:2", 1);
		if (kind == "maximized") QCOMPARE(native.maximizeRequests, QList<bool> {false});
		else QVERIFY(native.maximizeRequests.isEmpty());

		if (secondary) {
			// A saved slot on the allowed monitor must not authorize a
			// restore on the currently excluded monitor.
			manager->managed.at(subject).restoreScreen = tiledPeer->screen();
			qs::hyprland::ipc::dispatchFullscreen(subject, u"address:2", 1);
			QVERIFY(native.maximizeRequests.isEmpty());
		}
	}

	void eligibleFloatingAndTiledNavigationPreserveLegitimateOperations() {
		auto* secondary = addLeftMonitor();
		const auto cleanupMonitor = qScopeGuard([&] { removeMonitor(secondary); });
		fakeDesktop.monitors[0].work = QRect(0, 0, 1920, 1040);

		manager->setExcluded({QStringLiteral("screen:fixture-secondary")});
		manager->setGapsOut(10);

		auto* a = add(1, QStringLiteral("editor"));
		auto* b = add(2, QStringLiteral("editor"));
		auto* floating = add(3, QStringLiteral("editor"));
		enable();

		QCOMPARE(manager->setFloatingDetailed(floating, true, false), FloatingChangeResult::Changed);
		manager->sync();
		QCOMPARE(manager->classifyInteractive(floating), TilingManager::InteractiveTarget::EligibleFloating);
		QVERIFY(manager->canFocusCandidate(floating, true));
		QVERIFY(manager->canFocusCandidate(floating, false));

		// Eligible floating window can still be explicitly moved, resized, and centered.
		using Edge = TilingManager::Edge;
		fakeWindow(floating->hwnd()).frame = QRect(300, 200, 400, 300);
		fakeDesktop.active = floating->hwnd();
		manager->moveFloating(floating, Edge::Left);
		QCOMPARE(fakeWindow(floating->hwnd()).frame.left(), 10);
		manager->moveFloating(floating, Edge::Right);
		QCOMPARE(fakeWindow(floating->hwnd()).frame.right(), 1920 - 10 - 1);
		TilingManager::resizeFloating(floating, 500, 360, true);
		QCOMPARE(fakeWindow(floating->hwnd()).frame.size(), QSize(500, 360));
		TilingManager::center(floating);
		QCOMPARE(fakeWindow(floating->hwnd()).frame, QRect((1920 - 500) / 2, (1040 - 360) / 2, 500, 360));

		// Tiled window moves normally within the layout and stops at a disabled monitor edge.
		fakeDesktop.active = a->hwnd();
		auto* layoutBefore = manager->managed.at(a).layout;
		const auto aMovesBefore = fakeWindow(a->hwnd()).moves;
		QVERIFY(layoutBefore != nullptr);
		QVERIFY(qs::hyprland::ipc::directional::moveWindow("l", [](WORD) {
			QFAIL("A disabled monitor edge must not send a Windows shortcut");
		}));
		QCOMPARE(manager->managed.at(a).layout, layoutBefore);
		QCOMPARE(manager->managed.at(a).layout->screen, QGuiApplication::primaryScreen());
		QCOMPARE(fakeWindow(a->hwnd()).moves, aMovesBefore);

		// When the adjacent monitor is enabled, moving across the edge moves to it.
		manager->setExcluded({});
		manager->sync();
		QVERIFY(qs::hyprland::ipc::directional::moveWindow("l", [](WORD) {
			QFAIL("A tiled move must not send a Windows shortcut");
		}));
		QCOMPARE(manager->managed.at(a).layout->screen, secondary->screen());
		QVERIFY(manager->isTiled(b));

		// Screen allowlist also blocks moving back onto a non-allowlisted monitor.
		fakeWindow(a->hwnd()).monitor = 1;
		manager->setIncluded({QStringLiteral("screen:fixture-secondary")});
		QCOMPARE(manager->includedRuleCount(), 1);
		manager->sync();
		QVERIFY(manager->isTiled(a));
		QVERIFY(manager->moveDirection(Edge::Right));
		QCOMPARE(manager->managed.at(a).layout->screen, secondary->screen());
	}

	void scrollingNoOpCommandsSkipSettleWhilePreservingHandledAndWrap() {
		manager->setLayout(QStringLiteral("scrolling"));
		manager->setScrollingColumnWidth(1.0);
		auto* a = add(1, QStringLiteral("editor"));
		enable();

		auto* layout = manager->managed.at(a).layout;
		QVERIFY(layout != nullptr);
		fakeDesktop.active = a->hwnd();
		manager->dirtyLayouts.clear();
		manager->syncTimer.stop();

		auto assertNoOp = [&](bool handled) {
			QVERIFY(handled);
			QVERIFY(manager->dirtyLayouts.isEmpty());
			QVERIFY(!manager->syncTimer.isActive());
		};
		using Edge = TilingManager::Edge;

		assertNoOp(manager->scrollColumns(a, 1));
		assertNoOp(manager->scrollColumns(a, -1));
		assertNoOp(manager->scrollView(a, 0));
		assertNoOp(manager->scrollView(a, -100));
		assertNoOp(manager->focusColumn(a, Edge::Left));
		assertNoOp(manager->focusColumn(a, Edge::Right));
		assertNoOp(manager->moveIntoColumn(a, Edge::Left));
		assertNoOp(manager->moveIntoColumn(a, Edge::Top));
		assertNoOp(manager->swapColumn(a, Edge::Left));
		assertNoOp(manager->swapColumn(a, Edge::Top));
		assertNoOp(manager->promote(a));
		assertNoOp(manager->centerColumn(a));
		assertNoOp(manager->columnWidth(a, 1.0, false));
		assertNoOp(manager->allColumnsWidth(a, 1.0));
		assertNoOp(manager->fitColumns(a, tiling::FitMode::Active));
		assertNoOp(manager->toggleFullWidth(a));

		// With a second column, edge no-ops still skip settle while real changes settle
		// and focusColumn keeps its wrap rule intact.
		manager->setScrollingColumnWidth(0.5);
		auto* b = add(2, QStringLiteral("browser"));
		manager->manage(b);
		manager->sync();

		auto* scroll = TilingManager::scrollingOf(layout);
		QVERIFY(scroll != nullptr);
		scroll->activate(TilingManager::idOf(a));
		fakeDesktop.active = a->hwnd();
		manager->dirtyLayouts.clear();
		manager->syncTimer.stop();

		assertNoOp(manager->scrollColumns(a, -1));
		assertNoOp(manager->moveIntoColumn(a, Edge::Left));

		QVERIFY(manager->columnWidth(a, 0.75, false));
		QVERIFY(manager->dirtyLayouts.contains(layout));
		manager->sync();

		// Wrap rule on neighbor(..., true) stays enabled (left from col 0 wraps to col 1).
		QCOMPARE(scroll->neighbor(TilingManager::idOf(a), Edge::Left, true), TilingManager::idOf(b));
	}

	void scrollViewBeforeFocusAcknowledgement_data() {
		QTest::addColumn<bool>("adjacent");
		QTest::newRow("continuous") << false;
		QTest::newRow("adjacent-display") << true;
	}

	void scrollViewBeforeFocusAcknowledgement() {
		QFETCH(bool, adjacent);
		auto* left = adjacent ? addLeftMonitor() : nullptr;
		auto cleanupMonitor = qScopeGuard([&] { if (left) removeMonitor(left); });
		QList<HWND> requests;
		fakeDesktop.activations = &requests;
		auto stopRecording = qScopeGuard([] { fakeDesktop.activations = nullptr; });
		manager->setLayout("scrolling");
		manager->setScrollingColumnWidth(1.0);
		manager->setGapsIn(0);
		manager->setGapsOut(0);
		add(1);
		add(2);
		add(3);
		enable();
		auto* layout = manager->managed.at(windows.first()).layout;
		auto* scroll = TilingManager::scrollingOf(layout);
		QVERIFY(scroll);
		QCOMPARE(scroll->columnCount(), 3);
		auto at = [&](int column) { return manager->windowOf(scroll->column(column).first()); };
		auto* a = at(0);
		auto* b = at(1);
		auto* c = at(2);
		auto* tracker = WindowTracker::instance();
		tracker->deliverForegroundEvent(a->hwnd());
		manager->sync();
		QCOMPARE(scroll->view(), 0);

		auto step = [&](int pixels) {
			QVERIFY(manager->scrollView(a, pixels));
			manager->sync();
			for (auto* w: windows) {
				const auto frame = fakeWindow(w->hwnd()).frame;
				if (adjacent) QVERIFY(!frame.intersects(fakeDesktop.monitors[1].monitor));
			}
		};
		step(600);
		QCOMPARE(scroll->view(), adjacent ? 0 : 600);
		QVERIFY(requests.isEmpty());
		// A refresh with unchanged monitor/gap data must preserve accumulated pixels.
		manager->markLayout(layout);
		manager->sync();
		step(600);
		QCOMPARE(scroll->active(), TilingManager::idOf(b));
		QCOMPARE(requests, QList<HWND> {b->hwnd()});
		QCOMPARE(tracker->activeWindow(), a);
		const auto before = scroll->view();
		QVERIFY(manager->scrollView(a, 0));
		QCOMPARE(scroll->view(), before);
		QVERIFY(manager->dirtyLayouts.isEmpty());
		step(600);
		QCOMPARE(requests.size(), 1);
		step(600);
		if (!adjacent) step(600);
		QCOMPARE(scroll->active(), TilingManager::idOf(c));
		QCOMPARE(requests, (QList<HWND> {b->hwnd(), c->hwnd()}));
		step(-600);
		step(-600);
		QCOMPARE(scroll->active(), TilingManager::idOf(b));
		QCOMPARE(requests, (QList<HWND> {b->hwnd(), c->hwnd(), b->hwnd()}));

		tracker->deliverForegroundEvent(b->hwnd());
		const auto acknowledged = scroll->view();
		QVERIFY(manager->scrollView(b, 0));
		QCOMPARE(scroll->view(), acknowledged);
		QCOMPARE(requests.size(), 3);
	}

	void scrollViewDoesNotReclaimFocusAfterExternalSwitch() {
		QList<HWND> requests;
		fakeDesktop.activations = &requests;
		auto stopRecording = qScopeGuard([] { fakeDesktop.activations = nullptr; });
		manager->setLayout("scrolling");
		manager->setScrollingColumnWidth(1.0);
		auto* a = add(1);
		add(2);
		auto* external = add(3);
		enable();
		QVERIFY(manager->setFloating(external, true, false));
		manager->sync();
		auto* tracker = WindowTracker::instance();
		tracker->deliverForegroundEvent(a->hwnd());
		manager->sync();
		auto* layout = manager->managed.at(a).layout;
		QVERIFY(manager->scrollView(a, 1920));
		QCOMPARE(requests.size(), 1);
		tracker->deliverForegroundEvent(external->hwnd());
		manager->sync();
		auto* scroll = TilingManager::scrollingOf(layout);
		const auto before = scroll->view();
		QVERIFY(!manager->scrollView(a, -1920));
		QCOMPARE(scroll->view(), before);
		manager->refocus(layout);
		manager->settle(layout);
		QCOMPARE(requests.size(), 1);
		QCOMPARE(tracker->activeWindow(), external);
	}

	void settleAndRefocusNeverStealFocusFromProtectedOrUnmanagedWindows() {
		manager->setLayout(QStringLiteral("scrolling"));
		auto* a = add(1, QStringLiteral("editor"));
		auto* b = add(2, QStringLiteral("browser"));
		auto* unmanaged = add(3, QStringLiteral("overlay"));
		enable();

		auto* layout = manager->managed.at(a).layout;
		auto* scroll = TilingManager::scrollingOf(layout);
		QVERIFY(scroll != nullptr);
		manager->unmanage(unmanaged);
		manager->sync();

		// Unmanaged active window: focusIdleStrip, refocus, and settle must not activate b.
		scroll->activate(TilingManager::idOf(b));
		fakeDesktop.active = unmanaged->hwnd();
		QVERIFY(!manager->focusIdleStrip());
		manager->refocus(layout);
		manager->settle(layout);
		QCOMPARE(fakeDesktop.active, unmanaged->hwnd());

		// Fullscreen active window on the same layout: refocus and settle must not activate b.
		fakeWindow(a->hwnd()).fullscreen = true;
		fakeWindow(a->hwnd()).frame = QRect(0, 0, 1920, 1080);
		emit a->fullscreenChanged();
		manager->sync();

		scroll->activate(TilingManager::idOf(b));
		fakeDesktop.active = a->hwnd();
		manager->refocus(layout);
		manager->settle(layout);
		QCOMPARE(fakeDesktop.active, a->hwnd());
	}
};

} // namespace qs::windows

int main(int argc, char** argv) {
	qputenv("QT_QPA_PLATFORM", "offscreen");
	QGuiApplication app(argc, argv);
	qs::windows::TilingManagerTest test;
	return QTest::qExec(&test, argc, argv);
}

#include "tiling_manager_test.moc"
