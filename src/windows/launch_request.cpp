#include "launch_request.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <objbase.h>
#include <qhash.h>

namespace qs::windows {

namespace {

struct LaunchRequest {
	quint64 requestId = 0;
	QString key;
	LaunchOperation operation;
	LaunchCompletionCallback completion;
	LaunchDeadline deadline;

	LaunchRequest(
	    quint64 requestId,
	    QString key,
	    LaunchOperation operation,
	    LaunchCompletionCallback completion,
	    LaunchDeadline deadline
	)
	    : requestId(requestId)
	    , key(std::move(key))
	    , operation(std::move(operation))
	    , completion(std::move(completion))
	    , deadline(deadline) {}
};

struct LauncherState {
	std::mutex mutex;
	std::condition_variable changed;
	std::deque<std::shared_ptr<LaunchRequest>> queue;
	QHash<QString, quint64> keys;
};

std::atomic<quint64> gNextRequestId {1}; // NOLINT

class WorkerComApartment {
public:
	WorkerComApartment(): hr(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)) {}
	WorkerComApartment(const WorkerComApartment&) = delete;
	WorkerComApartment& operator=(const WorkerComApartment&) = delete;
	~WorkerComApartment() {
		if (SUCCEEDED(this->hr)) CoUninitialize();
	}

	HRESULT hr;
};

void removeKeyLocked(LauncherState& state, const LaunchRequest& request) {
	if (!request.key.isEmpty() && state.keys.value(request.key) == request.requestId) {
		state.keys.remove(request.key);
	}
}

std::vector<std::shared_ptr<LaunchRequest>> collectExpiredLocked(LauncherState& state) {
	std::vector<std::shared_ptr<LaunchRequest>> expired;
	for (auto it = state.queue.begin(); it != state.queue.end();) {
		if (!(*it)->deadline.expired()) {
			++it;
			continue;
		}
		removeKeyLocked(state, **it);
		expired.push_back(*it);
		it = state.queue.erase(it);
	}
	return expired;
}

LaunchDeadline::Clock::time_point nearestDeadlineLocked(const LauncherState& state) {
	auto nearest = LaunchDeadline::Clock::time_point::max();
	for (const auto& request: state.queue) nearest = std::min(nearest, request->deadline.timePoint());
	return nearest;
}

void invokeCompletion(const LaunchCompletionCallback& callback, const LaunchCompletion& completion) {
	if (!callback) return;
	try {
		callback(completion);
	} catch (...) {
		// A consumer exception must not kill a process-lifetime launcher thread.
	}
}

void completeExpired(const std::vector<std::shared_ptr<LaunchRequest>>& expired) {
	for (const auto& request: expired) {
		invokeCompletion(
		    request->completion,
		    {request->requestId, LaunchOutcome::TimedOut, ERROR_TIMEOUT}
		);
	}
}

LaunchOutcome outcomeForStatus(process::LaunchStatus status) {
	switch (status) {
	case process::LaunchStatus::Started: return LaunchOutcome::Started;
	case process::LaunchStatus::Cancelled: return LaunchOutcome::Cancelled;
	case process::LaunchStatus::TimedOut: return LaunchOutcome::TimedOut;
	case process::LaunchStatus::Indeterminate: return LaunchOutcome::OutcomeUnknown;
	case process::LaunchStatus::Failed: return LaunchOutcome::Refused;
	}
	return LaunchOutcome::Refused;
}

LaunchCompletion completionForResult(
    const LaunchRequest& request,
    const process::LaunchResult& result
) {
	if (request.deadline.expired()) {
		const auto ambiguous = result.status == process::LaunchStatus::Started
		    || result.status == process::LaunchStatus::Indeterminate;
		return {
		    request.requestId,
		    ambiguous ? LaunchOutcome::OutcomeUnknown : LaunchOutcome::TimedOut,
		    ERROR_TIMEOUT,
		};
	}
	return {request.requestId, outcomeForStatus(result.status), result.error};
}

void workerLoop(LauncherState* state) {
	for (;;) {
		std::vector<std::shared_ptr<LaunchRequest>> expired;
		std::shared_ptr<LaunchRequest> request;
		{
			std::unique_lock lock(state->mutex);
			for (;;) {
				expired = collectExpiredLocked(*state);
				if (!expired.empty()) break;
				if (!state->queue.empty()) {
					request = state->queue.front();
					state->queue.pop_front();
					break;
				}
				state->changed.wait(lock);
			}
		}

		completeExpired(expired);
		if (!request) continue;

		process::LaunchResult result;
		{
			WorkerComApartment com;
			try {
				result = request->operation(request->deadline);
			} catch (...) {
				result = process::detail::launchResultForError(ERROR_GEN_FAILURE);
			}
		}
		const auto completion = completionForResult(*request, result);
		{
			std::lock_guard lock(state->mutex);
			removeKeyLocked(*state, *request);
		}
		state->changed.notify_all();
		invokeCompletion(request->completion, completion);
	}
}

void deadlineLoop(LauncherState* state) {
	for (;;) {
		std::vector<std::shared_ptr<LaunchRequest>> expired;
		{
			std::unique_lock lock(state->mutex);
			expired = collectExpiredLocked(*state);
			if (expired.empty()) {
				if (state->queue.empty()) {
					state->changed.wait(lock);
				} else {
					state->changed.wait_until(lock, nearestDeadlineLocked(*state));
				}
			}
		}
		completeExpired(expired);
	}
}

LauncherState& launcherState() {
	static auto* state = [] {
		auto* state = new LauncherState(); // process-lifetime; workers are never joined at exit
		for (int i = 0; i < LAUNCH_WORKER_COUNT; ++i) {
			std::thread(workerLoop, state).detach();
		}
		std::thread(deadlineLoop, state).detach();
		return state;
	}();
	return *state;
}

void appendKeyField(QString& key, const QString& value) {
	key.append(QString::number(value.size()));
	key.append(u':');
	key.append(value);
}

} // namespace

