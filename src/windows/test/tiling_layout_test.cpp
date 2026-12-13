#include <limits>
#include <tuple>

#include <qlist.h>
#include <qjsondocument.h>
#include <qobject.h>
#include <qrect.h>
#include <qsize.h>
#include <qtest.h>
#include <qtestcase.h>
#include <qtemporarydir.h>

#include "tiling_layout.hpp"
#include "tiling_persistence.hpp"

using qs::windows::tiling::CenterMode;
using qs::windows::tiling::DwindleLayout;
using qs::windows::tiling::Edge;
using qs::windows::tiling::FitMode;
using qs::windows::tiling::LayoutEngine;
using qs::windows::tiling::MasterLayout;
using qs::windows::tiling::Options;
using qs::windows::tiling::ScrollingLayout;

namespace {

using Id = LayoutEngine::Id;

constexpr Id A = 1;
constexpr Id B = 2;
constexpr Id C = 3;
constexpr Id D = 4;

const QRect AREA = QRect(0, 0, 1000, 800);

int rightOf(const QRect& rect) { return rect.left() + rect.width(); }
int bottomOf(const QRect& rect) { return rect.top() + rect.height(); }

bool touches(const QRect& a, const QRect& b) {
	return a.left() < rightOf(b) && b.left() < rightOf(a) && a.top() < bottomOf(b)
	    && b.top() < bottomOf(a);
}

void setup(
    ScrollingLayout& layout,
    const QList<QRect>& others = {},
    CenterMode mode = CenterMode::Overflow
) {
	auto options = Options();
	options.centerMode = mode;
	layout.configure(options);
	layout.setGaps(0, 0);
	layout.setMonitors(AREA, others);
	layout.compute(AREA);
}

void fill(ScrollingLayout& layout, const QList<Id>& ids) {
	auto previous = Id(0);
	for (auto id: ids) {
		layout.insert(id, previous, nullptr);
		previous = id;
	}
	layout.activate(ids.first());
	layout.compute(AREA);
}

}

class TestTilingLayout: public QObject {
	Q_OBJECT;

private slots:
	void nestedMinimumsRecoverRatios() {
		DwindleLayout tree;
		tree.insert(A, 0, nullptr);
		tree.insert(B, A, nullptr, Edge::Right);
		tree.insert(C, B, nullptr, Edge::Bottom);
		QVERIFY(tree.splitRatio(A, 1.2, true));
		QVERIFY(tree.splitRatio(B, 0.8, true));
		tree.compute(AREA);
		const auto original = tree.box(B);
		QCOMPARE(original, QRect(600, 0, 400, 320));
		tree.setMinimums({{A, {310, 0}}, {B, {610, 470}}, {C, {0, 250}}}, 5, 15);
		tree.compute(AREA);
		QCOMPARE(tree.box(B), QRect(370, 0, 630, 490));
		QCOMPARE(tree.box(C), QRect(370, 490, 630, 310));
		tree.setMinimums({{A, {600, 0}}, {B, {610, 0}}}, 5, 15);
		tree.compute(AREA);
		QCOMPARE(tree.box(B), original);
		tree.setMinimums({}, 5, 15);
		tree.compute(AREA);
		QCOMPARE(tree.box(B), original);
	}

	void masterAndScrollingMinimums() {
		MasterLayout master;
		for (auto id: {A, B, C}) master.insert(id, 0, nullptr);
		master.setMinimums({{B, {570, 490}}, {C, {0, 280}}}, 5, 10);
		master.compute(AREA);
		QCOMPARE(master.box(A).width(), 415);
		QCOMPARE(master.box(B).height(), 505);
		QCOMPARE(master.box(C).height(), 295);
		ScrollingLayout scroll;
		setup(scroll);
		fill(scroll, {A, B, C});
		QVERIFY(scroll.moveInto(B, Edge::Left));
		scroll.setGaps(5, 10);
		scroll.setMinimums({{B, {620, 480}}, {A, {0, 290}}}, 5, 0);
		scroll.compute(AREA);
		QCOMPARE(scroll.visibleBox(A).width(), 630);
		QCOMPARE(scroll.visibleBox(B).height(), 490);
		QCOMPARE(scroll.visibleBox(A).height(), 300);
		QVERIFY(!touches(scroll.visibleBox(A), scroll.visibleBox(C)));
		QCOMPARE(scroll.columnWidth(0), 0.5);
	}

	void masterCenterAndWeightedRecovery() {
		MasterLayout master;
		for (auto id: {A, B, C, D}) master.insert(id, 0, nullptr);
		Options options;
		options.orientation = qs::windows::tiling::Orientation::Center;
		master.configure(options);
		master.compute(AREA);
		QVERIFY(master.moveEdge(B, Edge::Bottom, 300));
		master.compute(AREA);
		const auto original = master.box(B);
		QCOMPARE(original.height(), 300);
		master.setMinimums({{B, {300, 505}}, {C, {260, 0}}, {D, {0, 270}}}, 0, 0);
		master.compute(AREA);
		QCOMPARE(master.box(A), QRect(260, 0, 440, 800));
		QCOMPARE(master.box(B), QRect(700, 0, 300, 505));
		master.setMinimums({}, 0, 0);
		master.compute(AREA);
		QCOMPARE(master.box(B), original);
	}

	void restorePlanning_data();
	void restorePlanning();
	void snapshotHintsFailClosed();
	void snapshotRoundTrip();
	void layoutStateRoundTrip_data();
	void layoutStateRoundTrip();
	void staleLayoutLeavesCollapse_data();
	void staleLayoutLeavesCollapse();
	void dwindleDropSplitsTheChosenSide_data();
	void dwindleDropSplitsTheChosenSide();
	void smallDropBandsLeaveSwapReachable();
	void proportionalDropBandsHaveNoPixelCap_data();
	void proportionalDropBandsHaveNoPixelCap();
	void masterDropSideOrdersAroundTarget();
	void scrollingDropSideChoosesColumnOrStack();
	void dwindleDropFollowsTheTargetAspect_data();
	void dwindleDropFollowsTheTargetAspect();
	void dwindleDropCollapsesTheSource();
	void dwindleEmptyDestinationAcceptsDrop();
	void newColumnsGoRightOfTheFocusedOne();
	void gapsKeepWindowSizesWhileScrolling();
	void parksColumnsOffTheScreen();
	void focusingScrollsTheLeastNeeded();
	void centersWhenTheNeighbourDoesNotFit();
	void alwaysAndNeverCenter();
	void peeksOnlyWhereNoMonitorIsNext();
	void parkedWindowsStayOffEveryMonitor();
	void parkingKeepsTheOwnMonitorNearest();
	void removingAColumnClosesTheGap();
	void removingAColumnLeftOfTheViewKeepsTheView();
	void closingANewWindowReturnsToItsOpener();
	void movingAWindowSwapsOrExpels();
	void movingIntoAColumnStacks();
	void promoteAndSwapColumns();
	void widthPresetsCycle();
	void fullWidthToggles();
	void fitModes();
	void scrollingByColumnsAndPixels();
	void resizingAndEdges();
	void hiddenWindowsTakeNoSpace();
	void removingAHiddenWindowKeepsTheView();
	void neighboursWrapOnRequest();
	void swapKeepsTheView();
	void adoptedWindowsHaveNeighbours();
	void widerThanScreenBidirectionalReveal();
	void stackedColumnNavigationReorderAndExtremeWeights();
	void scrollByClampsAtStripBounds();
	void shrinkingAndMergingCloseRightDeadSpace();
	void viewportAndGapChangesScaleAndKeepAlwaysCentered();
	void outerGapParkingAndConstrainedWidths();
	void hiddenWindowsAndPeekingRemoval();
	void nonzeroAndNegativeOriginViewportsAndMultiMonitor();
	void insertionEdgesAndReorderPreservation();
	void pixelScrollWideColumnsContinuousAndManagerRefresh();
	void pixelScrollAdjacentMonitorsPreventSpillAndAccumulate();
	void pixelScrollMixedWidthsAndClearingInvariants();
	void pixelScrollStatePersistenceAndOvershootBounds();
};

void TestTilingLayout::restorePlanning_data() {
	QTest::addColumn<QList<quintptr>>("discovery");
	QTest::addColumn<bool>("monitorPresent");
	QTest::addColumn<bool>("reused");
	QTest::addColumn<QList<quintptr>>("expected");
	QTest::addColumn<QList<qsizetype>>("unmatched");
	QTest::newRow("adopt-in-saved-order") << QList<quintptr>{3, 1, 2} << true << false
	    << QList<quintptr>{1, 2, 3} << QList<qsizetype>{};
	QTest::newRow("missing-monitor") << QList<quintptr>{3, 1, 2} << false << false
	    << QList<quintptr>{} << QList<qsizetype>{0, 1, 2};
	QTest::newRow("new-window-interleaved") << QList<quintptr>{3, 4, 1, 2} << true << false
	    << QList<quintptr>{1, 2, 3} << QList<qsizetype>{1};
	QTest::newRow("stale-entry") << QList<quintptr>{3, 1} << true << false
	    << QList<quintptr>{1, 3} << QList<qsizetype>{};
	QTest::newRow("hwnd-reused-by-another-process") << QList<quintptr>{3, 1, 2} << true << true
	    << QList<quintptr>{1, 3} << QList<qsizetype>{2};
}

void TestTilingLayout::restorePlanning() {
	using namespace qs::windows::tiling;
	QFETCH(QList<quintptr>, discovery);
	QFETCH(bool, monitorPresent);
	QFETCH(bool, reused);
	QFETCH(QList<quintptr>, expected);
	QFETCH(QList<qsizetype>, unmatched);
	QList<SavedWindow> saved;
	for (quintptr i = 1; i <= 3; ++i) {
		saved.append({{i, 10, 100, "app", QString::number(i)}, "monitor", "desktop"});
	}
	QList<WindowIdentity> live;
	for (auto hwnd: discovery) {
		live.append({hwnd, reused && hwnd == 2 ? 11U : 10U, 100, "app", QString::number(hwnd)});
	}
	auto plan = planRestore(
	    saved, live, monitorPresent ? QSet<QString>{"monitor"} : QSet<QString>{},
	    {"desktop"}
	);
	QList<quintptr> order;
	for (const auto& match: plan.matched) order.append(live.at(match.current).hwnd);
	QCOMPARE(order, expected);
	QCOMPARE(plan.unmatched, unmatched);
	// A removed virtual desktop must fall back just like a removed monitor.
	QVERIFY(planRestore(saved, live, {"monitor"}, {}).matched.isEmpty());
}

void TestTilingLayout::snapshotHintsFailClosed() {
	using namespace qs::windows::tiling;
	QList<SavedWindow> saved {{{1, 10, 100, "app", "title"}, "monitor", "desktop"}};
	auto plan = [&](const QList<WindowIdentity>& live) {
		return planRestore(saved, live, {"monitor"}, {"desktop"});
	};
	QCOMPARE(plan({{2, 10, 100, "app", "title"}}).matched.size(), 1);
	QVERIFY(plan({{2, 10, 101, "app", "title"}}).matched.isEmpty()); // PID reuse.
	QVERIFY(plan({{1, 11, 100, "app", "title"}, {2, 10, 100, "app", "title"}}).matched.isEmpty());
	QVERIFY(plan({{2, 10, 100, "app", "title"}, {3, 10, 100, "app", "title"}}).matched.isEmpty());
	QVERIFY(plan({{1, 10, 0, "app", "title"}}).matched.isEmpty());
	saved.append(saved.first());
	QVERIFY(plan({{2, 10, 100, "app", "title"}}).matched.isEmpty());
}

void TestTilingLayout::snapshotRoundTrip() {
	using namespace qs::windows::tiling;
	QTemporaryDir directory;
	QVERIFY(directory.isValid());
	const auto path = directory.filePath("state/tiling-layout.json");
	LayoutSnapshot snapshot;
	snapshot.windows.append({
	    {0x123, 42, 0x123456789abcdef0ULL, persistenceHint("app"), persistenceHint("title")},
	    "monitor-hash", "desktop-guid", 1, true, false,
	});
	QVERIFY(writeSnapshot(path, snapshot));
	QCOMPARE(encodeSnapshot(readSnapshot(path)), encodeSnapshot(snapshot));
	QVERIFY(!QJsonDocument(encodeSnapshot(snapshot)).toJson().contains("\"title\":\"title\""));
	auto future = encodeSnapshot(snapshot);
	future.insert("version", 2);
	QVERIFY(decodeSnapshot(future).windows.isEmpty());
	snapshot.windows.clear();
	QVERIFY(writeSnapshot(path, snapshot));
	QVERIFY(readSnapshot(path).windows.isEmpty());
	QVERIFY(writeSnapshot({}, snapshot));
}

void TestTilingLayout::layoutStateRoundTrip_data() {
	QTest::addColumn<int>("kind");
	QTest::newRow("dwindle") << 0;
	QTest::newRow("master") << 1;
	QTest::newRow("scrolling") << 2;
}

