#pragma once

#include <algorithm>
#include <cmath>

#include <qlist.h>
#include <qpoint.h>
#include <qrect.h>
#include <qtypes.h>

namespace qs::windows::tiling::motion {

// Elapsed-time durations and pacing bounds for tiling motion.
// Background layout coalescing and verification timers remain unchanged.
constexpr int INTERACTIVE_MOTION_MS = 110;
constexpr int SELF_RESIZE_SNAP_MS = 150;
constexpr int MIN_STEP_INTERVAL_MS = 4;
constexpr int MAX_STEP_INTERVAL_MS = 16;
constexpr int MIN_ANIMATED_DELTA_PX = 4;
constexpr int MAX_INTERACTIVE_ANIMATED_TILES = 8;

struct FrameInsets {
	int left = 0;
	int top = 0;
	int right = 0;
	int bottom = 0;
};

[[nodiscard]] inline FrameInsets insetsFrom(const QRect& raw, const QRect& frame) {
	return {
	    .left = frame.left() - raw.left(),
	    .top = frame.top() - raw.top(),
	    .right = (raw.left() + raw.width()) - (frame.left() + frame.width()),
	    .bottom = (raw.top() + raw.height()) - (frame.top() + frame.height()),
	};
}

[[nodiscard]] inline QRect rawRectForFrame(const QRect& target, const FrameInsets& insets) {
	return QRect(
	    target.left() - insets.left,
	    target.top() - insets.top,
	    qMax(1, target.width() + insets.left + insets.right),
	    qMax(1, target.height() + insets.top + insets.bottom)
	);
}

[[nodiscard]] inline int stepIntervalMs(qreal refreshRate) {
	if (refreshRate < 1.0) refreshRate = 60.0;
	return qBound(
	    MIN_STEP_INTERVAL_MS,
	    static_cast<int>(std::lround(1000.0 / refreshRate)),
	    MAX_STEP_INTERVAL_MS
	);
}

// Small first-frame lead so interactive swaps/drops emit visible motion at t=0
// without jumping excessively on 60 Hz displays.
[[nodiscard]] inline int initialLeadMs(int stepMs, int durationMs) {
	if (durationMs <= 0) return 0;
	const int cap = qMax(1, qMin(8, durationMs / 8));
	return qBound(1, stepMs / 2, cap);
}

[[nodiscard]] inline double easeOutCubic(double progress) {
	const double t = qBound(0.0, progress, 1.0);
	return 1.0 - std::pow(1.0 - t, 3.0);
}

[[nodiscard]] inline QRect interpolateRect(const QRect& from, const QRect& to, double progress) {
	if (progress >= 1.0) return to;
	if (progress <= 0.0) return from;
	const double eased = easeOutCubic(progress);
	auto mix = [eased](int a, int b) { return a + qRound((b - a) * eased); };
	return QRect(
	    mix(from.left(), to.left()),
	    mix(from.top(), to.top()),
	    qMax(1, mix(from.width(), to.width())),
	    qMax(1, mix(from.height(), to.height()))
	);
}

[[nodiscard]] inline int maxRectDeltaPx(const QRect& a, const QRect& b) {
	return std::max({
	    qAbs(a.left() - b.left()),
	    qAbs(a.top() - b.top()),
	    qAbs(a.width() - b.width()),
	    qAbs(a.height() - b.height()),
	});
}

struct InteractiveMotionEligibility {
	bool animationsEnabled = true;
	bool elevated = false;
	bool offscreen = false;
	bool dpiVirtualized = false;
	bool hung = false;
	bool sameMonitor = false;
	bool committedCrossMonitor = false;
	int movingTiles = 0;
	QRect from;
	QRect target;

