#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

#include <qjsonobject.h>
#include <qpointer.h>
#include <qstring.h>
#include <qtimer.h>

class QObject;

namespace qs::windows::input_timing {

inline constexpr size_t DEFAULT_RING_CAPACITY = 4096;
inline constexpr uint64_t DEFAULT_STALL_THRESHOLD_NS = 50'000'000ULL; // 50 ms
inline constexpr size_t DEFAULT_MAX_RECENT_STALLS = 64;
inline constexpr uint32_t DEFAULT_HEARTBEAT_INTERVAL_MS = 50;

enum class TimingKind : uint8_t {
	HookArrivalAge = 0,
	HookOwnedProcessing = 1,
	HookNextHook = 2,
	HookWatchdog = 3,
	ForegroundRequest = 4,
	ForegroundAttach = 5,
	ForegroundDetach = 6,
	GuiHeartbeatGap = 7,
	Count = 8,
};

inline constexpr size_t TIMING_KIND_COUNT = static_cast<size_t>(TimingKind::Count);

// Bitflags for HookArrivalAge / HookOwnedProcessing / HookNextHook records.
inline constexpr uint32_t FlagHookInjected = 1u << 0;
inline constexpr uint32_t FlagHookOwnInjection = 1u << 1;
inline constexpr uint32_t FlagHookSwallowed = 1u << 2;
inline constexpr uint32_t FlagHookNonAction = 1u << 3;
inline constexpr uint32_t FlagWinPassThrough = 1u << 4;
inline constexpr uint32_t FlagWinOwnershipLost = 1u << 5;
inline constexpr uint32_t FlagWinUnknownForeground = 1u << 6;
inline constexpr uint32_t FlagWinIntegrityRefusal = 1u << 7;
inline constexpr uint32_t FlagWinUnhookedReleaseMasked = 1u << 8;

// Sub-event identifiers stored in `flags` for TimingKind::HookWatchdog records.
enum class WatchdogEvent : uint32_t {
	None = 0,
	Install = 1,
	InstallFailed = 2,
	Uninstall = 3,
	Rearm = 4,
	RearmFailed = 5,
	Stop = 6,
	StopTimeout = 7,
	DesktopSwitch = 8,
	UnmatchedEviction = 9,
	SessionRecovery = 10,
	MouseRearm = 11,
	WinLeaseExpired = 12,
};

// Strictly content-free timing sample. Carries only monotonic timestamps,
// durations, operation/kind identifiers, return codes, flags, and an optional
// session-local salted opaque token. Never stores characters, virtual keys,
// window titles, clipboard data, or command lines.
struct TimingRecord {
	uint64_t sequence = 0;
	uint64_t operationId = 0;
	uint64_t startNs = 0;
	uint64_t endNs = 0;
	uint64_t durationNs = 0;
	uint64_t token = 0;
	int64_t resultCode = 0;
	uint32_t flags = 0;
	TimingKind kind = TimingKind::HookArrivalAge;
};

static_assert(std::is_trivially_copyable_v<TimingRecord>);

// Bounded, lock-free / wait-free overwriting ring buffer.
// Producers execute a bounded number of atomic instructions with zero locks,
// zero heap allocations, and zero syscalls. Off-hook readers take tear-free
// snapshots via per-slot sequence numbers without blocking producers.
template <size_t Capacity>
class TimingRing {
	static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0, "Capacity must be a power of two");
	static constexpr size_t MASK = Capacity - 1;

	struct Slot {
		std::atomic<uint64_t> seq {0};
		TimingRecord record {};
	};

	static_assert(std::atomic<uint64_t>::is_always_lock_free);

public:
	struct Snapshot {
		std::vector<TimingRecord> records;
		uint64_t totalWritten = 0;
		uint64_t overwritten = 0;
		uint64_t dropped = 0;
		size_t capacity = Capacity;
	};

	static constexpr size_t capacity() noexcept { return Capacity; }