void TestTilingLayout::layoutStateRoundTrip() {
	using namespace qs::windows::tiling;
	QFETCH(int, kind);
	auto layout = LayoutEngine::create(static_cast<Kind>(kind));
	Options options;
	layout->configure(options);
	layout->insert(A, 0, nullptr);
	layout->compute(AREA);
	layout->insert(B, A, nullptr, Edge::Bottom);
	layout->compute(AREA);
	layout->insert(C, A, nullptr, Edge::Left);
	layout->compute(AREA);
	layout->insert(D, B, nullptr);
	layout->compute(AREA);
	layout->swap(A, C);
	layout->splitRatio(B, 1.3, true);
	layout->resize(B, 35, 25);
	if (kind == 0) {
		layout->toggleSplit(B);
		layout->swapSplit(D);
	} else if (kind == 2) {
		auto& scroll = static_cast<ScrollingLayout&>(*layout);
		scroll.setMonitors(AREA, {});
		scroll.moveInto(B, Edge::Left);
		scroll.setColumnWidth(A, 0.7, false);
		scroll.activate(C);
		scroll.scrollBy(65);
	}
	layout->compute(AREA);
	// Serialize stable HWND tokens, then adopt different in-memory IDs.
	QHash<Id, Id> tokens {{A, 101}, {B, 102}, {C, 103}, {D, 104}};
	QHash<Id, Id> live {{101, 21}, {102, 22}, {103, 23}, {104, 24}};
	auto state = layout->saveState(tokens);
	auto restored = LayoutEngine::restoreState(static_cast<Kind>(kind), state, live);
	restored->configure(options);
	if (kind == 2) static_cast<ScrollingLayout&>(*restored).setMonitors(AREA, {});
	restored->compute(AREA);
	QList<Id> expectedOrder;
	for (auto id: layout->ids()) expectedOrder.append(id + 20);
	QCOMPARE(restored->ids(), expectedOrder);
	for (auto id: {A, B, C, D}) QCOMPARE(restored->box(id + 20), layout->box(id));
	QHash<Id, Id> again {{21, 101}, {22, 102}, {23, 103}, {24, 104}};
	QCOMPARE(restored->saveState(again), state);
}

void TestTilingLayout::staleLayoutLeavesCollapse_data() { layoutStateRoundTrip_data(); }

void TestTilingLayout::staleLayoutLeavesCollapse() {
	using namespace qs::windows::tiling;
	QFETCH(int, kind);
	auto layout = LayoutEngine::create(static_cast<Kind>(kind));
	layout->insert(A, 0, nullptr);
	layout->compute(AREA);
	layout->insert(B, A, nullptr);
	layout->compute(AREA);
	layout->insert(C, B, nullptr);
	layout->compute(AREA);
	auto state = layout->saveState({{A, 1}, {B, 2}, {C, 3}});
	auto restored = LayoutEngine::restoreState(static_cast<Kind>(kind), state, {{1, 21}, {3, 23}});
	restored->compute(AREA);
	QCOMPARE(restored->ids(), (QList<Id>{21, 23}));
	QVERIFY(!restored->box(21).isEmpty());
	QVERIFY(!restored->box(23).isEmpty());
	QVERIFY(LayoutEngine::restoreState(static_cast<Kind>(kind), state, {})->isEmpty());
}

void TestTilingLayout::dwindleDropSplitsTheChosenSide_data() {
	QTest::addColumn<QPoint>("cursor");
	QTest::addColumn<Edge>("side");
	QTest::addColumn<QRect>("inserted");
	QTest::newRow("left") << QPoint(-1190, 150) << Edge::Left << QRect(-1200, 0, 600, 300);
	QTest::newRow("right") << QPoint(-10, 150) << Edge::Right << QRect(-600, 0, 600, 300);
	QTest::newRow("top") << QPoint(-850, 15) << Edge::Top << QRect(-1200, 0, 1200, 150);
	QTest::newRow("bottom") << QPoint(-850, 285) << Edge::Bottom << QRect(-1200, 150, 1200, 150);
}

void TestTilingLayout::dwindleDropSplitsTheChosenSide() {
	QFETCH(QPoint, cursor);
	QFETCH(Edge, side);
	QFETCH(QRect, inserted);
	const auto area = QRect(-1200, 0, 1200, 300);
	QCOMPARE(qs::windows::tiling::dropSide(area, cursor, true), side);
	for (auto preserve: {false, true}) {
		DwindleLayout layout;
		Options options;
		options.preserveSplit = preserve;
		options.forceSplit = 1;
		layout.configure(options);
		layout.insert(A, 0, nullptr);
		layout.compute(area);
		layout.insert(B, A, nullptr, side);
		layout.compute(area);
		QCOMPARE(layout.box(B), inserted);
		QCOMPARE(layout.box(A).united(layout.box(B)), area);
		QVERIFY(!touches(layout.box(A), layout.box(B)));
		layout.compute(area);
		QCOMPARE(layout.box(B), inserted);
	}
}

void TestTilingLayout::smallDropBandsLeaveSwapReachable() {
	const std::optional<Edge> swap;
	for (const auto size: {QSize(19, 25), QSize(25, 19), QSize(11, 11)}) {
		const QRect box(QPoint(-41, -29), size);
		const auto bands = qs::windows::tiling::insertBands(box, 4);
		const auto centre = box.center();
		for (const auto edge: {Edge::Left, Edge::Right, Edge::Top, Edge::Bottom}) {
			auto point = centre;
			if (edge == Edge::Left) point.setX(box.left());
			if (edge == Edge::Right) point.setX(box.right());
			if (edge == Edge::Top) point.setY(box.top());
			if (edge == Edge::Bottom) point.setY(box.bottom());
			const auto split = qs::windows::tiling::insertSide(box, point, bands, 16, &swap);
			QVERIFY(split == edge);
			QVERIFY(!qs::windows::tiling::insertSide(box, centre, bands, 16, &split));
		}
	}

	for (const auto size: {QSize(1, 1), QSize(2, 2), QSize(1, 25), QSize(25, 1), QSize(2, 25), QSize(25, 2)}) {
		const QRect box(QPoint(-41, -29), size);
		const auto bands = qs::windows::tiling::insertBands(box, 4);
		const auto horizontal = size.width() >= 3;
		const auto vertical = size.height() >= 3;
		if (!horizontal) QCOMPARE(bands.across, 0);
		if (!vertical) QCOMPARE(bands.down, 0);

		for (auto x = box.left(); x <= box.right(); x++) {
			for (auto y = box.top(); y <= box.bottom(); y++) {
				const auto hit = qs::windows::tiling::insertSide(box, QPoint(x, y), bands, 16, &swap);
				if (!horizontal) QVERIFY(hit != Edge::Left && hit != Edge::Right);
				if (!vertical) QVERIFY(hit != Edge::Top && hit != Edge::Bottom);
				if (!horizontal && !vertical) QVERIFY(!hit);
			}
		}

		const auto centre = box.center();
		if (horizontal) {
			const auto left = qs::windows::tiling::insertSide(box, QPoint(box.left(), centre.y()), bands, 16, &swap);
			const auto right = qs::windows::tiling::insertSide(box, QPoint(box.right(), centre.y()), bands, 16, &swap);
			QVERIFY(left == Edge::Left);
			QVERIFY(right == Edge::Right);
		}
		if (vertical) {
			const auto top = qs::windows::tiling::insertSide(box, QPoint(centre.x(), box.top()), bands, 16, &swap);
			const auto bottom = qs::windows::tiling::insertSide(box, QPoint(centre.x(), box.bottom()), bands, 16, &swap);
			QVERIFY(top == Edge::Top);
			QVERIFY(bottom == Edge::Bottom);
		}
	}
}

void TestTilingLayout::proportionalDropBandsHaveNoPixelCap_data() {
	QTest::addColumn<QRect>("box");
	QTest::addColumn<qreal>("dpr");
	const QList<QSize> sizes {{1920, 1080}, {2560, 1440}, {3840, 2160}, {3440, 1440}};
	const QList<qreal> dprs {1.0, 1.25, 1.5, 2.0};
	for (qsizetype i = 0; i < sizes.size(); i++) {
		for (qsizetype scale = 0; scale < dprs.size(); scale++) {
			const auto size = sizes.at(i);
			const QPoint origin(-size.width() - 137 - int(i) * 31, -401 - int(i) * 47 - int(scale) * 13);
			const auto name = QByteArray::number(size.width()) + 'x' + QByteArray::number(size.height()) + '-'
			                + QByteArray::number(dprs.at(scale));
			QTest::newRow(name.constData()) << QRect(origin, size) << dprs.at(scale);
		}
	}
}

void TestTilingLayout::proportionalDropBandsHaveNoPixelCap() {
	QFETCH(QRect, box);
	QFETCH(qreal, dpr);
	const auto minimum = qMax(1, qRound(4 * dpr));
	const auto bands = qs::windows::tiling::insertBands(box, minimum);
	QCOMPARE(bands.across, box.width() / 4);
	QCOMPARE(bands.down, box.height() / 4);
	QVERIFY(bands.across > qRound(160 * dpr));

	const std::optional<Edge> swap;
	const auto hysteresis = qRound(8 * dpr);
	const auto depth = box.width() / 5;
	QVERIFY(depth < bands.across);
	QVERIFY(depth > qRound(160 * dpr));
	for (const auto edge: {Edge::Left, Edge::Right}) {
		auto cursor = QPoint(box.left() + depth, box.center().y());
		if (edge == Edge::Right) cursor.setX(box.right() - depth);
		const auto split = qs::windows::tiling::insertSide(box, cursor, bands, hysteresis, &swap);
		QVERIFY(split == edge);
	}
	QVERIFY(!qs::windows::tiling::insertSide(box, box.center(), bands, hysteresis, &swap));
}

void TestTilingLayout::masterDropSideOrdersAroundTarget() {
	for (const auto side: {Edge::Left, Edge::Right, Edge::Top, Edge::Bottom}) {
		MasterLayout layout;
		layout.insert(A, 0, nullptr);
		layout.insert(B, A, nullptr);
		layout.insert(C, B, nullptr);
		layout.insert(D, B, nullptr, side);
		const auto before = side == Edge::Left || side == Edge::Top;
		QCOMPARE(layout.ids(), before ? (QList<Id> {A, D, B, C}) : (QList<Id> {A, B, D, C}));
	}

	for (const auto side: {Edge::Left, Edge::Right, Edge::Top, Edge::Bottom}) {
		MasterLayout layout;
		layout.insert(A, 0, nullptr);
		layout.insert(B, A, nullptr);
		layout.insert(C, B, nullptr);
		layout.insert(D, A, nullptr, side);
		const auto before = side == Edge::Left || side == Edge::Top;
		QCOMPARE(layout.ids(), before ? (QList<Id> {D, A, B, C}) : (QList<Id> {A, D, B, C}));
	}
}

void TestTilingLayout::scrollingDropSideChoosesColumnOrStack() {
	for (const auto side: {Edge::Left, Edge::Right, Edge::Top, Edge::Bottom}) {
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B, C});
		layout.insert(D, B, nullptr, side);
		if (side == Edge::Left || side == Edge::Right) {
			QCOMPARE(layout.columnCount(), 4);
			QCOMPARE(layout.ids(), side == Edge::Left ? (QList<Id> {A, D, B, C}) : (QList<Id> {A, B, D, C}));
		} else {
			QCOMPARE(layout.columnCount(), 3);
			QCOMPARE(
			    layout.column(layout.columnOf(B)),
			    side == Edge::Top ? (QList<Id> {D, B}) : (QList<Id> {B, D})
			);
		}
	}
}

// Without smart_split the target's aspect picks the axis, as in Hyprland's
// dwindle; the cursor only picks the side, however near an edge it is.
void TestTilingLayout::dwindleDropFollowsTheTargetAspect_data() {
	QTest::addColumn<QRect>("target");
	QTest::addColumn<QPoint>("cursor");
	QTest::addColumn<Edge>("side");
	const auto landscape = QRect(-3717, 36, 3681, 2124);
	const auto portrait = QRect(0, 0, 960, 1080);
	QTest::newRow("landscape-title-bar-left") << landscape << QPoint(-3000, 60) << Edge::Left;
	QTest::newRow("landscape-title-bar-right") << landscape << QPoint(-400, 60) << Edge::Right;
	QTest::newRow("landscape-bottom-left") << landscape << QPoint(-3000, 2140) << Edge::Left;
	QTest::newRow("portrait-left-edge-top") << portrait << QPoint(5, 300) << Edge::Top;
	QTest::newRow("portrait-left-edge-bottom") << portrait << QPoint(5, 800) << Edge::Bottom;
	QTest::newRow("square-is-side-by-side") << QRect(0, 0, 800, 800) << QPoint(400, 10) << Edge::Right;
}

void TestTilingLayout::dwindleDropFollowsTheTargetAspect() {
	QFETCH(QRect, target);
	QFETCH(QPoint, cursor);
	QFETCH(Edge, side);
	QCOMPARE(qs::windows::tiling::dropSide(target, cursor, false), side);
}

void TestTilingLayout::dwindleDropCollapsesTheSource() {
	DwindleLayout layout;
	layout.insert(A, 0, nullptr);
	layout.compute(AREA);
	layout.insert(B, A, nullptr, Edge::Right);
	layout.insert(C, B, nullptr, Edge::Bottom);
	layout.compute(AREA);
	const auto target = layout.box(B);
	const auto side =
	    qs::windows::tiling::dropSide(target, QPoint(target.center().x(), target.top()), true);
	layout.remove(A);
	layout.insert(A, B, nullptr, side);
	layout.compute(AREA);
	QCOMPARE(layout.count(), 3);
	QCOMPARE(layout.box(A), QRect(0, 0, 1000, 200));
	QCOMPARE(layout.box(B), QRect(0, 200, 1000, 200));
	QCOMPARE(layout.box(C), QRect(0, 400, 1000, 400));
}

