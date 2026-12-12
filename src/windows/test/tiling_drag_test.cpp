#include <cmath>
#include <utility>

#include <qguiapplication.h>
#include <qpa/qplatformscreen.h>
#include <qpa/qwindowsysteminterface.h>
#include <qsignalspy.h>
#include <qtest.h>

#include "../super_drag_flags.hpp"
#include "../tiling.hpp"
#include "tiling_fake_desktop.hpp"

// Drag and drop of tiled windows against the production tiler and the fake
// desktop: what a release does, and that the preview the shell draws during
// the drag is exactly what the release then places.
namespace qs::windows {

namespace {

class DragScreen: public QPlatformScreen {
public:
	DragScreen(QRect geometry, qreal ratio, QString name)
	    : rect(geometry)
	    , ratio(ratio)
	    , label(std::move(name)) {}
	[[nodiscard]] QRect geometry() const override { return this->rect; }
	[[nodiscard]] int depth() const override { return 32; }
	[[nodiscard]] QImage::Format format() const override { return QImage::Format_RGB32; }
	[[nodiscard]] QString name() const override { return this->label; }
	[[nodiscard]] qreal devicePixelRatio() const override { return this->ratio; }
	[[nodiscard]] QDpi logicalDpi() const override { return {96, 96}; }

private:
	QRect rect;
	qreal ratio;
	QString label;
};

// The screen-local logical rectangle the shell draws for a physical one.
QRectF logical(const QRect& physical, const QRect& monitor, qreal dpr) {
	return {
	    (physical.x() - monitor.x()) / dpr,
	    (physical.y() - monitor.y()) / dpr,
	    physical.width() / dpr,
	    physical.height() / dpr
	};
}

} // namespace

class TilingDragTest: public QObject {
	Q_OBJECT;

	using Mode = TilingManager::DropMode;
	using Edge = TilingManager::Edge;

	TilingManager* manager = nullptr;
	QList<TrackedWindow*> windows;
	QList<DragScreen*> extraScreens;

	TrackedWindow* add(quintptr id, int monitor = 0) {
		auto* window = new TrackedWindow(id);
		fakeDesktop.windows.insert(window->hwnd(), FakeWindow {});
		fakeWindow(window->hwnd()).monitor = monitor;
		this->windows.append(window);
		WindowTracker::instance()->fixtures.append(window);
		return window;
	}

	QScreen* addMonitor(const QRect& physical, qreal dpr, const QString& name) {
		auto* platform = new DragScreen(QRect(physical.topLeft(), physical.size() / dpr), dpr, name);
		QWindowSystemInterface::handleScreenAdded(platform);
		QWindowSystemInterface::flushWindowSystemEvents();
		if (fakeDesktop.screens.isEmpty()) fakeDesktop.screens = {QGuiApplication::primaryScreen()};
		fakeDesktop.monitors.append({physical, physical, true});
		fakeDesktop.screens.append(platform->screen());
		this->extraScreens.append(platform);
		return platform->screen();
	}

	void enable() {
		manager->setEnabled(true);
		manager->sync();
	}

	[[nodiscard]] QRect box(TrackedWindow* window) const {
		const auto& m = manager->managed.at(window);
		return m.layout == nullptr ? QRect() : m.layout->tree->box(TilingManager::idOf(window));
	}

	static QRect& frame(TrackedWindow* window) { return fakeWindow(window->hwnd()).frame; }

	void beginOperation(TrackedWindow* window, MoveSizeOperation operation, const QPoint& cursor) {
		fakeDesktop.cursor = cursor;
		emit WindowTracker::instance()->moveSizeStarted(window, operation);
	}

	// A title-bar drag holds the window 12 dp below its top edge; a Super drag
	// grabs wherever the cursor is, here the middle of the window.
	void begin(TrackedWindow* window, bool super) {
		const auto& rect = frame(window);
		const auto dpr = window->screen() != nullptr ? window->screen()->devicePixelRatio() : 1.0;
		const auto caption = QPoint(rect.center().x(), rect.top() + qRound(12 * dpr));
		const auto cursor = super ? rect.center() : caption;
		beginOperation(window, super ? MoveSizeOperation::Move : MoveSizeOperation::Inferred, cursor);
	}

	void updateMonitor(FakeWindow& native, const QPoint& cursor) {
		for (qsizetype i = 0; i < fakeDesktop.monitors.size(); i++) {
			if (fakeDesktop.monitors.at(i).monitor.contains(cursor)) native.monitor = static_cast<int>(i);
		}
	}

	// The window follows the cursor, as in a native move loop or a Super drag,
	// and is usually on whichever monitor the cursor is on.
	void moveTo(TrackedWindow* window, const QPoint& cursor, bool trackCursorScreen = true) {
		auto& native = fakeWindow(window->hwnd());
		native.frame.translate(cursor - fakeDesktop.cursor);
		fakeDesktop.cursor = cursor;
		if (trackCursorScreen) updateMonitor(native, cursor);
		emit WindowTracker::instance()->movingLocationChanged(window);
	}

	// A coalesced first location event after a DPI crossing: the frame has
	// jumped with the cursor and Windows has scaled its physical size once.
	void moveToScaled(TrackedWindow* window, const QPoint& cursor, qreal scale) {
		auto& native = fakeWindow(window->hwnd());
		const auto grab = fakeDesktop.cursor - native.frame.topLeft();
		native.frame.setSize(
		    QSize(
		        static_cast<int>(std::lround(native.frame.width() * scale)),
		        static_cast<int>(std::lround(native.frame.height() * scale))
		    )
		);
		native.frame.moveTopLeft(
		    cursor
		    - QPoint(
		        static_cast<int>(std::lround(grab.x() * scale)),
		        static_cast<int>(std::lround(grab.y() * scale))
		    )
		);
		fakeDesktop.cursor = cursor;
		updateMonitor(native, cursor);
		emit WindowTracker::instance()->movingLocationChanged(window);
	}

	void finish(TrackedWindow* window) {
		emit WindowTracker::instance()->moveSizeEnded(window);
		manager->sync();
		for (int steps = 0; manager->snapTimer.isActive() && steps < 64; ++steps) {
			fakeDesktop.now += qMax(1, manager->snapTimer.interval());
			manager->stepSnaps();
		}
	}

	void dragTo(TrackedWindow* window, const QPoint& cursor, bool super) {
		this->begin(window, super);
		this->moveTo(window, cursor);
		this->finish(window);
	}

	void startDeferredCrossMonitorInsert(TrackedWindow* window, TrackedWindow* target) {
		fakeWindow(window->hwnd()).ignoreMoves = true;
		const auto tile = frame(window);
		beginOperation(
		    window,
		    MoveSizeOperation::Move,
		    QPoint(tile.right() - 20, tile.center().y())
		);
		moveTo(window, inBand(frame(target), 0), false);
		finish(window);
	}

	// Past the gaps (doubled at DPR 2), inside the tile's frame.
	static QPoint inBand(const QRect& box, int side) {
		auto point = box.center();
		switch (side) {
		case 0: point.setX(box.left() + 60); break;
		case 1: point.setX(box.right() - 60); break;
		case 2: point.setY(box.top() + 60); break;
		case 3: point.setY(box.bottom() - 60); break;
		default: break;
		}
		return point;
	}