	bool push(const TimingRecord& input) noexcept {
		const uint64_t ticket = this->writeCount.fetch_add(1, std::memory_order_relaxed);
		auto& slot = this->entries[ticket & MASK];

		uint64_t seq = slot.seq.load(std::memory_order_relaxed);
		if ((seq & 1ULL) != 0) {
			this->droppedCount.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		if (!slot.seq.compare_exchange_strong(
		        seq,
		        seq + 1,
		        std::memory_order_acq_rel,
		        std::memory_order_relaxed
		    ))
		{
			this->droppedCount.fetch_add(1, std::memory_order_relaxed);
			return false;
		}

		slot.record = input;
		slot.record.sequence = ticket + 1;
		slot.seq.store(seq + 2, std::memory_order_release);
		return true;
	}

	[[nodiscard]] Snapshot snapshot() const {
		Snapshot out;
		out.totalWritten = this->writeCount.load(std::memory_order_acquire);
		out.dropped = this->droppedCount.load(std::memory_order_acquire);
		out.records.reserve(static_cast<size_t>(std::min<uint64_t>(out.totalWritten, Capacity)));

		for (size_t i = 0; i < Capacity; ++i) {
			const auto& slot = this->entries[i];
			for (int attempt = 0; attempt < 3; ++attempt) {
				const uint64_t s1 = slot.seq.load(std::memory_order_acquire);
				if (s1 == 0) break;
				if ((s1 & 1ULL) != 0) continue;
				const TimingRecord copy = slot.record;
				std::atomic_thread_fence(std::memory_order_acquire);
				const uint64_t s2 = slot.seq.load(std::memory_order_acquire);
				if (s1 == s2) {
					if (copy.sequence != 0) out.records.push_back(copy);
					break;
				}
			}
		}

		std::sort(
		    out.records.begin(),
		    out.records.end(),
		    [](const TimingRecord& a, const TimingRecord& b) { return a.sequence < b.sequence; }
		);
		if (!out.records.empty()) {
			out.totalWritten = std::max(out.totalWritten, out.records.back().sequence);
		}
		out.overwritten = out.totalWritten > Capacity ? (out.totalWritten - Capacity) : 0;
		return out;
	}

	void reset() noexcept {
		this->writeCount.store(0, std::memory_order_relaxed);
		this->droppedCount.store(0, std::memory_order_relaxed);
		for (auto& slot: this->entries) {
			slot.seq.store(0, std::memory_order_release);
			slot.record = {};
		}
	}

private:
	std::atomic<uint64_t> writeCount {0};
	std::atomic<uint64_t> droppedCount {0};
	std::array<Slot, Capacity> entries {};
};

struct BucketStats {
	TimingKind kind = TimingKind::HookArrivalAge;
	uint64_t count = 0;
	uint64_t stallCount = 0;
	uint64_t minNs = 0;
	uint64_t p50Ns = 0;
	uint64_t p95Ns = 0;
	uint64_t p99Ns = 0;
	uint64_t maxNs = 0;
};

struct TimingSummary {
	uint64_t totalWritten = 0;
	uint64_t retainedCount = 0;
	uint64_t overwrittenCount = 0;
	uint64_t droppedCount = 0;
	size_t ringCapacity = DEFAULT_RING_CAPACITY;
	uint64_t stallThresholdNs = DEFAULT_STALL_THRESHOLD_NS;
	size_t maxRecentStalls = DEFAULT_MAX_RECENT_STALLS;
	std::array<BucketStats, TIMING_KIND_COUNT> buckets {};
	std::array<uint64_t, 5> winDecisionCounts {};
	uint64_t keyboardRearmCount = 0;
	std::vector<TimingRecord> recentStalls;
};

namespace detail {
extern std::atomic<bool> gEnabled;
} // namespace detail

// Inline fast-path check: a single relaxed atomic load when disabled.
[[nodiscard]] inline bool enabled() noexcept {
	return detail::gEnabled.load(std::memory_order_relaxed);
}

[[nodiscard]] const char* kindName(TimingKind kind) noexcept;

// High-resolution monotonic clock in nanoseconds (QueryPerformanceCounter).
[[nodiscard]] uint64_t nowNs() noexcept;

// Current 32-bit tick clock in milliseconds (GetTickCount), used to measure
// upstream arrival age of KBDLLHOOKSTRUCT::time events.
[[nodiscard]] uint32_t nowTickMs() noexcept;

// Monotonic operation id for correlating multi-phase events (arrival, owned
// hook work, CallNextHookEx, or foreground request + attach/detach).
[[nodiscard]] uint64_t nextOperationId() noexcept;

// Fast, allocation-free, per-process salted opaque token. Returns 0 for 0.
// Intended for off-hook paths such as foreground request/attach/detach.
[[nodiscard]] uint64_t opaqueToken(uintptr_t rawValue) noexcept;

// Wait-free record insertion. Completely inert when tracing is disabled.
void record(
    TimingKind kind,
    uint64_t startNs,
    uint64_t endNs,
    uint64_t operationId = 0,
    int64_t resultCode = 0,
    uint64_t token = 0,
    uint32_t flags = 0
) noexcept;

// Wait-free record insertion with an explicit duration (for example, upstream
// arrival age or GUI heartbeat excess gap).
void recordDuration(
    TimingKind kind,
    uint64_t startNs,
    uint64_t endNs,
    uint64_t durationNs,
    uint64_t operationId = 0,
    int64_t resultCode = 0,
    uint64_t token = 0,
    uint32_t flags = 0
) noexcept;

// Records upstream keyboard hook arrival age (nowTickMs() - eventTimeMs)
// without performing any I/O, allocations, or window/process queries.
// Ignores implausible >60s deltas (such as uncalibrated synthetic timestamps).
void recordHookArrivalAge(
    uint32_t eventTimeMs,
    uint64_t entryNs,
    uint64_t operationId,
    uint32_t flags = 0
) noexcept;

// Off-hook-thread snapshot, percentile summary, and content-free JSON export.
[[nodiscard]] TimingRing<DEFAULT_RING_CAPACITY>::Snapshot snapshot();
[[nodiscard]] TimingSummary summarize(
    const std::vector<TimingRecord>& records,
    uint64_t totalWritten,
    uint64_t overwrittenCount,
    uint64_t droppedCount,
    size_t ringCapacity,
    uint64_t stallThresholdNs = DEFAULT_STALL_THRESHOLD_NS,
    size_t maxRecentStalls = DEFAULT_MAX_RECENT_STALLS
);
[[nodiscard]] TimingSummary summarizeCurrent(
    uint64_t stallThresholdNs = DEFAULT_STALL_THRESHOLD_NS,
    size_t maxRecentStalls = DEFAULT_MAX_RECENT_STALLS
);
[[nodiscard]] QJsonObject summaryToJson(const TimingSummary& summary);
[[nodiscard]] bool exportSummaryToFile(
    const QString& path,
    uint64_t stallThresholdNs = DEFAULT_STALL_THRESHOLD_NS,
    size_t maxRecentStalls = DEFAULT_MAX_RECENT_STALLS
);

// Opt-in GUI thread heartbeat gap monitor. Never creates a timer or allocates
// when tracing is disabled.
class GuiHeartbeatMonitor {
public:
	explicit GuiHeartbeatMonitor(uint32_t intervalMs = DEFAULT_HEARTBEAT_INTERVAL_MS);
	~GuiHeartbeatMonitor();