void TestTilingLayout::dwindleEmptyDestinationAcceptsDrop() {
	DwindleLayout source;
	source.insert(A, 0, nullptr);
	source.insert(B, A, nullptr);
	source.compute(AREA);
	source.remove(A);
	source.compute(AREA);
	QCOMPARE(source.box(B), AREA);
	DwindleLayout destination;
	destination.insert(A, 0, nullptr);
	const auto other = AREA.translated(-1000, 0);
	destination.compute(other);
	QCOMPARE(destination.box(A), other);
	QVERIFY(!source.contains(A));
	QVERIFY(!destination.contains(B));
}

void TestTilingLayout::newColumnsGoRightOfTheFocusedOne() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C});

	layout.activate(A);
	layout.insert(D, A, nullptr);
	QCOMPARE(layout.ids(), (QList<Id> {A, D, B, C}));
	QCOMPARE(layout.active(), A);
	QCOMPARE(layout.columnWidth(1), 0.5);

	layout.compute(AREA);
	QCOMPARE(layout.box(A), QRect(0, 0, 500, 800));
	QCOMPARE(layout.box(D), QRect(500, 0, 500, 800));
	QVERIFY(layout.isParked(B));
	QVERIFY(layout.isParked(C));
}

void TestTilingLayout::gapsKeepWindowSizesWhileScrolling() {
	ScrollingLayout layout;
	setup(layout);
	layout.setGaps(5, 10);
	fill(layout, {A, B, C});

	auto frame = [&](Id id) { return layout.box(id).adjusted(5, 5, -5, -5); };

	QCOMPARE(frame(A), QRect(10, 10, 485, 780));
	QCOMPARE(frame(B), QRect(505, 10, 485, 780));
	QCOMPARE(rightOf(frame(B)), 990);

	layout.activate(C);
	layout.compute(AREA);
	QCOMPARE(frame(B), QRect(10, 10, 485, 780));
	QCOMPARE(frame(C), QRect(505, 10, 485, 780));
	QCOMPARE(layout.box(C).size(), layout.visibleBox(A).size());

	auto full = Options();
	full.columnWidth = 1.0;
	layout.configure(full);
	layout.insert(D, C, nullptr);
	layout.activate(D);
	layout.compute(AREA);
	QCOMPARE(frame(D), QRect(10, 10, 980, 780));
}

void TestTilingLayout::parksColumnsOffTheScreen() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C, D});

	QVERIFY(!layout.isParked(A));
	QVERIFY(!layout.isParked(B));
	QVERIFY(layout.isParked(C));
	QVERIFY(layout.isParked(D));
	QCOMPARE(layout.box(C), QRect(1000 + ScrollingLayout::PARK_MARGIN, 0, 500, 800));
	QCOMPARE(layout.visibleBox(C), QRect(1000, 0, 500, 800));

	layout.activate(D);
	layout.compute(AREA);
	QVERIFY(layout.isParked(A));
	QVERIFY(layout.isParked(B));
	QCOMPARE(layout.box(A).left(), -ScrollingLayout::PARK_MARGIN - 500);
	QCOMPARE(layout.box(C), QRect(0, 0, 500, 800));
}

void TestTilingLayout::focusingScrollsTheLeastNeeded() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C, D});
	QCOMPARE(layout.view(), 0);

	layout.activate(B);
	QCOMPARE(layout.view(), 0);

	layout.activate(C);
	QCOMPARE(layout.view(), 500);

	layout.activate(D);
	QCOMPARE(layout.view(), 1000);

	layout.activate(A);
	QCOMPARE(layout.view(), 0);
}

void TestTilingLayout::centersWhenTheNeighbourDoesNotFit() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C});
	for (auto id: {A, B, C}) layout.setColumnWidth(id, 2.0 / 3.0, false);
	layout.compute(AREA);
	QCOMPARE(layout.view(), 0);

	layout.activate(B);
	layout.compute(AREA);
	QCOMPARE(layout.view(), 500);
	QCOMPARE(layout.box(B), QRect(167, 0, 666, 800));
	QCOMPARE(layout.box(A), QRect(-500, 0, 667, 800));
	QVERIFY(!layout.isParked(A));
	QVERIFY(!layout.isParked(C));

	layout.activate(C);
	layout.compute(AREA);
	QCOMPARE(layout.view(), 1000);
	QCOMPARE(layout.box(C), QRect(333, 0, 667, 800));
}

void TestTilingLayout::alwaysAndNeverCenter() {
	ScrollingLayout always;
	setup(always, {}, CenterMode::Always);
	fill(always, {A, B, C});
	QCOMPARE(always.view(), -250);
	always.activate(B);
	QCOMPARE(always.view(), 250);
	always.compute(AREA);
	QCOMPARE(always.box(B), QRect(250, 0, 500, 800));

	ScrollingLayout never;
	setup(never, {}, CenterMode::Never);
	fill(never, {A, B, C});
	for (auto id: {A, B, C}) never.setColumnWidth(id, 2.0 / 3.0, false);
	never.activate(B);
	QCOMPARE(never.view(), 333);
}

void TestTilingLayout::peeksOnlyWhereNoMonitorIsNext() {
	auto left = QRect(-1920, 0, 1920, 1080);
	auto right = QRect(1000, 0, 1920, 1080);

	for (const auto& [others, parkA, parkC]: {
	         std::tuple {QList<QRect> {}, false, false},
	         std::tuple {QList<QRect> {left}, true, false},
	         std::tuple {QList<QRect> {right}, false, true},
	         std::tuple {QList<QRect> {left, right}, true, true},
	     })
	{
		ScrollingLayout layout;
		setup(layout, others);
		fill(layout, {A, B, C});
		for (auto id: {A, B, C}) layout.setColumnWidth(id, 2.0 / 3.0, false);
		layout.activate(B);
		layout.compute(AREA);

		QCOMPARE(layout.isParked(A), parkA);
		QCOMPARE(layout.isParked(C), parkC);
		QVERIFY(!layout.isParked(B));
		QCOMPARE(layout.box(B), QRect(167, 0, 666, 800));

		for (auto id: {A, C}) {
			for (const auto& other: others) QVERIFY(!touches(layout.box(id), other));
		}
	}
}

void TestTilingLayout::parkedWindowsStayOffEveryMonitor() {
	auto layouts = QList<QList<QRect>> {
	    {},
	    {QRect(-1920, 0, 1920, 1080)},
	    {QRect(1000, -200, 2560, 1440)},
	    {QRect(0, 800, 1000, 800)},
	    {QRect(0, -1080, 1920, 1080), QRect(1000, 0, 800, 600), QRect(-800, 300, 800, 600)},
	};

	for (const auto& others: layouts) {
		ScrollingLayout layout;
		setup(layout, others);
		fill(layout, {A, B, C, D});
		layout.activate(C);
		layout.compute(AREA);

		auto monitors = others;
		monitors.append(AREA);

		for (auto id: layout.ids()) {
			if (!layout.isParked(id)) continue;
			for (const auto& monitor: monitors) QVERIFY(!touches(layout.box(id), monitor));
			QCOMPARE(layout.box(id).size(), layout.visibleBox(id).size());
		}
	}
}

void TestTilingLayout::parkingKeepsTheOwnMonitorNearest() {
	ScrollingLayout layout;
	setup(layout, {QRect(-1920, 0, 1920, 1080)});
	fill(layout, {A, B, C});
	layout.activate(C);
	layout.compute(AREA);

	QVERIFY(layout.isParked(A));
	auto parked = layout.box(A);
	QVERIFY(bottomOf(parked) <= -ScrollingLayout::PARK_MARGIN);
	QCOMPARE(parked.size(), QSize(500, 800));

	ScrollingLayout single;
	setup(single);
	fill(single, {A, B, C});
	single.activate(C);
	single.compute(AREA);
	QCOMPARE(single.box(A), QRect(-ScrollingLayout::PARK_MARGIN - 500, 0, 500, 800));
}

void TestTilingLayout::removingAColumnClosesTheGap() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C});

	layout.remove(B);
	layout.compute(AREA);
	QCOMPARE(layout.ids(), (QList<Id> {A, C}));
	QCOMPARE(layout.box(C), QRect(500, 0, 500, 800));
	QVERIFY(!layout.isParked(C));
	QCOMPARE(layout.active(), A);

	layout.remove(A);
	layout.compute(AREA);
	QCOMPARE(layout.active(), C);
	QCOMPARE(layout.box(C), QRect(0, 0, 500, 800));
}

void TestTilingLayout::removingAColumnLeftOfTheViewKeepsTheView() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C, D});
	layout.activate(D);
	layout.compute(AREA);
	QCOMPARE(layout.box(C), QRect(0, 0, 500, 800));

	layout.remove(A);
	layout.compute(AREA);
	QCOMPARE(layout.box(C), QRect(0, 0, 500, 800));
	QCOMPARE(layout.box(D), QRect(500, 0, 500, 800));

	layout.remove(D);
	layout.compute(AREA);
	QCOMPARE(layout.active(), C);
	QCOMPARE(layout.box(B), QRect(0, 0, 500, 800));
	QCOMPARE(layout.box(C), QRect(500, 0, 500, 800));
}

void TestTilingLayout::closingANewWindowReturnsToItsOpener() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C});

	layout.insert(D, A, nullptr);
	layout.activate(D);
	layout.remove(D);
	QCOMPARE(layout.active(), A);

	layout.insert(D, A, nullptr);
	layout.activate(D);
	layout.activate(B);
	layout.activate(D);
	layout.remove(D);
	QCOMPARE(layout.active(), B);
}

void TestTilingLayout::movingAWindowSwapsOrExpels() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C});

	QVERIFY(layout.moveWindow(A, Edge::Right));
	QCOMPARE(layout.ids(), (QList<Id> {B, A, C}));
	QVERIFY(layout.moveWindow(A, Edge::Right));
	QCOMPARE(layout.ids(), (QList<Id> {B, C, A}));
	QVERIFY(!layout.moveWindow(A, Edge::Right));

	QVERIFY(layout.moveInto(A, Edge::Left));
	QCOMPARE(layout.column(1), (QList<Id> {C, A}));
	QVERIFY(layout.moveWindow(A, Edge::Top));
	QCOMPARE(layout.column(1), (QList<Id> {A, C}));
	QVERIFY(!layout.moveWindow(A, Edge::Top));

	QVERIFY(layout.moveWindow(A, Edge::Left));
	QCOMPARE(layout.columnCount(), 3);
	QCOMPARE(layout.column(1), (QList<Id> {A}));
	QCOMPARE(layout.column(2), (QList<Id> {C}));
}

void TestTilingLayout::movingIntoAColumnStacks() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C});
	layout.activate(B);

	QVERIFY(layout.moveInto(B, Edge::Left));
	QCOMPARE(layout.columnCount(), 2);
	QCOMPARE(layout.column(0), (QList<Id> {A, B}));
	QCOMPARE(layout.active(), B);

	layout.compute(AREA);
	QCOMPARE(layout.box(A), QRect(0, 0, 500, 400));
	QCOMPARE(layout.box(B), QRect(0, 400, 500, 400));

	QVERIFY(layout.moveInto(B, Edge::Right));
	QCOMPARE(layout.column(0), (QList<Id> {A}));
	QCOMPARE(layout.column(1), (QList<Id> {C, B}));

	QVERIFY(layout.moveInto(B, Edge::Right));
	QCOMPARE(layout.columnCount(), 3);
	QCOMPARE(layout.column(2), (QList<Id> {B}));
}

void TestTilingLayout::promoteAndSwapColumns() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C});

	QVERIFY(!layout.promote(B));
	layout.moveInto(B, Edge::Left);
	QVERIFY(layout.promote(B));
	QCOMPARE(layout.ids(), (QList<Id> {A, B, C}));
	QCOMPARE(layout.columnCount(), 3);

	QVERIFY(layout.swapColumn(A, Edge::Left));
	QCOMPARE(layout.ids(), (QList<Id> {B, C, A}));
	QVERIFY(layout.swapColumn(A, Edge::Right));
	QCOMPARE(layout.ids(), (QList<Id> {A, B, C}));
	QVERIFY(layout.swapColumn(A, Edge::Right));
	QCOMPARE(layout.ids(), (QList<Id> {B, A, C}));
}

void TestTilingLayout::widthPresetsCycle() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A});

	layout.cycleWidth(A, 1);
	QCOMPARE(layout.columnWidth(0), 2.0 / 3.0);
	layout.cycleWidth(A, 1);
	QCOMPARE(layout.columnWidth(0), 1.0);
	layout.cycleWidth(A, 1);
	QCOMPARE(layout.columnWidth(0), 1.0 / 3.0);
	layout.cycleWidth(A, -1);
	QCOMPARE(layout.columnWidth(0), 1.0);
	layout.cycleWidth(A, -1);
	QCOMPARE(layout.columnWidth(0), 2.0 / 3.0);

	layout.setColumnWidth(A, 0.6, false);
	layout.cycleWidth(A, 1);
	QCOMPARE(layout.columnWidth(0), 2.0 / 3.0);

	layout.setColumnWidth(A, -0.1, true);
	QVERIFY(qAbs(layout.columnWidth(0) - (2.0 / 3.0 - 0.1)) < 1e-9);
	layout.setColumnWidth(A, 5.0, false);
	QCOMPARE(layout.columnWidth(0), ScrollingLayout::MAX_WIDTH);
	layout.setColumnWidth(A, 0.0, false);
	QCOMPARE(layout.columnWidth(0), ScrollingLayout::MIN_WIDTH);
}