	[[nodiscard]] bool eligible() const {
		if (!this->animationsEnabled || this->elevated || this->offscreen || this->dpiVirtualized
		    || this->hung || !this->sameMonitor || this->committedCrossMonitor)
		{
			return false;
		}
		if (this->movingTiles <= 0 || this->movingTiles > MAX_INTERACTIVE_ANIMATED_TILES) return false;
		if (!this->from.isValid() || !this->target.isValid()) return false;
		return maxRectDeltaPx(this->from, this->target) > MIN_ANIMATED_DELTA_PX;
	}
};

// Frame-paced coalescing delay for live Super-drag edge resize.
// Returns 0 on the first delta or once one display interval has elapsed, and
// the remaining interval otherwise so high-rate mouse bursts coalesce cleanly.
[[nodiscard]] inline int
edgeDragScheduleDelayMs(qint64 now, qint64 lastSyncAt, int intervalMs) {
	if (intervalMs <= 0 || lastSyncAt <= 0 || now < lastSyncAt) return 0;
	const qint64 elapsed = now - lastSyncAt;
	if (elapsed >= intervalMs) return 0;
	return static_cast<int>(intervalMs - elapsed);
}

enum class MotionStepAction : quint8 {
	WaitForCadence,
	WaitForInFlight,
	SendIntermediate,
	Finalize,
};

// Decide what a snapping window should do on a snapTimer tick.
// - Finalize once elapsed progress reaches 1.0 even if a prior async send has
//   not landed yet, so the latest target is always sent and verified.
// - WaitForCadence when this window's own display refresh interval has not
//   elapsed yet (prevents a faster monitor from over-stepping a slower one).
// - WaitForInFlight when a prior async SetWindowPos has not been applied yet
//   (prevents piling up stale intermediate moves in slow applications).
// - Finalize immediately when the eased step already equals the target rect
//   and nothing is in flight (avoids sending the final target twice).
[[nodiscard]] inline MotionStepAction decideMotionStep(
    qint64 now,
    qint64 nextStepAt,
    double progress,
    bool asyncInFlight,
    bool reachedTarget,
    bool changedFromLastSent
) {
	if (progress >= 1.0) return MotionStepAction::Finalize;
	if (now < nextStepAt) return MotionStepAction::WaitForCadence;
	if (asyncInFlight) return MotionStepAction::WaitForInFlight;
	if (reachedTarget) return MotionStepAction::Finalize;
	if (!changedFromLastSent) return MotionStepAction::WaitForCadence;
	return MotionStepAction::SendIntermediate;
}

// True when an intermediate sent at `now` would land no earlier than the
// finalize send at `finalizeAt`, given the window's last observed
// send-to-land latency. Such an intermediate is stale work: finalizing now
// sends the exact target instead, reaching it one client latency sooner
// and never queueing the final behind an intermediate that the finalize
// time has already passed. Unknown (non-positive) latency never triggers,
// so fast clients keep their full intermediate sequence.
[[nodiscard]] inline bool finalizeInsteadOfIntermediate(
    qint64 now, qint64 estimatedLatencyMs, qint64 finalizeAt
) {
	if (estimatedLatencyMs <= 0) return false;
	return now + estimatedLatencyMs >= finalizeAt;
}

// Conservative axis-aligned zone inside `bounds` that contains `cursor` and
// does not intersect any rectangle in `obstacles`. Used to cache hover zones
// in gaps and empty monitor regions during live drags without changing drop
// hit-test results.
[[nodiscard]] inline QRect
safeGapZone(const QRect& bounds, const QPoint& cursor, const QList<QRect>& obstacles) {
	if (!bounds.isValid() || !bounds.contains(cursor)) return {};

	QRect safe = bounds;
	for (const auto& obstacle: obstacles) {
		if (!obstacle.isValid() || !safe.intersects(obstacle)) continue;
		if (obstacle.contains(cursor)) return {};

		QRect best;
		qint64 bestArea = -1;
		auto tryCandidate = [&](QRect candidate) {
			if (!candidate.isValid() || !candidate.contains(cursor)) return;
			const qint64 area = qint64(candidate.width()) * candidate.height();
			if (area > bestArea) {
				bestArea = area;
				best = candidate;
			}
		};

		if (cursor.x() < obstacle.left()) {
			QRect c = safe;
			c.setRight(obstacle.left() - 1);
			tryCandidate(c);
		}
		if (cursor.x() > obstacle.right()) {
			QRect c = safe;
			c.setLeft(obstacle.right() + 1);
			tryCandidate(c);
		}
		if (cursor.y() < obstacle.top()) {
			QRect c = safe;
			c.setBottom(obstacle.top() - 1);
			tryCandidate(c);
		}
		if (cursor.y() > obstacle.bottom()) {
			QRect c = safe;
			c.setTop(obstacle.bottom() + 1);
			tryCandidate(c);
		}

		if (bestArea < 0) return {};
		safe = best;
	}

	return safe;
}

} // namespace qs::windows::tiling::motion
