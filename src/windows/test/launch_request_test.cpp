#include <atomic>
#include <memory>

#include <qcoreapplication.h>
#include <qlist.h>
#include <qmutex.h>
#include <qprocess.h>
#include <qtest.h>
#include <qvector.h>
#include <qwaitcondition.h>

#include <qt_windows.h>

#include "../core/common.hpp"
#include "../launch_request.hpp"

using namespace qs::windows;

namespace {

constexpr auto BLOCKING_CHILD_ARG = "--launch-blocking-child";
constexpr auto EXIT_CHILD_ARG = "--launch-exit-child";

class EventHandle {
public:
	EventHandle(): handle(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
	~EventHandle() {
		if (this->handle != nullptr) CloseHandle(this->handle);
	}
	EventHandle(const EventHandle&) = delete;
	EventHandle& operator=(const EventHandle&) = delete;

	void set() const { SetEvent(this->handle); }
	[[nodiscard]] HANDLE get() const { return this->handle; }

private:
	HANDLE handle;
};

struct CompletionCapture {
	QMutex mutex;
	QWaitCondition condition;
	QList<LaunchCompletion> completions;

	LaunchCompletionCallback callback() {
		return [this](const LaunchCompletion& completion) {
			QMutexLocker lock(&this->mutex);
			this->completions.append(completion);
			this->condition.wakeAll();
		};
	}

	bool waitFor(quint64 requestId, LaunchCompletion& completion, int timeoutMs = 5000) {
		QMutexLocker lock(&this->mutex);
		const auto deadline = QDeadlineTimer(timeoutMs);
		for (;;) {
			for (const auto& item: this->completions) {
				if (item.requestId == requestId) {
					completion = item;
					return true;
				}
			}
			if (!this->condition.wait(&this->mutex, deadline)) return false;
		}
	}

	int countFor(quint64 requestId) {
		QMutexLocker lock(&this->mutex);
		auto count = 0;
		for (const auto& item: this->completions) {
			if (item.requestId == requestId) ++count;
		}
		return count;
	}
};

struct BlockingChildRecord {
	DWORD processId = 0;
	bool terminationSucceeded = false;
	bool reapSucceeded = false;
};

process::LaunchResult startedResult() {
	return {.status = process::LaunchStatus::Started, .error = ERROR_SUCCESS};
}

process::LaunchResult resultForIsolatedChild(const process::detail::IsolatedProcessResult& isolated) {
	if (isolated.outcome == process::detail::IsolatedProcessOutcome::Exited) return startedResult();
	if (isolated.outcome == process::detail::IsolatedProcessOutcome::Failed && isolated.processId == 0) {
		return process::detail::launchResultForError(isolated.error);
	}
	return {.status = process::LaunchStatus::Indeterminate, .error = isolated.error};
}

process::LaunchResult runExitChild(const LaunchDeadline& deadline, const QString& executable) {
	auto environment = process::cleanEnvironmentBlock();
	const auto isolated = process::detail::runIsolatedLaunchProcess(
	    executable,
	    {QString::fromLatin1(EXIT_CHILD_ARG)},
	    environment,
	    deadline
	);
	if (isolated.outcome == process::detail::IsolatedProcessOutcome::Exited) {
		if (isolated.exitCode == 42) return startedResult();
		return {.status = process::LaunchStatus::Indeterminate, .error = DWORD(ERROR_GEN_FAILURE)};
	}
	return resultForIsolatedChild(isolated);
}

} // namespace

class LaunchRequestTest: public QObject {
	Q_OBJECT

private:
	QProcessEnvironment savedEnvironment;

private slots:
	void initTestCase() {
		this->savedEnvironment = qs::Common::INITIAL_ENVIRONMENT;
		qs::Common::INITIAL_ENVIRONMENT = QProcessEnvironment::systemEnvironment();
	}