void TestTilingLayout::fullWidthToggles() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B});
	layout.activate(B);

	QVERIFY(layout.toggleFullWidth(B));
	layout.compute(AREA);
	QCOMPARE(layout.columnWidth(1), 1.0);
	QCOMPARE(layout.box(B), QRect(0, 0, 1000, 800));
	QVERIFY(layout.isParked(A));

	QVERIFY(layout.toggleFullWidth(B));
	layout.compute(AREA);
	QCOMPARE(layout.columnWidth(1), 0.5);
	QVERIFY(!layout.isParked(B));

	layout.setColumnWidth(B, 1.0, false);
	layout.toggleFullWidth(B);
	QCOMPARE(layout.columnWidth(1), 0.5);
}

void TestTilingLayout::fitModes() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C, D});
	for (auto id: {A, B, C, D}) layout.setColumnWidth(id, 0.4, false);
	layout.compute(AREA);
	QVERIFY(!layout.isParked(C));
	QVERIFY(layout.isParked(D));

	QVERIFY(layout.fit(A, FitMode::Visible));
	layout.compute(AREA);
	for (auto c = 0; c < 3; c++) QCOMPARE(layout.columnWidth(c), 1.0 / 3.0);
	QCOMPARE(layout.box(A).left(), 0);
	QCOMPARE(rightOf(layout.box(C)), 1000);
	QVERIFY(!layout.isParked(C));

	QVERIFY(layout.fit(A, FitMode::All));
	layout.compute(AREA);
	for (auto c = 0; c < 4; c++) QCOMPARE(layout.columnWidth(c), 0.25);
	QCOMPARE(rightOf(layout.box(D)), 1000);

	layout.activate(C);
	QVERIFY(layout.fit(C, FitMode::ToEnd));
	layout.compute(AREA);
	QCOMPARE(layout.columnWidth(2), 0.5);
	QCOMPARE(layout.box(C).left(), 0);
	QCOMPARE(rightOf(layout.box(D)), 1000);

	QVERIFY(layout.fit(C, FitMode::ToBeginning));
	layout.compute(AREA);
	QCOMPARE(layout.columnWidth(0), 1.0 / 3.0);
	QCOMPARE(rightOf(layout.box(C)), 1000);

	QVERIFY(layout.fit(C, FitMode::Active));
	layout.compute(AREA);
	QCOMPARE(layout.box(C), QRect(0, 0, 1000, 800));
}

void TestTilingLayout::scrollingByColumnsAndPixels() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C, D});

	QVERIFY(layout.scrollColumns(1));
	QCOMPARE(layout.active(), B);
	QCOMPARE(layout.view(), 0);
	QVERIFY(layout.scrollColumns(2));
	QCOMPARE(layout.active(), D);
	QCOMPARE(layout.view(), 1000);
	QVERIFY(!layout.scrollColumns(1));

	layout.activate(A);
	QCOMPARE(layout.view(), 0);
	QVERIFY(layout.scrollBy(600));
	QCOMPARE(layout.view(), 600);
	QCOMPARE(layout.active(), C);

	QVERIFY(layout.scrollBy(-50));
	QCOMPARE(layout.view(), 550);
	QCOMPARE(layout.active(), C);

	ScrollingLayout wide;
	setup(wide);
	fill(wide, {A, B});
	wide.setColumnWidth(A, 1.0, false);
	wide.setColumnWidth(B, 1.0, false);
	wide.compute(AREA);
	QVERIFY(wide.scrollBy(300));
	wide.compute(AREA);
	QCOMPARE(wide.active(), A);
	QCOMPARE(wide.view(), 300);
	QVERIFY(!wide.isParked(A));
	QVERIFY(!wide.isParked(B));
	QCOMPARE(wide.box(A), QRect(-300, 0, 1000, 800));
	QCOMPARE(wide.box(B), QRect(700, 0, 1000, 800));

	QVERIFY(wide.scrollBy(300));
	wide.compute(AREA);
	QCOMPARE(wide.active(), B);
	QCOMPARE(wide.view(), 600);
	QCOMPARE(wide.box(A), QRect(-600, 0, 1000, 800));
	QCOMPARE(wide.box(B), QRect(400, 0, 1000, 800));

	QVERIFY(wide.scrollBy(400));
	wide.compute(AREA);
	QCOMPARE(wide.active(), B);
	QCOMPARE(wide.view(), 1000);
	QVERIFY(wide.isParked(A));
	QCOMPARE(wide.box(B), QRect(0, 0, 1000, 800));

	QVERIFY(wide.scrollBy(-300));
	wide.compute(AREA);
	QCOMPARE(wide.active(), B);
	QCOMPARE(wide.view(), 700);
	QVERIFY(wide.scrollBy(-300));
	wide.compute(AREA);
	QCOMPARE(wide.active(), A);
	QCOMPARE(wide.view(), 400);
	QVERIFY(wide.scrollBy(-400));
	wide.compute(AREA);
	QCOMPARE(wide.active(), A);
	QCOMPARE(wide.view(), 0);
	QVERIFY(wide.isParked(B));
	QCOMPARE(wide.box(A), QRect(0, 0, 1000, 800));
}

void TestTilingLayout::resizingAndEdges() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C});
	layout.activate(B);

	QVERIFY(layout.resize(A, 100, 0));
	QCOMPARE(layout.columnWidth(0), 0.6);

	layout.setColumnWidth(A, 0.5, false);
	layout.activate(C);
	layout.compute(AREA);
	QCOMPARE(layout.box(C), QRect(500, 0, 500, 800));

	QVERIFY(layout.hasEdge(C, Edge::Left));
	QVERIFY(!layout.hasEdge(C, Edge::Top));
	QVERIFY(layout.moveEdge(C, Edge::Left, 400));
	layout.compute(AREA);
	QCOMPARE(layout.box(C), QRect(400, 0, 600, 800));

	QVERIFY(layout.moveEdge(C, Edge::Right, 900));
	layout.compute(AREA);
	QCOMPARE(layout.box(C), QRect(400, 0, 500, 800));

	layout.moveInto(C, Edge::Left);
	layout.compute(AREA);
	QVERIFY(layout.hasEdge(C, Edge::Top));
	QVERIFY(!layout.hasEdge(C, Edge::Bottom));
	QVERIFY(layout.moveEdge(B, Edge::Bottom, 300));
	layout.compute(AREA);
	QCOMPARE(layout.box(B).height(), 300);
	QCOMPARE(layout.box(C).height(), 500);

	QVERIFY(layout.resize(C, 0, 100));
	layout.compute(AREA);
	QCOMPARE(layout.box(C).height(), 600);
	QCOMPARE(layout.box(B).height(), 200);
}

void TestTilingLayout::hiddenWindowsTakeNoSpace() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C});

	layout.setHidden(B, true);
	layout.compute(AREA);
	QCOMPARE(layout.box(B), QRect());
	QCOMPARE(layout.box(C), QRect(500, 0, 500, 800));
	QCOMPARE(layout.neighbor(A, Edge::Right, false), C);

	layout.setHidden(B, false);
	layout.compute(AREA);
	QCOMPARE(layout.box(B), QRect(500, 0, 500, 800));
	QVERIFY(layout.isParked(C));
}

void TestTilingLayout::removingAHiddenWindowKeepsTheView() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C, D});
	layout.activate(C);
	layout.compute(AREA);
	QCOMPARE(layout.box(C), QRect(500, 0, 500, 800));

	layout.setHidden(B, true);
	layout.compute(AREA);
	QCOMPARE(layout.box(A), QRect(0, 0, 500, 800));
	QCOMPARE(layout.box(C), QRect(500, 0, 500, 800));

	layout.remove(B);
	layout.compute(AREA);
	QCOMPARE(layout.box(A), QRect(0, 0, 500, 800));
	QCOMPARE(layout.box(C), QRect(500, 0, 500, 800));
	QVERIFY(layout.isParked(D));
}

void TestTilingLayout::neighboursWrapOnRequest() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C});

	QCOMPARE(layout.neighbor(A, Edge::Left, false), Id(0));
	QCOMPARE(layout.neighbor(A, Edge::Left, true), C);
	QCOMPARE(layout.neighbor(C, Edge::Right, true), A);
	QCOMPARE(layout.neighbor(A, Edge::Top, true), Id(0));

	layout.moveInto(B, Edge::Left);
	layout.activate(A);
	QCOMPARE(layout.neighbor(A, Edge::Bottom, false), B);
	QCOMPARE(layout.neighbor(B, Edge::Bottom, true), A);

	layout.activate(B);
	QCOMPARE(layout.neighbor(C, Edge::Left, false), B);
}

void TestTilingLayout::swapKeepsTheView() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C});
	layout.activate(B);
	layout.compute(AREA);

	layout.swap(B, A);
	layout.compute(AREA);
	QCOMPARE(layout.ids(), (QList<Id> {B, A, C}));
	QCOMPARE(layout.box(B), QRect(0, 0, 500, 800));
	QCOMPARE(layout.box(A), QRect(500, 0, 500, 800));
	QCOMPARE(layout.active(), B);

	QVERIFY(layout.replace(B, D));
	QCOMPARE(layout.active(), D);
	QCOMPARE(layout.ids(), (QList<Id> {D, A, C}));
}

void TestTilingLayout::adoptedWindowsHaveNeighbours() {
	ScrollingLayout layout;
	setup(layout, {QRect(1000, 0, 1000, 800)});

	layout.insert(A, 0, nullptr);
	layout.insert(B, 0, nullptr);
	layout.insert(C, 0, nullptr);
	layout.activate(C);
	layout.insert(D, 0, nullptr);
	layout.compute(AREA);

	QCOMPARE(layout.ids(), (QList<Id> {A, C, D, B}));
	QCOMPARE(layout.active(), C);
	QCOMPARE(layout.box(A), QRect(0, 0, 500, 800));
	QCOMPARE(layout.box(C), QRect(500, 0, 500, 800));

	QCOMPARE(layout.neighbor(C, Edge::Left, false), A);
	QCOMPARE(layout.neighbor(C, Edge::Right, false), D);
	QCOMPARE(layout.neighbor(A, Edge::Right, false), C);
	QCOMPARE(layout.neighbor(B, Edge::Left, false), D);
	QCOMPARE(layout.neighbor(A, Edge::Left, false), Id(0));

	QVERIFY(layout.activate(A));
	layout.compute(AREA);
	QCOMPARE(layout.view(), 0);
	QVERIFY(layout.activate(D));
	layout.compute(AREA);
	QCOMPARE(layout.box(D), QRect(500, 0, 500, 800));
	QVERIFY(layout.isParked(A));
}

void TestTilingLayout::widerThanScreenBidirectionalReveal() {
	constexpr Id E = 5;
	constexpr Id F = 6;
	const QList<Id> order {A, B, C, D, E, F};
	const QList<double> widths {0.5, 0.7, 0.4, 0.8, 0.6, 0.5};

	for (auto mode: {CenterMode::Overflow, CenterMode::Never, CenterMode::Always}) {
		ScrollingLayout layout;
		setup(layout, {}, mode);
		fill(layout, order);
		for (qsizetype i = 0; i < order.size(); ++i) {
			layout.setColumnWidth(order[i], widths[i], false);
		}
		layout.activate(A);
		layout.compute(AREA);

		auto verifyActiveVisible = [&](Id id) {
			QCOMPARE(layout.active(), id);
			QVERIFY(!layout.isParked(id));
			const auto box = layout.box(id);
			QVERIFY(box.left() >= AREA.left());
			QVERIFY(rightOf(box) <= rightOf(AREA));
			QCOMPARE(box.height(), AREA.height());
			if (mode == CenterMode::Always) {
				const auto expectedLeft = (AREA.width() - box.width()) / 2;
				QVERIFY(qAbs(box.left() - expectedLeft) <= 1);
			}
			// Non-parked visible boxes must never overlap each other.
			QList<QRect> visibleRects;
			for (auto other: order) {
				if (!layout.isParked(other)) visibleRects.append(layout.box(other));
			}
			for (qsizetype i = 0; i < visibleRects.size(); ++i) {
				for (qsizetype j = i + 1; j < visibleRects.size(); ++j) {
					QVERIFY(!touches(visibleRects[i], visibleRects[j]));
				}
			}
		};

		verifyActiveVisible(A);
		// Walk forward through the entire strip with scrollColumns.
		for (qsizetype i = 1; i < order.size(); ++i) {
			QVERIFY(layout.scrollColumns(1));
			layout.compute(AREA);
			verifyActiveVisible(order[i]);
		}
		QVERIFY(!layout.scrollColumns(1));

		// Walk backward through the entire strip with scrollColumns.
		for (qsizetype i = order.size() - 2; i >= 0; --i) {
			QVERIFY(layout.scrollColumns(-1));
			layout.compute(AREA);
			verifyActiveVisible(order[i]);
		}
		QVERIFY(!layout.scrollColumns(-1));

		// Non-adjacent jumps across the strip in both directions.
		for (auto target: {E, B, F, A, D, C}) {
			QVERIFY(layout.activate(target));
			layout.compute(AREA);
			verifyActiveVisible(target);
		}
	}

	// Overflow mode must center symmetrically on overflowing neighbors (0.7 + 0.4 = 1.1 > 1.0)
	// and avoid re-centering when consecutive columns fit (0.4 + 0.5 = 0.9 <= 1.0).
	ScrollingLayout overflow;
	setup(overflow, {}, CenterMode::Overflow);
	fill(overflow, {A, B, C, D});
	overflow.setColumnWidth(A, 0.7, false);
	overflow.setColumnWidth(B, 0.4, false);
	overflow.setColumnWidth(C, 0.5, false);
	overflow.setColumnWidth(D, 0.7, false);
	overflow.activate(A);
	overflow.compute(AREA);
	QCOMPARE(overflow.view(), 0);

	// A (700) + B (400) > 1000 => B centers at [300, 700] => view = 400.
	overflow.activate(B);
	overflow.compute(AREA);
	QCOMPARE(overflow.view(), 400);
	QCOMPARE(overflow.box(B), QRect(300, 0, 400, 800));

	// B (400) + C (500) = 900 <= 1000 => C fits at right edge [500, 1000] without centering => view = 600.
	overflow.activate(C);
	overflow.compute(AREA);
	QCOMPARE(overflow.view(), 600);
	QCOMPARE(overflow.box(B), QRect(100, 0, 400, 800));
	QCOMPARE(overflow.box(C), QRect(500, 0, 500, 800));

	// Returning to B while B is already fully visible must not scroll at all.
	overflow.activate(B);
	overflow.compute(AREA);
	QCOMPARE(overflow.view(), 600);

	// Moving back to A (0.7 + 0.4 > 1.0) clamps to left edge 0.
	overflow.activate(A);
	overflow.compute(AREA);
	QCOMPARE(overflow.view(), 0);
}

