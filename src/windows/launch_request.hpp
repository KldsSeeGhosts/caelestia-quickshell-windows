#pragma once

#include <cstddef>
#include <functional>

#include <qstring.h>

#include "launch_deadline.hpp"
#include "process_launch.hpp"

namespace qs::windows {

inline constexpr int LAUNCH_WORKER_COUNT = 2;
inline constexpr std::size_t LAUNCH_QUEUE_CAPACITY = 8;

enum class LaunchOutcome : quint8 {
	Started,
	Refused,
	Cancelled,
	TimedOut,
	OutcomeUnknown,
};

struct LaunchCompletion {
	quint64 requestId = 0;
	LaunchOutcome outcome = LaunchOutcome::Refused;
	DWORD error = ERROR_GEN_FAILURE;
};

enum class LaunchAdmissionRefusal : quint8 {
	None,
	Invalid,
	Duplicate,
	QueueFull,
};

struct LaunchAdmission {
	bool accepted = false;
	quint64 requestId = 0;
	LaunchAdmissionRefusal refusal = LaunchAdmissionRefusal::None;
	DWORD error = ERROR_SUCCESS;
};

using LaunchOperation = std::function<process::LaunchResult(const LaunchDeadline&)>;
using LaunchCompletionCallback = std::function<void(const LaunchCompletion&)>;

[[nodiscard]] quint64 nextLaunchRequestId();
[[nodiscard]] QString launchOutcomeName(LaunchOutcome outcome);
[[nodiscard]] QString launchRequestKey(
    const QString& kind,
    const QString& target,
    const QString& arguments = QString(),
    const QString& workingDirectory = QString()
);

// Admission is synchronous and bounded. An accepted request always receives
// exactly one terminal callback unless the process exits first; an immediate
// refusal is terminal and does not invoke the callback.
[[nodiscard]] LaunchAdmission submitLaunchRequest(
    const QString& key,
    LaunchOperation operation,
    LaunchCompletionCallback completion = {},
    qint64 timeoutMs = LAUNCH_REQUEST_TIMEOUT_MS
);

} // namespace qs::windows
