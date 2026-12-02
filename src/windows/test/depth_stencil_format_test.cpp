#include <QtGui/QGuiApplication>
#include <QtQuick/QQuickWindow>
#include <QtTest>

#include "../../window/proxywindow.hpp"

class DepthStencilFormatTest: public QObject {
	Q_OBJECT

private slots:
	void disabledBeforeCreationRequestsNoDepthOrStencil() {
		ProxyWindowBase window;
		QVERIFY(window.depthStencilEnabled());
		window.setVisible(false);
		window.setDepthStencilEnabled(false);
		QVERIFY(!window.depthStencilEnabled());

		window.createWindow();
		QVERIFY(window.backingWindow() != nullptr);
		const auto format = window.backingWindow()->requestedFormat();
		QCOMPARE(format.depthBufferSize(), 0);
		QCOMPARE(format.stencilBufferSize(), 0);
	}
};

int main(int argc, char** argv) {
	QGuiApplication app(argc, argv);
	DepthStencilFormatTest test;
	return QTest::qExec(&test, argc, argv);
}

#include "depth_stencil_format_test.moc"