void TestTilingLayout::stackedColumnNavigationReorderAndExtremeWeights() {
	constexpr Id E = 5;
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C});
	layout.insert(D, A, nullptr, Edge::Bottom);
	layout.insert(E, B, nullptr, Edge::Bottom);
	layout.activate(A);
	layout.compute(AREA);

	const auto viewBefore = layout.view();
	QCOMPARE(layout.neighbor(A, Edge::Bottom, false), D);
	QCOMPARE(layout.neighbor(D, Edge::Bottom, false), Id(0));
	QCOMPARE(layout.neighbor(D, Edge::Bottom, true), A);
	QCOMPARE(layout.neighbor(A, Edge::Top, true), D);

	// Switching focus within a stacked column must not move the viewport horizontally.
	QVERIFY(layout.activate(D));
	layout.compute(AREA);
	QCOMPARE(layout.view(), viewBefore);
	QCOMPARE(layout.box(A), QRect(0, 0, 500, 400));
	QCOMPARE(layout.box(D), QRect(0, 400, 500, 400));

	// Focus right into col 1 lands on col 1's remembered focused window (B), then down to E.
	QCOMPARE(layout.neighbor(D, Edge::Right, false), B);
	QVERIFY(layout.activate(E));
	QCOMPARE(layout.neighbor(D, Edge::Right, false), E);

	// Swapping active window D (col 0) with non-focused window B (col 1) must update col 1's focused
	// row to D so navigating away and back returns to D rather than stale E.
	QVERIFY(layout.activate(D));
	layout.swap(D, B);
	QCOMPARE(layout.active(), D);
	QCOMPARE(layout.column(0), (QList<Id> {A, B}));
	QCOMPARE(layout.column(1), (QList<Id> {D, E}));
	QCOMPARE(layout.neighbor(B, Edge::Right, false), D);

	// Vertical reorder preserves stack height coverage without gaps or overlaps.
	QVERIFY(layout.moveWindow(D, Edge::Bottom));
	QCOMPARE(layout.column(1), (QList<Id> {E, D}));
	layout.compute(AREA);
	QVERIFY(!touches(layout.box(E), layout.box(D)));
	QCOMPARE(layout.box(E).height() + layout.box(D).height(), AREA.height());

	// Extreme height weights on a tiny viewport must still yield strictly positive, non-overlapping boxes.
	ScrollingLayout tight;
	setup(tight);
	tight.insert(A, 0, nullptr);
	tight.insert(B, A, nullptr, Edge::Bottom);
	tight.insert(C, B, nullptr, Edge::Bottom);
	tight.compute(QRect(0, 0, 400, 100));
	// Push A tiny and C tiny via repeated edge moves, then shrink viewport to 10px tall.
	QVERIFY(tight.moveEdge(A, Edge::Bottom, 1));
	tight.compute(QRect(0, 0, 400, 100));
	QVERIFY(tight.moveEdge(C, Edge::Top, 99));
	tight.compute(QRect(0, 0, 400, 10));
	const auto aBox = tight.box(A);
	const auto bBox = tight.box(B);
	const auto cBox = tight.box(C);
	QVERIFY(aBox.height() >= 1);
	QVERIFY(bBox.height() >= 1);
	QVERIFY(cBox.height() >= 1);
	QVERIFY(!touches(aBox, bBox));
	QVERIFY(!touches(bBox, cBox));
	QVERIFY(!touches(aBox, cBox));
	QCOMPARE(aBox.top(), 0);
	QCOMPARE(bottomOf(cBox), 10);
}

void TestTilingLayout::scrollByClampsAtStripBounds() {
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C, D});
	QCOMPARE(layout.view(), 0);

	// Scrolling left at the start must not enter negative empty space.
	layout.scrollBy(-100);
	layout.compute(AREA);
	QCOMPARE(layout.view(), 0);
	QCOMPARE(layout.box(A), QRect(0, 0, 500, 800));
	QCOMPARE(layout.box(B), QRect(500, 0, 500, 800));

	// Large scroll right must clamp to the strip end instead of snapping back to column 0.
	layout.scrollBy(5000);
	layout.compute(AREA);
	QCOMPARE(layout.view(), 1000);
	QCOMPARE(layout.box(C), QRect(0, 0, 500, 800));
	QCOMPARE(layout.box(D), QRect(500, 0, 500, 800));

	// Scrolling further right past the strip end must not create dead space on the right.
	layout.activate(D);
	layout.scrollBy(300);
	layout.compute(AREA);
	QCOMPARE(layout.view(), 1000);
	QCOMPARE(layout.box(C), QRect(0, 0, 500, 800));
	QCOMPARE(layout.box(D), QRect(500, 0, 500, 800));

	// CenterMode::Always bounds scrollBy between first and last column centers.
	ScrollingLayout always;
	setup(always, {}, CenterMode::Always);
	fill(always, {A, B, C});
	always.scrollBy(-5000);
	QCOMPARE(always.view(), -250);
	QCOMPARE(always.active(), A);
	always.scrollBy(5000);
	QCOMPARE(always.view(), 750);
	QCOMPARE(always.active(), C);

	// Hidden-only strip returns false from scrollBy without corrupting offset.
	ScrollingLayout hidden;
	setup(hidden);
	fill(hidden, {A});
	hidden.setHidden(A, true);
	QVERIFY(!hidden.scrollBy(100));
}

void TestTilingLayout::shrinkingAndMergingCloseRightDeadSpace() {
	// toggleFullWidth on/off on the rightmost column must restore the view with no dead space.
	{
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B});
		layout.activate(B);
		QVERIFY(layout.toggleFullWidth(B));
		layout.compute(AREA);
		QCOMPARE(layout.box(B), QRect(0, 0, 1000, 800));
		QVERIFY(layout.isParked(A));

		QVERIFY(layout.toggleFullWidth(B));
		layout.compute(AREA);
		QCOMPARE(layout.view(), 0);
		QVERIFY(!layout.isParked(A));
		QCOMPARE(layout.box(A), QRect(0, 0, 500, 800));
		QCOMPARE(layout.box(B), QRect(500, 0, 500, 800));
	}

	// cycleWidth from 1.0 -> 1/3 on the rightmost column must pull neighbors back in.
	{
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B, C});
		layout.activate(C);
		layout.setColumnWidth(C, 1.0, false);
		layout.compute(AREA);
		QCOMPARE(layout.view(), 1000);

		layout.cycleWidth(C, 1);
		layout.compute(AREA);
		QCOMPARE(layout.view(), 333);
		QCOMPARE(rightOf(layout.box(C)), 1000);
		QVERIFY(!layout.isParked(B));
	}

	// setAllWidths shrinking all columns to fit on screen must clamp view to 0 and unpark all.
	{
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B, C, D});
		layout.activate(D);
		layout.compute(AREA);
		QCOMPARE(layout.view(), 1000);

		QVERIFY(layout.setAllWidths(0.25));
		layout.compute(AREA);
		QCOMPARE(layout.view(), 0);
		for (auto id: {A, B, C, D}) QVERIFY(!layout.isParked(id));
		QCOMPARE(layout.box(A), QRect(0, 0, 250, 800));
		QCOMPARE(layout.box(D), QRect(750, 0, 250, 800));
	}

	// moveInto merging the rightmost column left must clamp view and unpark A.
	{
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B, C});
		layout.activate(C);
		layout.compute(AREA);
		QCOMPARE(layout.view(), 500);
		QVERIFY(layout.isParked(A));

		QVERIFY(layout.moveInto(C, Edge::Left));
		layout.compute(AREA);
		QCOMPARE(layout.view(), 0);
		QVERIFY(!layout.isParked(A));
		QCOMPARE(layout.box(A), QRect(0, 0, 500, 800));
		QCOMPARE(layout.box(B), QRect(500, 0, 500, 400));
		QCOMPARE(layout.box(C), QRect(500, 400, 500, 400));
	}

	// Resizing a parked column left of the view must not jump on-screen columns.
	{
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B, C, D});
		layout.activate(D);
		layout.compute(AREA);
		QCOMPARE(layout.box(C), QRect(0, 0, 500, 800));
		QCOMPARE(layout.box(D), QRect(500, 0, 500, 800));

		QVERIFY(layout.setColumnWidth(A, 0.8, false));
		layout.compute(AREA);
		QCOMPARE(layout.box(C), QRect(0, 0, 500, 800));
		QCOMPARE(layout.box(D), QRect(500, 0, 500, 800));
	}

	// Dragging a left edge rightward past view=0 must not create a negative-view void on the left.
	{
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B});
		QVERIFY(layout.moveEdge(A, Edge::Left, 200));
		layout.compute(AREA);
		QCOMPARE(layout.view(), 0);
		QCOMPARE(layout.box(A), QRect(0, 0, 300, 800));
		QCOMPARE(layout.box(B), QRect(300, 0, 500, 800));
	}
}

void TestTilingLayout::viewportAndGapChangesScaleAndKeepAlwaysCentered() {
	// Widening, narrowing, and restoring the viewport must scale view cleanly without right dead space.
	{
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B, C});
		layout.activate(C);
		layout.compute(AREA);
		QCOMPARE(layout.box(B), QRect(0, 0, 500, 800));
		QCOMPARE(layout.box(C), QRect(500, 0, 500, 800));

		const QRect wide(0, 0, 1600, 800);
		layout.setMonitors(wide, {});
		layout.compute(wide);
		QCOMPARE(layout.view(), 800);
		QCOMPARE(layout.box(B), QRect(0, 0, 800, 800));
		QCOMPARE(layout.box(C), QRect(800, 0, 800, 800));

		const QRect narrow(0, 0, 600, 800);
		layout.setMonitors(narrow, {});
		layout.compute(narrow);
		QCOMPARE(layout.view(), 300);
		QCOMPARE(layout.box(B), QRect(0, 0, 300, 800));
		QCOMPARE(layout.box(C), QRect(300, 0, 300, 800));

		layout.setMonitors(AREA, {});
		layout.compute(AREA);
		QCOMPARE(layout.view(), 500);
		QCOMPARE(layout.box(B), QRect(0, 0, 500, 800));
		QCOMPARE(layout.box(C), QRect(500, 0, 500, 800));
	}

	// Inserting the first window in CenterMode::Always BEFORE compute(area) must still center it.
	{
		ScrollingLayout always;
		Options opts;
		opts.centerMode = CenterMode::Always;
		always.configure(opts);
		always.insert(A, 0, nullptr);
		always.compute(AREA);
		QCOMPARE(always.view(), -250);
		QCOMPARE(always.box(A), QRect(250, 0, 500, 800));
	}

	// Toggling centerMode via configure() (as layoutmsg togglefit does) must immediately update view.
	{
		ScrollingLayout layout;
		setup(layout, {}, CenterMode::Overflow);
		fill(layout, {A, B, C});
		QCOMPARE(layout.box(A), QRect(0, 0, 500, 800));

		Options alwaysOpts;
		alwaysOpts.centerMode = CenterMode::Always;
		layout.configure(alwaysOpts);
		layout.compute(AREA);
		QCOMPARE(layout.view(), -250);
		QCOMPARE(layout.box(A), QRect(250, 0, 500, 800));

		// Viewport resize, width change, and column swap in Always mode must keep active centered.
		const QRect wide(0, 0, 2000, 800);
		layout.setMonitors(wide, {});
		layout.compute(wide);
		QCOMPARE(layout.box(A), QRect(500, 0, 1000, 800));

		layout.setMonitors(AREA, {});
		layout.compute(AREA);
		QCOMPARE(layout.box(A), QRect(250, 0, 500, 800));

		QVERIFY(layout.setColumnWidth(A, 0.4, false));
		layout.compute(AREA);
		QCOMPARE(layout.box(A), QRect(300, 0, 400, 800));

		QVERIFY(layout.swapColumn(A, Edge::Right));
		layout.compute(AREA);
		QCOMPARE(layout.box(A), QRect(300, 0, 400, 800));

		// Switching back to Overflow must clamp away the negative view.
		layout.activate(B);
		layout.compute(AREA);
		QCOMPARE(layout.box(B), QRect(250, 0, 500, 800));
		Options overflowOpts;
		overflowOpts.centerMode = CenterMode::Overflow;
		layout.configure(overflowOpts);
		layout.compute(AREA);
		QCOMPARE(layout.view(), 0);
		QCOMPARE(layout.box(B), QRect(0, 0, 500, 800));
	}

	// Runtime gap changes must scale/clamp the view without dead space or parking visible neighbors.
	{
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B, C});
		layout.activate(C);
		layout.compute(AREA);
		QCOMPARE(layout.box(C), QRect(500, 0, 500, 800));

		layout.setGaps(5, 20);
		layout.compute(AREA);
		const auto frameB = layout.box(B).adjusted(5, 5, -5, -5);
		const auto frameC = layout.box(C).adjusted(5, 5, -5, -5);
		QCOMPARE(frameB.left(), 20);
		QCOMPARE(rightOf(frameC), 980);
		QVERIFY(layout.isParked(A));

		layout.setGaps(0, 0);
		layout.compute(AREA);
		QCOMPARE(layout.box(B), QRect(0, 0, 500, 800));
		QCOMPARE(layout.box(C), QRect(500, 0, 500, 800));
	}
}