	void cleanupTestCase() { qs::Common::INITIAL_ENVIRONMENT = this->savedEnvironment; }
	void blockedWorkersDoNotStarveLaterRequests() {
		const auto executable = QCoreApplication::applicationFilePath();
		const auto firstKey = QStringLiteral("test-starvation-first");
		std::atomic<int> blockingStarted {0};
		std::atomic<int> thirdStarted {0};
		std::atomic<int> reuseStarted {0};
		QMutex recordsMutex;
		QVector<BlockingChildRecord> records;
		CompletionCapture capture;

		const auto blocking = [&](const LaunchDeadline& deadline) {
			++blockingStarted;
			auto environment = process::cleanEnvironmentBlock();
			const auto isolated = process::detail::runIsolatedLaunchProcess(
			    executable,
			    {QString::fromLatin1(BLOCKING_CHILD_ARG)},
			    environment,
			    deadline
			);
			if (isolated.processId != 0) {
				QMutexLocker lock(&recordsMutex);
				records.append({
				    .processId = isolated.processId,
				    .terminationSucceeded = isolated.terminationSucceeded,
				    .reapSucceeded = isolated.reapSucceeded,
				});
			}
			return resultForIsolatedChild(isolated);
		};

		const auto first = submitLaunchRequest(firstKey, blocking, capture.callback(), 500);
		const auto second = submitLaunchRequest(QStringLiteral("test-starvation-second"), blocking, capture.callback(), 500);
		QVERIFY(first.accepted);
		QVERIFY(second.accepted);
		QTRY_VERIFY_WITH_TIMEOUT(blockingStarted.load() == 2, 2000);

		const auto third = submitLaunchRequest(
		    QStringLiteral("test-starvation-third"),
		    [&](const LaunchDeadline& deadline) {
			    ++thirdStarted;
			    return runExitChild(deadline, executable);
		    },
		    capture.callback(),
		    4000
		);
		QVERIFY(third.accepted);

		LaunchCompletion thirdCompletion;
		QVERIFY(capture.waitFor(third.requestId, thirdCompletion));
		QCOMPARE(thirdCompletion.outcome, LaunchOutcome::Started);
		QCOMPARE(thirdStarted.load(), 1);

		LaunchCompletion firstCompletion;
		LaunchCompletion secondCompletion;
		QVERIFY(capture.waitFor(first.requestId, firstCompletion));
		QVERIFY(capture.waitFor(second.requestId, secondCompletion));
		QCOMPARE(firstCompletion.outcome, LaunchOutcome::OutcomeUnknown);
		QCOMPARE(secondCompletion.outcome, LaunchOutcome::OutcomeUnknown);

		QCOMPARE(records.size(), 2);
		for (const auto& record: records) {
			QVERIFY(record.processId != 0);
			QVERIFY(record.terminationSucceeded);
			QVERIFY(record.reapSucceeded);
		}

		const auto reused = submitLaunchRequest(
		    firstKey,
		    [&](const LaunchDeadline& deadline) {
			    ++reuseStarted;
			    return runExitChild(deadline, executable);
		    },
		    capture.callback(),
		    2000
		);
		QVERIFY(reused.accepted);
		LaunchCompletion reusedCompletion;
		QVERIFY(capture.waitFor(reused.requestId, reusedCompletion));
		QCOMPARE(reusedCompletion.outcome, LaunchOutcome::Started);
		QCOMPARE(reuseStarted.load(), 1);

		for (const auto requestId: {first.requestId, second.requestId, third.requestId, reused.requestId}) {
			QCOMPARE(capture.countFor(requestId), 1);
		}
	}

	void elevationHandoffRunsOffTheGeneralWorkers() {
		std::atomic<int> calls {0};
		std::atomic<bool> sawElevationContext {false};
		CompletionCapture capture;
		const auto admission = submitLaunchRequest(
		    QStringLiteral("test-elevation-handoff"),
		    [&](const LaunchDeadline& deadline) {
			    ++calls;
			    if (deadline.executionContext() == LaunchExecutionContext::GeneralWorker) {
				    return process::LaunchResult {
				        .status = process::LaunchStatus::ElevationRequired,
				        .error = ERROR_ELEVATION_REQUIRED,
				    };
			    }
			    if (deadline.executionContext() == LaunchExecutionContext::ElevationWorker) {
				    sawElevationContext = true;
			    }
			    return startedResult();
		    },
		    capture.callback(),
		    2000
		);
		QVERIFY(admission.accepted);

		LaunchCompletion completion;
		QVERIFY(capture.waitFor(admission.requestId, completion));
		QCOMPARE(completion.outcome, LaunchOutcome::Started);
		QCOMPARE(calls.load(), 2);
		QVERIFY(sawElevationContext.load());
		QCOMPARE(capture.countFor(admission.requestId), 1);
	}

