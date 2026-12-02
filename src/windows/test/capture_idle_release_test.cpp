// CaptureWorker idle release with an injected device factory. The timer seam
// keeps the fixture at milliseconds instead of the production 20 second idle delay.

#include <atomic>
#include <type_traits>
#include <utility>

#include <QtTest>

#include "capture_device.hpp"

#include "../capture.cpp"

using namespace qs::windows::capture;

namespace {
struct FactoryState {
	int calls = 0;
};

FactoryState* factoryState = nullptr;

HRESULT countingFactory(CaptureDeviceParts* parts) {
	++factoryState->calls;
	return createCaptureDevice(parts);
}

HRESULT noRemoval(ID3D11Device*) { return S_OK; }

template <typename F>
auto invokeOnCaptureWorker(CaptureWorker* worker, F&& function) -> decltype(function()) {
	using Result = decltype(function());
	if constexpr (std::is_void_v<Result>) {
		QMetaObject::invokeMethod(worker, std::forward<F>(function), Qt::BlockingQueuedConnection);
	} else {
		Result result {};
		QMetaObject::invokeMethod(
		    worker,
		    [&] { result = function(); },
		    Qt::BlockingQueuedConnection
		);
		return result;
	}
}

bool captureDevicePresent(CaptureWorker* worker) {
	return invokeOnCaptureWorker(worker, [worker] { return worker->device().get() != nullptr; });
}
} // namespace

class CaptureIdleReleaseTest: public QObject {
	Q_OBJECT

private slots:
	void idleDeviceIsReleasedAndRecreated() {
		idleReleaseDelayOverride() = 10;
		FactoryState state;
		factoryState = &state;
		CaptureDevice::Source source;
		source.create = countingFactory;
		source.removedReason = noRemoval;

		CaptureWorker worker(source);
		if (!worker.prepareDevice()) QSKIP("No Direct3D 11 capture device is available");
		QCOMPARE(state.calls, 1);
		QVERIFY(worker.device().get() != nullptr);

		worker.scheduleIdleRelease();
		QVERIFY(worker.idleReleaseTimerActiveForTesting());
		worker.noteSessionStarted();
		QVERIFY(!worker.idleReleaseTimerActiveForTesting());
		QTest::qWait(35);
		QVERIFY(worker.device().get() != nullptr);

		worker.noteSessionStopped();
		QVERIFY(worker.idleReleaseTimerActiveForTesting());
		QTRY_VERIFY_WITH_TIMEOUT(worker.device().get() == nullptr, 1000);
		QCOMPARE(state.calls, 1);

		QVERIFY(worker.prepareDevice());
		QCOMPARE(state.calls, 2);
		QVERIFY(worker.device().get() != nullptr);

		worker.scheduleIdleRelease();
		QVERIFY(worker.idleReleaseTimerActiveForTesting());
		worker.noteMonitorGrabStarted();
		QVERIFY(!worker.idleReleaseTimerActiveForTesting());
		QTest::qWait(35);
		QVERIFY(worker.device().get() != nullptr);
		worker.noteMonitorGrabFinished();
		QVERIFY(worker.idleReleaseTimerActiveForTesting());
		QTRY_VERIFY_WITH_TIMEOUT(worker.device().get() == nullptr, 1000);

		QVERIFY(worker.prepareDevice());
		QCOMPARE(state.calls, 3);
		factoryState = nullptr;
	}

	void failedSessionStartAfterIdleReleaseReleasesDeviceAgain() {
		idleReleaseDelayOverride() = 30;
		auto* captureThread = CaptureThread::instance();
		auto* worker = captureThread->worker();

		auto ready = false;
		QElapsedTimer wait;
		wait.start();
		while (!ready && wait.elapsed() < 2000) {
			ready = invokeOnCaptureWorker(worker, [worker] { return worker->ready(); });
			if (!ready) QTest::qWait(10);
		}
		if (!ready) QSKIP("Windows.Graphics.Capture is not available on this system");

		QTRY_VERIFY_WITH_TIMEOUT(!captureDevicePresent(worker), 1000);

		auto core = std::make_shared<SessionCore>();
		core->target.monitor = reinterpret_cast<HMONITOR>(static_cast<LONG_PTR>(-12345)); // NOLINT
		auto* session = new CaptureSession(core);
		session->moveToThread(captureThread->thread());

		auto startReturned = std::make_shared<std::atomic<bool>>(false);
		auto timerArmed = std::make_shared<std::atomic<bool>>(false);
		QMetaObject::invokeMethod(session, &CaptureSession::start, Qt::QueuedConnection);
		QMetaObject::invokeMethod(
		    worker,
		    [worker, startReturned, timerArmed] {
			    timerArmed->store(worker->idleReleaseTimerActiveForTesting());
			    startReturned->store(true);
		    },
		    Qt::QueuedConnection
		);
		QTRY_VERIFY_WITH_TIMEOUT(startReturned->load(), 1000);

		QTRY_VERIFY_WITH_TIMEOUT(timerArmed->load(), 250);
		QTRY_VERIFY_WITH_TIMEOUT(!captureDevicePresent(worker), 1000);
		session->deleteLater();
	}
};

QTEST_GUILESS_MAIN(CaptureIdleReleaseTest)
#include "capture_idle_release_test.moc"