void TestTilingLayout::outerGapParkingAndConstrainedWidths() {
	// With gapsOut > 2 * gapsIn, off-viewport columns must park instead of leaking into outer gaps.
	{
		ScrollingLayout layout;
		setup(layout);
		layout.setGaps(0, 20);
		fill(layout, {A, B, C});

		QVERIFY(!layout.isParked(A));
		QVERIFY(!layout.isParked(B));
		QVERIFY(layout.isParked(C));
		QCOMPARE(layout.box(A), QRect(20, 20, 480, 760));
		QCOMPARE(layout.box(B), QRect(500, 20, 480, 760));

		layout.activate(C);
		layout.compute(AREA);
		QVERIFY(layout.isParked(A));
		QVERIFY(!layout.isParked(B));
		QVERIFY(!layout.isParked(C));
		QCOMPARE(layout.box(B), QRect(20, 20, 480, 760));
		QCOMPARE(layout.box(C), QRect(500, 20, 480, 760));
	}

	// Same check with non-zero gapsIn where gapsOut > 2 * gapsIn (gapsIn=5, gapsOut=20).
	{
		ScrollingLayout layout;
		setup(layout);
		layout.setGaps(5, 20);
		fill(layout, {A, B, C});
		QVERIFY(!layout.isParked(A));
		QVERIFY(!layout.isParked(B));
		QVERIFY(layout.isParked(C));

		layout.activate(C);
		layout.compute(AREA);
		QVERIFY(layout.isParked(A));
		QVERIFY(!layout.isParked(B));
		QVERIFY(!layout.isParked(C));
	}

	// Constrained viewport where earlier 0.1 columns hit min pitch must not steal width from later columns.
	{
		constexpr Id E = 5;
		constexpr Id F = 6;
		ScrollingLayout layout;
		setup(layout);
		layout.setGaps(20, 10);
		const QRect narrow(0, 0, 200, 600);
		layout.setMonitors(narrow, {});
		layout.compute(narrow);
		fill(layout, {A, B, C, D, E, F});
		for (auto id: {A, B, C, D, E}) layout.setColumnWidth(id, ScrollingLayout::MIN_WIDTH, false);
		layout.setColumnWidth(F, 0.5, false);
		layout.activate(F);
		layout.compute(narrow);

		// m.view = 180, m.base = 220 => 0.5 column has pitch 110 => frame width 70 (box width 110).
		const auto frameF = layout.box(F).adjusted(20, 20, -20, -20);
		QCOMPARE(frameF.width(), 70);
		QVERIFY(!layout.isParked(F));
		QVERIFY(frameF.left() >= narrow.left() + 10);
		QVERIFY(rightOf(frameF) <= rightOf(narrow) - 10);
	}

	// Extreme narrow viewport (width <= 2 * gapsOut) must keep positive sizes and reachable active.
	{
		ScrollingLayout tiny;
		setup(tiny);
		tiny.setGaps(5, 20);
		const QRect slim(0, 0, 20, 400);
		tiny.setMonitors(slim, {});
		tiny.compute(slim);
		fill(tiny, {A, B});
		tiny.compute(slim);
		QVERIFY(!tiny.isParked(A));
		QVERIFY(tiny.box(A).width() > 0);
		QVERIFY(tiny.activate(B));
		tiny.compute(slim);
		QVERIFY(!tiny.isParked(B));
		QVERIFY(tiny.box(B).width() > 0);
	}

	// FitMode::All with more than 10 columns clamps each to MIN_WIDTH and still keeps active visible.
	{
		ScrollingLayout many;
		setup(many);
		QList<Id> ids;
		for (Id id = 1; id <= 12; ++id) ids.append(id);
		fill(many, ids);
		many.activate(12);
		many.compute(AREA);
		QVERIFY(many.fit(12, FitMode::All));
		QCOMPARE(many.view(), 200);
		many.compute(AREA);
		QVERIFY(!many.isParked(12));
		QCOMPARE(many.box(12), QRect(900, 0, 100, 800));
	}
}

void TestTilingLayout::hiddenWindowsAndPeekingRemoval() {
	constexpr Id E = 5;

	// Hiding the active and trailing columns must never leave all remaining visible windows parked.
	{
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B, C, D});
		layout.activate(D);
		layout.activate(C);
		layout.compute(AREA);
		QCOMPARE(layout.view(), 1000);

		layout.setHidden(C, true);
		layout.setHidden(D, true);
		layout.compute(AREA);
		QVERIFY(!layout.isParked(A));
		QVERIFY(!layout.isParked(B));
		QCOMPARE(layout.box(A), QRect(0, 0, 500, 800));
		QCOMPARE(layout.box(B), QRect(500, 0, 500, 800));
	}

	// A column whose only co-occupant is hidden must behave as a single-window column for moveWindow/promote.
	{
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B});
		layout.insert(C, A, nullptr, Edge::Bottom);
		layout.setHidden(C, true);
		layout.activate(A);
		layout.compute(AREA);

		QVERIFY(!layout.promote(A));
		QVERIFY(layout.moveWindow(A, Edge::Right));
		layout.compute(AREA);
		QCOMPARE(layout.columnOf(B), 0);
		QCOMPARE(layout.columnOf(A), 1);

		// Only one visible column with a hidden column cannot swapColumn.
		layout.setHidden(B, true);
		QVERIFY(!layout.swapColumn(A, Edge::Left));
		QVERIFY(!layout.center(B));
	}

	// Removing the last visible window of a column with a hidden co-occupant left of view must not jump.
	{
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B, C, D, E});
		layout.insert(99, A, nullptr, Edge::Bottom);
		layout.setHidden(99, true);
		layout.activate(D);
		layout.activate(C);
		layout.compute(AREA);
		QCOMPARE(layout.box(C), QRect(0, 0, 500, 800));
		QCOMPARE(layout.box(D), QRect(500, 0, 500, 800));

		layout.remove(A);
		layout.compute(AREA);
		QCOMPARE(layout.box(C), QRect(0, 0, 500, 800));
		QCOMPARE(layout.box(D), QRect(500, 0, 500, 800));
	}

	// Removing a partially-peeking column on the left of a centered active column must keep active stationary.
	{
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B, C, D, E});
		for (auto id: {A, B, C, D, E}) layout.setColumnWidth(id, 0.6, false);
		layout.activate(C);
		layout.compute(AREA);
		const auto boxC = layout.box(C);
		QCOMPARE(boxC, QRect(200, 0, 600, 800));

		layout.remove(B);
		layout.compute(AREA);
		QCOMPARE(layout.box(C), boxC);
	}

	// Closing a newly-opened window whose opener is now hidden must not activate the hidden opener.
	{
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B});
		layout.insert(C, A, nullptr);
		layout.activate(C);
		layout.setHidden(A, true);
		layout.remove(C);
		layout.compute(AREA);
		QCOMPARE(layout.active(), B);
		QVERIFY(!layout.isHidden(layout.active()));
	}
}

void TestTilingLayout::nonzeroAndNegativeOriginViewportsAndMultiMonitor() {
	for (const auto& [origin, leftOther, rightOther]: {
	         std::tuple {QPoint(-2560, -1440), QRect(-4480, -1440, 1920, 1080), QRect(-1360, -1440, 1920, 1080)},
	         std::tuple {QPoint(1920, 320), QRect(0, 320, 1920, 1080), QRect(3120, 320, 1920, 1080)},
	     })
	{
		const QRect area(origin, QSize(1200, 800));
		ScrollingLayout layout;
		Options opts;
		opts.centerMode = CenterMode::Overflow;
		layout.configure(opts);
		layout.setGaps(5, 10);
		layout.setMonitors(area, {leftOther, rightOther});
		layout.compute(area);

		layout.insert(A, 0, nullptr);
		layout.insert(B, A, nullptr);
		layout.insert(C, B, nullptr);
		layout.insert(D, B, nullptr, Edge::Bottom);
		layout.activate(A);
		layout.compute(area);

		auto frame = [&](Id id) { return layout.box(id).adjusted(5, 5, -5, -5); };
		QCOMPARE(frame(A).left(), area.left() + 10);
		QCOMPARE(frame(A).top(), area.top() + 10);
		QCOMPARE(rightOf(frame(B)), rightOf(area) - 10);
		QCOMPARE(bottomOf(frame(D)), bottomOf(area) - 10);
		QVERIFY(layout.isParked(C));
		QVERIFY(!touches(frame(C), area));
		QVERIFY(!touches(frame(C), leftOther));
		QVERIFY(!touches(frame(C), rightOther));

		// Edge dragging in negative/nonzero coordinates must align accurately.
		const auto dividerY = bottomOf(frame(B)) + 5;
		QVERIFY(layout.moveEdge(B, Edge::Bottom, dividerY - 50));
		layout.compute(area);
		QCOMPARE(bottomOf(frame(B)) + 5, dividerY - 50);

		const auto rightEdgeA = rightOf(frame(A)) + 5;
		QVERIFY(layout.moveEdge(A, Edge::Right, rightEdgeA + 100));
		layout.compute(area);
		QCOMPARE(rightOf(frame(A)) + 5, rightEdgeA + 100);

		// Centering B with wide columns must park peeking neighbors that would cross other monitors.
		layout.setColumnWidth(A, 2.0 / 3.0, false);
		layout.setColumnWidth(B, 2.0 / 3.0, false);
		layout.setColumnWidth(C, 2.0 / 3.0, false);
		layout.activate(B);
		layout.compute(area);
		QVERIFY(!layout.isParked(B));
		QVERIFY(!layout.isParked(D));
		QVERIFY(layout.isParked(A));
		QVERIFY(layout.isParked(C));
		for (auto id: {A, C}) {
			QVERIFY(!touches(frame(id), area));
			QVERIFY(!touches(frame(id), leftOther));
			QVERIFY(!touches(frame(id), rightOther));
		}
	}
}

void TestTilingLayout::insertionEdgesAndReorderPreservation() {
	constexpr Id E = 5;
	ScrollingLayout layout;
	setup(layout);
	fill(layout, {A, B, C});
	layout.activate(C);
	layout.compute(AREA);
	QCOMPARE(layout.box(B), QRect(0, 0, 500, 800));
	QCOMPARE(layout.box(C), QRect(500, 0, 500, 800));

	// Inserting a column left of active C must keep C anchored at [500, 1000].
	layout.insert(D, C, nullptr, Edge::Left);
	layout.compute(AREA);
	QCOMPARE(layout.ids(), (QList<Id> {A, B, D, C}));
	QCOMPARE(layout.active(), C);
	QCOMPARE(layout.box(D), QRect(0, 0, 500, 800));
	QCOMPARE(layout.box(C), QRect(500, 0, 500, 800));

	// Inserting at Edge::Top of active C stacks E above C without moving the view.
	layout.insert(E, C, nullptr, Edge::Top);
	layout.compute(AREA);
	QCOMPARE(layout.column(3), (QList<Id> {E, C}));
	QCOMPARE(layout.box(E), QRect(500, 0, 500, 400));
	QCOMPARE(layout.box(C), QRect(500, 400, 500, 400));

	// swapColumn wrapping active from right edge to column 0 reveals active immediately (even before compute).
	QVERIFY(layout.swapColumn(C, Edge::Right));
	QCOMPARE(layout.columnOf(C), 0);
	QCOMPARE(layout.view(), 0);
	layout.compute(AREA);
	QVERIFY(!layout.isParked(C));
	QCOMPARE(layout.box(C), QRect(0, 400, 500, 400));

	// swapColumn wrapping active from column 0 back to the right end reveals active immediately.
	QVERIFY(layout.swapColumn(C, Edge::Left));
	QCOMPARE(layout.columnOf(C), 3);
	QCOMPARE(layout.view(), 1000);
	layout.compute(AREA);
	QVERIFY(!layout.isParked(C));
	QCOMPARE(layout.box(C), QRect(500, 400, 500, 400));
}

