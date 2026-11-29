#include "input_timing.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cwctype>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include <qcoreapplication.h>
#include <qfile.h>
#include <qjsonarray.h>
#include <qjsondocument.h>
#include <qjsonobject.h>
#include <qobject.h>
#include <qstring.h>
#include <qt_windows.h>
#include <qtimer.h>

namespace qs::windows::input_timing {

namespace {

constexpr std::array WIN_DECISIONS {
	std::pair {FlagWinPassThrough, "passThrough"},
	std::pair {FlagWinOwnershipLost, "ownershipLost"},
	std::pair {FlagWinUnknownForeground, "unknownForeground"},
	std::pair {FlagWinIntegrityRefusal, "integrityRefusal"},
	std::pair {FlagWinUnhookedReleaseMasked, "unhookedReleaseMasked"},
};

bool readEnvEnabled() noexcept {
	wchar_t buffer[16] {};
	const DWORD len = GetEnvironmentVariableW(
	    L"QS_INPUT_TIMING_TRACE",
	    buffer,
	    static_cast<DWORD>(std::size(buffer))
	);
	if (len == 0 || len >= std::size(buffer)) return false;
	return envFlagEnabled(buffer);
}

uint64_t splitmix64(uint64_t x) noexcept {
	x += 0x9e3779b97f4a7c15ULL;
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
	return x ^ (x >> 31);
}

uint64_t processSalt() noexcept {
	static const uint64_t salt = []() noexcept -> uint64_t {
		LARGE_INTEGER qpc {};
		QueryPerformanceCounter(&qpc);
		FILETIME ft {};
		GetSystemTimeAsFileTime(&ft);
		const uint64_t timeBits =
		    (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
		const uint64_t seed = static_cast<uint64_t>(qpc.QuadPart) ^ timeBits
		                    ^ (static_cast<uint64_t>(GetCurrentProcessId()) << 32)
		                    ^ static_cast<uint64_t>(GetCurrentThreadId())
		                    ^ reinterpret_cast<uintptr_t>(&salt);
		const uint64_t mixed = splitmix64(seed);
		return mixed == 0 ? 0x6a09e667f3bcc909ULL : mixed;
	}();
	return salt;
}

uint64_t qpcFrequency() noexcept {
	static const uint64_t freq = []() noexcept -> uint64_t {
		LARGE_INTEGER f {};
		return QueryPerformanceFrequency(&f) && f.QuadPart > 0
		         ? static_cast<uint64_t>(f.QuadPart)
		         : 0ULL;
	}();
	return freq;
}

// Static BSS storage: zero heap allocation ever, and untouched when disabled.
TimingRing<DEFAULT_RING_CAPACITY> gRing; // NOLINT
std::atomic<uint64_t> gNextOperationId {1}; // NOLINT
std::atomic<ClockFn> gClockOverride {nullptr}; // NOLINT
std::atomic<TickMsFn> gTickOverride {nullptr}; // NOLINT
static_assert(std::atomic<bool>::is_always_lock_free);
static_assert(std::atomic<uint64_t>::is_always_lock_free);
static_assert(std::atomic<ClockFn>::is_always_lock_free);
static_assert(std::atomic<TickMsFn>::is_always_lock_free);

uint64_t nearestRankPercentile(const std::vector<uint64_t>& sorted, uint64_t pct) noexcept {
	if (sorted.empty()) return 0;
	const size_t n = sorted.size();
	const uint64_t rank = (static_cast<uint64_t>(n) * pct + 99ULL) / 100ULL;
	const size_t idx = rank > 0 ? std::min<size_t>(static_cast<size_t>(rank - 1), n - 1) : 0;
	return sorted[idx];
}

constexpr uint64_t MAX_PLAUSIBLE_ARRIVAL_AGE_MS = 60'000ULL;

QString formatOpaqueToken(uint64_t token) {
	if (token == 0) return QStringLiteral("0");
	return QStringLiteral("0x") + QString::number(token, 16);
}

} // namespace

namespace detail {
std::atomic<bool> gEnabled {readEnvEnabled()}; // NOLINT
} // namespace detail

bool envFlagEnabled(const wchar_t* value) noexcept {
	if (value == nullptr || value[0] == L'\0') return false;
	if (value[0] == L'1' && value[1] == L'\0') return true;

	auto eqIgnoreCase = [](const wchar_t* a, const wchar_t* b) noexcept {
		for (size_t i = 0;; ++i) {
			if (std::towlower(a[i]) != std::towlower(b[i])) return false;
			if (a[i] == L'\0') return true;
		}
	};
	return eqIgnoreCase(value, L"true") || eqIgnoreCase(value, L"yes") || eqIgnoreCase(value, L"on");
}

uint64_t qpcTicksToNs(uint64_t ticks, uint64_t frequency) noexcept {
	if (frequency == 0) return 0;
	if (frequency == 10'000'000ULL) return ticks * 100ULL;

	constexpr uint64_t NS_PER_SEC = 1'000'000'000ULL;
	const uint64_t seconds = ticks / frequency;
	const uint64_t remainder = ticks % frequency;
	if (frequency <= (std::numeric_limits<uint64_t>::max() / NS_PER_SEC)) {
		return seconds * NS_PER_SEC + (remainder * NS_PER_SEC) / frequency;
	}
	return static_cast<uint64_t>(
	    (static_cast<long double>(ticks) * static_cast<long double>(NS_PER_SEC))
	    / static_cast<long double>(frequency)
	);
}

const char* kindName(TimingKind kind) noexcept {
	switch (kind) {
	case TimingKind::HookArrivalAge: return "hook_arrival_age";
	case TimingKind::HookOwnedProcessing: return "hook_owned_processing";
	case TimingKind::HookNextHook: return "hook_next_hook";
	case TimingKind::HookWatchdog: return "hook_watchdog";
	case TimingKind::ForegroundRequest: return "foreground_request";
	case TimingKind::ForegroundAttach: return "foreground_attach";
	case TimingKind::ForegroundDetach: return "foreground_detach";
	case TimingKind::GuiHeartbeatGap: return "gui_heartbeat_gap";
	case TimingKind::Count: break;
	}
	return "unknown";
}

uint64_t nowNs() noexcept {
	if (auto* overrideClock = gClockOverride.load(std::memory_order_relaxed); overrideClock != nullptr) {
		return overrideClock();
	}
	LARGE_INTEGER counter {};
	if (!QueryPerformanceCounter(&counter) || counter.QuadPart <= 0) return 0;
	return qpcTicksToNs(static_cast<uint64_t>(counter.QuadPart), qpcFrequency());
}

uint32_t nowTickMs() noexcept {
	if (auto* overrideTick = gTickOverride.load(std::memory_order_relaxed); overrideTick != nullptr) {
		return overrideTick();
	}
	return static_cast<uint32_t>(GetTickCount());
}

uint64_t nextOperationId() noexcept {
	return gNextOperationId.fetch_add(1, std::memory_order_relaxed);
}

uint64_t opaqueToken(uintptr_t rawValue) noexcept {
	if (rawValue == 0) return 0;
	const uint64_t hashed = splitmix64(static_cast<uint64_t>(rawValue) ^ processSalt());
	return hashed == 0 ? 1ULL : hashed;
}

void record(
    TimingKind kind,
    uint64_t startNs,
    uint64_t endNs,
    uint64_t operationId,
    int64_t resultCode,
    uint64_t token,
    uint32_t flags
) noexcept {
	if (!enabled()) return;
	const uint64_t durationNs = endNs >= startNs ? (endNs - startNs) : 0ULL;
	recordDuration(kind, startNs, endNs, durationNs, operationId, resultCode, token, flags);
}

void recordDuration(
    TimingKind kind,
    uint64_t startNs,
    uint64_t endNs,
    uint64_t durationNs,
    uint64_t operationId,
    int64_t resultCode,
    uint64_t token,
    uint32_t flags
) noexcept {
	if (!enabled()) return;
	if (static_cast<size_t>(kind) >= TIMING_KIND_COUNT) return;
	TimingRecord rec {
	    .sequence = 0,
	    .operationId = operationId,
	    .startNs = startNs,
	    .endNs = endNs,
	    .durationNs = durationNs,
	    .token = token,
	    .resultCode = resultCode,
	    .flags = flags,
	    .kind = kind,
	};
	(void)gRing.push(rec);
}

void recordHookArrivalAge(
    uint32_t eventTimeMs,
    uint64_t entryNs,
    uint64_t operationId,
    uint32_t flags
) noexcept {
	if (!enabled()) return;
	const uint32_t currentMs = nowTickMs();
	const int32_t signedDeltaMs = static_cast<int32_t>(currentMs - eventTimeMs);
	if (signedDeltaMs > static_cast<int32_t>(MAX_PLAUSIBLE_ARRIVAL_AGE_MS)
	    || signedDeltaMs < -static_cast<int32_t>(MAX_PLAUSIBLE_ARRIVAL_AGE_MS))
	{
		return;
	}
	const uint64_t ageMs = signedDeltaMs > 0 ? static_cast<uint64_t>(signedDeltaMs) : 0ULL;
	const uint64_t ageNs = ageMs * 1'000'000ULL;
	const uint64_t estimatedOriginNs = entryNs >= ageNs ? (entryNs - ageNs) : 0ULL;
	recordDuration(
	    TimingKind::HookArrivalAge,
	    estimatedOriginNs,
	    entryNs,
	    ageNs,
	    operationId,
	    static_cast<int64_t>(ageMs),
	    0,
	    flags
	);
}

TimingRing<DEFAULT_RING_CAPACITY>::Snapshot snapshot() {
	return gRing.snapshot();
}

TimingSummary summarize(
    const std::vector<TimingRecord>& records,
    uint64_t totalWritten,
    uint64_t overwrittenCount,
    uint64_t droppedCount,
    size_t ringCapacity,
    uint64_t stallThresholdNs,
    size_t maxRecentStalls
) {
	TimingSummary summary;
	summary.totalWritten = totalWritten;
	summary.retainedCount = records.size();
	summary.overwrittenCount = overwrittenCount;
	summary.droppedCount = droppedCount;
	summary.ringCapacity = ringCapacity;
	summary.stallThresholdNs = stallThresholdNs;
	summary.maxRecentStalls = maxRecentStalls;

	std::array<std::vector<uint64_t>, TIMING_KIND_COUNT> samples {};
	for (size_t i = 0; i < TIMING_KIND_COUNT; ++i) {
		summary.buckets[i].kind = static_cast<TimingKind>(i);
	}

	std::vector<TimingRecord> stalls;
	for (const auto& rec: records) {
		const size_t idx = static_cast<size_t>(rec.kind);
		if (idx >= TIMING_KIND_COUNT) continue;
		samples[idx].push_back(rec.durationNs);
		if (rec.kind == TimingKind::HookOwnedProcessing) {
			for (size_t i = 0; i < WIN_DECISIONS.size(); ++i) {
				if ((rec.flags & WIN_DECISIONS[i].first) != 0) summary.winDecisionCounts[i]++;
			}
		} else if (rec.kind == TimingKind::HookWatchdog) {
			const auto event = static_cast<WatchdogEvent>(rec.flags);
			if (event == WatchdogEvent::Rearm || event == WatchdogEvent::RearmFailed) {
				// The monitor's generic retry also uses Rearm, without a
				// keyboard hook generation. Count only keyboard attempts.
				if (rec.token != 0) summary.keyboardRearmCount++;
			}
			if (event == WatchdogEvent::WinLeaseExpired) summary.winDecisionCounts[1]++;
		}
		if (rec.durationNs >= stallThresholdNs) {
			summary.buckets[idx].stallCount++;
			stalls.push_back(rec);
		}
	}

	for (size_t i = 0; i < TIMING_KIND_COUNT; ++i) {
		auto& values = samples[i];
		auto& stats = summary.buckets[i];
		stats.count = values.size();
		if (values.empty()) continue;

		std::sort(values.begin(), values.end());
		stats.minNs = values.front();
		stats.p50Ns = nearestRankPercentile(values, 50);
		stats.p95Ns = nearestRankPercentile(values, 95);
		stats.p99Ns = nearestRankPercentile(values, 99);
		stats.maxNs = values.back();
	}

	if (maxRecentStalls > 0 && !stalls.empty()) {
		const size_t start = stalls.size() > maxRecentStalls ? (stalls.size() - maxRecentStalls) : 0;
		summary.recentStalls.assign(
		    stalls.begin() + static_cast<std::ptrdiff_t>(start),
		    stalls.end()
		);
	}

	return summary;
}

TimingSummary summarizeCurrent(uint64_t stallThresholdNs, size_t maxRecentStalls) {
	const auto snap = snapshot();
	return summarize(
	    snap.records,
	    snap.totalWritten,
	    snap.overwritten,
	    snap.dropped,
	    snap.capacity,
	    stallThresholdNs,
	    maxRecentStalls
	);
}

QJsonObject summaryToJson(const TimingSummary& summary) {
	QJsonObject bucketsObj;
	for (const auto& bucket: summary.buckets) {
		QJsonObject b;
		b.insert(QStringLiteral("count"), static_cast<qint64>(bucket.count));
		b.insert(QStringLiteral("stallCount"), static_cast<qint64>(bucket.stallCount));
		b.insert(QStringLiteral("minNs"), static_cast<qint64>(bucket.minNs));
		b.insert(QStringLiteral("p50Ns"), static_cast<qint64>(bucket.p50Ns));
		b.insert(QStringLiteral("p95Ns"), static_cast<qint64>(bucket.p95Ns));
		b.insert(QStringLiteral("p99Ns"), static_cast<qint64>(bucket.p99Ns));
		b.insert(QStringLiteral("maxNs"), static_cast<qint64>(bucket.maxNs));
		bucketsObj.insert(QString::fromLatin1(kindName(bucket.kind)), b);
	}

	QJsonArray stallsArr;
	for (const auto& rec: summary.recentStalls) {
		QJsonObject item;
		item.insert(QStringLiteral("seq"), static_cast<qint64>(rec.sequence));
		item.insert(QStringLiteral("opId"), static_cast<qint64>(rec.operationId));
		item.insert(QStringLiteral("kind"), QString::fromLatin1(kindName(rec.kind)));
		item.insert(QStringLiteral("startNs"), static_cast<qint64>(rec.startNs));
		item.insert(QStringLiteral("endNs"), static_cast<qint64>(rec.endNs));
		item.insert(QStringLiteral("durationNs"), static_cast<qint64>(rec.durationNs));
		item.insert(QStringLiteral("resultCode"), static_cast<qint64>(rec.resultCode));
		item.insert(QStringLiteral("flags"), static_cast<qint64>(rec.flags));
		item.insert(QStringLiteral("token"), formatOpaqueToken(rec.token));
		stallsArr.append(item);
	}

	QJsonObject root;
	root.insert(QStringLiteral("schemaVersion"), 1);
	root.insert(QStringLiteral("ringCapacity"), static_cast<qint64>(summary.ringCapacity));
	root.insert(QStringLiteral("totalWritten"), static_cast<qint64>(summary.totalWritten));
	root.insert(QStringLiteral("retainedCount"), static_cast<qint64>(summary.retainedCount));
	root.insert(QStringLiteral("overwrittenCount"), static_cast<qint64>(summary.overwrittenCount));
	root.insert(QStringLiteral("droppedCount"), static_cast<qint64>(summary.droppedCount));
	root.insert(QStringLiteral("stallThresholdNs"), static_cast<qint64>(summary.stallThresholdNs));
	root.insert(QStringLiteral("maxRecentStalls"), static_cast<qint64>(summary.maxRecentStalls));
	root.insert(QStringLiteral("buckets"), bucketsObj);
	QJsonObject wins;
	for (size_t i = 0; i < WIN_DECISIONS.size(); ++i) {
		wins.insert(QString::fromLatin1(WIN_DECISIONS[i].second), static_cast<qint64>(summary.winDecisionCounts[i]));
	}
	wins.insert(QStringLiteral("keyboardWatchdogRearm"), static_cast<qint64>(summary.keyboardRearmCount));
	root.insert(QStringLiteral("winDecisions"), wins);
	root.insert(QStringLiteral("recentStalls"), stallsArr);
	return root;
}

bool exportSummaryToFile(
    const QString& path,
    uint64_t stallThresholdNs,
    size_t maxRecentStalls
) {
	if (path.isEmpty()) return false;
	QFile file(path);
	if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
	const auto payload =
	    QJsonDocument(summaryToJson(summarizeCurrent(stallThresholdNs, maxRecentStalls)))
	        .toJson(QJsonDocument::Compact)
	    + '\n';
	const auto written = file.write(payload);
	file.flush();
	return written == payload.size();
}

GuiHeartbeatMonitor::GuiHeartbeatMonitor(uint32_t intervalMs)
    : intervalMs(intervalMs == 0 ? DEFAULT_HEARTBEAT_INTERVAL_MS : intervalMs)
    , expectedIntervalNs(static_cast<uint64_t>(this->intervalMs) * 1'000'000ULL) {}

GuiHeartbeatMonitor::~GuiHeartbeatMonitor() { this->stop(); }

bool GuiHeartbeatMonitor::start(QObject* parent) {
	if (!enabled()) return false;
	if (this->timer && this->timer->isActive()) return true;

	this->lastBeatNs = nowNs();
	this->timer = new QTimer(parent);
	this->timer->setTimerType(Qt::PreciseTimer);
	this->timer->setInterval(static_cast<int>(this->intervalMs));
	QObject::connect(this->timer, &QTimer::timeout, this->timer, [this] { this->tick(); });
	this->timer->start();
	return true;
}

void GuiHeartbeatMonitor::stop() {
	if (this->timer) {
		this->timer->stop();
		delete this->timer.data();
		this->timer = nullptr;
	}
	this->lastBeatNs = 0;
}

bool GuiHeartbeatMonitor::isActive() const noexcept {
	return !this->timer.isNull() && this->timer->isActive();
}

void GuiHeartbeatMonitor::tick() noexcept {
	if (!enabled()) return;
	const uint64_t now = nowNs();
	const uint64_t prev = this->lastBeatNs;
	this->lastBeatNs = now;
	if (prev == 0) return;

	const uint64_t elapsedNs = now >= prev ? (now - prev) : 0ULL;
	const uint64_t gapNs =
	    elapsedNs > this->expectedIntervalNs ? (elapsedNs - this->expectedIntervalNs) : 0ULL;
	recordDuration(
	    TimingKind::GuiHeartbeatGap,
	    prev,
	    now,
	    gapNs,
	    nextOperationId(),
	    static_cast<int64_t>(elapsedNs),
	    0,
	    this->intervalMs
	);
}

void installGuiHeartbeat(QObject* app, uint32_t intervalMs) {
	if (!enabled() || app == nullptr) return;
	static std::unique_ptr<GuiHeartbeatMonitor> monitor; // NOLINT
	if (monitor && monitor->isActive()) return;

	monitor = std::make_unique<GuiHeartbeatMonitor>(intervalMs);
	monitor->start(app);

	if (auto* coreApp = qobject_cast<QCoreApplication*>(app)) {
		QObject::connect(coreApp, &QCoreApplication::aboutToQuit, coreApp, [] {
			if (monitor) monitor->stop();
			const auto exportPath = qEnvironmentVariable("QS_INPUT_TIMING_EXPORT_PATH");
			if (!exportPath.isEmpty()) {
				(void)exportSummaryToFile(exportPath);
			}
			monitor.reset();
		});
	}
}

void setEnabled(bool isEnabled) noexcept {
	detail::gEnabled.store(isEnabled, std::memory_order_release);
}

void reset() noexcept {
	gRing.reset();
	gNextOperationId.store(1, std::memory_order_relaxed);
}

void setClockForTesting(ClockFn clockFn) noexcept {
	gClockOverride.store(clockFn, std::memory_order_release);
}

void setTickMsForTesting(TickMsFn tickFn) noexcept {
	gTickOverride.store(tickFn, std::memory_order_release);
}

} // namespace qs::windows::input_timing
