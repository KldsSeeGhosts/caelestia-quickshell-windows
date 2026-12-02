#include <memory>

#include <qt_windows.h>

#include <QtGui/QGuiApplication>
#include <QtQuick/QQuickWindow>
#include <QtTest>

#include "../capture.hpp"
#include "../wayland/screencopy_view.hpp"

using namespace qs::windows::capture;
using qs::wayland::screencopy::ScreencopyView;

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
};

int main(int argc, char** argv) {
	QGuiApplication app(argc, argv);
	ScreencopyHiddenReleaseTest test;
	return QTest::qExec(&test, argc, argv);
}

#include "screencopy_hidden_release_test.moc"