void TestTilingLayout::pixelScrollWideColumnsContinuousAndManagerRefresh() {
	auto managerRefresh = [](ScrollingLayout& layout,
	                         const QRect& area,
	                         const QList<QRect>& others,
	                         CenterMode mode,
	                         int gapsIn,
	                         int gapsOut) {
		Options opts;
		opts.centerMode = mode;
		layout.configure(opts);
		layout.setGaps(gapsIn, gapsOut);
		layout.setMonitors(area, others);
		for (auto id: layout.ids()) layout.setHidden(id, layout.isHidden(id));
		layout.compute(area);
		// Manager onFocusChanged/settle calls activate() with the active window.
		QVERIFY(!layout.activate(layout.active()));
		layout.compute(area);
	};

	// Repeated pixel scroll across 3 full-width columns in all centering modes with manager settle/compute/activate calls between steps.
	for (auto mode: {CenterMode::Overflow, CenterMode::Always, CenterMode::Never}) {
		ScrollingLayout layout;
		setup(layout, {}, mode);
		fill(layout, {A, B, C});
		layout.setColumnWidth(A, 1.0, false);
		layout.setColumnWidth(B, 1.0, false);
		layout.setColumnWidth(C, 1.0, false);
		layout.activate(A);
		managerRefresh(layout, AREA, {}, mode, 0, 0);

		const QList<std::pair<int, Id>> forwardExpected {
		    {300, A},
		    {600, B},
		    {900, B},
		    {1200, B},
		    {1500, C},
		    {1800, C},
		    {2000, C},
		};
		for (const auto& [expectedView, expectedActive]: forwardExpected) {
			QVERIFY(layout.scrollBy(300));
			managerRefresh(layout, AREA, {}, mode, 0, 0);
			QCOMPARE(layout.view(), expectedView);
			QCOMPARE(layout.active(), expectedActive);
			QVERIFY(!layout.isParked(expectedActive));
			QVERIFY(touches(layout.box(expectedActive), AREA));
		}

		const QList<std::pair<int, Id>> backwardExpected {
		    {1700, C},
		    {1400, B},
		    {1100, B},
		    {800, B},
		    {500, A},
		    {200, A},
		    {0, A},
		};
		for (const auto& [expectedView, expectedActive]: backwardExpected) {
			QVERIFY(layout.scrollBy(-300));
			managerRefresh(layout, AREA, {}, mode, 0, 0);
			QCOMPARE(layout.view(), expectedView);
			QCOMPARE(layout.active(), expectedActive);
			QVERIFY(!layout.isParked(expectedActive));
			QVERIFY(touches(layout.box(expectedActive), AREA));
		}
	}

	// Direction reversal mid-transition across wide columns shifts focus cleanly without snapping back.
	{
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B});
		layout.setColumnWidth(A, 1.0, false);
		layout.setColumnWidth(B, 1.0, false);
		layout.compute(AREA);

		QVERIFY(layout.scrollBy(300));
		layout.compute(AREA);
		QCOMPARE(layout.view(), 300);
		QCOMPARE(layout.active(), A);

		QVERIFY(layout.scrollBy(200));
		layout.compute(AREA);
		QCOMPARE(layout.view(), 500);
		QCOMPARE(layout.active(), B);

		QVERIFY(layout.scrollBy(-1));
		layout.compute(AREA);
		QCOMPARE(layout.view(), 499);
		QCOMPARE(layout.active(), A);

		QVERIFY(layout.scrollBy(-200));
		layout.compute(AREA);
		QCOMPARE(layout.view(), 299);
		QCOMPARE(layout.active(), A);
	}

	// Stacked full-width columns preserve each column's focused row across midpoint focus transfer.
	{
		ScrollingLayout layout;
		setup(layout);
		layout.insert(A, 0, nullptr);
		layout.insert(B, A, nullptr, Edge::Bottom);
		layout.insert(C, A, nullptr, Edge::Right);
		layout.insert(D, C, nullptr, Edge::Bottom);
		layout.setColumnWidth(A, 1.0, false);
		layout.setColumnWidth(C, 1.0, false);
		layout.activate(D);
		layout.activate(B);
		layout.compute(AREA);
		QCOMPARE(layout.active(), B);

		QVERIFY(layout.scrollBy(300));
		layout.compute(AREA);
		QCOMPARE(layout.active(), B);
		QCOMPARE(layout.view(), 300);

		QVERIFY(layout.scrollBy(300));
		layout.compute(AREA);
		QCOMPARE(layout.active(), D);
		QCOMPARE(layout.view(), 600);

		QVERIFY(layout.scrollBy(-200));
		layout.compute(AREA);
		QCOMPARE(layout.active(), B);
		QCOMPARE(layout.view(), 400);
	}

	// Wide 0.6 columns in CenterMode::Always slide continuously across the midpoint when safe.
	{
		ScrollingLayout layout;
		setup(layout, {}, CenterMode::Always);
		fill(layout, {A, B});
		layout.setColumnWidth(A, 0.6, false);
		layout.setColumnWidth(B, 0.6, false);
		layout.activate(A);
		layout.compute(AREA);
		QCOMPARE(layout.view(), -200);

		QVERIFY(layout.scrollBy(150));
		layout.compute(AREA);
		QCOMPARE(layout.view(), -50);
		QCOMPARE(layout.active(), A);

		QVERIFY(layout.scrollBy(150));
		layout.compute(AREA);
		QCOMPARE(layout.view(), 100);
		QCOMPARE(layout.active(), B);

		QVERIFY(layout.scrollBy(150));
		layout.compute(AREA);
		QCOMPARE(layout.view(), 250);
		QCOMPARE(layout.active(), B);

		QVERIFY(layout.scrollBy(150));
		layout.compute(AREA);
		QCOMPARE(layout.view(), 400);
		QCOMPARE(layout.active(), B);
	}
}

void TestTilingLayout::pixelScrollAdjacentMonitorsPreventSpillAndAccumulate() {
	const QRect leftMon(-1000, 0, 1000, 800);
	const QRect rightMon(1000, 0, 1000, 800);
	const QRect topMon(0, -800, 1000, 800);
	const QRect bottomMon(0, 800, 1000, 800);

	auto verifySafe = [](const ScrollingLayout& layout,
	                     const QRect& area,
	                     const QList<QRect>& others,
	                     int gapsIn) {
		const auto active = layout.active();
		QVERIFY(active != 0);
		QVERIFY(!layout.isParked(active));
		const auto activeFrame = layout.box(active).adjusted(gapsIn, gapsIn, -gapsIn, -gapsIn);
		QVERIFY(touches(activeFrame, area));
		for (auto id: layout.ids()) {
			if (layout.isHidden(id)) continue;
			const auto frame = layout.box(id).adjusted(gapsIn, gapsIn, -gapsIn, -gapsIn);
			for (const auto& other: others) {
				QVERIFY2(!touches(frame, other), "window spilled onto adjacent monitor");
			}
		}
	};

	// Left-only, right-only, and both left+right adjacent monitors block spilling partial views
	// and accumulate intentional deltas to advance discretely in both directions across all centering modes.
	const QList<QList<QRect>> horizontalTopologies {
	    {leftMon},
	    {rightMon},
	    {leftMon, rightMon},
	};
	for (const auto& others: horizontalTopologies) {
		for (auto mode: {CenterMode::Overflow, CenterMode::Always, CenterMode::Never}) {
			ScrollingLayout layout;
			setup(layout, others, mode);
			fill(layout, {A, B, C});
			layout.setColumnWidth(A, 1.0, false);
			layout.setColumnWidth(B, 1.0, false);
			layout.setColumnWidth(C, 1.0, false);
			layout.activate(A);
			layout.compute(AREA);
			verifySafe(layout, AREA, others, 0);

			// +300 accumulates carry while staying safely at A; manager refresh preserves carry; second +300 advances to B.
			QVERIFY(layout.scrollBy(300));
			Options opts;
			opts.centerMode = mode;
			layout.configure(opts);
			layout.setGaps(0, 0);
			layout.setMonitors(AREA, others);
			for (auto id: layout.ids()) layout.setHidden(id, false);
			layout.compute(AREA);
			QVERIFY(!layout.activate(A));
			layout.compute(AREA);
			QCOMPARE(layout.active(), A);
			QCOMPARE(layout.view(), 0);
			verifySafe(layout, AREA, others, 0);

			QVERIFY(layout.scrollBy(300));
			layout.compute(AREA);
			QCOMPARE(layout.active(), B);
			QCOMPARE(layout.view(), 1000);
			verifySafe(layout, AREA, others, 0);

			// Continue forward to C in two +300 steps.
			QVERIFY(layout.scrollBy(300));
			layout.compute(AREA);
			QCOMPARE(layout.active(), B);
			QCOMPARE(layout.view(), 1000);
			verifySafe(layout, AREA, others, 0);

			QVERIFY(layout.scrollBy(300));
			layout.compute(AREA);
			QCOMPARE(layout.active(), C);
			QCOMPARE(layout.view(), 2000);
			verifySafe(layout, AREA, others, 0);

			// Reverse from C back to B and A in two -300 steps each.
			QVERIFY(layout.scrollBy(-300));
			layout.compute(AREA);
			QCOMPARE(layout.active(), C);
			QCOMPARE(layout.view(), 2000);
			verifySafe(layout, AREA, others, 0);

			QVERIFY(layout.scrollBy(-300));
			layout.compute(AREA);
			QCOMPARE(layout.active(), B);
			QCOMPARE(layout.view(), 1000);
			verifySafe(layout, AREA, others, 0);

			QVERIFY(layout.scrollBy(-300));
			layout.compute(AREA);
			QCOMPARE(layout.active(), B);
			QCOMPARE(layout.view(), 1000);
			verifySafe(layout, AREA, others, 0);

			QVERIFY(layout.scrollBy(-300));
			layout.compute(AREA);
			QCOMPARE(layout.active(), A);
			QCOMPARE(layout.view(), 0);
			verifySafe(layout, AREA, others, 0);
		}
	}

	// Direction reversal during discrete carry resets stale carry cleanly in both directions.
	{
		ScrollingLayout layout;
		setup(layout, {leftMon, rightMon});
		fill(layout, {A, B});
		layout.setColumnWidth(A, 1.0, false);
		layout.setColumnWidth(B, 1.0, false);
		layout.compute(AREA);

		QVERIFY(layout.scrollBy(300)); // carry = +300
		layout.compute(AREA);
		QCOMPARE(layout.active(), A);
		QVERIFY(layout.scrollBy(-100)); // reverses and clears carry
		layout.compute(AREA);
		QCOMPARE(layout.active(), A);
		QCOMPARE(layout.view(), 0);
		QVERIFY(layout.scrollBy(300)); // must start fresh at +300 (< 500), not +600
		layout.compute(AREA);
		QCOMPARE(layout.active(), A);
		QCOMPARE(layout.view(), 0);
		QVERIFY(layout.scrollBy(300)); // now reaches +600 -> advances to B
		layout.compute(AREA);
		QCOMPARE(layout.active(), B);
		QCOMPARE(layout.view(), 1000);

		// Symmetric reversal check from B.
		QVERIFY(layout.scrollBy(-300)); // carry = -300
		QVERIFY(layout.scrollBy(100));  // clears carry
		QVERIFY(layout.scrollBy(-300)); // fresh -300 (< 500)
		layout.compute(AREA);
		QCOMPARE(layout.active(), B);
		QVERIFY(layout.scrollBy(-300)); // reaches -600 -> advances to A
		layout.compute(AREA);
		QCOMPARE(layout.active(), A);
		QCOMPARE(layout.view(), 0);
	}

	// Top and bottom adjacent monitors do NOT obstruct horizontal peeking, so continuous scroll remains enabled.
	{
		const QList<QRect> verticalOthers {topMon, bottomMon};
		ScrollingLayout layout;
		setup(layout, verticalOthers);
		fill(layout, {A, B});
		layout.setColumnWidth(A, 1.0, false);
		layout.setColumnWidth(B, 1.0, false);
		layout.compute(AREA);

		QVERIFY(layout.scrollBy(300));
		layout.compute(AREA);
		QCOMPARE(layout.view(), 300);
		QCOMPARE(layout.active(), A);
		QVERIFY(!layout.isParked(A));
		QVERIFY(!layout.isParked(B));
		verifySafe(layout, AREA, verticalOthers, 0);

		QVERIFY(layout.scrollBy(300));
		layout.compute(AREA);
		QCOMPARE(layout.view(), 600);
		QCOMPARE(layout.active(), B);
		verifySafe(layout, AREA, verticalOthers, 0);
	}

	// Nonzero/negative monitor origin with outer/inner gaps and small steps never lose progress or spill.
	{
		const QRect area(-2560, -1440, 1200, 800);
		const QRect leftAdj(-4480, -1440, 1920, 1080);
		const QRect rightAdj(-1360, -1440, 1920, 1080);
		const QList<QRect> others {leftAdj}; // left-only with gapsOut=10 exercises small-step transition into left monitor

		ScrollingLayout layout;
		Options opts;
		opts.centerMode = CenterMode::Overflow;
		layout.configure(opts);
		layout.setGaps(5, 10);
		layout.setMonitors(area, others);
		layout.compute(area);
		layout.insert(A, 0, nullptr);
		layout.insert(B, A, nullptr);
		layout.setColumnWidth(A, 1.0, false);
		layout.setColumnWidth(B, 1.0, false);
		layout.activate(A);
		layout.compute(area);

		// Tiny +5px steps must never loop at the gapsOut boundary; they must reach B without spilling.
		for (int i = 0; i < 130 && layout.active() != B; i++) {
			QVERIFY(layout.scrollBy(5));
			layout.compute(area);
			verifySafe(layout, area, others, 5);
		}
		QCOMPARE(layout.active(), B);

		// Both sides present with gaps: symmetric forward and backward progression.
		const QList<QRect> both {leftAdj, rightAdj};
		layout.setMonitors(area, both);
		layout.activate(A);
		layout.compute(area);
		for (int i = 0; i < 6 && layout.active() != B; i++) {
			QVERIFY(layout.scrollBy(200));
			layout.compute(area);
			verifySafe(layout, area, both, 5);
		}
		QCOMPARE(layout.active(), B);
		for (int i = 0; i < 6 && layout.active() != A; i++) {
			QVERIFY(layout.scrollBy(-200));
			layout.compute(area);
			verifySafe(layout, area, both, 5);
		}
		QCOMPARE(layout.active(), A);
	}
}

