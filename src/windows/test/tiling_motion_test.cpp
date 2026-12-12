#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>
#include <vector>

#include <qguiapplication.h>
#include <qlogging.h>
#include <qpa/qplatformscreen.h>
#include <qpa/qwindowsysteminterface.h>
#include <qsignalspy.h>
#include <qtest.h>

#include "../tiling.hpp"
#include "../tiling_motion.hpp"
#include "tiling_fake_desktop.hpp"

namespace qs::windows {

namespace {

class BenchScreen: public QPlatformScreen {
public:
	BenchScreen(QRect geometry, qreal ratio, qreal hz, QString name)
	    : rect(geometry)
	    , ratio(ratio)
	    , rate(hz)
	    , label(std::move(name)) {}
	[[nodiscard]] QRect geometry() const override { return this->rect; }
	[[nodiscard]] int depth() const override { return 32; }
	[[nodiscard]] QImage::Format format() const override { return QImage::Format_RGB32; }
	[[nodiscard]] QString name() const override { return this->label; }
	[[nodiscard]] qreal devicePixelRatio() const override { return this->ratio; }
	[[nodiscard]] QDpi logicalDpi() const override { return {96, 96}; }
	[[nodiscard]] qreal refreshRate() const override { return this->rate; }

private:
	QRect rect;
	qreal ratio;
	qreal rate;
	QString label;
};

struct Percentiles {
	double p50 = 0.0;
	double p95 = 0.0;
};

Percentiles percentiles(std::vector<double> samples) {
	if (samples.empty()) return {};
	std::sort(samples.begin(), samples.end());
	auto at = [&](double p) {
		const auto idx = static_cast<std::size_t>(
		    std::ceil(p * static_cast<double>(samples.size()))
		);
		return samples[std::min(samples.size() - 1, idx > 0 ? idx - 1 : std::size_t(0))];
	};
	return {at(0.50), at(0.95)};
}

int dwmFrames(double simulatedMs, double hz) {
	if (simulatedMs <= 0.0) return 0;
	return static_cast<int>(std::ceil(simulatedMs / (1000.0 / hz)));
}

} // namespace

class TilingMotionTest: public QObject {
	Q_OBJECT;

	using Edge = TilingManager::Edge;

	TilingManager* manager = nullptr;
	QList<TrackedWindow*> windows;
	QList<BenchScreen*> extraScreens;

	TrackedWindow* add(quintptr id, int monitor = 0) {
		auto* window = new TrackedWindow(id);
		fakeDesktop.windows.insert(window->hwnd(), FakeWindow {});
		fakeWindow(window->hwnd()).monitor = monitor;
		this->windows.append(window);
		WindowTracker::instance()->fixtures.append(window);
		return window;
	}

	QScreen* addMonitor(const QRect& physical, qreal dpr, qreal hz, const QString& name) {
		auto* platform = new BenchScreen(QRect(physical.topLeft(), physical.size() / dpr), dpr, hz, name);
		QWindowSystemInterface::handleScreenAdded(platform);
		QWindowSystemInterface::flushWindowSystemEvents();
		if (fakeDesktop.screens.isEmpty()) fakeDesktop.screens = {QGuiApplication::primaryScreen()};
		fakeDesktop.monitors.append({physical, physical, true});
		fakeDesktop.screens.append(platform->screen());
		this->extraScreens.append(platform);
		return platform->screen();
	}

	void resetCounters() {
		for (auto* w: this->windows) {
			auto& native = fakeWindow(w->hwnd());
			native.moves = 0;
			native.styleReads = 0;
			native.frameReads = 0;
			native.maxPendingMoves = 0;
			native.maxStaleMoves = 0;
			native.firstMoveAppliedAt = -1;
			native.lastMoveAppliedAt = -1;
		}
	}

	struct Counters {
		int moves = 0;
		int styleReads = 0;
		int frameReads = 0;
		int maxPendingMoves = 0;
		int maxStaleMoves = 0;
	};

	Counters sumCounters() const {
		Counters total;
		for (auto* w: this->windows) {
			const auto& native = fakeWindow(w->hwnd());
			total.moves += native.moves;
			total.styleReads += native.styleReads;
			total.frameReads += native.frameReads;
			total.maxPendingMoves = qMax(total.maxPendingMoves, native.maxPendingMoves);
			total.maxStaleMoves = qMax(total.maxStaleMoves, native.maxStaleMoves);
		}
		return total;
	}

	int deliverDueMoves(qint64 upTo) {
		int delivered = 0;
		for (;;) {
			TrackedWindow* earliestWindow = nullptr;
			qint64 earliestAt = upTo + 1;
			for (auto* w: this->windows) {
				auto& native = fakeWindow(w->hwnd());
				if (!native.pendingMoves.isEmpty() && native.pendingMoves.first().applyAt < earliestAt) {
					earliestAt = native.pendingMoves.first().applyAt;
					earliestWindow = w;
				}
			}
			if (earliestWindow == nullptr) break;
			auto& native = fakeWindow(earliestWindow->hwnd());
			auto move = native.pendingMoves.takeFirst();
			if (move.applyAt > fakeDesktop.now) fakeDesktop.now = move.applyAt;
			applyFakeRawMove(native, move.rawRect, fakeDesktop.now);
			emit earliestWindow->rectChanged();
			delivered++;
		}
		return delivered;
	}

	void runSimulatedUntilIdle(int maxMs = 2000) {
		const qint64 limit = fakeDesktop.now + maxMs;
		qint64 nextSnapAt = -1;
		qint64 nextVerifyAt = -1;
		qint64 nextDeadlineAt = -1;

		auto refreshTimers = [&]() {
			if (!manager->snapTimer.isActive()) {
				nextSnapAt = -1;
			} else if (nextSnapAt < fakeDesktop.now) {
				nextSnapAt = fakeDesktop.now + qMax(1, manager->snapTimer.interval());
			}
			if (!manager->verifyTimer.isActive()) {
				nextVerifyAt = -1;
			} else if (nextVerifyAt < fakeDesktop.now) {
				nextVerifyAt = fakeDesktop.now + qMax(1, manager->verifyTimer.interval());
			}
			if (!manager->deadlineTimer.isActive()) {
				nextDeadlineAt = -1;
			} else if (nextDeadlineAt < fakeDesktop.now) {
				nextDeadlineAt = fakeDesktop.now + qMax(1, manager->deadlineTimer.interval());
			}
		};

		for (int guard = 0; guard < 2000 && fakeDesktop.now <= limit; ++guard) {
			refreshTimers();
			qint64 nextEvent = std::numeric_limits<qint64>::max();
			enum class Event { None, Sync, Verify, Snap, Move, Deadline };
			Event kind = Event::None;
			TrackedWindow* moveWindow = nullptr;

			if (manager->syncTimer.isActive()) {
				const qint64 due = manager->syncDueAt > 0
				                     ? manager->syncDueAt
				                     : fakeDesktop.now + manager->syncTimer.interval();
				if (due < nextEvent) {
					nextEvent = due;
					kind = Event::Sync;
				}
			}
			for (auto* w: this->windows) {
				const auto& native = fakeWindow(w->hwnd());
				if (!native.pendingMoves.isEmpty() && native.pendingMoves.first().applyAt < nextEvent) {
					nextEvent = native.pendingMoves.first().applyAt;
					kind = Event::Move;
					moveWindow = w;
				}
			}
			if (nextVerifyAt >= 0 && nextVerifyAt < nextEvent) {
				nextEvent = nextVerifyAt;
				kind = Event::Verify;
			}
			if (nextSnapAt >= 0 && nextSnapAt < nextEvent) {
				nextEvent = nextSnapAt;
				kind = Event::Snap;
			}
			if (nextDeadlineAt >= 0 && nextDeadlineAt < nextEvent) {
				nextEvent = nextDeadlineAt;
				kind = Event::Deadline;
			}
			if (kind == Event::None || nextEvent > limit) break;

			if (nextEvent > fakeDesktop.now) fakeDesktop.now = nextEvent;
			switch (kind) {
			case Event::Sync:
				manager->syncTimer.stop();
				manager->syncDueAt = 0;
				manager->sync();
				break;
			case Event::Move: {
				auto& native = fakeWindow(moveWindow->hwnd());
				auto move = native.pendingMoves.takeFirst();
				applyFakeRawMove(native, move.rawRect, fakeDesktop.now);
				emit moveWindow->rectChanged();
				break;
			}
			case Event::Verify:
				manager->verifyTimer.stop();
				nextVerifyAt = -1;
				manager->verify();
				break;
			case Event::Snap:
				nextSnapAt = -1;
				manager->stepSnaps();
				if (manager->snapTimer.isActive()) {
					nextSnapAt = fakeDesktop.now + qMax(1, manager->snapTimer.interval());
				}
				break;
			case Event::Deadline:
				manager->deadlineTimer.stop();
				nextDeadlineAt = -1;
				manager->onDeadline();
				break;
			case Event::None: break;
			}
		}
	}

	void enable() {
		manager->setEnabled(true);
		manager->sync();
	}

	void drain() { QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall); }

	int settleSnaps() {
		int steps = 0;
		while (manager->snapTimer.isActive() && steps < 64) {
			const int stepMs = qMax(1, manager->snapTimer.interval());
			fakeDesktop.now += stepMs;
			manager->stepSnaps();
			steps++;
		}
		return steps;
	}

	int fireScheduledSyncAndMeasureLatency() {
		if (!manager->syncTimer.isActive()) return 0;
		const int delay = manager->syncTimer.interval();
		manager->syncTimer.stop();
		fakeDesktop.now += delay;
		manager->sync();
		return delay;
	}

	void moveDragged(TrackedWindow* window, const QPoint& cursor) {
		auto& native = fakeWindow(window->hwnd());
		native.frame.translate(cursor - fakeDesktop.cursor);
		fakeDesktop.cursor = cursor;
		emit WindowTracker::instance()->movingLocationChanged(window);
	}

private slots:
	void init() {
		fakeDesktop = {};
		manager = new TilingManager(QStringLiteral("Local\\QuickshellTiling-motion-fixture"));
	}

	void cleanup() {
		manager->setEnabled(false);
		delete manager;
		manager = nullptr;
		for (auto* platform: this->extraScreens) QWindowSystemInterface::handleScreenRemoved(platform);
		QWindowSystemInterface::flushWindowSystemEvents();
		this->extraScreens.clear();
		qDeleteAll(this->windows);
		this->windows.clear();
		WindowTracker::instance()->fixtures.clear();
	}

