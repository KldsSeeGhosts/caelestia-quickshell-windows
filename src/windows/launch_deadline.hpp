#pragma once

#include <algorithm>
#include <chrono>

#include <qtypes.h>

namespace qs::windows {

inline constexpr qint64 LAUNCH_REQUEST_TIMEOUT_MS = 10000;

enum class LaunchExecutionContext : quint8 {
	Caller,
	GeneralWorker,
	ElevationWorker,
};

// One deadline covers queue time and dispatch time. Operations receive it so
// an activation that started late cannot silently consume a fresh timeout.
class LaunchDeadline {
public:
	using Clock = std::chrono::steady_clock;

	[[nodiscard]] static LaunchDeadline afterMilliseconds(qint64 milliseconds) {
		return LaunchDeadline(Clock::now() + std::chrono::milliseconds(std::max<qint64>(0, milliseconds)));
	}

	[[nodiscard]] bool expired() const { return Clock::now() >= this->at; }

	[[nodiscard]] qint64 remainingMilliseconds() const {
		const auto now = Clock::now();
		if (now >= this->at) return 0;
		return std::chrono::ceil<std::chrono::milliseconds>(this->at - now).count();
	}

	[[nodiscard]] Clock::time_point timePoint() const { return this->at; }
	[[nodiscard]] LaunchExecutionContext executionContext() const { return this->context; }

	[[nodiscard]] LaunchDeadline forExecutionContext(LaunchExecutionContext context) const {
		return LaunchDeadline(this->at, context);
	}

private:
	explicit LaunchDeadline(
	    Clock::time_point at,
	    LaunchExecutionContext context = LaunchExecutionContext::Caller
	)
	    : at(at)
	    , context(context) {}

	Clock::time_point at;
	LaunchExecutionContext context;
};

} // namespace qs::windows
