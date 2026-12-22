#include <memory>

#include <qt_windows.h>

#include <QtGui/QGuiApplication>
#include <QtQuick/QQuickRenderControl>
#include <QtQuick/QQuickWindow>
#include <QtQuick/QSGRendererInterface>
#include <QtQuick/QSGSimpleTextureNode>
#include <QtTest>
#include <rhi/qrhi.h>

#include "../capture.hpp"
#include "../capture_device.hpp"
#include "../capture_format.hpp"
#include "../wayland/screencopy_view.hpp"
#include "../wayland/toplevel.hpp"
#include "../window_tracker.hpp"

using namespace qs::windows::capture;
using qs::wayland::screencopy::ScreencopyView;

namespace {
struct QuickRenderHarness {
	QuickRenderHarness(): window(&this->control) {
		this->window.resize(320, 200);
		this->initialized = this->control.initialize();
		this->window.setVisible(true);
	}

	[[nodiscard]] bool hasD3d11() const {
		return this->initialized && this->control.rhi() != nullptr
		    && this->control.rhi()->backend() == QRhi::D3D11;
	}

	void render() {
		this->control.polishItems();
		this->control.beginFrame();
		if (this->control.sync()) this->control.render();
		this->control.endFrame();
	}

	bool initialized = false;
	QQuickRenderControl control;
	QQuickWindow window;
};

class ProbeScreencopyView: public ScreencopyView {
public:
	using ScreencopyView::ScreencopyView;

	QSGTexture* texture = nullptr;
	QSize textureSize;

protected:
	QSGNode* updatePaintNode(QSGNode* oldNode, UpdatePaintNodeData* data) override {
		auto* node = ScreencopyView::updatePaintNode(oldNode, data);
		auto* textureNode = static_cast<QSGSimpleTextureNode*>(node);
		auto* texture = textureNode == nullptr ? nullptr : textureNode->texture();
		this->texture = texture;
		this->textureSize = texture == nullptr ? QSize() : texture->textureSize();
		return node;
	}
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

	// Capture stops as soon as the captured window closes, before its Toplevel is
	// deleted. The view must still notice the deletion: a stale captureSource is
	// dereferenced by the next setCaptureSource().
	void stoppedCaptureStillForgetsDestroyedToplevel() {
		// No tracker: the real one would install WinEvent hooks.
		auto* window = qs::windows::TrackedWindow::createForTest(nullptr, nullptr);
		auto* source = new qs::wayland::toplevel::Toplevel(window, nullptr);

		ScreencopyView view;
		view.setCaptureSource(source);
		view.installHandleForTesting(new CaptureHandle(CaptureTarget {}, CaptureOptions {}));

		QVERIFY(QMetaObject::invokeMethod(&view, "onCaptureStopped", Qt::DirectConnection, Q_ARG(bool, false)));
		QCOMPARE(view.captureSource(), source);

		delete source;
		QVERIFY(view.captureSource() == nullptr);
		view.setCaptureSource(nullptr);

		delete window;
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

	void failedReplacementRetriesOnNextSyncOfSameFrame() {
		CaptureDevice device;
		if (!device.ensure()) QSKIP("No Direct3D 11 capture device is available");
		auto first = createSharedFrame(device.d3d().get(), {32, 18}, SDR_FRAME_FORMAT);
		auto second = createSharedFrame(device.d3d().get(), {64, 36}, SDR_FRAME_FORMAT);
		if (!first || !second) QSKIP("Unable to create shared Direct3D 11 frames");

		QuickRenderHarness harness;
		if (!harness.hasD3d11()) QSKIP("No Direct3D 11 scene graph is available");

		ProbeScreencopyView view;
		view.setParentItem(harness.window.contentItem());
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
		harness.render();
		auto* firstTexture = view.texture;
		QVERIFY(firstTexture != nullptr);
		QCOMPARE(view.textureSize, QSize(32, 18));

		second->format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		handle->setLatestFrameForTesting(second, 2);
		QVERIFY(QMetaObject::invokeMethod(&view, "onFrameReady", Qt::DirectConnection));
		view.update();
		harness.render();
		QCOMPARE(view.texture, firstTexture);
		QCOMPARE(view.textureSize, QSize(32, 18));

		second->format = SDR_FRAME_FORMAT.dxgi;
		view.update();
		harness.render();
		QVERIFY(view.texture != nullptr);
		QVERIFY(view.texture != firstTexture);
		QCOMPARE(view.textureSize, QSize(64, 36));
		QCOMPARE(ScreencopyView::activeRenderImportCountForTesting(), 1);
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