	// A title-bar drag and a Super drag follow the same cursor rule.
	static void gestures() {
		QTest::addColumn<bool>("super");
		QTest::newRow("caption") << false;
		QTest::newRow("super") << true;
	}

private slots:
	void init() {
		fakeDesktop = {};
		manager = new TilingManager(QStringLiteral("Local\\QuickshellTiling-drag-fixture"));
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

	// The reported case: two side-by-side tiles are each portrait, so the old
	// drop always stacked them. The tile's shape decides nothing now: the
	// centre swaps, and only an explicit edge band inserts on that side.
	void captionDropSideBySide_data() {
		QTest::addColumn<int>("spot");
		QTest::newRow("centre") << 0;
		QTest::newRow("upper-centre") << 1;
		QTest::newRow("top-band") << 2;
		QTest::newRow("corner") << 3;
	}

	void captionDropSideBySide() {
		QFETCH(int, spot);
		auto* a = add(1);
		auto* b = add(2);
		enable();
		const auto boxA = box(a);
		const auto boxB = box(b);
		const auto tileB = frame(b);
		QVERIFY(boxA.right() < boxB.left());
		QVERIFY(tileB.height() > tileB.width());
		const auto band = tileB.height() / 4;
		auto cursor = tileB.center();
		// The upper half of a portrait tile, short of its top band.
		if (spot == 1) cursor.setY(tileB.top() + band + 20);
		if (spot == 2) cursor.setY(tileB.top() + 12);
		// Much deeper in the right band than the bottom one at this corner.
		if (spot == 3) cursor = tileB.bottomRight() - QPoint(11, 150);
		begin(a, false);
		moveTo(a, cursor);
		const auto plan = manager->drag.plan;
		QCOMPARE(plan.target, b);
		finish(a);
		const auto ra = box(a);
		const auto rb = box(b);
		QCOMPARE(manager->managed.at(a).layout->tree->ids().size(), 2);
		QCOMPARE(frame(a), plan.landing);
		switch (spot) {
		case 0:
		case 1:
			QCOMPARE(plan.mode, Mode::Swap);
			QCOMPARE(ra, boxB);
			QCOMPARE(rb, boxA);
			QVERIFY(frame(a).left() > frame(b).right());
			break;
		case 2:
			QCOMPARE(plan.mode, Mode::Insert);
			QVERIFY(plan.side == Edge::Top);
			QCOMPARE(ra.bottom() + 1, rb.top());
			QCOMPARE(ra.left(), rb.left());
			break;
		case 3:
			QCOMPARE(plan.mode, Mode::Insert);
			QVERIFY(plan.side == Edge::Right);
			QCOMPARE(rb.right() + 1, ra.left());
			QCOMPARE(ra.top(), rb.top());
			break;
		default: break;
		}
	}

	void centreSwaps_data() { gestures(); }

	void centreSwaps() {
		QFETCH(bool, super);
		auto* a = add(1);
		auto* b = add(2);
		enable();
		const auto boxA = box(a);
		const auto boxB = box(b);
		dragTo(a, boxB.center(), super);
		QCOMPARE(box(a), boxB);
		QCOMPARE(box(b), boxA);
	}

	void edgeInserts_data() {
		QTest::addColumn<bool>("super");
		QTest::addColumn<bool>("landscape");
		QTest::addColumn<int>("side");
		const char* sides[] = {"left", "right", "top", "bottom"};
		for (auto super: {false, true}) {
			for (auto landscape: {false, true}) {
				for (int side = 0; side < 4; side++) {
					auto name = QByteArray(super ? "super-" : "caption-") + (landscape ? "landscape-" : "portrait-")
					          + sides[side];
					QTest::newRow(name.constData()) << super << landscape << side;
				}
			}
		}
	}

	void edgeInserts() {
		QFETCH(bool, super);
		QFETCH(bool, landscape);
		QFETCH(int, side);
		// A portrait monitor stacks two tiles, so each is landscape.
		if (landscape) fakeDesktop.monitors[0] = {{0, 0, 1080, 1920}, {0, 0, 1080, 1920}, true};
		auto* a = add(1);
		auto* b = add(2);
		enable();
		const auto work = fakeDesktop.monitors[0].work;
		const auto boxB = box(b);
		QCOMPARE(boxB.width() > boxB.height(), landscape);
		begin(a, super);
		moveTo(a, inBand(boxB, side));
		QCOMPARE(manager->drag.plan.mode, Mode::Insert);
		QCOMPARE(manager->dragMode(), QStringLiteral("insert"));
		finish(a);
		const auto ra = box(a);
		const auto rb = box(b);
		switch (side) {
		case 0: QCOMPARE(ra.right() + 1, rb.left()); QCOMPARE(ra.top(), rb.top()); break;
		case 1: QCOMPARE(rb.right() + 1, ra.left()); QCOMPARE(ra.top(), rb.top()); break;
		case 2: QCOMPARE(ra.bottom() + 1, rb.top()); QCOMPARE(ra.left(), rb.left()); break;
		case 3: QCOMPARE(rb.bottom() + 1, ra.top()); QCOMPARE(ra.left(), rb.left()); break;
		default: break;
		}
		QCOMPARE(ra.united(rb), work);
	}

	// Jitter across a zone boundary and across a tile boundary: the 8 dp
	// hysteresis keeps the previous result, so the preview does not flicker.
	void hysteresisNoFlicker_data() { gestures(); }

	void hysteresisNoFlicker() {
		QFETCH(bool, super);
		auto* a = add(1);
		auto* b = add(2);
		auto* c = add(3);
		enable();
		// Tiles are hit by their frames, so measure those.
		const auto boxB = frame(b);
		const auto boxC = frame(c);
		// A | (B over C); the band is 25% of B's width.
		QCOMPARE(box(b).bottom() + 1, box(c).top());
		const auto band = boxB.width() / 4;
		const auto y = boxB.center().y();

		// A band is entered 8 dp past its boundary and left 8 dp past it.
		begin(a, super);
		moveTo(a, QPoint(boxB.left() + band + 20, y));
		QCOMPARE(manager->drag.plan.mode, Mode::Swap);
		moveTo(a, QPoint(boxB.left() + band - 3, y));
		QCOMPARE(manager->drag.plan.mode, Mode::Swap);
		moveTo(a, QPoint(boxB.left() + band - 10, y));
		QCOMPARE(manager->drag.plan.mode, Mode::Insert);
		QVERIFY(manager->drag.plan.side == Edge::Left);
		moveTo(a, QPoint(boxB.left() + band + 3, y));
		QCOMPARE(manager->drag.plan.mode, Mode::Insert);
		moveTo(a, QPoint(boxB.left() + band + 10, y));
		QCOMPARE(manager->drag.plan.mode, Mode::Swap);
		manager->cancelDrag(a);
		finish(a);

		begin(a, super);
		moveTo(a, QPoint(boxB.left() + band + 20, boxB.center().y()));
		QVERIFY(manager->dragActive());
		QCOMPARE(manager->drag.plan.mode, Mode::Swap);
		QCOMPARE(manager->drag.plan.target, b);
		QSignalSpy zone(manager, &TilingManager::dragChanged);
		for (int i = 0; i < 50; i++) {
			moveTo(a, QPoint(boxB.left() + band + (i % 2 == 0 ? -3 : 3), y - 25 + i));
		}
		QVERIFY2(zone.count() <= 1, qPrintable(QString::number(zone.count())));
		QCOMPARE(manager->drag.plan.mode, Mode::Swap);

		// Across the middle of the gap between B and C.
		const auto gap = (boxB.bottom() + boxC.top()) / 2;
		QSignalSpy tile(manager, &TilingManager::dragChanged);
		for (int i = 0; i < 50; i++) {
			moveTo(a, QPoint(boxB.center().x() + i, gap + (i % 2 == 0 ? -3 : 3)));
		}
		QVERIFY2(tile.count() <= 1, qPrintable(QString::number(tile.count())));
		finish(a);
	}

	// Master and scrolling commit edge drops as ordering insertions. These
	// layouts reflow, so the preview draws the landing rectangle without a ghost.
	void masterAndScrollingEdgeInsertion_data() {
		QTest::addColumn<QString>("layout");
		QTest::addColumn<bool>("super");
		for (const auto* layout: {"master", "scrolling"}) {
			for (auto super: {false, true}) {
				auto name = QByteArray(layout) + (super ? "-super" : "-caption");
				QTest::newRow(name.constData()) << QString::fromLatin1(layout) << super;
			}
		}
	}

	void masterAndScrollingEdgeInsertion() {
		QFETCH(QString, layout);
		QFETCH(bool, super);
		manager->setLayout(layout);
		auto* a = add(1);
		auto* b = add(2);
		auto* c = add(3);
		enable();
		begin(c, super);
		moveTo(c, inBand(frame(b), 0));
		QCOMPARE(manager->drag.plan.mode, Mode::Insert);
		QVERIFY(manager->drag.plan.side == Edge::Left);
		QVERIFY(manager->dragDisplaced().isNull());
		const auto landing = manager->drag.plan.landing;
		finish(c);
		QCOMPARE(frame(c), landing);
		const auto ids = manager->managed.at(a).layout->tree->ids();
		QCOMPARE(ids, (QList<quintptr> {TilingManager::idOf(a), TilingManager::idOf(c), TilingManager::idOf(b)}));
	}

	// The preview is the result: what the shell is shown during the drag is
	// where sync() puts the windows after the release.
	void planEqualsCommit_data() {
		QTest::addColumn<QString>("layout");
		QTest::addColumn<QString>("op");
		QTest::addColumn<bool>("super");
		QTest::addColumn<qreal>("dpr");
		const char* ops[] = {
		    "swap", "insert-left", "insert-right", "insert-top", "insert-bottom",
		    "home", "move", "cross", "cross-insert",
		};
		for (const auto* layout: {"dwindle", "master", "scrolling"}) {
			for (const auto* op: ops) {
				for (auto super: {false, true}) {
					for (auto dpr: {2.0, 1.5, 1.75}) {
						auto name = QByteArray(layout) + '-' + op + (super ? "-super-" : "-caption-")
						          + QByteArray::number(dpr);
						QTest::newRow(name.constData())
						    << QString::fromLatin1(layout) << QString::fromLatin1(op) << super << qreal(dpr);
					}
				}
			}
		}
	}

	void planEqualsCommit() {
		QFETCH(QString, layout);
		QFETCH(QString, op);
		QFETCH(bool, super);
		QFETCH(qreal, dpr);
		manager->setLayout(layout);
		// A second monitor left of and above the primary one, at an odd
		// negative origin and a whole or fractional DPR.
		auto* hidpi = addMonitor(QRect(-3840, -403, 3840, 2160), dpr, QStringLiteral("fixture-hidpi"));
		QCOMPARE(hidpi->devicePixelRatio(), dpr);
		auto* a = add(1, 0);
		auto* b = add(2, 0);
		TrackedWindow* c = nullptr;
		if (op != QStringLiteral("move")) c = add(3, 1);
		enable();
		const auto boxA = box(a);
		const auto boxB = box(b);
		const auto dwindle = layout == QStringLiteral("dwindle");

		auto cursor = boxB.center();
		auto expected = Mode::Swap;
		TrackedWindow* target = b;
		if (op.startsWith(QStringLiteral("insert-"))) {
			const QStringList sides {"insert-left", "insert-right", "insert-top", "insert-bottom"};
			cursor = inBand(boxB, static_cast<int>(sides.indexOf(op)));
			expected = Mode::Insert;
		} else if (op == QStringLiteral("home")) {
			cursor = boxA.center() + QPoint(40, 40);
			expected = Mode::Home;
			target = nullptr;
		} else if (op == QStringLiteral("move")) {
			cursor = QPoint(-1920, 600);
			expected = Mode::Move;
			target = nullptr;
		} else if (op == QStringLiteral("cross")) {
			cursor = box(c).center();
			target = c;
		} else if (op == QStringLiteral("cross-insert")) {
			cursor = inBand(box(c), 0);
			target = c;
			expected = Mode::Insert;
		}

		begin(a, super);
		moveTo(a, cursor);
		QVERIFY(manager->dragActive());
		const auto plan = manager->drag.plan;
		QCOMPARE(plan.mode, expected);
		QCOMPARE(plan.target, target);
		const auto landing = manager->dragLanding();
		const auto displaced = manager->dragDisplaced();
		const auto screen = manager->dragScreen();
		finish(a);
		QVERIFY(!manager->dragActive());

		if (expected == Mode::Home) {
			QVERIFY(landing.isNull());
			QCOMPARE(box(a), boxA);
			QCOMPARE(box(b), boxB);
			return;
		}

		auto* destination = manager->managed.at(a).layout;
		QVERIFY(destination != nullptr);
		QCOMPARE(destination->screen->name(), screen);
		const auto index = fakeDesktop.screens.indexOf(destination->screen);
		const auto monitor = fakeDesktop.monitors.at(index < 0 ? 0 : index).monitor;
		const auto scale = destination->screen->devicePixelRatio();
		QCOMPARE(frame(a), plan.landing);
		QCOMPARE(landing, logical(plan.landing, monitor, scale));
		// A move to the empty monitor draws its landing too.
		QVERIFY(!landing.isEmpty());
		if (!plan.displaced.isNull()) {
			QVERIFY(target != nullptr);
			QCOMPARE(frame(target), plan.displaced);
			QCOMPARE(displaced, logical(plan.displaced, monitor, scale));
		} else {
			QVERIFY(displaced.isNull());
		}
		// A same-screen dwindle swap always shows where the other window goes;
		// master and scrolling never draw a ghost.
		if (op == QStringLiteral("swap") && dwindle) QVERIFY(!plan.displaced.isNull());
		if (!dwindle) QVERIFY(plan.displaced.isNull());
	}

	// A point one fifth into the target is inside its outer quarter at every
	// scale, and well away from the physical monitor edge.
	void proportionalBandsReachableAcrossDisplays_data() {
		QTest::addColumn<QSize>("size");
		QTest::addColumn<qreal>("dpr");
		QTest::addColumn<int>("side");
		QTest::addColumn<bool>("super");
		const QList<QSize> sizes {{1920, 1080}, {2560, 1440}, {3840, 2160}, {3440, 1440}};
		const QList<qreal> dprs {1.0, 1.25, 1.5, 2.0};
		for (const auto& size: sizes) {
			for (const auto dpr: dprs) {
				for (int side = 0; side < 2; side++) {
					for (auto super: {false, true}) {
						const auto name = QByteArray::number(size.width()) + 'x' + QByteArray::number(size.height()) + '-'
						                + QByteArray::number(dpr) + (side == 0 ? "-left" : "-right")
						                + (super ? "-super" : "-caption");
						QTest::newRow(name.constData()) << size << dpr << side << super;
					}
				}
			}
		}
	}

	void proportionalBandsReachableAcrossDisplays() {
		QFETCH(QSize, size);
		QFETCH(qreal, dpr);
		QFETCH(int, side);
		QFETCH(bool, super);
		const QPoint origin(-size.width() - 137, -403 - size.height() / 9);
		auto* destination = addMonitor(QRect(origin, size), dpr, QStringLiteral("fixture-normalized"));
		auto* a = add(1, 0);
		auto* b = add(2, 1);
		enable();

		const auto tile = frame(b);
		const auto depth = tile.width() / 5;
		QVERIFY(depth < tile.width() / 4);
		QVERIFY(depth > qRound(160 * dpr));
		auto cursor = QPoint(tile.left() + depth, tile.center().y());
		if (side == 1) cursor.setX(tile.right() - depth);
		const auto monitor = fakeDesktop.monitors.at(1).monitor;
		if (side == 0) QVERIFY(cursor.x() - monitor.left() > monitor.width() / 6);
		else QVERIFY(monitor.right() - cursor.x() > monitor.width() / 6);

		begin(a, super);
		moveTo(a, cursor);
		QCOMPARE(manager->drag.plan.target, b);
		QCOMPARE(manager->drag.plan.mode, Mode::Insert);
		QVERIFY(manager->drag.plan.side == (side == 0 ? Edge::Left : Edge::Right));
		const auto landing = manager->drag.plan.landing;
		finish(a);

		QCOMPARE(frame(a), landing);
		auto* pair = manager->managed.at(b).layout;
		QCOMPARE(manager->managed.at(a).layout, pair);
		QCOMPARE(pair->screen.data(), destination);
		QVERIFY(pair->tree->contains(TilingManager::idOf(a)));
		QVERIFY(pair->tree->contains(TilingManager::idOf(b)));
		if (side == 0) QVERIFY(box(a).right() < box(b).left());
		else QVERIFY(box(b).right() < box(a).left());
	}

	void crossMonitorInsertKeepsDestinationPair_data() {
		QTest::addColumn<QString>("layout");
		QTest::addColumn<bool>("super");
		for (const auto* layout: {"dwindle", "master", "scrolling"}) {
			for (auto super: {false, true}) {
				const auto name = QByteArray(layout) + (super ? "-super" : "-caption");
				QTest::newRow(name.constData()) << QString::fromLatin1(layout) << super;
			}
		}
	}

	void crossMonitorInsertKeepsDestinationPair() {
		QFETCH(QString, layout);
		QFETCH(bool, super);
		manager->setLayout(layout);
		auto* destination = addMonitor(
		    QRect(-2680, -360, 2560, 1440), 1.25, QStringLiteral("fixture-cross-destination")
		);
		auto* a = add(1, 0);
		auto* b = add(2, 1);
		enable();
		begin(a, super);
		moveTo(a, inBand(frame(b), 0));
		QCOMPARE(manager->drag.plan.target, b);
		QCOMPARE(manager->drag.plan.mode, Mode::Insert);
		QVERIFY(manager->drag.plan.side == Edge::Left);
		const auto landing = manager->drag.plan.landing;
		finish(a);

		QCOMPARE(frame(a), landing);
		auto* pair = manager->managed.at(b).layout;
		QCOMPARE(manager->managed.at(a).layout, pair);
		QCOMPARE(pair->screen.data(), destination);
		QCOMPARE(manager->managed.at(b).layout->screen.data(), destination);
		QCOMPARE(pair->tree->ids().size(), 2);
		QVERIFY(pair->tree->contains(TilingManager::idOf(a)));
		QVERIFY(pair->tree->contains(TilingManager::idOf(b)));
		QVERIFY(fakeDesktop.monitors.at(1).monitor.contains(frame(b).center()));
	}

	void crossMonitorInsertSurvivesPendingSourceScreenUpdate_data() {
		QTest::addColumn<QString>("layout");
		for (const auto* layout: {"dwindle", "master", "scrolling"}) {
			QTest::newRow(layout) << QString::fromLatin1(layout);
		}
	}

	void crossMonitorInsertSurvivesPendingSourceScreenUpdate() {
		QFETCH(QString, layout);
		manager->setLayout(layout);
		auto* destination = addMonitor(
		    QRect(1920, 0, 1920, 1080), 1.0, QStringLiteral("fixture-pending-screen-destination")
		);
		auto* primary = QGuiApplication::primaryScreen();
		auto* a = add(1, 0);
		auto* b = add(2, 1);
		enable();

		const auto tile = frame(a);
		beginOperation(
		    a,
		    MoveSizeOperation::Move,
		    QPoint(tile.right() - 20, tile.center().y())
		);
		const auto cursor = inBand(frame(b), 0);
		moveTo(a, cursor, false);
		QCOMPARE(a->screen(), primary);
		QVERIFY(fakeDesktop.monitors.at(1).monitor.contains(fakeDesktop.cursor));
		const auto source = fakeDesktop.monitors.at(0).monitor;
		const auto there = fakeDesktop.monitors.at(1).monitor;
		const auto onSource = frame(a).intersected(source);
		const auto onDestination = frame(a).intersected(there);
		QVERIFY(qint64(onSource.width()) * onSource.height() > qint64(onDestination.width()) * onDestination.height());
		QCOMPARE(manager->drag.plan.target, b);
		QCOMPARE(manager->drag.plan.mode, Mode::Insert);
		QVERIFY(manager->drag.plan.side == Edge::Left);
		const auto landing = manager->drag.plan.landing;

		emit a->screenChanged();
		QVERIFY(manager->dirtyWindows.contains(a));
		finish(a);

		QCOMPARE(frame(a), landing);
		auto* pair = manager->managed.at(b).layout;
		QCOMPARE(manager->managed.at(a).layout, pair);
		QCOMPARE(pair->screen.data(), destination);
		QVERIFY(pair->tree->contains(TilingManager::idOf(a)));
		QVERIFY(pair->tree->contains(TilingManager::idOf(b)));
	}

	void deferredCrossMonitorCancelledDragClearsScreenGuard() {
		auto* destination = addMonitor(
		    QRect(1920, 0, 1920, 1080), 1.0, QStringLiteral("fixture-cancel-deferred-destination")
		);
		auto* primary = QGuiApplication::primaryScreen();
		auto* a = add(1, 0);
		auto* b = add(2, 1);
		enable();

		startDeferredCrossMonitorInsert(a, b);
		QCOMPARE(a->screen(), primary);
		QCOMPARE(manager->managed.at(a).layout->screen.data(), destination);
		QCOMPARE(manager->managed.at(a).committedScreen.data(), destination);
		QVERIFY(manager->managed.at(a).verifying);

		beginOperation(a, MoveSizeOperation::Move, frame(a).center());
		QVERIFY(!manager->managed.at(a).verifying);
		QVERIFY(manager->managed.at(a).committedScreen.isNull());
		manager->cancelDrag(a);
		emit WindowTracker::instance()->moveSizeEnded(a);

		emit a->screenChanged();
		fakeWindow(a->hwnd()).ignoreMoves = false;
		manager->sync();
		QCOMPARE(manager->managed.at(a).layout->screen.data(), primary);
	}

	void deferredCrossMonitorHideClearsScreenGuard() {
		auto* destination = addMonitor(
		    QRect(1920, 0, 1920, 1080), 1.0, QStringLiteral("fixture-hide-deferred-destination")
		);
		auto* primary = QGuiApplication::primaryScreen();
		auto* a = add(1, 0);
		auto* b = add(2, 1);
		enable();

		startDeferredCrossMonitorInsert(a, b);
		QCOMPARE(manager->managed.at(a).layout->screen.data(), destination);
		QCOMPARE(manager->managed.at(a).committedScreen.data(), destination);
		QVERIFY(manager->managed.at(a).verifying);

		auto& native = fakeWindow(a->hwnd());
		native.minimized = true;
		emit a->minimizedChanged();
		manager->sync();
		QVERIFY(!manager->managed.at(a).verifying);
		QVERIFY(manager->managed.at(a).committedScreen.isNull());

		native.minimized = false;
		native.ignoreMoves = false;
		emit a->minimizedChanged();
		emit a->screenChanged();
		manager->sync();
		QCOMPARE(manager->managed.at(a).layout->screen.data(), primary);
	}

	void deferredCrossMonitorRetargetKeepsScreenGuard() {
		auto* destination = addMonitor(
		    QRect(1920, 0, 1920, 1080), 1.0, QStringLiteral("fixture-retarget-deferred-destination")
		);
		auto* a = add(1, 0);
		auto* b = add(2, 1);
		enable();

		startDeferredCrossMonitorInsert(a, b);
		const auto firstTarget = manager->managed.at(a).target;
		QCOMPARE(manager->managed.at(a).committedScreen.data(), destination);
		QVERIFY(manager->managed.at(a).verifying);

		manager->setGapsIn(manager->gapsIn() + 4);
		manager->sync();
		QVERIFY(manager->managed.at(a).target != firstTarget);
		QVERIFY(manager->managed.at(a).verifying);
		QCOMPARE(manager->managed.at(a).committedScreen.data(), destination);
		QCOMPARE(manager->managed.at(a).layout->screen.data(), destination);
	}

	void deferredCrossMonitorRelayoutKeepsDestinationAssignment() {
		auto* destination = addMonitor(
		    QRect(1920, 0, 1920, 1080), 1.0, QStringLiteral("fixture-relayout-deferred-destination")
		);
		auto* primary = QGuiApplication::primaryScreen();
		auto* a = add(1, 0);
		auto* b = add(2, 1);
		enable();

		startDeferredCrossMonitorInsert(a, b);
		QCOMPARE(a->screen(), primary);
		QCOMPARE(manager->managed.at(a).layout->screen.data(), destination);
		QCOMPARE(manager->managed.at(a).committedScreen.data(), destination);
		QVERIFY(manager->managed.at(a).verifying);

		fakeWindow(a->hwnd()).ignoreMoves = false;
		const auto movesBefore = fakeWindow(a->hwnd()).moves;
		manager->relayout();
		manager->sync();

		const auto& m = manager->managed.at(a);
		QCOMPARE(m.layout, manager->managed.at(b).layout);
		QCOMPARE(m.layout->screen.data(), destination);
		QCOMPARE(m.committedScreen.data(), destination);
		QVERIFY(m.verifying);
		QVERIFY(fakeWindow(a->hwnd()).moves > movesBefore);
		QVERIFY(fakeDesktop.monitors.at(1).monitor.contains(m.target));
		QCOMPARE(frame(a), m.target);
	}

	void crossMonitorCentreSwapExchangesMonitors_data() {
		crossMonitorInsertKeepsDestinationPair_data();
	}

	void crossMonitorCentreSwapExchangesMonitors() {
		QFETCH(QString, layout);
		QFETCH(bool, super);
		manager->setLayout(layout);
		auto* destination = addMonitor(
		    QRect(-2680, -360, 2560, 1440), 1.25, QStringLiteral("fixture-cross-swap")
		);
		auto* primary = QGuiApplication::primaryScreen();
		auto* a = add(1, 0);
		auto* b = add(2, 1);
		enable();
		begin(a, super);
		moveTo(a, frame(b).center());
		QCOMPARE(manager->drag.plan.target, b);
		QCOMPARE(manager->drag.plan.mode, Mode::Swap);
		const auto landing = manager->drag.plan.landing;
		finish(a);

		QCOMPARE(frame(a), landing);
		QCOMPARE(manager->managed.at(a).layout->screen.data(), destination);
		QCOMPARE(manager->managed.at(b).layout->screen.data(), primary);
	}

	void swapCatchesWiderSplit_data() {
		QTest::addColumn<Edge>("edge");
		QTest::addColumn<bool>("super");
		QTest::addColumn<bool>("scaled");
		for (const auto edge: {Edge::Left, Edge::Right, Edge::Top, Edge::Bottom}) {
			for (const auto super: {false, true}) {
				for (const auto scaled: {false, true}) {
					const auto name = QByteArray::number(static_cast<int>(edge))
					                + (super ? "-super-" : "-caption-") + (scaled ? "dpi" : "quarter");
					QTest::newRow(name.constData()) << edge << super << scaled;
				}
			}
		}
	}

	void swapCatchesWiderSplit() {
		QFETCH(Edge, edge);
		QFETCH(bool, super);
		QFETCH(bool, scaled);
		const auto dpr = scaled ? 1.5 : 1.0;
		addMonitor(scaled ? QRect(-3840, -203, 3840, 2160) : QRect(-520, 0, 520, 400), dpr,
		           QStringLiteral("fixture-destination"));
		auto* a = add(1);
		auto* b = add(2, 1);
		enable();
		const auto tile = frame(b);
		const bool horizontal = edge == Edge::Left || edge == Edge::Right;
		const int length = horizontal ? tile.width() : tile.height();
		const int band = qMax(length / 4, qRound(4 * dpr));
		const int threshold = band - qRound(8 * dpr);
		QVERIFY(threshold > 0);
		auto atDepth = [&](int depth) {
			auto point = tile.center();
			if (horizontal) point.setX(edge == Edge::Left ? tile.left() + depth : tile.right() - depth);
			else point.setY(edge == Edge::Top ? tile.top() + depth : tile.bottom() - depth);
			return point;
		};
		begin(a, super);
		moveTo(a, tile.center());
		QCOMPARE(manager->drag.plan.mode, Mode::Swap);
		moveTo(a, atDepth(threshold));
		QCOMPARE(manager->drag.plan.mode, Mode::Swap);
		moveTo(a, atDepth(threshold - 1));
		QCOMPARE(manager->drag.plan.mode, Mode::Insert);
		QVERIFY(manager->drag.plan.side == edge);
		const auto landing = manager->drag.plan.landing;
		finish(a);
		QCOMPARE(frame(a), landing);
	}

	// Equally deep in two proportional bands: the horizontal band wins, the
	// same way every time.
	void cornerTieIsDeterministic_data() {
		QTest::addColumn<int>("corner");
		QTest::newRow("top-left") << 0;
		QTest::newRow("top-right") << 1;
		QTest::newRow("bottom-left") << 2;
		QTest::newRow("bottom-right") << 3;
	}

	void cornerTieIsDeterministic() {
		QFETCH(int, corner);
		fakeDesktop.monitors[0] = {{0, 0, 1630, 620}, {0, 0, 1630, 620}, true};
		auto* a = add(1);
		auto* b = add(2);
		enable();
		const auto tile = frame(b);
		QCOMPARE(tile.size(), QSize(800, 600));
		const auto right = corner % 2 == 1;
		const auto bottom = corner >= 2;
		const QPoint cursor(
		    right ? tile.right() - 100 : tile.left() + 100,
		    bottom ? tile.bottom() - 75 : tile.top() + 75
		);
		for (int attempt = 0; attempt < 2; attempt++) {
			begin(a, attempt == 1);
			moveTo(a, cursor);
			QCOMPARE(manager->drag.plan.mode, Mode::Insert);
			QVERIFY(manager->drag.plan.side == (right ? Edge::Right : Edge::Left));
			manager->cancelDrag(a);
			finish(a);
		}
	}

	// The release commits the plan the preview showed. The cursor moving on
	// without a location event, so with no new plan shown, changes nothing.
	void releaseCommitsShownPlan_data() {
		QTest::addColumn<bool>("super");
		QTest::addColumn<int>("drift");
		const char* drifts[] = {"swap-then-edge", "insert-then-centre", "swap-then-own-tile"};
		for (auto super: {false, true}) {
			for (int drift = 0; drift < 3; drift++) {
				auto name = QByteArray(super ? "super-" : "caption-") + drifts[drift];
				QTest::newRow(name.constData()) << super << drift;
			}
		}
	}

	void releaseCommitsShownPlan() {
		QFETCH(bool, super);
		QFETCH(int, drift);
		auto* a = add(1);
		auto* b = add(2);
		enable();
		const auto boxA = box(a);
		const auto boxB = box(b);
		const auto shown = drift == 1 ? Mode::Insert : Mode::Swap;
		begin(a, super);
		moveTo(a, drift == 1 ? inBand(boxB, 2) : boxB.center());
		QCOMPARE(manager->drag.plan.mode, shown);
		QCOMPARE(manager->drag.plan.target, b);
		const auto landing = manager->drag.plan.landing;
		QSignalSpy changed(manager, &TilingManager::dragChanged);
		switch (drift) {
		case 0: fakeDesktop.cursor = inBand(boxB, 2); break;
		case 1: fakeDesktop.cursor = boxB.center(); break;
		case 2: fakeDesktop.cursor = boxA.center(); break;
		default: break;
		}
		finish(a);
		QCOMPARE(changed.count(), 1);
		QCOMPARE(frame(a), landing);
		const auto ra = box(a);
		const auto rb = box(b);
		if (shown == Mode::Swap) {
			QCOMPARE(ra, boxB);
			QCOMPARE(rb, boxA);
		} else {
			QCOMPARE(ra.bottom() + 1, rb.top());
			QCOMPARE(ra.left(), rb.left());
		}
	}

	// The target reflows under the still cursor so that the same cursor would
	// now insert instead of swap. The shown intent is gone: the drop is home,
	// and the release does not substitute the new one.
	void reflowedIntentIsHome_data() { gestures(); }

	void reflowedIntentIsHome() {
		QFETCH(bool, super);
		auto* a = add(1);
		auto* b = add(2);
		enable();
		begin(a, super);
		// Just past B's proportional top band: a swap now, inside that band
		// after the wider outer gap moves the tile towards the cursor.
		moveTo(a, QPoint(frame(b).center().x(), frame(b).top() + frame(b).height() / 4 + 4));
		QCOMPARE(manager->drag.plan.mode, Mode::Swap);
		QCOMPARE(manager->drag.plan.target, b);
		const auto top = frame(b).top();
		// A larger outer gap moves B's top edge 30 px towards the cursor.
		manager->setGapsOut(40);
		manager->sync();
		QCOMPARE(frame(b).top(), top + 30);
		QCOMPARE(manager->drag.plan.mode, Mode::Home);
		QVERIFY(manager->dragLanding().isNull());
		const auto boxA = box(a);
		const auto boxB = box(b);
		finish(a);
		QCOMPARE(box(a), boxA);
		QCOMPARE(box(b), boxB);
		QVERIFY(box(a).right() < box(b).left());
	}

	// With window contents hidden while dragging there are no location events
	// and no preview; the release plans once, by the same cursor rule.
	void noPreviewPlansAtRelease_data() {
		QTest::addColumn<bool>("super");
		QTest::addColumn<bool>("edge");
		for (auto super: {false, true}) {
			for (auto edge: {false, true}) {
				auto name = QByteArray(super ? "super-" : "caption-") + (edge ? "edge" : "centre");
				QTest::newRow(name.constData()) << super << edge;
			}
		}
	}

	void noPreviewPlansAtRelease() {
		QFETCH(bool, super);
		QFETCH(bool, edge);
		auto* a = add(1);
		auto* b = add(2);
		enable();
		const auto boxA = box(a);
		const auto boxB = box(b);
		QSignalSpy changed(manager, &TilingManager::dragChanged);
		begin(a, super);
		const auto cursor = edge ? inBand(boxB, 2) : boxB.center();
		frame(a).translate(cursor - fakeDesktop.cursor);
		fakeDesktop.cursor = cursor;
		finish(a);
		QCOMPARE(changed.count(), 0);
		const auto ra = box(a);
		const auto rb = box(b);
		if (edge) {
			QCOMPARE(ra.bottom() + 1, rb.top());
			QCOMPARE(ra.left(), rb.left());
		} else {
			QCOMPARE(ra, boxB);
			QCOMPARE(rb, boxA);
		}
	}

	// A shown plan withdrawn when its target closed is not planned again by
	// the release fallback, even after the cursor moved over another tile.
	void withdrawnPlanStaysHome_data() { gestures(); }

	void withdrawnPlanStaysHome() {
		QFETCH(bool, super);
		auto* a = add(1);
		auto* b = add(2);
		auto* c = add(3);
		enable();
		const auto boxA = box(a);
		begin(a, super);
		moveTo(a, box(b).center());
		QCOMPARE(manager->drag.plan.target, b);
		manager->unmanage(b);
		QVERIFY(!manager->dragActive());
		const auto cursor = box(c).center();
		frame(a).translate(cursor - fakeDesktop.cursor);
		fakeDesktop.cursor = cursor;
		finish(a);
		QCOMPARE(box(a), boxA);
		QCOMPARE(manager->managed.at(c).layout, manager->managed.at(a).layout);
		QVERIFY(box(c).left() > boxA.right());
	}

	// A window still maximized when its drag ends is left to Windows.
	void maximizedDragEndCommitsNothing_data() { gestures(); }

	void maximizedDragEndCommitsNothing() {
		QFETCH(bool, super);
		auto* a = add(1);
		auto* b = add(2);
		enable();
		const auto boxA = box(a);
		const auto boxB = box(b);
		fakeWindow(a->hwnd()).maximized = true;
		emit a->maximizedChanged();
		manager->sync();
		QCOMPARE(manager->stateOf(manager->managed.at(a)), TilingManager::State::Suspended);
		begin(a, super);
		QCOMPARE(manager->dragging, a);
		moveTo(a, boxB.center());
		finish(a);
		QCOMPARE(box(a), boxA);
		QCOMPARE(box(b), boxB);
	}

	// Aero Snap can resize the frame during a title-bar move. A drag that
	// started as a move still follows the plan instead of moving split edges.
	void snapResizedMoveFollowsPlan() {
		auto* a = add(1);
		auto* b = add(2);
		enable();
		const auto boxA = box(a);
		const auto boxB = box(b);
		const auto tile = frame(a);
		begin(a, false);
		moveTo(a, boxB.center());
		QCOMPARE(manager->drag.kind, TilingManager::DragKind::Move);
		// Snap gives it B's upper half; its top edge stays where it was.
		frame(a) = QRect(boxB.left(), tile.top(), boxB.width(), boxB.height() / 2);
		emit WindowTracker::instance()->movingLocationChanged(a);
		finish(a);
		QCOMPARE(box(a), boxB);
		QCOMPARE(box(b), boxA);
	}

	// The first delivered location event already crosses a DPI boundary: the
	// window both jumps to the destination monitor and physically rescales.
	// No smaller intermediate event exists for Windows to deliver first.
	void coalescedFirstLocationDpiResizeStillMoves_data() {
		QTest::addColumn<qreal>("dpr");
		QTest::addColumn<bool>("super");
		for (auto dpr: {1.5, 2.0}) {
			for (auto super: {false, true}) {
				auto name = QByteArray::number(dpr) + (super ? "-super" : "-caption");
				QTest::newRow(name.constData()) << qreal(dpr) << super;
			}
		}
	}

	void coalescedFirstLocationDpiResizeStillMoves() {
		QFETCH(qreal, dpr);
		QFETCH(bool, super);
		auto* destination = addMonitor(
		    QRect(-3840, -403, 3840, 2160), dpr, QStringLiteral("fixture-dpi-destination")
		);
		auto* a = add(1, 0);
		add(2, 0);
		enable();
		begin(a, super);
		moveToScaled(a, fakeDesktop.monitors.at(1).monitor.center(), dpr);
		QCOMPARE(manager->drag.kind, TilingManager::DragKind::Move);
		QVERIFY(manager->dragActive());
		QCOMPARE(manager->drag.plan.mode, Mode::Move);
		QCOMPARE(manager->drag.plan.screen, destination);
		const auto landing = manager->drag.plan.landing;
		finish(a);
		QCOMPARE(frame(a), landing);
		QCOMPARE(manager->managed.at(a).layout->screen.data(), destination);
	}

	// The reverse crossing physically shrinks the window on its first event.
	void reverseFirstLocationDpiResizeStillMoves_data() { gestures(); }

	void reverseFirstLocationDpiResizeStillMoves() {
		QFETCH(bool, super);
		addMonitor(QRect(1920, 0, 3840, 2160), 2.0, QStringLiteral("fixture-dpi-source"));
		auto* a = add(1, 1);
		add(2, 1);
		enable();
		begin(a, super);
		moveToScaled(a, fakeDesktop.monitors.at(0).monitor.center(), 0.5);
		QCOMPARE(manager->drag.kind, TilingManager::DragKind::Move);
		QVERIFY(manager->dragActive());
		QCOMPARE(manager->drag.plan.mode, Mode::Move);
		const auto landing = manager->drag.plan.landing;
		finish(a);
		QCOMPARE(frame(a), landing);
		QCOMPARE(manager->managed.at(a).layout->screen.data(), QGuiApplication::primaryScreen());
	}

	// A draggable custom caption can begin inside the resize-hit margin of the
	// frame. Crossing a monitor boundary still translates the whole frame, so
	// that proximity is only a hint and cannot lock the gesture into Resize.
	void nearEdgeCaptionDpiCrossingStillMoves() {
		constexpr auto dpr = 2.0;
		auto* destination = addMonitor(
		    QRect(-3840, -403, 3840, 2160), dpr, QStringLiteral("fixture-near-edge-dpi")
		);
		auto* a = add(1, 0);
		add(2, 0);
		enable();
		const auto tile = frame(a);
		beginOperation(a, MoveSizeOperation::Inferred, QPoint(tile.center().x(), tile.top() + 4));
		moveToScaled(a, fakeDesktop.monitors.at(1).monitor.center(), dpr);
		QCOMPARE(manager->drag.kind, TilingManager::DragKind::Move);
		QVERIFY(manager->dragActive());
		QCOMPARE(manager->drag.plan.mode, Mode::Move);
		QCOMPARE(manager->drag.plan.screen, destination);
		const auto landing = manager->drag.plan.landing;
		finish(a);
		QCOMPARE(frame(a), landing);
		QCOMPARE(manager->managed.at(a).layout->screen.data(), destination);
	}

	// This native crossing keeps the logical size constant but does not follow
	// the cursor grab after the physical rescale, and its bottom edge stays
	// anchored. Without the DPI-invariant logical-size check it has only
	// resize-shaped edge evidence.
	void logicalSizeAcrossDpiIdentifiesNativeMove() {
		constexpr auto dpr = 2.0;
		auto* destination = addMonitor(
		    QRect(-3840, -403, 3840, 2160), dpr, QStringLiteral("fixture-logical-size-dpi")
		);
		auto* a = add(1, 0);
		add(2, 0);
		enable();
		const auto tile = frame(a);
		beginOperation(
		    a,
		    MoveSizeOperation::Inferred,
		    QPoint(tile.center().x(), tile.bottom() - 20)
		);

		const auto dx = -(tile.left() + tile.width()) - tile.width() / 2;
		const auto dy = -tile.height();
		const auto cursor = fakeDesktop.cursor + QPoint(dx, dy);
		QVERIFY(fakeDesktop.monitors.at(1).monitor.contains(cursor));
		auto& native = fakeWindow(a->hwnd());
		native.frame.setSize(
		    QSize(
		        static_cast<int>(std::lround(native.frame.width() * dpr)),
		        static_cast<int>(std::lround(native.frame.height() * dpr))
		    )
		);
		native.frame.translate(dx, dy);
		fakeDesktop.cursor = cursor;
		updateMonitor(native, cursor);
		emit WindowTracker::instance()->movingLocationChanged(a);

		QCOMPARE(manager->drag.kind, TilingManager::DragKind::Move);
		QVERIFY(manager->dragActive());
		QCOMPARE(manager->drag.plan.mode, Mode::Move);
		QCOMPARE(manager->drag.plan.screen, destination);
		const auto landing = manager->drag.plan.landing;
		finish(a);
		QCOMPARE(frame(a), landing);
		QCOMPARE(manager->managed.at(a).layout->screen.data(), destination);
	}

	// Aero Snap can be part of the first delivered frame too. The caption
	// start and cursor translation keep this a move even though one edge of
	// the snapped rectangle happens to stay anchored.
	void firstLocationSnapResizeStillMoves() {
		auto* a = add(1);
		auto* b = add(2);
		enable();
		const auto boxA = box(a);
		const auto boxB = box(b);
		const auto tile = frame(a);
		begin(a, false);
		frame(a) = QRect(boxB.left(), tile.top(), boxB.width(), boxB.height() / 2);
		fakeDesktop.cursor = boxB.center();
		emit WindowTracker::instance()->movingLocationChanged(a);
		QCOMPARE(manager->drag.kind, TilingManager::DragKind::Move);
		QVERIFY(manager->dragActive());
		QCOMPARE(manager->drag.plan.mode, Mode::Swap);
		finish(a);
		QCOMPARE(box(a), boxB);
		QCOMPARE(box(b), boxA);
	}

	// A maximized window restored by the move changes size on its first
	// location event. That restore is still part of the move, not a resize.
	void maximizedRestoreFirstLocationStillMoves() {
		auto* a = add(1);
		auto* b = add(2);
		enable();
		const auto boxA = box(a);
		const auto boxB = box(b);
		fakeWindow(a->hwnd()).maximized = true;
		emit a->maximizedChanged();
		manager->sync();
		begin(a, false);
		const auto cursor = boxB.center();
		const auto delta = cursor - fakeDesktop.cursor;
		auto& native = fakeWindow(a->hwnd());
		native.maximized = false;
		emit a->maximizedChanged();
		native.frame.setSize(QSize(native.frame.width() / 2, native.frame.height() / 2));
		native.frame.translate(delta);
		fakeDesktop.cursor = cursor;
		emit WindowTracker::instance()->movingLocationChanged(a);
		QCOMPARE(manager->drag.kind, TilingManager::DragKind::Move);
		QVERIFY(manager->dragActive());
		finish(a);
		QCOMPARE(box(a), boxB);
		QCOMPARE(box(b), boxA);
	}

	void superDragFlagMapsToMoveSizeOperation() {
		QCOMPARE(moveSizeOperationForSuperDragFlags(0), MoveSizeOperation::Move);
		QCOMPARE(moveSizeOperationForSuperDragFlags(SUPER_DRAG_FLAG_RESIZE), MoveSizeOperation::Resize);
		QCOMPARE(
		    moveSizeOperationForSuperDragFlags(
		        SUPER_DRAG_FLAG_RESIZE | SUPER_DRAG_FLAG_LEFT | SUPER_DRAG_FLAG_TOP
		    ),
		    MoveSizeOperation::Resize
		);
		QCOMPARE(
		    moveSizeOperationForSuperDragFlags(SUPER_DRAG_FLAG_LEFT | SUPER_DRAG_FLAG_TOP),
		    MoveSizeOperation::Move
		);
	}

	// The Super-drag controller's explicit resize is authoritative even when
	// the first rectangle has not yet formed enough native resize evidence.
	void superResizeIsNotReinferred() {
		auto* a = add(1);
		auto* b = add(2);
		enable();
		const auto boxA = box(a);
		beginOperation(a, MoveSizeOperation::Resize, frame(a).center());
		QCOMPARE(manager->drag.kind, TilingManager::DragKind::Resize);
		auto& native = fakeWindow(a->hwnd());
		native.frame.setWidth(native.frame.width() + 100);
		fakeDesktop.cursor += QPoint(100, 0);
		emit WindowTracker::instance()->movingLocationChanged(a);
		QVERIFY(!manager->dragActive());
		finish(a);
		QCOMPARE(box(a).left(), boxA.left());
		QVERIFY(box(a).width() > boxA.width() + 50);
		QVERIFY(box(b).left() > boxA.right());
	}

	void borderResizeKeepsMoveEdge() {
		auto* a = add(1);
		auto* b = add(2);
		enable();
		const auto boxA = box(a);
		QSignalSpy changed(manager, &TilingManager::dragChanged);
		// The gesture starts on the right border, which follows the cursor 100 px into B.
		auto& native = fakeWindow(a->hwnd());
		const auto grab = QPoint(native.frame.left() + native.frame.width() - 1, native.frame.center().y());
		beginOperation(a, MoveSizeOperation::Inferred, grab);
		native.frame.setWidth(native.frame.width() + 100);
		fakeDesktop.cursor = grab + QPoint(100, 0);
		emit WindowTracker::instance()->movingLocationChanged(a);
		QCOMPARE(manager->drag.kind, TilingManager::DragKind::Resize);
		QVERIFY(!manager->dragActive());
		finish(a);
		QCOMPARE(changed.count(), 0);
		QCOMPARE(box(a).left(), boxA.left());
		QVERIFY(box(a).width() > boxA.width() + 50);
		QVERIFY(box(b).left() > boxA.right());
	}

	// A coalesced 1 px border update is not a move. The resize stays undecided
	// until the grabbed edge moves far enough to be positive evidence.
	void subToleranceBorderResizeDoesNotLockMove() {
		auto* a = add(1);
		auto* b = add(2);
		enable();
		const auto boxA = box(a);
		QSignalSpy changed(manager, &TilingManager::dragChanged);
		auto& native = fakeWindow(a->hwnd());
		const auto grab = QPoint(native.frame.left() + native.frame.width() - 1, native.frame.center().y());
		beginOperation(a, MoveSizeOperation::Inferred, grab);

		native.frame.setWidth(native.frame.width() + 1);
		fakeDesktop.cursor = grab + QPoint(1, 0);
		emit WindowTracker::instance()->movingLocationChanged(a);
		QCOMPARE(manager->drag.kind, TilingManager::DragKind::Unknown);
		QVERIFY(!manager->dragActive());

		native.frame.setWidth(native.frame.width() + 99);
		fakeDesktop.cursor = grab + QPoint(100, 0);
		emit WindowTracker::instance()->movingLocationChanged(a);
		QCOMPARE(manager->drag.kind, TilingManager::DragKind::Resize);
		QVERIFY(!manager->dragActive());
		finish(a);
		QCOMPARE(changed.count(), 0);
		QCOMPARE(box(a).left(), boxA.left());
		QVERIFY(box(a).width() > boxA.width() + 50);
		QVERIFY(box(b).left() > boxA.right());
	}

	// The corner control for edge-aware inference: both grabbed edges move
	// while their opposite edges stay anchored, so this is positive resize evidence.
	void cornerResizeIsNotMove() {
		auto* a = add(1);
		auto* b = add(2);
		enable();
		const auto boxA = box(a);
		QSignalSpy changed(manager, &TilingManager::dragChanged);
		auto& native = fakeWindow(a->hwnd());
		const auto grab = native.frame.bottomRight();
		beginOperation(a, MoveSizeOperation::Inferred, grab);

		native.frame.setWidth(native.frame.width() + 100);
		native.frame.setHeight(native.frame.height() + 80);
		fakeDesktop.cursor = grab + QPoint(100, 80);
		emit WindowTracker::instance()->movingLocationChanged(a);
		QCOMPARE(manager->drag.kind, TilingManager::DragKind::Resize);
		QVERIFY(!manager->dragActive());
		finish(a);
		QCOMPARE(changed.count(), 0);
		QCOMPARE(box(a).left(), boxA.left());
		QCOMPARE(box(a).top(), boxA.top());
		QVERIFY(box(a).width() > boxA.width() + 50);
		QVERIFY(box(b).left() > boxA.right());
	}

	void noPlanWithoutMotion_data() {
		QTest::addColumn<bool>("escape");
		QTest::newRow("click") << false;
		QTest::newRow("escape") << true;
	}

	void noPlanWithoutMotion() {
		QFETCH(bool, escape);
		auto* a = add(1);
		auto* b = add(2);
		enable();
		const auto boxA = box(a);
		const auto boxB = box(b);
		const auto tile = frame(a);
		QSignalSpy changed(manager, &TilingManager::dragChanged);
		begin(a, false);
		if (escape) {
			moveTo(a, boxB.center());
			QVERIFY(manager->dragActive());
			// Esc puts the frame back while the cursor is still over B.
			frame(a) = tile;
			emit WindowTracker::instance()->movingLocationChanged(a);
		} else {
			// A click inside the drag threshold is not a drag.
			fakeDesktop.cursor += QPoint(1, 1);
			emit WindowTracker::instance()->movingLocationChanged(a);
		}
		finish(a);
		QVERIFY(!manager->dragActive());
		QCOMPARE(changed.count(), escape ? 2 : 0);
		QCOMPARE(box(a), boxA);
		QCOMPARE(box(b), boxB);
		QCOMPARE(frame(a), tile);
	}

	// A | (B over C). Dragging A over B, C closes: B grows to the full height.
	// The preview follows, and the release places what it showed.
	void previewFollowsLayoutChange() {
		auto* a = add(1);
		auto* b = add(2);
		auto* c = add(3);
		enable();
		begin(a, false);
		moveTo(a, box(b).center());
		QCOMPARE(manager->drag.plan.target, b);
		const auto before = manager->drag.plan.landing;
		QSignalSpy changed(manager, &TilingManager::dragChanged);
		manager->unmanage(c);
		manager->sync();
		QCOMPARE(changed.count(), 1);
		// One pixel inside the cached zone.
		moveTo(a, fakeDesktop.cursor + QPoint(1, 0));
		const auto plan = manager->drag.plan;
		QCOMPARE(plan.target, b);
		QVERIFY(plan.landing.height() > before.height());
		finish(a);
		QCOMPARE(frame(a), plan.landing);
	}

	// Minimizing the target during the drag expands C under the still cursor.
	// The release does not pick C: the drop is home.
	void invalidatedTargetIsHome_data() {
		QTest::addColumn<bool>("synced");
		QTest::newRow("synced") << true;
		QTest::newRow("unsynced") << false;
	}

	void invalidatedTargetIsHome() {
		QFETCH(bool, synced);
		auto* a = add(1);
		auto* b = add(2);
		auto* c = add(3);
		enable();
		const auto boxA = box(a);
		const auto tile = frame(a);
		begin(a, false);
		moveTo(a, box(b).center());
		QCOMPARE(manager->drag.plan.target, b);
		fakeWindow(b->hwnd()).minimized = true;
		emit b->minimizedChanged();
		if (synced) {
			manager->sync();
			QVERIFY(box(c).contains(fakeDesktop.cursor));
			QCOMPARE(manager->drag.plan.mode, Mode::Home);
			QVERIFY(manager->dragLanding().isNull());
		}
		finish(a);
		QCOMPARE(box(a), boxA);
		QCOMPARE(frame(a), tile);
	}

	// A location event for the still cursor after the invalidation reports the
	// dragged window, not motion: it must not pick the tile that expanded under
	// that cursor. Only real motion past the drag threshold re-plans.
	void stationaryLocationEventKeepsInvalidation() {
		auto* a = add(1);
		auto* b = add(2);
		auto* c = add(3);
		enable();
		const auto boxA = box(a);
		const auto tile = frame(a);
		begin(a, false);
		moveTo(a, box(b).center());
		QCOMPARE(manager->drag.plan.target, b);
		const auto still = fakeDesktop.cursor;
		fakeWindow(b->hwnd()).minimized = true;
		emit b->minimizedChanged();
		manager->sync();
		QCOMPARE(manager->drag.plan.mode, Mode::Home);
		QVERIFY(manager->drag.invalidated);
		QVERIFY(box(c).contains(still));

		// The delayed location event: same frame, same cursor.
		emit WindowTracker::instance()->movingLocationChanged(a);
		QVERIFY(manager->drag.invalidated);
		QCOMPARE(manager->drag.plan.mode, Mode::Home);
		QCOMPARE(manager->drag.plan.target, nullptr);

		// Real motion past the threshold does plan the tile under the cursor,
		// and the release places what the preview showed.
		const auto threshold = manager->drag.threshold;
		moveTo(a, still + QPoint(threshold.width() + 2, threshold.height() + 2));
		QVERIFY(!manager->drag.invalidated);
		QCOMPARE(manager->drag.plan.target, c);
		const auto plan = manager->drag.plan;
		finish(a);
		QCOMPARE(plan.target, c);
		QCOMPARE(frame(a), plan.landing);
		QVERIFY(box(a) != boxA);
		QVERIFY(frame(a) != tile);
	}

	// The gap between two frames is home: no tile is drawn there.
	void gapIsHome_data() { gestures(); }

	void gapIsHome() {
		QFETCH(bool, super);
		manager->setGapsIn(10);
		manager->setGapsOut(20);
		auto* a = add(1);
		auto* b = add(2);
		enable();
		const auto boxA = box(a);
		const auto boxB = box(b);
		const auto spot = QPoint(boxB.left() + 1, boxB.center().y());
		QVERIFY(!frame(b).contains(spot));
		begin(a, super);
		moveTo(a, spot);
		QCOMPARE(manager->drag.plan.mode, Mode::Home);
		finish(a);
		QCOMPARE(box(a), boxA);
		QCOMPARE(box(b), boxB);
	}

	// Motion inside the cached rectangle skips planning entirely. Its corners
	// must agree with a fresh classification using the displayed drop as history.
	void cachedDropZonesAgreeWithPlanner() {
		auto* a = add(1);
		auto* b = add(2);
		enable();
		const auto& source = manager->managed.at(a);
		const QRect tile = frame(b);
		const QPoint centre = tile.center();
		for (const QPoint& point: {centre, QPoint(tile.left(), centre.y()), QPoint(tile.right(), centre.y()),
		                          QPoint(centre.x(), tile.top()), QPoint(centre.x(), tile.bottom())}) {
			const auto shown = manager->planDrop(source, point, nullptr);
			QCOMPARE(shown.target, b);
			QVERIFY(shown.zone.contains(point));
			for (int x: {shown.zone.left(), shown.zone.center().x(), shown.zone.right()}) {
				for (int y: {shown.zone.top(), shown.zone.center().y(), shown.zone.bottom()}) {
					const auto fresh = manager->planDrop(source, QPoint(x, y), &shown);
					QVERIFY(fresh.sameDrop(shown));
				}
			}
		}
	}

	// Esc during a Super drag: the preview clears, later motion plans nothing
	// and the release commits nothing.
	void superEscapeCancels() {
		auto* a = add(1);
		auto* b = add(2);
		enable();
		const auto boxA = box(a);
		const auto boxB = box(b);
		begin(a, true);
		moveTo(a, boxB.center());
		QVERIFY(manager->dragActive());
		QSignalSpy changed(manager, &TilingManager::dragChanged);
		manager->cancelDrag(a);
		QVERIFY(!manager->dragActive());
		QCOMPARE(changed.count(), 1);
		moveTo(a, boxB.center() + QPoint(30, 30));
		QVERIFY(!manager->dragActive());
		finish(a);
		QCOMPARE(changed.count(), 1);
		QCOMPARE(box(a), boxA);
		QCOMPARE(box(b), boxB);
	}

	void dragClearsOnUnmanageStopDisable_data() {
		QTest::addColumn<int>("action");
		QTest::newRow("unmanage-dragged") << 0;
		QTest::newRow("unmanage-target") << 1;
		QTest::newRow("disable") << 2;
	}

	void dragClearsOnUnmanageStopDisable() {
		QFETCH(int, action);
		auto* a = add(1);
		auto* b = add(2);
		enable();
		begin(a, false);
		moveTo(a, box(b).center());
		QVERIFY(manager->dragActive());
		QVERIFY(!manager->dragLanding().isNull());
		QSignalSpy changed(manager, &TilingManager::dragChanged);
		switch (action) {
		case 0: manager->unmanage(a); break;
		case 1: manager->unmanage(b); break;
		case 2: manager->setEnabled(false); break;
		default: break;
		}
		QVERIFY(!manager->dragActive());
		QVERIFY(manager->dragLanding().isNull());
		QCOMPARE(changed.count(), 1);
		if (action == 1) {
			// The drag goes on over the target's old slot: nothing to swap with.
			moveTo(a, fakeDesktop.cursor + QPoint(10, 10));
			QCOMPARE(manager->drag.plan.target, nullptr);
		}
	}
};

} // namespace qs::windows

int main(int argc, char** argv) {
	qputenv("QT_QPA_PLATFORM", "offscreen");
	QGuiApplication app(argc, argv);
	qs::windows::TilingDragTest test;
	return QTest::qExec(&test, argc, argv);
}

#include "tiling_drag_test.moc"