	GuiHeartbeatMonitor(const GuiHeartbeatMonitor&) = delete;
	GuiHeartbeatMonitor& operator=(const GuiHeartbeatMonitor&) = delete;
	GuiHeartbeatMonitor(GuiHeartbeatMonitor&&) = delete;
	GuiHeartbeatMonitor& operator=(GuiHeartbeatMonitor&&) = delete;

	// Starts the QTimer only when tracing is enabled. Returns false when inert.
	bool start(QObject* parent = nullptr);
	void stop();
	[[nodiscard]] bool isActive() const noexcept;

	// Records one heartbeat sample against the monotonic clock. Safe to call
	// directly in deterministic tests without a running QTimer.
	void tick() noexcept;

private:
	uint32_t intervalMs = DEFAULT_HEARTBEAT_INTERVAL_MS;
	uint64_t expectedIntervalNs = 0;
	uint64_t lastBeatNs = 0;
	QPointer<QTimer> timer;
};

// Installs a process-wide GUI heartbeat monitor on `app` only when tracing is
// enabled. Completely inert when disabled.
void installGuiHeartbeat(QObject* app, uint32_t intervalMs = DEFAULT_HEARTBEAT_INTERVAL_MS);

// Deterministic test controls.
using ClockFn = uint64_t (*)() noexcept;
using TickMsFn = uint32_t (*)() noexcept;

void setEnabled(bool enabled) noexcept;
void reset() noexcept;
void setClockForTesting(ClockFn clockFn) noexcept;
void setTickMsForTesting(TickMsFn tickFn) noexcept;
[[nodiscard]] bool envFlagEnabled(const wchar_t* value) noexcept;
[[nodiscard]] uint64_t qpcTicksToNs(uint64_t ticks, uint64_t frequency) noexcept;

} // namespace qs::windows::input_timing
