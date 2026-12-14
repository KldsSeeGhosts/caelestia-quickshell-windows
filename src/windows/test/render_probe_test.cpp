#include <qtest.h>

#include "../render_probe.hpp"

class RenderProbeTest: public QObject {
	Q_OBJECT;

private slots:
	void staticWindow() {
		auto probe = qs::windows::RenderProbe();
		auto window = QQuickWindow();
		window.resize(100, 100);
		QVERIFY(!probe.sample());
		window.show();
		QTRY_VERIFY(window.isExposed());
		const auto first = probe.sample();
		QVERIFY(first);
		QCOMPARE(probe.sample(), first);
		QTRY_VERIFY(probe.sample() != first);
		const auto second = probe.sample();
		QTRY_VERIFY(probe.sample() != second);
		window.hide();
		QVERIFY(!probe.sample());
	}
};

QTEST_MAIN(RenderProbeTest)
#include "render_probe_test.moc"
