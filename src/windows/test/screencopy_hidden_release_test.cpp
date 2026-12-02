#include <memory>

#include <qt_windows.h>

#include <QtGui/QGuiApplication>
#include <QtQuick/QQuickRenderControl>
#include <QtQuick/QQuickWindow>
#include <QtQuick/QSGRendererInterface>
#include <QtTest>

#include "../capture.hpp"
#include "../capture_device.hpp"
#include "../capture_format.hpp"
#include "../wayland/screencopy_view.hpp"

using namespace qs::windows::capture;
using qs::wayland::screencopy::ScreencopyView;

namespace {
struct QuickRenderHarness {
	QuickRenderHarness(): window(&this->control) {
		this->window.resize(320, 200);
		this->window.setVisible(true);
		this->control.initialize();
	}

	void render() {
		this->control.polishItems();
		this->control.beginFrame();
		if (this->control.sync()) this->control.render();
		this->control.endFrame();
	}

	QQuickRenderControl control;
	QQuickWindow window;
};
} // namespace

class ScreencopyHiddenReleaseTest: public QObject {
	Q_OBJECT

private slots:
	void hiddenViewDropsFrameButVisibleFreezeSurvives() {
		QQuickWindow window;
		window.resize(320, 200);
		window.show();
		QVERIFY(window.isVisible());

		ScreencopyView view;
		view.setParentItem(window.contentItem());
		QVERIFY(view.isVisible());

		CaptureTarget target;
		target.monitor = reinterpret_cast<HMONITOR>(0x3001);
		CaptureOptions options;
		options.live = false;
		auto* handle = new CaptureHandle(target, options);
		auto frame = std::make_shared<SharedFrame>();
		frame->size = QSize(32, 18);
		handle->setLatestFrameForTesting(frame, 1);
		view.installHandleForTesting(handle);

		QVERIFY(QMetaObject::invokeMethod(&view, "onFrameReady", Qt::DirectConnection));
		QVERIFY(view.hasFrame());
		QVERIFY(!view.wantsFrameForTesting());
		QCOMPARE(handle->latestFrame(), frame);

		// A visible live:false freeze frame is the AreaPicker path. It must not
		// be invalidated merely because capture is no longer active.
		view.syncSessionForTesting();
		QVERIFY(view.hasFrame());
		QCOMPARE(handle->latestFrame(), frame);

		view.setVisible(false);
		QVERIFY(!view.hasFrame());
		QVERIFY(handle->latestFrame() == nullptr);
		QVERIFY(view.wantsFrameForTesting());
	}

	void nodeTextureSurvivesShowAndReleasesThroughHideAndDetach() {
		CaptureDevice device;
		if (!device.ensure()) QSKIP("No Direct3D 11 capture device is available");
		auto first = createSharedFrame(device.d3d().get(), {32, 18}, SDR_FRAME_FORMAT);
		if (!first) QSKIP("Unable to create a shared Direct3D 11 frame");

		QQuickWindow window;
		window.resize(320, 200);
		window.show();
		QVERIFY(QTest::qWaitForWindowExposed(&window, 1000));
		ScreencopyView view;
		view.setParentItem(window.contentItem());
		view.setSize(QSizeF(160, 90));
		CaptureTarget target;
		target.monitor = reinterpret_cast<HMONITOR>(0x3001);
		CaptureOptions options;
		options.live = false;
		auto* handle = new CaptureHandle(target, options);
		handle->setLatestFrameForTesting(first, 1);
		view.installHandleForTesting(handle);
		QVERIFY(QMetaObject::invokeMethod(&view, "onFrameReady", Qt::DirectConnection));

		view.update();
		window.update();
		window.grabWindow();
		QTRY_VERIFY_WITH_TIMEOUT(ScreencopyView::activeRenderImportCountForTesting() == 1, 1500);

		view.setVisible(false);
		window.grabWindow();
		QTRY_VERIFY_WITH_TIMEOUT(ScreencopyView::activeRenderImportCountForTesting() == 0, 1500);
		QVERIFY(view.wantsFrameForTesting());

		view.setVisible(true);
		auto second = createSharedFrame(device.d3d().get(), {32, 18}, SDR_FRAME_FORMAT);
		QVERIFY(second != nullptr);
		handle->setLatestFrameForTesting(second, 2);
		QVERIFY(QMetaObject::invokeMethod(&view, "onFrameReady", Qt::DirectConnection));
		view.update();
		window.update();
		window.grabWindow();
		QTRY_VERIFY_WITH_TIMEOUT(ScreencopyView::activeRenderImportCountForTesting() == 1, 1500);

		view.setParentItem(nullptr);
		window.grabWindow();
		QTRY_VERIFY_WITH_TIMEOUT(ScreencopyView::activeRenderImportCountForTesting() == 0, 1500);
		device.release();
	}

	void hostWindowHideReleaseDestroysNode() {
		CaptureDevice device;
		if (!device.ensure()) QSKIP("No Direct3D 11 capture device is available");
		auto frame = createSharedFrame(device.d3d().get(), {32, 18}, SDR_FRAME_FORMAT);
		if (!frame) QSKIP("Unable to create a shared Direct3D 11 frame");

		QQuickWindow window;
		window.resize(320, 200);
		window.setPersistentSceneGraph(false);
		window.setPersistentGraphics(false);
		window.show();
		QVERIFY(QTest::qWaitForWindowExposed(&window, 1000));
		ScreencopyView view;
		view.setParentItem(window.contentItem());
		view.setSize(QSizeF(160, 90));
		CaptureTarget target;
		target.monitor = reinterpret_cast<HMONITOR>(0x3001);
		CaptureOptions options;
		options.live = false;
		auto* handle = new CaptureHandle(target, options);
		handle->setLatestFrameForTesting(frame, 1);
		view.installHandleForTesting(handle);
		QVERIFY(QMetaObject::invokeMethod(&view, "onFrameReady", Qt::DirectConnection));

		view.update();
		window.update();
		window.grabWindow();
		QTRY_VERIFY_WITH_TIMEOUT(ScreencopyView::activeRenderImportCountForTesting() == 1, 1500);

		window.hide();
		window.releaseResources();
		QTRY_VERIFY_WITH_TIMEOUT(ScreencopyView::activeRenderImportCountForTesting() == 0, 1500);
		device.release();
	}
};

int main(int argc, char** argv) {
	qputenv("QT_QPA_PLATFORM", "windows");
	qputenv("QSG_RHI_BACKEND", "d3d11");
	QQuickWindow::setGraphicsApi(QSGRendererInterface::Direct3D11);
	QGuiApplication app(argc, argv);
	ScreencopyHiddenReleaseTest test;
	return QTest::qExec(&test, argc, argv);
}

#include "screencopy_hidden_release_test.moc"