	void duplicatesAndCapacityAreRefused() {
		EventHandle firstGate;
		EventHandle secondGate;
		std::atomic<int> started {0};
		CompletionCapture capture;
		const auto blocking = [&](HANDLE gate) {
			return [&, gate](const LaunchDeadline&) {
				++started;
				WaitForSingleObject(gate, INFINITE);
				return startedResult();
			};
		};
		const auto first = submitLaunchRequest(
		    QStringLiteral("dedupe-target"), blocking(firstGate.get()), capture.callback(), 5000
		);
		const auto second = submitLaunchRequest(
		    QStringLiteral("capacity-second"), blocking(secondGate.get()), capture.callback(), 5000
		);
		QVERIFY(first.accepted);
		QVERIFY(second.accepted);
		QTRY_VERIFY_WITH_TIMEOUT(started.load() == 2, 2000);

		const auto duplicate = submitLaunchRequest(
		    QStringLiteral("dedupe-target"), blocking(firstGate.get()), capture.callback(), 5000
		);
		QVERIFY(!duplicate.accepted);
		QCOMPARE(duplicate.refusal, LaunchAdmissionRefusal::Duplicate);

		QList<quint64> acceptedIds {first.requestId, second.requestId};
		auto acceptedQueued = 0;
		for (int i = 0; i < static_cast<int>(LAUNCH_QUEUE_CAPACITY); ++i) {
			const auto admission = submitLaunchRequest(
			    QStringLiteral("capacity-queued-%1").arg(i), blocking(firstGate.get()), capture.callback(), 5000
			);
			if (admission.accepted) {
				++acceptedQueued;
				acceptedIds.append(admission.requestId);
			}
		}
		QCOMPARE(acceptedQueued, static_cast<int>(LAUNCH_QUEUE_CAPACITY));
		const auto overflow = submitLaunchRequest(
		    QStringLiteral("capacity-overflow"), blocking(firstGate.get()), capture.callback(), 5000
		);
		QVERIFY(!overflow.accepted);
		QCOMPARE(overflow.refusal, LaunchAdmissionRefusal::QueueFull);

		firstGate.set();
		secondGate.set();
		for (const auto requestId: acceptedIds) {
			LaunchCompletion completion;
			QVERIFY(capture.waitFor(requestId, completion));
			QCOMPARE(completion.outcome, LaunchOutcome::Started);
			QCOMPARE(capture.countFor(requestId), 1);
		}
		QCOMPARE(started.load(), acceptedIds.size());
		QCOMPARE(capture.countFor(duplicate.requestId), 0);
		QCOMPARE(capture.countFor(overflow.requestId), 0);
	}

	void isolatedProcessTimesOutAndTerminatesChild() {
		const auto blocker = QCoreApplication::applicationDirPath() + QStringLiteral("/portable_clipboard.exe");
		auto environment = process::cleanEnvironmentBlock();
		const auto timeout = LaunchDeadline::afterMilliseconds(250);
		const auto blocked = process::detail::runIsolatedLaunchProcess(
		    blocker,
		    {QStringLiteral("--suite"), QStringLiteral("launcher_exit"), QStringLiteral("--global-blocked")},
		    environment,
		    timeout
		);
		QCOMPARE(blocked.outcome, process::detail::IsolatedProcessOutcome::TimedOut);
		QVERIFY(blocked.processId != 0);
		QVERIFY(blocked.terminationSucceeded);
		QVERIFY(blocked.reapSucceeded);

		const auto cmd = QString::fromLocal8Bit(qgetenv("SystemRoot")) + QStringLiteral("\\System32\\cmd.exe");
		auto successEnvironment = process::cleanEnvironmentBlock();
		const auto successDeadline = LaunchDeadline::afterMilliseconds(3000);
		const auto exited = process::detail::runIsolatedLaunchProcess(
		    cmd,
		    {QStringLiteral("/c"), QStringLiteral("exit"), QStringLiteral("42")},
		    successEnvironment,
		    successDeadline
		);
		QCOMPARE(exited.outcome, process::detail::IsolatedProcessOutcome::Exited);
		QCOMPARE(exited.exitCode, DWORD(42));
	}

	void expiredDeadlineDoesNotStartChild() {
		const auto cmd = QString::fromLocal8Bit(qgetenv("SystemRoot")) + QStringLiteral("\\System32\\cmd.exe");
		auto environment = process::cleanEnvironmentBlock();
		const auto expired = LaunchDeadline::afterMilliseconds(0);
		const auto result = process::detail::runIsolatedLaunchProcess(
		    cmd, {QStringLiteral("/c"), QStringLiteral("exit"), QStringLiteral("42")}, environment, expired
		);
		QCOMPARE(result.outcome, process::detail::IsolatedProcessOutcome::NotStarted);
		QCOMPARE(result.processId, DWORD(0));
	}
};

int main(int argc, char** argv) {
	if (argc >= 2 && qstrcmp(argv[1], BLOCKING_CHILD_ARG) == 0) {
		for (;;) Sleep(1000);
	}
	if (argc >= 2 && qstrcmp(argv[1], EXIT_CHILD_ARG) == 0) return 42;

	QCoreApplication app(argc, argv);
	LaunchRequestTest test;
	return QTest::qExec(&test, argc, argv);
}

#include "launch_request_test.moc"
