// CaptureWorker idle release with an injected device factory. The timer seam
// keeps the fixture at milliseconds instead of the production 20 second idle delay.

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
} // namespace

class CaptureIdleReleaseTest: public QObject {
	Q_OBJECT

private slots:
	void idleDeviceIsReleasedAndRecreated() {
		FactoryState state;
		factoryState = &state;
		CaptureDevice::Source source;
		source.create = countingFactory;
		source.removedReason = noRemoval;

		CaptureWorker worker(source);
		worker.setIdleReleaseDelayMsForTesting(10);
		if (!worker.prepareDevice()) QSKIP("No Direct3D 11 capture device is available");
		QCOMPARE(state.calls, 1);
		QVERIFY(worker.device().get() != nullptr);

		worker.noteSessionStarted();
		QTest::qWait(35);
		QVERIFY(worker.device().get() != nullptr);

		worker.noteSessionStopped();
		QTRY_VERIFY_WITH_TIMEOUT(worker.device().get() == nullptr, 1000);
		QCOMPARE(state.calls, 1);

		QVERIFY(worker.prepareDevice());
		QCOMPARE(state.calls, 2);
		QVERIFY(worker.device().get() != nullptr);

		worker.noteMonitorGrabStarted();
		QTest::qWait(35);
		QVERIFY(worker.device().get() != nullptr);
		worker.noteMonitorGrabFinished();
		QTRY_VERIFY_WITH_TIMEOUT(worker.device().get() == nullptr, 1000);

		QVERIFY(worker.prepareDevice());
		QCOMPARE(state.calls, 3);
		factoryState = nullptr;
	}
};

QTEST_GUILESS_MAIN(CaptureIdleReleaseTest)
#include "capture_idle_release_test.moc"