	void motionHelperMathAndPolicy() {
		namespace motion = tiling::motion;

		QCOMPARE(motion::stepIntervalMs(0.0), 16);
		QCOMPARE(motion::stepIntervalMs(-10.0), 16);
		QCOMPARE(motion::stepIntervalMs(60.0), 16);
		QCOMPARE(motion::stepIntervalMs(120.0), 8);
		QCOMPARE(motion::stepIntervalMs(144.0), 7);
		QCOMPARE(motion::stepIntervalMs(240.0), 4);
		QCOMPARE(motion::stepIntervalMs(360.0), 4);

		QCOMPARE(motion::easeOutCubic(-0.5), 0.0);
		QCOMPARE(motion::easeOutCubic(0.0), 0.0);
		QVERIFY(motion::easeOutCubic(0.25) > 0.5);
		QVERIFY(motion::easeOutCubic(0.5) > motion::easeOutCubic(0.25));
		QCOMPARE(motion::easeOutCubic(1.0), 1.0);
		QCOMPARE(motion::easeOutCubic(2.0), 1.0);

		const QRect from(10, 10, 900, 1000);
		const QRect to(960, 10, 900, 1000);
		QCOMPARE(motion::interpolateRect(from, to, 0.0), from);
		QCOMPARE(motion::interpolateRect(from, to, 1.0), to);
		const auto mid = motion::interpolateRect(from, to, 0.5);
		QVERIFY(mid.left() > from.left() && mid.left() < to.left());

		QCOMPARE(motion::edgeDragScheduleDelayMs(1000, 0, 16), 0);
		QCOMPARE(motion::edgeDragScheduleDelayMs(1016, 1000, 16), 0);
		QCOMPARE(motion::edgeDragScheduleDelayMs(1020, 1000, 16), 0);
		QCOMPARE(motion::edgeDragScheduleDelayMs(1005, 1000, 16), 11);
		QCOMPARE(motion::edgeDragScheduleDelayMs(995, 1000, 16), 0);

		const QRect bounds(0, 0, 1920, 1080);
		const QList<QRect> obstacles {QRect(20, 20, 930, 1040), QRect(970, 20, 930, 1040)};
		const QPoint gapCursor(960, 540);
		const auto safe = motion::safeGapZone(bounds, gapCursor, obstacles);
		QVERIFY(safe.isValid());
		QVERIFY(safe.contains(gapCursor));
		QVERIFY(bounds.contains(safe));
		for (const auto& obstacle: obstacles) QVERIFY(!safe.intersects(obstacle));
		QVERIFY(motion::safeGapZone(bounds, QPoint(100, 100), obstacles).isNull());
		QVERIFY(motion::safeGapZone(bounds, QPoint(-5, 100), obstacles).isNull());

		motion::InteractiveMotionEligibility base {
		    .animationsEnabled = true,
		    .elevated = false,
		    .offscreen = false,
		    .dpiVirtualized = false,
		    .hung = false,
		    .sameMonitor = true,
		    .committedCrossMonitor = false,
		    .movingTiles = 2,
		    .from = from,
		    .target = to,
		};
		QVERIFY(base.eligible());

		auto checkDisabled = [&](auto mutate) {
			auto copy = base;
			mutate(copy);
			QVERIFY(!copy.eligible());
		};
		checkDisabled([](auto& c) { c.animationsEnabled = false; });
		checkDisabled([](auto& c) { c.elevated = true; });
		checkDisabled([](auto& c) { c.offscreen = true; });
		checkDisabled([](auto& c) { c.dpiVirtualized = true; });
		checkDisabled([](auto& c) { c.hung = true; });
		checkDisabled([](auto& c) { c.sameMonitor = false; });
		checkDisabled([](auto& c) { c.committedCrossMonitor = true; });
		checkDisabled([](auto& c) { c.movingTiles = 0; });
		checkDisabled([](auto& c) { c.movingTiles = motion::MAX_INTERACTIVE_ANIMATED_TILES + 1; });
		checkDisabled([](auto& c) { c.target = c.from.translated(2, 0); });

		// decideMotionStep policy checks.
		QCOMPARE(
		    motion::decideMotionStep(100, 116, 1.0, true, false, false),
		    motion::MotionStepAction::Finalize
		);
		QCOMPARE(
		    motion::decideMotionStep(108, 116, 0.4, false, false, true),
		    motion::MotionStepAction::WaitForCadence
		);
		QCOMPARE(
		    motion::decideMotionStep(116, 116, 0.5, true, false, true),
		    motion::MotionStepAction::WaitForInFlight
		);
		QCOMPARE(
		    motion::decideMotionStep(116, 116, 0.9, false, true, true),
		    motion::MotionStepAction::Finalize
		);
		QCOMPARE(
		    motion::decideMotionStep(116, 116, 0.5, false, false, false),
		    motion::MotionStepAction::WaitForCadence
		);
		QCOMPARE(
		    motion::decideMotionStep(116, 116, 0.5, false, false, true),
		    motion::MotionStepAction::SendIntermediate
		);

		// finalizeInsteadOfIntermediate: unknown latency never finalizes,
		// and the boundary is exactly now + latency == finalizeAt.
		QVERIFY(!motion::finalizeInsteadOfIntermediate(100, 0, 102));
		QVERIFY(!motion::finalizeInsteadOfIntermediate(100, -5, 102));
		QVERIFY(!motion::finalizeInsteadOfIntermediate(100, 1, 102));
		QVERIFY(motion::finalizeInsteadOfIntermediate(100, 2, 102));
		QVERIFY(motion::finalizeInsteadOfIntermediate(100, 50, 102));
		QVERIFY(!motion::finalizeInsteadOfIntermediate(50, 50, 102));
	}

	void interactiveSwapStartsImmediatelyAndEasesSmoothly() {
		auto* a = add(1);
		auto* b = add(2);
		fakeDesktop.active = a->hwnd();
		enable();
		const auto tileA = fakeWindow(a->hwnd()).frame;
		const auto tileB = fakeWindow(b->hwnd()).frame;

		QSignalSpy reported(manager->telemetry(), &tiling::TilingTelemetry::placementReported);
		QVERIFY(manager->swapDirection(Edge::Right));
		QVERIFY(manager->syncTimer.isActive());
		QCOMPARE(manager->syncTimer.interval(), 0);
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);

		// First visual step already moved at t=0; both tiles are animating.
		QVERIFY(manager->snapTimer.isActive());
		QVERIFY(manager->managed.at(a).snapping);
		QVERIFY(manager->managed.at(b).snapping);
		QVERIFY(fakeWindow(a->hwnd()).frame.left() > tileA.left());
		QVERIFY(fakeWindow(a->hwnd()).frame.left() < tileB.left());
		QVERIFY(fakeWindow(b->hwnd()).frame.left() < tileB.left());
		QVERIFY(fakeWindow(b->hwnd()).frame.left() > tileA.left());

		int lastA = fakeWindow(a->hwnd()).frame.left();
		int steps = 0;
		while (manager->snapTimer.isActive() && steps < 32) {
			fakeDesktop.now += manager->snapTimer.interval();
			manager->stepSnaps();
			QVERIFY(fakeWindow(a->hwnd()).frame.left() >= lastA);
			lastA = fakeWindow(a->hwnd()).frame.left();
			steps++;
		}
		QVERIFY(steps >= 3);
		QCOMPARE(fakeWindow(a->hwnd()).frame, tileB);
		QCOMPARE(fakeWindow(b->hwnd()).frame, tileA);
		QVERIFY(!manager->snapTimer.isActive());
		QVERIFY(!manager->syncTimer.isActive());