void TestTilingLayout::pixelScrollMixedWidthsAndClearingInvariants() {
	const QList<QRect> adjacent {QRect(-1000, 0, 1000, 800), QRect(1000, 0, 1000, 800)};

	// Mixed widths (0.4 / 1.0 / 0.4) progress symmetrically in both directions in continuous and discrete modes.
	{
		ScrollingLayout continuous;
		setup(continuous);
		fill(continuous, {A, B, C});
		continuous.setColumnWidth(A, 0.4, false);
		continuous.setColumnWidth(B, 1.0, false);
		continuous.setColumnWidth(C, 0.4, false);
		continuous.activate(A);
		continuous.compute(AREA);
		QCOMPARE(continuous.view(), 0);

		for (int expectedView: {100, 200, 300, 400, 500, 600, 700, 800}) {
			QVERIFY(continuous.scrollBy(100));
			continuous.compute(AREA);
			QCOMPARE(continuous.view(), expectedView);
			QVERIFY(!continuous.isParked(continuous.active()));
		}
		QCOMPARE(continuous.active(), C);

		for (int expectedView: {700, 600, 500, 400, 300, 200, 100, 0}) {
			QVERIFY(continuous.scrollBy(-100));
			continuous.compute(AREA);
			QCOMPARE(continuous.view(), expectedView);
			QVERIFY(!continuous.isParked(continuous.active()));
		}
		QCOMPARE(continuous.active(), A);
	}
	{
		ScrollingLayout discrete;
		setup(discrete, adjacent);
		fill(discrete, {A, B, C});
		discrete.setColumnWidth(A, 0.4, false);
		discrete.setColumnWidth(B, 1.0, false);
		discrete.setColumnWidth(C, 0.4, false);
		discrete.activate(A);
		discrete.compute(AREA);

		// A -> B distance is 400 (threshold 200); B -> C distance is 400 (threshold 200).
		QVERIFY(discrete.scrollBy(150));
		discrete.compute(AREA);
		QCOMPARE(discrete.active(), A);
		QVERIFY(discrete.scrollBy(150));
		discrete.compute(AREA);
		QCOMPARE(discrete.active(), B);
		QCOMPARE(discrete.view(), 400);

		QVERIFY(discrete.scrollBy(150));
		discrete.compute(AREA);
		QCOMPARE(discrete.active(), B);
		QVERIFY(discrete.scrollBy(150));
		discrete.compute(AREA);
		QCOMPARE(discrete.active(), C);
		QCOMPARE(discrete.view(), 800);

		// Symmetric return C -> B -> A with -150 steps.
		QVERIFY(discrete.scrollBy(-150));
		discrete.compute(AREA);
		QCOMPARE(discrete.active(), C);
		QVERIFY(discrete.scrollBy(-150));
		discrete.compute(AREA);
		QCOMPARE(discrete.active(), B);
		QCOMPARE(discrete.view(), 400);

		QVERIFY(discrete.scrollBy(-150));
		discrete.compute(AREA);
		QCOMPARE(discrete.active(), B);
		QVERIFY(discrete.scrollBy(-150));
		discrete.compute(AREA);
		QCOMPARE(discrete.active(), A);
		QCOMPARE(discrete.view(), 0);
	}

	// Helper verifying that a non-pixel operation clears stale +300 carry on full-width dual-monitor columns.
	auto assertCarryCleared = [&](const auto& action) {
		ScrollingLayout layout;
		setup(layout, adjacent);
		fill(layout, {A, B});
		layout.setColumnWidth(A, 1.0, false);
		layout.setColumnWidth(B, 1.0, false);
		layout.activate(A);
		layout.compute(AREA);

		QVERIFY(layout.scrollBy(300)); // prime carry = +300
		layout.compute(AREA);
		QCOMPARE(layout.active(), A);

		action(layout);
		layout.compute(AREA);

		// After the action, a single +300 must NOT advance from A to B if carry was cleared.
		QCOMPARE(layout.active(), A);
		QVERIFY(layout.scrollBy(300));
		layout.compute(AREA);
		QCOMPARE(layout.active(), A);
	};

	assertCarryCleared([](ScrollingLayout& l) {
		QVERIFY(l.activate(B));
		QVERIFY(l.activate(A));
	});
	assertCarryCleared([](ScrollingLayout& l) {
		QVERIFY(l.scrollColumns(1));
		QVERIFY(l.scrollColumns(-1));
	});
	assertCarryCleared([](ScrollingLayout& l) {
		QVERIFY(l.center(A)); // explicit center on already-active column clears carry
	});
	assertCarryCleared([](ScrollingLayout& l) {
		QVERIFY(l.setColumnWidth(A, 1.0, false));
	});
	assertCarryCleared([](ScrollingLayout& l) {
		QVERIFY(l.fit(A, FitMode::Active));
	});
	assertCarryCleared([](ScrollingLayout& l) {
		l.setHidden(B, true);
		l.setHidden(B, false);
	});
	assertCarryCleared([](ScrollingLayout& l) {
		QVERIFY(l.moveEdge(A, Edge::Right, 1000));
	});
	assertCarryCleared([](ScrollingLayout& l) {
		Options opts;
		opts.centerMode = CenterMode::Never;
		l.configure(opts);
		opts.centerMode = CenterMode::Overflow;
		l.configure(opts);
	});
	assertCarryCleared([](ScrollingLayout& l) {
		l.compute(QRect(0, 0, 1200, 800));
		l.compute(AREA);
	});

	// Hidden middle full-width column is skipped cleanly by incremental pixel scrolling.
	{
		ScrollingLayout layout;
		setup(layout, adjacent);
		fill(layout, {A, B, C});
		layout.setColumnWidth(A, 1.0, false);
		layout.setColumnWidth(B, 1.0, false);
		layout.setColumnWidth(C, 1.0, false);
		layout.setHidden(B, true);
		layout.activate(A);
		layout.compute(AREA);

		QVERIFY(layout.scrollBy(300));
		layout.compute(AREA);
		QCOMPARE(layout.active(), A);
		QVERIFY(layout.scrollBy(300));
		layout.compute(AREA);
		QCOMPARE(layout.active(), C);
		QCOMPARE(layout.view(), 1000);
	}

	// Removing the active column during a safe partial view settles the remaining column cleanly.
	{
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B});
		layout.setColumnWidth(A, 1.0, false);
		layout.setColumnWidth(B, 1.0, false);
		layout.compute(AREA);

		QVERIFY(layout.scrollBy(300));
		layout.compute(AREA);
		QCOMPARE(layout.view(), 300);

		layout.remove(A);
		layout.compute(AREA);
		QCOMPARE(layout.active(), B);
		QCOMPARE(layout.view(), 0);
		QCOMPARE(layout.box(B), AREA);
	}

	// Adding an adjacent monitor while parked at a safe partial view immediately settles on compute.
	{
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B});
		layout.setColumnWidth(A, 1.0, false);
		layout.setColumnWidth(B, 1.0, false);
		layout.compute(AREA);

		QVERIFY(layout.scrollBy(300));
		layout.compute(AREA);
		QCOMPARE(layout.view(), 300);

		layout.setMonitors(AREA, {QRect(1000, 0, 1000, 800)});
		layout.compute(AREA);
		QCOMPARE(layout.active(), A);
		QCOMPARE(layout.view(), 0);
		QVERIFY(layout.isParked(B));
		QVERIFY(!touches(layout.box(B), QRect(1000, 0, 1000, 800)));
	}

	// Dragging right edge of an active wide column past the viewport still fits active instead of leaving it partial.
	{
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B});
		layout.setColumnWidth(A, 0.7, false);
		layout.setColumnWidth(B, 0.6, false);
		layout.activate(B);
		layout.compute(AREA);
		QCOMPARE(layout.box(B), QRect(400, 0, 600, 800));

		QVERIFY(layout.moveEdge(B, Edge::Right, 1100));
		layout.compute(AREA);
		QCOMPARE(layout.active(), B);
		QCOMPARE(layout.box(B), QRect(300, 0, 700, 800));
	}
}

void TestTilingLayout::pixelScrollStatePersistenceAndOvershootBounds() {
	const QList<QRect> adjacent {QRect(-1000, 0, 1000, 800), QRect(1000, 0, 1000, 800)};

	// Discrete carry is never persisted in layout state; restored layout starts with zero carry and settled view.
	{
		ScrollingLayout layout;
		setup(layout, adjacent);
		fill(layout, {A, B});
		layout.setColumnWidth(A, 1.0, false);
		layout.setColumnWidth(B, 1.0, false);
		layout.compute(AREA);

		QVERIFY(layout.scrollBy(300));
		layout.compute(AREA);
		QCOMPARE(layout.view(), 0);

		const QHash<Id, Id> tokens {{A, 101}, {B, 102}};
		const QHash<Id, Id> live {{101, A}, {102, B}};
		const auto state = layout.saveState(tokens);
		QCOMPARE(state.value(QStringLiteral("offset")).toInt(), 0);

		auto restored = LayoutEngine::restoreState(qs::windows::tiling::Kind::Scrolling, state, live);
		auto& restoredScroll = static_cast<ScrollingLayout&>(*restored);
		Options opts;
		restoredScroll.configure(opts);
		restoredScroll.setGaps(0, 0);
		restoredScroll.setMonitors(AREA, adjacent);
		restoredScroll.compute(AREA);
		QCOMPARE(restoredScroll.active(), A);
		QCOMPARE(restoredScroll.view(), 0);

		// One +300 on restored layout must not advance because transient carry was not persisted.
		QVERIFY(restoredScroll.scrollBy(300));
		restoredScroll.compute(AREA);
		QCOMPARE(restoredScroll.active(), A);
		QCOMPARE(restoredScroll.view(), 0);
	}

	// Restoring a single-monitor partial offset onto a layout with an adjacent monitor settles immediately.
	{
		ScrollingLayout single;
		setup(single);
		fill(single, {A, B});
		single.setColumnWidth(A, 1.0, false);
		single.setColumnWidth(B, 1.0, false);
		single.compute(AREA);
		QVERIFY(single.scrollBy(300));
		single.compute(AREA);
		QCOMPARE(single.view(), 300);

		const QHash<Id, Id> tokens {{A, 101}, {B, 102}};
		const QHash<Id, Id> live {{101, A}, {102, B}};
		const auto state = single.saveState(tokens);

		auto restored = LayoutEngine::restoreState(qs::windows::tiling::Kind::Scrolling, state, live);
		auto& dual = static_cast<ScrollingLayout&>(*restored);
		Options opts;
		dual.configure(opts);
		dual.setGaps(0, 0);
		dual.setMonitors(AREA, {QRect(1000, 0, 1000, 800)});
		dual.compute(AREA);
		QCOMPARE(dual.active(), A);
		QCOMPARE(dual.view(), 0);
		QVERIFY(dual.isParked(B));
		QVERIFY(!touches(dual.box(B), QRect(1000, 0, 1000, 800)));
	}

	// Restoring a non-dominant or offscreen offset settles active back into full view.
	{
		ScrollingLayout layout;
		setup(layout);
		fill(layout, {A, B});
		layout.setColumnWidth(A, 1.0, false);
		layout.setColumnWidth(B, 1.0, false);
		layout.compute(AREA);

		const QHash<Id, Id> tokens {{A, 101}, {B, 102}};
		const QHash<Id, Id> live {{101, A}, {102, B}};
		for (int badOffset: {700, 1500, -500}) {
			auto state = layout.saveState(tokens);
			state.insert(QStringLiteral("offset"), badOffset);
			auto restored = LayoutEngine::restoreState(qs::windows::tiling::Kind::Scrolling, state, live);
			auto& scroll = static_cast<ScrollingLayout&>(*restored);
			Options opts;
			scroll.configure(opts);
			scroll.setGaps(0, 0);
			scroll.setMonitors(AREA, {});
			scroll.compute(AREA);
			QCOMPARE(scroll.active(), A);
			QCOMPARE(scroll.view(), 0);
			QCOMPARE(scroll.box(A), AREA);
		}
	}

	// Wall overshoot accumulates no carry and extreme deltas clamp without signed overflow.
	{
		ScrollingLayout layout;
		setup(layout, adjacent);
		fill(layout, {A, B, C});
		layout.setColumnWidth(A, 1.0, false);
		layout.setColumnWidth(B, 1.0, false);
		layout.setColumnWidth(C, 1.0, false);
		layout.compute(AREA);

		// Overshoot left wall repeatedly, then scroll right.
		for (int i = 0; i < 5; i++) QVERIFY(layout.scrollBy(-300));
		layout.compute(AREA);
		QCOMPARE(layout.active(), A);
		QCOMPARE(layout.view(), 0);

		QVERIFY(layout.scrollBy(300));
		layout.compute(AREA);
		QCOMPARE(layout.active(), A);
		QVERIFY(layout.scrollBy(300));
		layout.compute(AREA);
		QCOMPARE(layout.active(), B);
		QCOMPARE(layout.view(), 1000);

		// Extreme positive and negative deltas clamp cleanly to strip ends without overflow.
		QVERIFY(layout.scrollBy(std::numeric_limits<int>::max()));
		layout.compute(AREA);
		QCOMPARE(layout.active(), C);
		QCOMPARE(layout.view(), 2000);

		for (int i = 0; i < 5; i++) QVERIFY(layout.scrollBy(300));
		layout.compute(AREA);
		QCOMPARE(layout.active(), C);
		QCOMPARE(layout.view(), 2000);

		QVERIFY(layout.scrollBy(std::numeric_limits<int>::min()));
		layout.compute(AREA);
		QCOMPARE(layout.active(), A);
		QCOMPARE(layout.view(), 0);
	}
}

QTEST_APPLESS_MAIN(TestTilingLayout)

#include "tiling_layout_test.moc"
