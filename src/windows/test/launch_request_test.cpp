#include <atomic>
#include <memory>

#include <qcoreapplication.h>
#include <qlist.h>
#include <qmutex.h>
#include <qtest.h>
#include <qwaitcondition.h>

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

	bool waitFor(quint64 requestId, LaunchCompletion& completion, int timeoutMs = 3000) {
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
};


process::LaunchResult startedResult() {
	return {.status = process::LaunchStatus::Started, .error = ERROR_SUCCESS};
}

} // namespace

class LaunchRequestTest: public QObject {
	Q_OBJECT

private slots:
	void blockedWorkersDoNotStarveLaterRequests() {
		EventHandle firstGate;
		EventHandle secondGate;
		std::atomic<int> started {0};
		std::atomic<int> thirdStarted {0};
		CompletionCapture capture;

		const auto blocking = [&](const LaunchDeadline&) {
			++started;
			WaitForSingleObject(firstGate.get(), INFINITE);
			return startedResult();
		};
		const auto first = submitLaunchRequest(QStringLiteral("test-first"), blocking, capture.callback(), 400);
		const auto second = submitLaunchRequest(
		    QStringLiteral("test-second"),
		    [&](const LaunchDeadline&) {
			    ++started;
			    WaitForSingleObject(secondGate.get(), INFINITE);
			    return startedResult();
		    },
		    capture.callback(),
		    400
		);
		QVERIFY(first.accepted);
		QVERIFY(second.accepted);
		QTRY_VERIFY_WITH_TIMEOUT(started.load() == 2, 2000);

		const auto third = submitLaunchRequest(
		    QStringLiteral("test-third"),
		    [&](const LaunchDeadline&) {
			    ++thirdStarted;
			    return startedResult();
		    },
		    capture.callback(),
		    150
		);
		QVERIFY(third.accepted);

		LaunchCompletion thirdCompletion;
		QVERIFY(capture.waitFor(third.requestId, thirdCompletion));
		QCOMPARE(thirdCompletion.outcome, LaunchOutcome::TimedOut);
		QCOMPARE(thirdStarted.load(), 0);

		Sleep(450);
		firstGate.set();
		secondGate.set();
		LaunchCompletion firstCompletion;
		LaunchCompletion secondCompletion;
		QVERIFY(capture.waitFor(first.requestId, firstCompletion));
		QVERIFY(capture.waitFor(second.requestId, secondCompletion));
		QCOMPARE(firstCompletion.outcome, LaunchOutcome::OutcomeUnknown);
		QCOMPARE(secondCompletion.outcome, LaunchOutcome::OutcomeUnknown);

		std::atomic<int> fourthStarted {0};
		const auto fourth = submitLaunchRequest(
		    QStringLiteral("test-fourth"),
		    [&](const LaunchDeadline&) {
			    ++fourthStarted;
			    return startedResult();
		    },
		    capture.callback(),
		    2000
		);
		QVERIFY(fourth.accepted);
		LaunchCompletion fourthCompletion;
		QVERIFY(capture.waitFor(fourth.requestId, fourthCompletion));
		QCOMPARE(fourthCompletion.outcome, LaunchOutcome::Started);
		QCOMPARE(fourthStarted.load(), 1);
	}

	void duplicatesAndCapacityAreRefused() {
		EventHandle firstGate;
		EventHandle secondGate;
		std::atomic<int> started {0};
		const auto blocking = [&](HANDLE gate) {
			return [&, gate](const LaunchDeadline&) {
				++started;
				WaitForSingleObject(gate, INFINITE);
				return startedResult();
			};
		};
		const auto first = submitLaunchRequest(QStringLiteral("dedupe-target"), blocking(firstGate.get()), {}, 1500);
		const auto second = submitLaunchRequest(QStringLiteral("capacity-second"), blocking(secondGate.get()), {}, 1500);
		QVERIFY(first.accepted);
		QVERIFY(second.accepted);
		QTRY_VERIFY_WITH_TIMEOUT(started.load() == 2, 2000);

		const auto duplicate = submitLaunchRequest(QStringLiteral("dedupe-target"), blocking(firstGate.get()), {}, 1500);
		QVERIFY(!duplicate.accepted);
		QCOMPARE(duplicate.refusal, LaunchAdmissionRefusal::Duplicate);

		int acceptedQueued = 0;
		for (int i = 0; i < static_cast<int>(LAUNCH_QUEUE_CAPACITY); ++i) {
			const auto admission = submitLaunchRequest(
			    QStringLiteral("capacity-queued-%1").arg(i), blocking(firstGate.get()), {}, 1500
			);
			if (admission.accepted) ++acceptedQueued;
		}
		QCOMPARE(acceptedQueued, static_cast<int>(LAUNCH_QUEUE_CAPACITY));
		const auto overflow = submitLaunchRequest(QStringLiteral("capacity-overflow"), blocking(firstGate.get()), {}, 1500);
		QVERIFY(!overflow.accepted);
		QCOMPARE(overflow.refusal, LaunchAdmissionRefusal::QueueFull);

		firstGate.set();
		secondGate.set();
		QTRY_VERIFY_WITH_TIMEOUT(started.load() >= 4, 3000);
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