		manager->onRectChanged(a);
		manager->onRectChanged(b);
		manager->verify();
		drain();
		QCOMPARE(manager->managed.at(a).disposition, tiling::PlacementDisposition::Landed);
		QCOMPARE(manager->managed.at(b).disposition, tiling::PlacementDisposition::Landed);
		QVERIFY(reported.count() >= 4);
	}

	void midFlightSwapReversalInterruptsSmoothlyWithoutTeleport() {
		auto* a = add(1);
		auto* b = add(2);
		fakeDesktop.active = a->hwnd();
		enable();
		const auto tileA = fakeWindow(a->hwnd()).frame;
		const auto tileB = fakeWindow(b->hwnd()).frame;

		QSignalSpy reported(manager->telemetry(), &tiling::TilingTelemetry::placementReported);
		QVERIFY(manager->swapDirection(Edge::Right));
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		fakeDesktop.now += 40;
		manager->stepSnaps();

		const auto midA = fakeWindow(a->hwnd()).frame;
		QVERIFY(midA.left() > tileA.left() + 100);
		QVERIFY(midA.left() < tileB.left() - 20);
		reported.clear();

		// Reverse mid-flight: must supersede and ease back from midA, never jump to tileB.
		QVERIFY(manager->swapDirection(Edge::Left));
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		drain();

		bool sawSuperseded = false;
		for (const auto& entry: reported) {
			const auto outcome = qvariant_cast<tiling::PlacementOutcome>(entry.first());
			if (outcome.disposition == tiling::PlacementDisposition::Superseded) {
				sawSuperseded = true;
			}
		}
		QVERIFY(sawSuperseded);
		QCOMPARE(manager->managed.at(a).snapFrom, midA);
		QVERIFY(fakeWindow(a->hwnd()).frame.left() < midA.left());
		QVERIFY(fakeWindow(a->hwnd()).frame.left() > tileA.left());

		settleSnaps();
		QCOMPARE(fakeWindow(a->hwnd()).frame, tileA);
		QCOMPARE(fakeWindow(b->hwnd()).frame, tileB);
		QVERIFY(!manager->snapTimer.isActive());
	}

	void dragPickupMidFlightImmediatelyCancelsMotion() {
		auto* a = add(1);
		auto* b = add(2);
		fakeDesktop.active = a->hwnd();
		enable();
		const auto tileA = fakeWindow(a->hwnd()).frame;

		QVERIFY(manager->swapDirection(Edge::Right));
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		QVERIFY(manager->managed.at(a).snapping);
		QVERIFY(manager->managed.at(b).snapping);

		const auto pickedFrame = fakeWindow(a->hwnd()).frame;
		const auto movesBefore = fakeWindow(a->hwnd()).moves;
		fakeDesktop.cursor = pickedFrame.center();
		emit WindowTracker::instance()->moveSizeStarted(a, MoveSizeOperation::Move);

		QVERIFY(!manager->managed.at(a).snapping);
		QVERIFY(manager->managed.at(b).snapping);
		settleSnaps();
		QCOMPARE(fakeWindow(a->hwnd()).moves, movesBefore);
		QCOMPARE(fakeWindow(b->hwnd()).frame, tileA);
		QVERIFY(!manager->snapTimer.isActive());

		// Also verify immediate snapTimer stop when the sole snapping window is picked up:
		// drop A back onto its own slot (Home) so only A animates home, then pick it up.
		const auto homeTarget = manager->managed.at(a).target;
		moveDragged(a, homeTarget.center() + QPoint(40, 40));
		emit WindowTracker::instance()->moveSizeEnded(a);
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		QVERIFY(manager->managed.at(a).snapping);
		QVERIFY(!manager->managed.at(b).snapping);
		QVERIFY(manager->snapTimer.isActive());
		emit WindowTracker::instance()->moveSizeStarted(a, MoveSizeOperation::Move);
		QVERIFY(!manager->managed.at(a).snapping);
		QVERIFY(!manager->snapTimer.isActive());
	}

	void reducedMotionFallsBackToImmediatePlacement() {
		fakeDesktop.animationsEnabled = false;
		auto* a = add(1);
		auto* b = add(2);
		fakeDesktop.active = a->hwnd();
		enable();
		const auto tileA = fakeWindow(a->hwnd()).frame;
		const auto tileB = fakeWindow(b->hwnd()).frame;

		resetCounters();
		QVERIFY(manager->swapDirection(Edge::Right));
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		QVERIFY(!manager->snapTimer.isActive());
		QVERIFY(!manager->managed.at(a).snapping);
		QVERIFY(!manager->managed.at(b).snapping);
		QCOMPARE(fakeWindow(a->hwnd()).frame, tileB);
		QCOMPARE(fakeWindow(b->hwnd()).frame, tileA);
		QCOMPARE(fakeWindow(a->hwnd()).moves, 1);
		QCOMPARE(fakeWindow(b->hwnd()).moves, 1);

		// Drag-drop swap under reduced motion also lands immediately without snapTimer.
		resetCounters();
		fakeDesktop.cursor = tileB.center();
		emit WindowTracker::instance()->moveSizeStarted(a, MoveSizeOperation::Move);
		moveDragged(a, tileA.center());
		emit WindowTracker::instance()->moveSizeEnded(a);
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		QVERIFY(!manager->snapTimer.isActive());
		QCOMPARE(fakeWindow(a->hwnd()).frame, tileA);
		QCOMPARE(fakeWindow(b->hwnd()).frame, tileB);

		// Settled self-resize also falls back to immediate placement when reduced motion is active.
		manager->onRectChanged(a);
		manager->verify();
		fakeWindow(a->hwnd()).frame = QRect(0, 0, 1600, 1000);
		manager->place(manager->managed.at(a), manager->managed.at(a).target);
		fakeDesktop.now += 250;
		manager->markWindow(a);
		manager->sync();
		QVERIFY(!manager->snapTimer.isActive());
		QCOMPARE(fakeWindow(a->hwnd()).frame, tileA);
	}

	void safetyGuardsForceImmediatePlacement_data() {
		QTest::addColumn<QString>("guard");
		QTest::newRow("cross-monitor") << QStringLiteral("cross-monitor");
		QTest::newRow("dpi-virtualized") << QStringLiteral("dpi-virtualized");
		QTest::newRow("elevated") << QStringLiteral("elevated");
		QTest::newRow("hung") << QStringLiteral("hung");
	}

	void safetyGuardsForceImmediatePlacement() {
		QFETCH(QString, guard);
		if (guard == QStringLiteral("cross-monitor")) {
			addMonitor(QRect(1920, 0, 1920, 1080), 1.5, 144.0, QStringLiteral("second-hidpi"));
			auto* a = add(1, 0);
			auto* b = add(2, 1);
			fakeDesktop.active = a->hwnd();
			enable();
			const auto tileB = fakeWindow(b->hwnd()).frame;
			QVERIFY(manager->swapDirection(Edge::Right));
			QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
			QVERIFY(!manager->managed.at(a).snapping);
			QVERIFY(!manager->managed.at(b).snapping);
			QVERIFY(!manager->snapTimer.isActive());
			QCOMPARE(fakeWindow(a->hwnd()).frame, tileB);
			return;
		}

		auto* a = add(1);
		auto* b = add(2);
		fakeDesktop.active = a->hwnd();
		if (guard == QStringLiteral("dpi-virtualized")) {
			fakeWindow(a->hwnd()).dpiAwareness = DPI_AWARENESS_UNAWARE;
			fakeWindow(a->hwnd()).dpiScale = 1.5;
		} else if (guard == QStringLiteral("hung")) {
			fakeWindow(a->hwnd()).hung = true;
		}
		enable();
		if (guard == QStringLiteral("elevated")) {
			auto& m = manager->managed.at(a);
			m.elevated = true;
			m.helperEligible = true;
		}

		QVERIFY(manager->swapDirection(Edge::Right));
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		QVERIFY(!manager->managed.at(a).snapping);
		// Non-guarded peer B may still animate smoothly on the same monitor.
		settleSnaps();
		QVERIFY(!manager->snapTimer.isActive());
	}

	void fullscreenMaximizedMinimizedAndGameProtectedMidFlight_data() {
		QTest::addColumn<QString>("kind");
		QTest::newRow("minimized") << QStringLiteral("minimized");
		QTest::newRow("maximized") << QStringLiteral("maximized");
		QTest::newRow("fullscreen") << QStringLiteral("fullscreen");
		QTest::newRow("game-borderless") << QStringLiteral("game-borderless");
		QTest::newRow("app-cloaked") << QStringLiteral("app-cloaked");
	}

	void fullscreenMaximizedMinimizedAndGameProtectedMidFlight() {
		QFETCH(QString, kind);
		fakeDesktop.monitors[0].work = {0, 0, 1920, 1040};
		auto* a = add(1);
		auto* b = add(2);
		fakeDesktop.active = a->hwnd();
		enable();

		QVERIFY(manager->swapDirection(Edge::Right));
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		QVERIFY(manager->managed.at(b).snapping);

		auto& nativeB = fakeWindow(b->hwnd());
		const auto movesBefore = nativeB.moves;
		if (kind == QStringLiteral("minimized")) {
			nativeB.minimized = true;
		} else if (kind == QStringLiteral("maximized")) {
			nativeB.maximized = true;
		} else if (kind == QStringLiteral("fullscreen")) {
			nativeB.fullscreen = true;
			nativeB.frame = fakeDesktop.monitors[0].monitor;
			nativeB.style &= ~WS_THICKFRAME;
		} else if (kind == QStringLiteral("game-borderless")) {
			nativeB.style &= ~WS_THICKFRAME;
			nativeB.exStyle |= WS_EX_TOPMOST;
			nativeB.frame = fakeDesktop.monitors[0].work;
		} else if (kind == QStringLiteral("app-cloaked")) {
			nativeB.cloak = FakeWindow::Cloak::App;
		}

		const auto protectedFrame = nativeB.frame;
		fakeDesktop.now += 20;
		manager->stepSnaps();
		QVERIFY(!manager->managed.at(b).snapping);
		QCOMPARE(nativeB.moves, movesBefore);
		QCOMPARE(nativeB.frame, protectedFrame);
		settleSnaps();
		QCOMPARE(nativeB.moves, movesBefore);
		QCOMPARE(nativeB.frame, protectedFrame);
	}

	void edgeDragCoalescesAtDisplayRefreshAndFlushesAtRelease_data() {
		QTest::addColumn<qreal>("hz");
		QTest::addColumn<int>("expectedInterval");
		QTest::newRow("60hz") << 60.0 << 16;
		QTest::newRow("144hz") << 144.0 << 7;
	}

	void edgeDragCoalescesAtDisplayRefreshAndFlushesAtRelease() {
		QFETCH(qreal, hz);
		QFETCH(int, expectedInterval);
		addMonitor(QRect(1920, 0, 1920, 1080), 1.0, hz, QStringLiteral("edge-%1hz").arg(int(hz)));
		auto* a = add(1, 1);
		add(2, 1);
		enable();

		QVERIFY(manager->beginEdgeDrag(a, false, false));
		manager->edgeDrag(QPoint(20, 0));
		QVERIFY(manager->syncTimer.isActive());
		QCOMPARE(manager->syncTimer.interval(), 0);
		QVERIFY(manager->motionLayouts.isEmpty());
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		QVERIFY(!manager->snapTimer.isActive());

		// Deltas arriving within one display frame coalesce onto the same due time.
		fakeDesktop.now += 2;
		manager->edgeDrag(QPoint(40, 0));
		QVERIFY(manager->syncTimer.isActive());
		const auto expectedDue = manager->syncDueAt;
		QCOMPARE(manager->syncTimer.interval(), expectedInterval - 2);
		fakeDesktop.now += 2;
		manager->edgeDrag(QPoint(60, 0));
		QCOMPARE(manager->syncDueAt, expectedDue);

		// Release upgrades the pending frame-paced timer to immediate 0 ms flush.
		manager->endEdgeDrag();
		QVERIFY(manager->syncTimer.isActive());
		QCOMPARE(manager->syncTimer.interval(), 0);
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		QVERIFY(!manager->snapTimer.isActive());
	}

	void backgroundSyncTimerStaysAtDefaultDelay() {
		auto* a = add(1);
		add(2);
		fakeDesktop.active = a->hwnd();
		enable();

		manager->setGapsIn(8);
		QVERIFY(manager->syncTimer.isActive());
		QCOMPARE(manager->syncTimer.interval(), 30);

		// An interactive command arriving during a pending background sync upgrades it to 0 ms.
		QVERIFY(manager->swapDirection(Edge::Right));
		QVERIFY(manager->syncTimer.isActive());
		QCOMPARE(manager->syncTimer.interval(), 0);
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		settleSnaps();
	}

	void delayedAsyncClientPreventsStaleBacklogAndLandsAccurately_data() {
		QTest::addColumn<int>("delayMs");
		QTest::newRow("slow-50ms") << 50;
		QTest::newRow("very-slow-150ms") << 150;
	}

	void delayedAsyncClientPreventsStaleBacklogAndLandsAccurately() {
		QFETCH(int, delayMs);
		auto* a = add(1);
		auto* b = add(2);
		fakeDesktop.active = a->hwnd();
		enable();
		const auto tileA = fakeWindow(a->hwnd()).frame;
		const auto tileB = fakeWindow(b->hwnd()).frame;

		fakeWindow(a->hwnd()).moveDelayMs = delayMs;
		fakeWindow(b->hwnd()).moveDelayMs = delayMs;
		resetCounters();

		QSignalSpy reported(manager->telemetry(), &tiling::TilingTelemetry::placementReported);
		QVERIFY(manager->swapDirection(Edge::Right));
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);

		// Initial move is queued asynchronously; frame has not updated yet.
		QCOMPARE(fakeWindow(a->hwnd()).pendingMoves.size(), 1);
		QCOMPARE(fakeWindow(b->hwnd()).pendingMoves.size(), 1);
		QCOMPARE(fakeWindow(a->hwnd()).frame, tileA);
		QCOMPARE(fakeWindow(b->hwnd()).frame, tileB);

		// Intermediate ticks while the initial move is still unapplied must not pile up moves.
		const int preApplyTicks = qMin(3, (delayMs - 1) / 16);
		for (int t = 0; t < preApplyTicks; ++t) {
			fakeDesktop.now += 16;
			manager->stepSnaps();
			QCOMPARE(fakeWindow(a->hwnd()).pendingMoves.size(), 1);
			QCOMPARE(fakeWindow(b->hwnd()).pendingMoves.size(), 1);
		}

		runSimulatedUntilIdle(1500);
		drain();

		QCOMPARE(fakeWindow(a->hwnd()).frame, tileB);
		QCOMPARE(fakeWindow(b->hwnd()).frame, tileA);
		QVERIFY(fakeWindow(a->hwnd()).pendingMoves.isEmpty());
		QVERIFY(fakeWindow(b->hwnd()).pendingMoves.isEmpty());
		QVERIFY(!manager->snapTimer.isActive());
		QVERIFY(!manager->syncTimer.isActive());

		// Bounded queue and sends: at most 1 stale move (only if finalize overlaps
		// an unapplied intermediate), zero false self-resize corrections.
		QVERIFY(fakeWindow(a->hwnd()).maxStaleMoves <= 1);
		QVERIFY(fakeWindow(b->hwnd()).maxStaleMoves <= 1);
		QVERIFY(fakeWindow(a->hwnd()).moves <= (delayMs >= 110 ? 2 : 4));
		QVERIFY(fakeWindow(b->hwnd()).moves <= (delayMs >= 110 ? 2 : 4));
		QCOMPARE(manager->managed.at(a).disposition, tiling::PlacementDisposition::Landed);
		QCOMPARE(manager->managed.at(b).disposition, tiling::PlacementDisposition::Landed);
		QCOMPARE(manager->managed.at(a).corrections, 0);
		QCOMPARE(manager->managed.at(b).corrections, 0);
		QCOMPARE(manager->managed.at(a).snaps, 0);
		QCOMPARE(manager->managed.at(b).snaps, 0);

		// Verify matching Accepted -> Landed placement identity for both windows.
		auto verifyAcceptedAndLanded = [&](TrackedWindow* w) {
			const auto expected = manager->managed.at(w).placement;
			bool sawAccepted = false;
			bool sawLanded = false;
			for (const auto& entry: reported) {
				const auto outcome = qvariant_cast<tiling::PlacementOutcome>(entry.first());
				if (outcome.identity != expected) continue;
				if (outcome.disposition == tiling::PlacementDisposition::Accepted) sawAccepted = true;
				if (outcome.disposition == tiling::PlacementDisposition::Landed) sawLanded = true;
			}
			QVERIFY(sawAccepted);
			QVERIFY(sawLanded);
		};
		verifyAcceptedAndLanded(a);
		verifyAcceptedAndLanded(b);
	}

	void rapidReverseSwapsOnDelayedClientNeverLoseFinalTarget() {
		// Case 1: Reverse back to original tileA before first async move lands.
		{
			auto* a = add(1);
			auto* b = add(2);
			fakeDesktop.active = a->hwnd();
			enable();
			const auto tileA = fakeWindow(a->hwnd()).frame;
			const auto tileB = fakeWindow(b->hwnd()).frame;

			fakeWindow(a->hwnd()).moveDelayMs = 60;
			fakeWindow(b->hwnd()).moveDelayMs = 60;
			resetCounters();

			QVERIFY(manager->swapDirection(Edge::Right));
			QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
			QCOMPARE(fakeWindow(a->hwnd()).pendingMoves.size(), 1);

			// Reverse at t=10ms while first move is still unapplied (frame is still tileA!).
			fakeDesktop.now += 10;
			QVERIFY(manager->swapDirection(Edge::Left));
			QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);

			// Must NOT falsely treat pre-move frame==tileA as Landed while move 1 is in flight,
			// and must NOT stack a second move during the reverse burst.
			QVERIFY(manager->managed.at(a).disposition != tiling::PlacementDisposition::Landed);
			QCOMPARE(fakeWindow(a->hwnd()).pendingMoves.size(), 1);
			QCOMPARE(fakeWindow(b->hwnd()).pendingMoves.size(), 1);

			runSimulatedUntilIdle(1500);
			drain();
			QCOMPARE(fakeWindow(a->hwnd()).frame, tileA);
			QCOMPARE(fakeWindow(b->hwnd()).frame, tileB);
			QCOMPARE(manager->managed.at(a).disposition, tiling::PlacementDisposition::Landed);
			QCOMPARE(manager->managed.at(b).disposition, tiling::PlacementDisposition::Landed);
			QCOMPARE(manager->managed.at(a).corrections, 0);
			QVERIFY(fakeWindow(a->hwnd()).maxStaleMoves <= 1);
			QVERIFY(!manager->snapTimer.isActive());
		}
		cleanup();
		init();

		// Case 2: 5-swap burst in 20ms on a 120ms delayed client.
		{
			auto* a = add(1);
			auto* b = add(2);
			fakeDesktop.active = a->hwnd();
			enable();
			const auto tileA = fakeWindow(a->hwnd()).frame;
			const auto tileB = fakeWindow(b->hwnd()).frame;

			fakeWindow(a->hwnd()).moveDelayMs = 120;
			fakeWindow(b->hwnd()).moveDelayMs = 120;
			resetCounters();

			QSignalSpy reported(manager->telemetry(), &tiling::TilingTelemetry::placementReported);
			for (int i = 0; i < 5; ++i) {
				if (i > 0) fakeDesktop.now += 5;
				QVERIFY(manager->swapDirection(i % 2 == 0 ? Edge::Right : Edge::Left));
				QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
				// Never more than 1 move in flight during the entire burst.
				QCOMPARE(fakeWindow(a->hwnd()).pendingMoves.size(), 1);
				QCOMPARE(fakeWindow(b->hwnd()).pendingMoves.size(), 1);
			}
			QCOMPARE(fakeWindow(a->hwnd()).maxStaleMoves, 0);

			runSimulatedUntilIdle(1500);
			drain();
			QCOMPARE(fakeWindow(a->hwnd()).frame, tileB);
			QCOMPARE(fakeWindow(b->hwnd()).frame, tileA);
			QCOMPARE(manager->managed.at(a).disposition, tiling::PlacementDisposition::Landed);
			QCOMPARE(manager->managed.at(b).disposition, tiling::PlacementDisposition::Landed);
			QVERIFY(fakeWindow(a->hwnd()).maxStaleMoves <= 1);
			QVERIFY(fakeWindow(a->hwnd()).moves <= 2);
			QVERIFY(fakeWindow(b->hwnd()).moves <= 2);

			int supersededCount = 0;
			for (const auto& entry: reported) {
				const auto outcome = qvariant_cast<tiling::PlacementOutcome>(entry.first());
				if (outcome.disposition == tiling::PlacementDisposition::Superseded) supersededCount++;
			}
			QVERIFY(supersededCount >= 8);
		}
	}

	void midFlightCancellationOnDelayedClientStopsFutureSends() {
		auto* a = add(1);
		auto* b = add(2);
		fakeDesktop.active = a->hwnd();
		enable();

		fakeWindow(a->hwnd()).moveDelayMs = 60;
		fakeWindow(b->hwnd()).moveDelayMs = 60;
		resetCounters();

		QVERIFY(manager->swapDirection(Edge::Right));
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		QCOMPARE(fakeWindow(a->hwnd()).moves, 1);
		QCOMPARE(fakeWindow(b->hwnd()).moves, 1);

		// Drag pickup cancels A while its first async move is still queued.
		fakeDesktop.cursor = fakeWindow(a->hwnd()).frame.center();
		emit WindowTracker::instance()->moveSizeStarted(a, MoveSizeOperation::Move);
		QVERIFY(!manager->managed.at(a).snapping);

		// Hide/minimize cancels B while its first async move is still queued.
		fakeWindow(b->hwnd()).minimized = true;
		fakeDesktop.now += 16;
		manager->stepSnaps();
		QVERIFY(!manager->managed.at(b).snapping);
		QVERIFY(!manager->snapTimer.isActive());

		// No additional moves sent to either cancelled window.
		QCOMPARE(fakeWindow(a->hwnd()).moves, 1);
		QCOMPARE(fakeWindow(b->hwnd()).moves, 1);

		// Vanish during an active delayed snap also stops cleanly and reports Vanished.
		cleanup();
		init();
		auto* c = add(1);
		auto* d = add(2);
		fakeDesktop.active = c->hwnd();
		enable();
		fakeWindow(c->hwnd()).moveDelayMs = 60;
		fakeWindow(d->hwnd()).moveDelayMs = 60;
		resetCounters();
		QSignalSpy reported(manager->telemetry(), &tiling::TilingTelemetry::placementReported);
		QVERIFY(manager->swapDirection(Edge::Right));
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		fakeWindow(c->hwnd()).exists = false;
		fakeDesktop.now += 16;
		manager->stepSnaps();
		QVERIFY(!manager->managed.at(c).snapping);
		QCOMPARE(manager->managed.at(c).disposition, tiling::PlacementDisposition::Vanished);
		QCOMPARE(fakeWindow(c->hwnd()).moves, 1);
	}

	void slowResizeEdgeDragAppliesBackpressureAndFlushesOnRelease() {
		addMonitor(QRect(1920, 0, 1920, 1080), 1.0, 144.0, QStringLiteral("slow-edge-144hz"));
		auto* a = add(1, 1);
		auto* b = add(2, 1);
		enable();

		fakeWindow(a->hwnd()).resizeDelayMs = 50;
		fakeWindow(b->hwnd()).resizeDelayMs = 50;
		resetCounters();

		QVERIFY(manager->beginEdgeDrag(a, false, false));
		for (int step = 1; step <= 40; ++step) {
			manager->edgeDrag(QPoint(step * 4, 0));
			if (manager->syncTimer.isActive() && manager->syncDueAt <= fakeDesktop.now) {
				manager->syncTimer.stop();
				manager->syncDueAt = 0;
				manager->sync();
			}
			for (int ms = 0; ms < 2; ++ms) {
				fakeDesktop.now += 1;
				deliverDueMoves(fakeDesktop.now);
				if (manager->syncTimer.isActive() && manager->syncDueAt <= fakeDesktop.now) {
					manager->syncTimer.stop();
					manager->syncDueAt = 0;
					manager->sync();
				}
			}
		}

		// Backpressure prevented 144Hz flood: only ~2 resizes per window during 80ms drag.
		QVERIFY(fakeWindow(a->hwnd()).moves <= 4);
		QVERIFY(fakeWindow(b->hwnd()).moves <= 4);
		QCOMPARE(fakeWindow(a->hwnd()).maxStaleMoves, 0);
		QCOMPARE(fakeWindow(b->hwnd()).maxStaleMoves, 0);

		// Release schedules immediate 0ms flush and delivers the final geometry cleanly.
		manager->endEdgeDrag();
		QVERIFY(manager->syncTimer.isActive());
		QCOMPARE(manager->syncTimer.interval(), 0);
		runSimulatedUntilIdle(1000);
		drain();

		const auto expectedA = manager->tileRect(manager->managed.at(a).layout, a);
		const auto expectedB = manager->tileRect(manager->managed.at(b).layout, b);
		QVERIFY(expectedA.width() > 1050);
		QCOMPARE(fakeWindow(a->hwnd()).frame, expectedA);
		QCOMPARE(fakeWindow(b->hwnd()).frame, expectedB);
		QCOMPARE(manager->managed.at(a).disposition, tiling::PlacementDisposition::Landed);
		QCOMPARE(manager->managed.at(b).disposition, tiling::PlacementDisposition::Landed);
		QVERIFY(fakeWindow(a->hwnd()).maxStaleMoves <= 1);
		QVERIFY(!manager->snapTimer.isActive());
		QVERIFY(!manager->syncTimer.isActive());
	}

	void slowSwapFinalizesInsteadOfSendingUnlandableIntermediate_data() {
		QTest::addColumn<int>("delayMs");
		QTest::newRow("slow-50ms") << 50;
		QTest::newRow("slow-60ms") << 60;
	}

	// On a 50-60ms client the lead step lands after the animation is half
	// over. The next eased intermediate would land at ~96% of the way, but
	// finalizing then queues the real final behind it. Sending the final as
	// soon as the lead lands (when the observed send-to-land latency means
	// another intermediate cannot land before the finalize time) reaches the
	// exact target sooner, with no stale intermediate in between.
	void slowSwapFinalizesInsteadOfSendingUnlandableIntermediate() {
		QFETCH(int, delayMs);
		auto* a = add(1);
		auto* b = add(2);
		fakeDesktop.active = a->hwnd();
		enable();
		const auto tileA = fakeWindow(a->hwnd()).frame;
		const auto tileB = fakeWindow(b->hwnd()).frame;

		fakeWindow(a->hwnd()).moveDelayMs = delayMs;
		fakeWindow(b->hwnd()).moveDelayMs = delayMs;
		resetCounters();
		const qint64 simStart = fakeDesktop.now;

		QVERIFY(manager->swapDirection(Edge::Right));
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		QCOMPARE(fakeWindow(a->hwnd()).pendingMoves.size(), 1);
		QCOMPARE(fakeWindow(b->hwnd()).pendingMoves.size(), 1);

		runSimulatedUntilIdle(1500);
		drain();

		QCOMPARE(fakeWindow(a->hwnd()).frame, tileB);
		QCOMPARE(fakeWindow(b->hwnd()).frame, tileA);
		QCOMPARE(manager->managed.at(a).disposition, tiling::PlacementDisposition::Landed);
		QCOMPARE(manager->managed.at(b).disposition, tiling::PlacementDisposition::Landed);
		QCOMPARE(manager->managed.at(a).corrections, 0);
		QCOMPARE(manager->managed.at(b).corrections, 0);

		const qint64 finalLatency = qMax(
		    fakeWindow(a->hwnd()).lastMoveAppliedAt, fakeWindow(b->hwnd()).lastMoveAppliedAt
		) - simStart;
		QVERIFY2(
		    finalLatency <= 140,
		    qPrintable(QStringLiteral(
		               "delay %1ms final latency %2ms exceeds 140ms (stale intermediate queued final)"
		    )
		                   .arg(delayMs)
		                   .arg(finalLatency))
		);
		QVERIFY2(
		    fakeWindow(a->hwnd()).moves <= 2 && fakeWindow(b->hwnd()).moves <= 2,
		    qPrintable(QStringLiteral("delay %1ms moves a=%2 b=%3, expected at most 2 each")
		                   .arg(delayMs)
		                   .arg(fakeWindow(a->hwnd()).moves)
		                   .arg(fakeWindow(b->hwnd()).moves))
		);
		QCOMPARE(fakeWindow(a->hwnd()).maxStaleMoves, 0);
		QCOMPARE(fakeWindow(b->hwnd()).maxStaleMoves, 0);
	}

	// Reversing to the origin tile while the lead step is still queued: the
	// deferred return animation must send its final as soon as the stale
	// lead lands instead of spending a second intermediate on the way back.
	void slowReversalFinalizesInsteadOfSendingUnlandableIntermediate() {
		auto* a = add(1);
		auto* b = add(2);
		fakeDesktop.active = a->hwnd();
		enable();
		const auto tileA = fakeWindow(a->hwnd()).frame;
		const auto tileB = fakeWindow(b->hwnd()).frame;

		fakeWindow(a->hwnd()).moveDelayMs = 50;
		fakeWindow(b->hwnd()).moveDelayMs = 50;
		resetCounters();

		QVERIFY(manager->swapDirection(Edge::Right));
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		QCOMPARE(fakeWindow(a->hwnd()).pendingMoves.size(), 1);

		fakeDesktop.now += 10;
		const qint64 reversalAt = fakeDesktop.now;
		QVERIFY(manager->swapDirection(Edge::Left));
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		// Deferred while the lead is in flight: still exactly one queued move.
		QCOMPARE(fakeWindow(a->hwnd()).pendingMoves.size(), 1);
		QCOMPARE(fakeWindow(b->hwnd()).pendingMoves.size(), 1);

		runSimulatedUntilIdle(1500);
		drain();

		QCOMPARE(fakeWindow(a->hwnd()).frame, tileA);
		QCOMPARE(fakeWindow(b->hwnd()).frame, tileB);
		QCOMPARE(manager->managed.at(a).disposition, tiling::PlacementDisposition::Landed);
		QCOMPARE(manager->managed.at(b).disposition, tiling::PlacementDisposition::Landed);
		QCOMPARE(manager->managed.at(a).corrections, 0);
		QVERIFY(fakeWindow(a->hwnd()).maxStaleMoves <= 1);
		QVERIFY(fakeWindow(b->hwnd()).maxStaleMoves <= 1);

		const qint64 finalLatency = qMax(
		    fakeWindow(a->hwnd()).lastMoveAppliedAt, fakeWindow(b->hwnd()).lastMoveAppliedAt
		) - reversalAt;
		QVERIFY2(
		    finalLatency <= 130,
		    qPrintable(QStringLiteral(
		               "reversal final latency %1ms exceeds 130ms (stale intermediate queued final)"
		    )
		                   .arg(finalLatency))
		);
		QVERIFY2(
		    fakeWindow(a->hwnd()).moves <= 2 && fakeWindow(b->hwnd()).moves <= 2,
		    qPrintable(QStringLiteral("reversal moves a=%1 b=%2, expected at most 2 each")
		                   .arg(fakeWindow(a->hwnd()).moves)
		                   .arg(fakeWindow(b->hwnd()).moves))
		);
	}

	// The same early finalize must hold independently on a 60 Hz monitor
	// and when a fused 144 Hz peer drives the shared snap timer faster.
	void mixedRefreshSlowSwapsFinalizeWithoutStaleIntermediate() {
		addMonitor(QRect(1920, 0, 1920, 1080), 1.0, 144.0, QStringLiteral("slow-mixed-144hz"));
		auto* a = add(1, 0);
		auto* b = add(2, 0);
		auto* c = add(3, 1);
		auto* d = add(4, 1);
		enable();
		const auto tileA = fakeWindow(a->hwnd()).frame;
		const auto tileB = fakeWindow(b->hwnd()).frame;
		const auto tileC = fakeWindow(c->hwnd()).frame;
		const auto tileD = fakeWindow(d->hwnd()).frame;

		for (auto* w: {a, b, c, d}) fakeWindow(w->hwnd()).moveDelayMs = 50;
		resetCounters();
		const qint64 simStart = fakeDesktop.now;

		fakeDesktop.active = a->hwnd();
		QVERIFY(manager->swapDirection(Edge::Right));
		fakeDesktop.active = c->hwnd();
		QVERIFY(manager->swapDirection(Edge::Right));
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);

		runSimulatedUntilIdle(1500);
		drain();

		QCOMPARE(fakeWindow(a->hwnd()).frame, tileB);
		QCOMPARE(fakeWindow(b->hwnd()).frame, tileA);
		QCOMPARE(fakeWindow(c->hwnd()).frame, tileD);
		QCOMPARE(fakeWindow(d->hwnd()).frame, tileC);
		for (auto* w: {a, b, c, d}) {
			QCOMPARE(
			    manager->managed.at(w).disposition, tiling::PlacementDisposition::Landed
			);
			QVERIFY2(
			    fakeWindow(w->hwnd()).moves <= 2,
			    qPrintable(QStringLiteral("window %1 moves=%2, expected at most 2")
			                   .arg(quintptr(w->hwnd()))
			                   .arg(fakeWindow(w->hwnd()).moves))
			);
			QCOMPARE(fakeWindow(w->hwnd()).maxStaleMoves, 0);
		}

		qint64 finalLatency = 0;
		for (auto* w: {a, b, c, d}) {
			finalLatency = qMax(finalLatency, fakeWindow(w->hwnd()).lastMoveAppliedAt);
		}
		QVERIFY2(
		    finalLatency - simStart <= 130,
		    qPrintable(QStringLiteral("mixed-refresh final latency %1ms exceeds 130ms")
		                   .arg(finalLatency - simStart))
		);
	}

	void midFlightFrameInsetChangeLandsOnExactTarget() {
		auto* a = add(1);
		auto* b = add(2);
		fakeDesktop.active = a->hwnd();
		fakeWindow(a->hwnd()).frameInsets = QMargins(7, 0, 7, 7);
		fakeWindow(b->hwnd()).frameInsets = QMargins(7, 0, 7, 7);
		enable();
		const auto tileA = fakeWindow(a->hwnd()).frame;
		const auto tileB = fakeWindow(b->hwnd()).frame;

		QVERIFY(manager->swapDirection(Edge::Right));
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		fakeDesktop.now += 16;
		manager->stepSnaps();

		// Frame borders change mid-flight (e.g. chrome/DPI/style update).
		fakeWindow(a->hwnd()).frameInsets = QMargins(12, 4, 12, 12);
		fakeWindow(b->hwnd()).frameInsets = QMargins(2, 0, 2, 2);

		settleSnaps();
		QCOMPARE(fakeWindow(a->hwnd()).frame, tileB);
		QCOMPARE(fakeWindow(b->hwnd()).frame, tileA);
		QVERIFY(!manager->snapTimer.isActive());

		manager->onRectChanged(a);
		manager->onRectChanged(b);
		manager->verify();
		QCOMPARE(manager->managed.at(a).disposition, tiling::PlacementDisposition::Landed);
		QCOMPARE(manager->managed.at(b).disposition, tiling::PlacementDisposition::Landed);
	}

	void mixedRefreshRatesPaceIndependentlyAndRelaxTimer() {
		addMonitor(QRect(1920, 0, 1920, 1080), 1.0, 240.0, QStringLiteral("fast-240hz"));
		auto* a = add(1, 0); // 60Hz monitor
		auto* b = add(2, 0);
		auto* c = add(3, 1); // 240Hz monitor
		auto* d = add(4, 1);
		enable();

		const auto tileA = fakeWindow(a->hwnd()).frame;
		const auto tileB = fakeWindow(b->hwnd()).frame;
		const auto tileC = fakeWindow(c->hwnd()).frame;
		const auto tileD = fakeWindow(d->hwnd()).frame;

		resetCounters();
		fakeDesktop.active = a->hwnd();
		QVERIFY(manager->swapDirection(Edge::Right));
		fakeDesktop.active = c->hwnd();
		QVERIFY(manager->swapDirection(Edge::Right));
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);

		// Timer runs at 4ms for the 240Hz monitor.
		QVERIFY(manager->snapTimer.isActive());
		QCOMPARE(manager->snapTimer.interval(), 4);
		QCOMPARE(fakeWindow(a->hwnd()).moves, 1);
		QCOMPARE(fakeWindow(c->hwnd()).moves, 1);

		// Three 4ms ticks (t=4, 8, 12): 240Hz windows step every 4ms, 60Hz windows wait!
		for (int i = 0; i < 3; ++i) {
			fakeDesktop.now += 4;
			manager->stepSnaps();
		}
		QCOMPARE(fakeWindow(a->hwnd()).moves, 1);
		QCOMPARE(fakeWindow(b->hwnd()).moves, 1);
		QCOMPARE(fakeWindow(c->hwnd()).moves, 4);
		QCOMPARE(fakeWindow(d->hwnd()).moves, 4);

		// At t=16ms: 60Hz windows take their next step.
		fakeDesktop.now += 4;
		manager->stepSnaps();
		QCOMPARE(fakeWindow(a->hwnd()).moves, 2);
		QCOMPARE(fakeWindow(b->hwnd()).moves, 2);

		// Cancel 240Hz windows mid-flight: snapTimer must immediately relax from 4ms to 16ms.
		emit WindowTracker::instance()->moveSizeStarted(c, MoveSizeOperation::Move);
		fakeWindow(d->hwnd()).minimized = true;
		manager->stepSnaps();
		QVERIFY(manager->snapTimer.isActive());
		QCOMPARE(manager->snapTimer.interval(), 16);

		// Finish 60Hz windows and verify bounded 60Hz move count and idle timer stop.
		settleSnaps();
		QVERIFY(!manager->snapTimer.isActive());
		QCOMPARE(fakeWindow(a->hwnd()).frame, tileB);
		QCOMPARE(fakeWindow(b->hwnd()).frame, tileA);
		QCOMPARE(fakeWindow(a->hwnd()).moves, 7);
		QCOMPARE(fakeWindow(b->hwnd()).moves, 7);
		QVERIFY(fakeWindow(c->hwnd()).frame != tileD); // Dragged window was not moved after pickup
		QVERIFY(fakeWindow(d->hwnd()).frame != tileC); // Minimized window was not moved
	}

	void precomputedApplyStateCannotBypassFullscreenReentryProtection() {
		fakeDesktop.monitors[0].work = {0, 0, 1920, 1040};
		auto* a = add(1);
		auto* b = add(2);
		fakeDesktop.active = a->hwnd();
		enable();

		// Case 1: Concurrent cross-process fullscreen transition mid-apply().
		// apply() precomputes states[A] == Tiled and states[B] == Tiled at entry.
		// While apply() places the first window in tree order, the second window
		// transitions to fullscreen before place() runs on it.
		TrackedWindow* transitioned = nullptr;
		int movesBefore = 0;
		bool armed = true;
		fakeDesktop.onSetWindowPos = [&](HWND firstPlaced) {
			if (!armed) return;
			armed = false;
			transitioned = (firstPlaced == a->hwnd()) ? b : a;
			auto& nativeOther = fakeWindow(transitioned->hwnd());
			movesBefore = nativeOther.moves;
			nativeOther.fullscreen = true;
			nativeOther.frame = fakeDesktop.monitors[0].monitor;
			nativeOther.style &= ~WS_THICKFRAME;
		};

		fakeDesktop.animationsEnabled = false;
		QVERIFY(manager->swapDirection(Edge::Right));
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		fakeDesktop.onSetWindowPos = nullptr;

		QVERIFY(!armed);
		QVERIFY(transitioned != nullptr);
		QCOMPARE(fakeWindow(transitioned->hwnd()).moves, movesBefore);
		QCOMPARE(fakeWindow(transitioned->hwnd()).frame, fakeDesktop.monitors[0].monitor);

		// Case 2: Style-exit revocation (fullscreen re-entry) mid-apply() before place().
		// Start with B in fullscreen style-exit (fullscreen=true, style regained WS_THICKFRAME,
		// fullscreenExitNotBefore elapsed), so apply() precomputes State::Tiled for B, then
		// B drops WS_THICKFRAME again while A is being placed.
		cleanup();
		init();
		fakeDesktop.monitors[0].work = {0, 0, 1920, 1040};
		auto* c = add(1);
		auto* d = add(2);
		fakeDesktop.active = c->hwnd();
		enable();

		auto& mD = manager->managed.at(d);
		auto& nativeD = fakeWindow(d->hwnd());
		nativeD.fullscreen = true;
		nativeD.frame = fakeDesktop.monitors[0].monitor;
		nativeD.style &= ~WS_THICKFRAME;
		manager->markWindow(d);
		manager->sync();
		QVERIFY(mD.fullscreenSuspended);
		QVERIFY(mD.fullscreenStyleValid);

		// Regain WS_THICKFRAME and let fullscreenExitNotBefore elapse -> stateOf(d) == Tiled.
		nativeD.style |= WS_THICKFRAME;
		manager->markWindow(d);
		manager->sync();
		fakeDesktop.now += 500;
		QCOMPARE(manager->stateOf(mD), TilingManager::State::Tiled);

		// The tracker still reports fullscreen, so an interactive swap must skip D.
		// Resize C's split instead to force an apply pass in C, D order.
		QCOMPARE(manager->classifyInteractive(d), TilingManager::InteractiveTarget::Protected);
		QVERIFY(manager->swapDirection(Edge::Right));
		QCOMPARE(mD.layout->tree->ids().first(), TilingManager::idOf(c));
		TrackedWindow* transitioned2 = nullptr;
		int movesBefore2 = 0;
		bool armed2 = true;
		fakeDesktop.onSetWindowPos = [&](HWND firstPlaced) {
			if (!armed2) return;
			armed2 = false;
			transitioned2 = (firstPlaced == c->hwnd()) ? d : c;
			auto& nativeOther = fakeWindow(transitioned2->hwnd());
			movesBefore2 = nativeOther.moves;
			nativeOther.fullscreen = true;
			nativeOther.frame = fakeDesktop.monitors[0].monitor;
			nativeOther.style &= ~WS_THICKFRAME;
		};
		QVERIFY(manager->resizeTiled(c, 80, 0));
		QCOMPARE(fireScheduledSyncAndMeasureLatency(), 0);
		fakeDesktop.onSetWindowPos = nullptr;

		QVERIFY(!armed2);
		QCOMPARE(transitioned2, d);
		QCOMPARE(fakeWindow(transitioned2->hwnd()).moves, movesBefore2);
		QCOMPARE(fakeWindow(transitioned2->hwnd()).frame, fakeDesktop.monitors[0].monitor);
		QVERIFY(!manager->managed.at(transitioned2).snapping);

		// Case 3: Direct send() without stateChecked=true also blocks fullscreen sends.
		const int movesBeforeDirect = fakeWindow(transitioned2->hwnd()).moves;
		manager->send(
		    manager->managed.at(transitioned2), fakeWindow(transitioned2->hwnd()).frame, std::nullopt, true, false
		);
		QCOMPARE(fakeWindow(transitioned2->hwnd()).moves, movesBeforeDirect);
		QCOMPARE(fakeWindow(transitioned2->hwnd()).frame, fakeDesktop.monitors[0].monitor);
	}

	void benchmarkNormalVsDelayedClients() {
		constexpr int ITERS = 40;

		// Compare normal (0ms, 4ms) vs delayed (50ms, 120ms, 150ms) simulated clients on 60Hz swap.
		// Note: sim_first_applied_ms and sim_final_landed_ms measure simulated fakeDesktop.now
		// timer intervals, not real wall time or DWM display scanout.
		for (const int delayMs: {0, 4, 50, 120, 150}) {
			auto* a = add(1);
			auto* b = add(2);
			add(3);
			add(4);
			fakeDesktop.active = a->hwnd();
			enable();
			for (auto* w: this->windows) emit w->rectChanged();
			manager->verify();

			fakeWindow(a->hwnd()).deferMoves = true;
			fakeWindow(b->hwnd()).deferMoves = true;
			fakeWindow(a->hwnd()).moveDelayMs = delayMs;
			fakeWindow(b->hwnd()).moveDelayMs = delayMs;

			std::vector<double> wallUs;
			std::vector<double> firstAppliedMs;
			std::vector<double> finalLandedMs;
			int totalMoves = 0;
			int maxStale = 0;

			for (int i = 0; i < ITERS; ++i) {
				const auto dir = (i % 2 == 0) ? Edge::Right : Edge::Left;
				resetCounters();
				const qint64 simStart = fakeDesktop.now;
				const auto t0 = std::chrono::steady_clock::now();
				QVERIFY(manager->swapDirection(dir));
				runSimulatedUntilIdle(2500);
				const auto t1 = std::chrono::steady_clock::now();

				const auto counts = sumCounters();
				wallUs.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
				const qint64 firstAt = qMin(
				    fakeWindow(a->hwnd()).firstMoveAppliedAt,
				    fakeWindow(b->hwnd()).firstMoveAppliedAt
				);
				const qint64 finalAt = qMax(
				    fakeWindow(a->hwnd()).lastMoveAppliedAt,
				    fakeWindow(b->hwnd()).lastMoveAppliedAt
				);
				firstAppliedMs.push_back(static_cast<double>(firstAt - simStart));
				finalLandedMs.push_back(static_cast<double>(finalAt - simStart));
				totalMoves += counts.moves;
				maxStale = qMax(maxStale, counts.maxStaleMoves);

				QCOMPARE(manager->managed.at(a).disposition, tiling::PlacementDisposition::Landed);
				QCOMPARE(manager->managed.at(b).disposition, tiling::PlacementDisposition::Landed);
			}

			const auto wall = percentiles(wallUs);
			const auto first = percentiles(firstAppliedMs);
			const auto fin = percentiles(finalLandedMs);
			qInfo().noquote() << QStringLiteral(
			    "BENCH async_swap_delay_%1ms: wall_us p50=%2 p95=%3 | "
			    "avg_moves=%4 max_stale_queue=%5 | "
			    "sim_first_applied_ms p50=%6 p95=%7 | sim_final_landed_ms p50=%8 p95=%9"
			)
			    .arg(delayMs)
			    .arg(wall.p50, 0, 'f', 1).arg(wall.p95, 0, 'f', 1)
			    .arg(static_cast<double>(totalMoves) / ITERS, 0, 'f', 2)
			    .arg(maxStale)
			    .arg(first.p50, 0, 'f', 1).arg(first.p95, 0, 'f', 1)
			    .arg(fin.p50, 0, 'f', 1).arg(fin.p95, 0, 'f', 1);

			cleanup();
			init();
		}

		// Compare normal (0ms) vs slow-resizing (50ms, 150ms) client on 144Hz edge-drag burst.
		for (const int resizeDelayMs: {0, 50, 150}) {
			addMonitor(QRect(1920, 0, 1920, 1080), 1.0, 144.0, QStringLiteral("bench-edge-async"));
			auto* a = add(1, 1);
			auto* b = add(2, 1);
			add(3, 1);
			add(4, 1);
			enable();
			for (auto* w: this->windows) emit w->rectChanged();
			manager->verify();

			for (auto* w: this->windows) {
				fakeWindow(w->hwnd()).deferMoves = true;
				fakeWindow(w->hwnd()).resizeDelayMs = resizeDelayMs;
			}

			std::vector<double> wallUs;
			std::vector<double> firstAppliedMs;
			std::vector<double> finalLandedMs;
			int totalMoves = 0;
			int maxStale = 0;
			constexpr int EDGE_ITERS = 20;

			for (int iter = 0; iter < EDGE_ITERS; ++iter) {
				const int sign = (iter % 2 == 0) ? 1 : -1;
				resetCounters();
				const qint64 simStart = fakeDesktop.now;
				const auto t0 = std::chrono::steady_clock::now();
				QVERIFY(manager->beginEdgeDrag(a, false, false));
				for (int step = 1; step <= 40; ++step) {
					manager->edgeDrag(QPoint(sign * step * 4, 0));
					if (manager->syncTimer.isActive() && manager->syncDueAt <= fakeDesktop.now) {
						manager->syncTimer.stop();
						manager->syncDueAt = 0;
						manager->sync();
					}
					for (int ms = 0; ms < 2; ++ms) {
						fakeDesktop.now += 1;
						deliverDueMoves(fakeDesktop.now);
						if (manager->syncTimer.isActive() && manager->syncDueAt <= fakeDesktop.now) {
							manager->syncTimer.stop();
							manager->syncDueAt = 0;
							manager->sync();
						}
					}
				}
				manager->endEdgeDrag();
				runSimulatedUntilIdle(1500);
				const auto t1 = std::chrono::steady_clock::now();

				const auto counts = sumCounters();
				wallUs.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
				qint64 firstAt = std::numeric_limits<qint64>::max();
				qint64 finalAt = simStart;
				for (auto* w: this->windows) {
					const auto& n = fakeWindow(w->hwnd());
					if (n.firstMoveAppliedAt >= 0) firstAt = qMin(firstAt, n.firstMoveAppliedAt);
					if (n.lastMoveAppliedAt >= 0) finalAt = qMax(finalAt, n.lastMoveAppliedAt);
				}
				firstAppliedMs.push_back(static_cast<double>(firstAt - simStart));
				finalLandedMs.push_back(static_cast<double>(finalAt - simStart));
				totalMoves += counts.moves;
				maxStale = qMax(maxStale, counts.maxStaleMoves);
				QCOMPARE(manager->managed.at(a).disposition, tiling::PlacementDisposition::Landed);
				QCOMPARE(manager->managed.at(b).disposition, tiling::PlacementDisposition::Landed);
			}

			const auto wall = percentiles(wallUs);
			const auto first = percentiles(firstAppliedMs);
			const auto fin = percentiles(finalLandedMs);
			qInfo().noquote() << QStringLiteral(
			    "BENCH edge_drag_144hz_delay_%1ms: wall_us p50=%2 p95=%3 | "
			    "avg_moves=%4 max_stale_queue=%5 | "
			    "sim_first_applied_ms p50=%6 p95=%7 | sim_final_landed_ms p50=%8 p95=%9"
			)
			    .arg(resizeDelayMs)
			    .arg(wall.p50, 0, 'f', 1).arg(wall.p95, 0, 'f', 1)
			    .arg(static_cast<double>(totalMoves) / EDGE_ITERS, 0, 'f', 2)
			    .arg(maxStale)
			    .arg(first.p50, 0, 'f', 1).arg(first.p95, 0, 'f', 1)
			    .arg(fin.p50, 0, 'f', 1).arg(fin.p95, 0, 'f', 1);

			cleanup();
			init();
		}
	}

	void benchmarkInteractiveMotion() {
		constexpr int ITERATIONS = 100;

		// 1. Drag-drop swap (4-tile dwindle, same monitor)
		{
			auto* a = add(1);
			auto* b = add(2);
			add(3);
			add(4);
			enable();
			std::vector<double> simMs;
			std::vector<double> wallUs;
			int totalMoves = 0;
			int totalStyles = 0;
			int totalFrames = 0;
			int totalSnapSteps = 0;
			for (int i = 0; i < ITERATIONS; ++i) {
				auto* dragged = (i % 2 == 0) ? a : b;
				auto* target = (i % 2 == 0) ? b : a;
				const auto fromCenter = fakeWindow(dragged->hwnd()).frame.center();
				const auto toCenter = fakeWindow(target->hwnd()).frame.center();
				resetCounters();
				const auto t0 = std::chrono::steady_clock::now();
				fakeDesktop.cursor = fromCenter;
				emit WindowTracker::instance()->moveSizeStarted(dragged, MoveSizeOperation::Move);
				for (int s = 1; s <= 30; ++s) {
					const auto p = fromCenter + (toCenter - fromCenter) * s / 30;
					moveDragged(dragged, p);
				}
				emit WindowTracker::instance()->moveSizeEnded(dragged);
				const int waitMs = fireScheduledSyncAndMeasureLatency();
				const int steps = settleSnaps();
				const auto t1 = std::chrono::steady_clock::now();
				const auto counts = sumCounters();
				simMs.push_back(static_cast<double>(waitMs));
				wallUs.push_back(
				    std::chrono::duration<double, std::micro>(t1 - t0).count()
				);
				totalMoves += counts.moves;
				totalStyles += counts.styleReads;
				totalFrames += counts.frameReads;
				totalSnapSteps += steps;
			}
			const auto sim = percentiles(simMs);
			const auto wall = percentiles(wallUs);
			qInfo().noquote() << QStringLiteral(
			    "BENCH drag_drop_swap: sim_first_move_ms p50=%1 p95=%2 | dwm60=%3/%4 dwm144=%5/%6 | "
			    "wall_us p50=%7 p95=%8 | avg_moves=%9 avg_styleReads=%10 avg_frameReads=%11 avg_snapSteps=%12"
			)
			    .arg(sim.p50, 0, 'f', 1).arg(sim.p95, 0, 'f', 1)
			    .arg(dwmFrames(sim.p50, 60.0)).arg(dwmFrames(sim.p95, 60.0))
			    .arg(dwmFrames(sim.p50, 144.0)).arg(dwmFrames(sim.p95, 144.0))
			    .arg(wall.p50, 0, 'f', 1).arg(wall.p95, 0, 'f', 1)
			    .arg(static_cast<double>(totalMoves) / ITERATIONS, 0, 'f', 2)
			    .arg(static_cast<double>(totalStyles) / ITERATIONS, 0, 'f', 2)
			    .arg(static_cast<double>(totalFrames) / ITERATIONS, 0, 'f', 2)
			    .arg(static_cast<double>(totalSnapSteps) / ITERATIONS, 0, 'f', 2);
		}
		cleanup();
		init();

		// 2. Drag-drop insert (displaced tiles, 4-tile dwindle)
		{
			auto* a = add(1);
			auto* b = add(2);
			add(3);
			add(4);
			enable();
			std::vector<double> simMs;
			std::vector<double> wallUs;
			int totalMoves = 0;
			int totalStyles = 0;
			int totalFrames = 0;
			int totalSnapSteps = 0;
			for (int i = 0; i < ITERATIONS; ++i) {
				auto* dragged = (i % 2 == 0) ? a : b;
				auto* target = (i % 2 == 0) ? b : a;
				const auto fromCenter = fakeWindow(dragged->hwnd()).frame.center();
				const auto targetRect = fakeWindow(target->hwnd()).frame;
				const auto bandPoint = QPoint(targetRect.center().x(), targetRect.top() + 20);
				resetCounters();
				const auto t0 = std::chrono::steady_clock::now();
				fakeDesktop.cursor = fromCenter;
				emit WindowTracker::instance()->moveSizeStarted(dragged, MoveSizeOperation::Move);
				for (int s = 1; s <= 20; ++s) {
					const auto p = fromCenter + (bandPoint - fromCenter) * s / 20;
					moveDragged(dragged, p);
				}
				emit WindowTracker::instance()->moveSizeEnded(dragged);
				const int waitMs = fireScheduledSyncAndMeasureLatency();
				const int steps = settleSnaps();
				const auto t1 = std::chrono::steady_clock::now();
				const auto counts = sumCounters();
				simMs.push_back(static_cast<double>(waitMs));
				wallUs.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
				totalMoves += counts.moves;
				totalStyles += counts.styleReads;
				totalFrames += counts.frameReads;
				totalSnapSteps += steps;
			}
			const auto sim = percentiles(simMs);
			const auto wall = percentiles(wallUs);
			qInfo().noquote() << QStringLiteral(
			    "BENCH drag_drop_insert: sim_first_move_ms p50=%1 p95=%2 | dwm60=%3/%4 dwm144=%5/%6 | "
			    "wall_us p50=%7 p95=%8 | avg_moves=%9 avg_styleReads=%10 avg_frameReads=%11 avg_snapSteps=%12"
			)
			    .arg(sim.p50, 0, 'f', 1).arg(sim.p95, 0, 'f', 1)
			    .arg(dwmFrames(sim.p50, 60.0)).arg(dwmFrames(sim.p95, 60.0))
			    .arg(dwmFrames(sim.p50, 144.0)).arg(dwmFrames(sim.p95, 144.0))
			    .arg(wall.p50, 0, 'f', 1).arg(wall.p95, 0, 'f', 1)
			    .arg(static_cast<double>(totalMoves) / ITERATIONS, 0, 'f', 2)
			    .arg(static_cast<double>(totalStyles) / ITERATIONS, 0, 'f', 2)
			    .arg(static_cast<double>(totalFrames) / ITERATIONS, 0, 'f', 2)
			    .arg(static_cast<double>(totalSnapSteps) / ITERATIONS, 0, 'f', 2);
		}
		cleanup();
		init();

		// 3. Keyboard swap sequence (4-tile dwindle)
		{
			auto* a = add(1);
			add(2);
			add(3);
			add(4);
			fakeDesktop.active = a->hwnd();
			enable();
			std::vector<double> simMs;
			std::vector<double> wallUs;
			int totalMoves = 0;
			int totalStyles = 0;
			int totalFrames = 0;
			int totalSnapSteps = 0;
			for (int i = 0; i < ITERATIONS; ++i) {
				const auto dir = (i % 2 == 0) ? Edge::Right : Edge::Left;
				resetCounters();
				const auto t0 = std::chrono::steady_clock::now();
				QVERIFY(manager->swapDirection(dir));
				const int waitMs = fireScheduledSyncAndMeasureLatency();
				const int steps = settleSnaps();
				const auto t1 = std::chrono::steady_clock::now();
				const auto counts = sumCounters();
				simMs.push_back(static_cast<double>(waitMs));
				wallUs.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
				totalMoves += counts.moves;
				totalStyles += counts.styleReads;
				totalFrames += counts.frameReads;
				totalSnapSteps += steps;
			}
			const auto sim = percentiles(simMs);
			const auto wall = percentiles(wallUs);
			qInfo().noquote() << QStringLiteral(
			    "BENCH keyboard_swap: sim_first_move_ms p50=%1 p95=%2 | dwm60=%3/%4 dwm144=%5/%6 | "
			    "wall_us p50=%7 p95=%8 | avg_moves=%9 avg_styleReads=%10 avg_frameReads=%11 avg_snapSteps=%12"
			)
			    .arg(sim.p50, 0, 'f', 1).arg(sim.p95, 0, 'f', 1)
			    .arg(dwmFrames(sim.p50, 60.0)).arg(dwmFrames(sim.p95, 60.0))
			    .arg(dwmFrames(sim.p50, 144.0)).arg(dwmFrames(sim.p95, 144.0))
			    .arg(wall.p50, 0, 'f', 1).arg(wall.p95, 0, 'f', 1)
			    .arg(static_cast<double>(totalMoves) / ITERATIONS, 0, 'f', 2)
			    .arg(static_cast<double>(totalStyles) / ITERATIONS, 0, 'f', 2)
			    .arg(static_cast<double>(totalFrames) / ITERATIONS, 0, 'f', 2)
			    .arg(static_cast<double>(totalSnapSteps) / ITERATIONS, 0, 'f', 2);
		}
		cleanup();
		init();

		// 4. Live Super-drag tiled edge resize (500 Hz burst: 40 deltas @ 2 ms on 60 Hz & 144 Hz)
		for (const qreal hz: {60.0, 144.0}) {
			addMonitor(QRect(1920, 0, 1920, 1080), 1.0, hz, QStringLiteral("bench-%1hz").arg(int(hz)));
			auto* a = add(1, 1);
			add(2, 1);
			add(3, 1);
			add(4, 1);
			enable();
			std::vector<double> firstDeltaMs;
			std::vector<double> perDeltaMs;
			std::vector<double> releaseMs;
			std::vector<double> wallUs;
			int totalFlushes = 0;
			int totalMoves = 0;
			int totalStyles = 0;
			int totalFrames = 0;
			constexpr int BURST_ITERS = 30;
			for (int iter = 0; iter < BURST_ITERS; ++iter) {
				const int sign = (iter % 2 == 0) ? 1 : -1;
				resetCounters();
				const auto t0 = std::chrono::steady_clock::now();
				QVERIFY(manager->beginEdgeDrag(a, false, false));
				qint64 timerDueAt = -1;
				auto trackTimer = [&]() {
					if (!manager->syncTimer.isActive()) {
						timerDueAt = -1;
						return;
					}
					const auto due = fakeDesktop.now + manager->syncTimer.interval();
					if (timerDueAt < 0 || due < timerDueAt) timerDueAt = due;
				};
				std::vector<qint64> pendingDeltaTimes;
				bool firstRecorded = false;
				int flushes = 0;
				auto flushIfDue = [&]() {
					if (timerDueAt >= 0 && fakeDesktop.now >= timerDueAt) {
						manager->syncTimer.stop();
						timerDueAt = -1;
						manager->sync();
						flushes++;
						for (auto ts: pendingDeltaTimes) {
							const double lat = static_cast<double>(fakeDesktop.now - ts);
							perDeltaMs.push_back(lat);
							if (!firstRecorded) {
								firstDeltaMs.push_back(lat);
								firstRecorded = true;
							}
						}
						pendingDeltaTimes.clear();
					}
				};
				for (int step = 1; step <= 40; ++step) {
					const int dx = sign * (step * 4);
					manager->edgeDrag(QPoint(dx, 0));
					pendingDeltaTimes.push_back(fakeDesktop.now);
					trackTimer();
					flushIfDue();
					for (int ms = 0; ms < 2; ++ms) {
						fakeDesktop.now += 1;
						flushIfDue();
					}
				}
				const qint64 endAt = fakeDesktop.now;
				manager->endEdgeDrag();
				trackTimer();
				while (timerDueAt >= 0) {
					fakeDesktop.now = std::max(fakeDesktop.now, timerDueAt);
					flushIfDue();
				}
				releaseMs.push_back(static_cast<double>(fakeDesktop.now - endAt));
				const auto t1 = std::chrono::steady_clock::now();
				const auto counts = sumCounters();
				wallUs.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
				totalFlushes += flushes;
				totalMoves += counts.moves;
				totalStyles += counts.styleReads;
				totalFrames += counts.frameReads;
			}
			const auto first = percentiles(firstDeltaMs);
			const auto per = percentiles(perDeltaMs);
			const auto rel = percentiles(releaseMs);
			const auto wall = percentiles(wallUs);
			qInfo().noquote() << QStringLiteral(
			    "BENCH edge_drag_%1hz: first_ms p50=%2 | delta_ms p50=%3 p95=%4 | release_ms p50=%5 | "
			    "wall_us p50=%6 p95=%7 | avg_flushes=%8/40 avg_moves=%9 avg_styleReads=%10 avg_frameReads=%11"
			)
			    .arg(int(hz))
			    .arg(first.p50, 0, 'f', 1)
			    .arg(per.p50, 0, 'f', 1).arg(per.p95, 0, 'f', 1)
			    .arg(rel.p50, 0, 'f', 1)
			    .arg(wall.p50, 0, 'f', 1).arg(wall.p95, 0, 'f', 1)
			    .arg(static_cast<double>(totalFlushes) / BURST_ITERS, 0, 'f', 2)
			    .arg(static_cast<double>(totalMoves) / BURST_ITERS, 0, 'f', 2)
			    .arg(static_cast<double>(totalStyles) / BURST_ITERS, 0, 'f', 2)
			    .arg(static_cast<double>(totalFrames) / BURST_ITERS, 0, 'f', 2);
			cleanup();
			init();
		}

		// 5. Drag hover sweep across gaps, outer bar, and secondary monitor outer gap (60 samples)
		{
			addMonitor(QRect(1920, 0, 1920, 1080), 1.0, 60.0, QStringLiteral("bench-secondary"));
			manager->setGapsIn(10);
			manager->setGapsOut(20);
			auto* a = add(1, 0);
			auto* b = add(2, 0);
			auto* c = add(3, 0);
			add(4, 0);
			add(5, 1);
			add(6, 1);
			enable();
			const auto frameA = fakeWindow(a->hwnd()).frame;
			const auto frameB = fakeWindow(b->hwnd()).frame;
			const auto frameC = fakeWindow(c->hwnd()).frame;
			const int gapY = (frameB.bottom() + frameC.top()) / 2;
			std::vector<double> wallUs;
			int totalStyles = 0;
			int totalFrames = 0;
			int totalChanged = 0;
			for (int i = 0; i < ITERATIONS; ++i) {
				resetCounters();
				QSignalSpy changed(manager, &TilingManager::dragChanged);
				const auto t0 = std::chrono::steady_clock::now();
				fakeDesktop.cursor = frameA.center();
				emit WindowTracker::instance()->moveSizeStarted(a, MoveSizeOperation::Move);
				for (int s = 0; s < 20; ++s) moveDragged(a, QPoint(frameB.left() + 40 + s * 20, gapY));
				for (int s = 0; s < 20; ++s) moveDragged(a, QPoint(40 + s * 40, 5));
				for (int s = 0; s < 20; ++s) moveDragged(a, QPoint(1960 + s * 40, 5));
				manager->cancelDrag(a);
				emit WindowTracker::instance()->moveSizeEnded(a);
				fireScheduledSyncAndMeasureLatency();
				settleSnaps();
				const auto t1 = std::chrono::steady_clock::now();
				const auto counts = sumCounters();
				wallUs.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
				totalStyles += counts.styleReads;
				totalFrames += counts.frameReads;
				totalChanged += changed.count();
			}
			const auto wall = percentiles(wallUs);
			qInfo().noquote() << QStringLiteral(
			    "BENCH drag_hover_gap_sweep: wall_us p50=%1 p95=%2 | avg_styleReads=%3 avg_frameReads=%4 avg_dragChanged=%5"
			)
			    .arg(wall.p50, 0, 'f', 1).arg(wall.p95, 0, 'f', 1)
			    .arg(static_cast<double>(totalStyles) / ITERATIONS, 0, 'f', 2)
			    .arg(static_cast<double>(totalFrames) / ITERATIONS, 0, 'f', 2)
			    .arg(static_cast<double>(totalChanged) / ITERATIONS, 0, 'f', 2);
		}
	}
};

} // namespace qs::windows

int main(int argc, char** argv) {
	qputenv("QT_QPA_PLATFORM", "offscreen");
	QGuiApplication app(argc, argv);
	qs::windows::TilingMotionTest test;
	return QTest::qExec(&test, argc, argv);
}

#include "tiling_motion_test.moc"