quint64 nextLaunchRequestId() {
	return gNextRequestId.fetch_add(1, std::memory_order_relaxed);
}

QString launchOutcomeName(LaunchOutcome outcome) {
	switch (outcome) {
	case LaunchOutcome::Started: return QStringLiteral("started");
	case LaunchOutcome::Refused: return QStringLiteral("refused");
	case LaunchOutcome::Cancelled: return QStringLiteral("cancelled");
	case LaunchOutcome::TimedOut: return QStringLiteral("timed_out");
	case LaunchOutcome::OutcomeUnknown: return QStringLiteral("outcome_unknown");
	}
	return QStringLiteral("refused");
}

QString launchRequestKey(
    const QString& kind,
    const QString& target,
    const QString& arguments,
    const QString& workingDirectory
) {
	QString key;
	appendKeyField(key, kind);
	appendKeyField(key, target);
	appendKeyField(key, arguments);
	appendKeyField(key, workingDirectory);
	return key;
}

LaunchAdmission submitLaunchRequest(
    const QString& key,
    LaunchOperation operation,
    LaunchCompletionCallback completion,
    qint64 timeoutMs
) {
	const auto requestId = nextLaunchRequestId();
	if (!operation) {
		return {
		    .accepted = false,
		    .requestId = requestId,
		    .refusal = LaunchAdmissionRefusal::Invalid,
		    .error = ERROR_INVALID_PARAMETER,
		};
	}

	auto& state = launcherState();
	{
		std::lock_guard lock(state.mutex);
		if (!key.isEmpty() && state.keys.contains(key)) {
			return {
			    .accepted = false,
			    .requestId = requestId,
			    .refusal = LaunchAdmissionRefusal::Duplicate,
			    .error = ERROR_ALREADY_EXISTS,
			};
		}
		if (state.queue.size() >= LAUNCH_QUEUE_CAPACITY) {
			return {
			    .accepted = false,
			    .requestId = requestId,
			    .refusal = LaunchAdmissionRefusal::QueueFull,
			    .error = ERROR_BUSY,
			};
		}
		auto request = std::make_shared<LaunchRequest>(
		    requestId,
		    key,
		    std::move(operation),
		    std::move(completion),
		    LaunchDeadline::afterMilliseconds(timeoutMs)
		);
		if (!key.isEmpty()) state.keys.insert(key, requestId);
		state.queue.push_back(std::move(request));
	}
	state.changed.notify_all();
	return {
	    .accepted = true,
	    .requestId = requestId,
	    .refusal = LaunchAdmissionRefusal::None,
	    .error = ERROR_SUCCESS,
	};
}

} // namespace qs::windows
