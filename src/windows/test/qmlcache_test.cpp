#include <memory>
#include <vector>

#include <qdir.h>
#include <qendian.h>
#include <qfile.h>
#include <qloggingcategory.h>
#include <qprocess.h>
#include <qqmlcomponent.h>
#include <qqmlengine.h>
#include <qstringlist.h>
#include <qtemporarydir.h>
#include <qtest.h>

#include "../../core/qmlcache.hpp"
#include "../../core/qsintercept.hpp"

namespace {
// Bundle layout, see tools/qmlcache-bundle.py: a 48 byte header, then 32 byte entries.
constexpr qsizetype QT_VERSION_OFFSET = 16;
constexpr qsizetype FIRST_UNIT_OFFSET = 48 + 8;
constexpr qsizetype FIRST_UNIT_SIZE = 48 + 12;
constexpr qsizetype UNIT_VERSION = 8;

QStringList gMessages;                // NOLINT
QtMessageHandler gPrevious = nullptr; // NOLINT

void capture(QtMsgType type, const QMessageLogContext& context, const QString& message) {
	if (qstrcmp(context.category, "quickshell.qmlcache") == 0) gMessages.append(message);
	else gPrevious(type, context, message);
}

bool write(const QString& path, const QByteArray& data) {
	QFile file(path);
	return file.open(QFile::WriteOnly) && file.write(data) == data.size();
}

QByteArray read(const QString& path) {
	QFile file(path);
	return file.open(QFile::ReadOnly) ? file.readAll() : QByteArray();
}

qsizetype field(const QByteArray& data, qsizetype offset) {
	return qFromLittleEndian<quint32>(data.constData() + offset);
}

bool sawMessage(const char* text) { return !gMessages.filter(QLatin1StringView(text)).isEmpty(); }
} // namespace

class TestQmlCache: public QObject {
	Q_OBJECT;

private slots:
	void initTestCase() {
		QVERIFY(this->config.isValid());
		QVERIFY(write(this->path("Main.qml"), MAIN));
		QVERIFY(write(this->path("logic.js"), "function value() { return 1; }\n"));

		QProcess generator;
		generator.start(
		    QStringLiteral(QS_TEST_PYTHON),
		    {"-I", "-B", QS_TEST_GENERATOR, this->config.path(), "--qmlcachegen", QS_TEST_QMLCACHEGEN}
		);
		QVERIFY(generator.waitForFinished(60000));
		QVERIFY2(generator.exitCode() == 0, generator.readAllStandardError().constData());
		this->bundle = read(this->path(".qmlcache/bundle.bin"));
		QVERIFY(field(this->bundle, FIRST_UNIT_SIZE) > 216);

		QLoggingCategory::setFilterRules("quickshell.qmlcache.debug=true");
		gPrevious = qInstallMessageHandler(&capture);
	}

	void cleanupTestCase() { qInstallMessageHandler(gPrevious); }

	void loadsGeneratedUnits() {
		QCOMPARE(this->load(this->bundle, MAIN), 1);
		QVERIFY(sawMessage("Using cached unit for \"Main.qml\""));
		QVERIFY(sawMessage("Using cached unit for \"logic.js\""));
	}

	void editedSourceWins() {
		QCOMPARE(this->load(this->bundle, QByteArray(MAIN).replace("Logic.value()", "2")), 2);
		QVERIFY(sawMessage("Cached unit is stale for \"Main.qml\""));
		QVERIFY(!sawMessage("Using cached unit for \"Main.qml\""));
	}

	void damagedBundleFallsBack_data() {
		QTest::addColumn<QByteArray>("data");
		const auto unit = field(this->bundle, FIRST_UNIT_OFFSET);
		const auto size = field(this->bundle, FIRST_UNIT_SIZE);
		auto changed = [this](qsizetype offset) {
			auto data = this->bundle;
			data[offset] = static_cast<char>(data[offset] ^ 0x01);
			return data;
		};

		QTest::newRow("empty") << QByteArray();
		QTest::newRow("header only") << this->bundle.first(48);
		QTest::newRow("truncated") << this->bundle.first(unit + size / 2);
		QTest::newRow("bad magic") << changed(0);
		QTest::newRow("other Qt") << changed(QT_VERSION_OFFSET);
		QTest::newRow("other unit version") << changed(unit + UNIT_VERSION);
		QTest::newRow("unit table") << changed(unit + 84);
		QTest::newRow("unit body") << changed(unit + size / 2);
		QTest::newRow("unit end") << changed(unit + size - 1);
	}

	void damagedBundleFallsBack() {
		QFETCH(QByteArray, data);
		QCOMPARE(this->load(data, MAIN), 1);
		QVERIFY(sawMessage("Ignoring QML bundle"));
		QVERIFY(!sawMessage("Using cached unit"));
	}

private:
	static constexpr auto MAIN = "import QtQml\nimport \"logic.js\" as Logic\nQtObject { property "
	                             "int value: Logic.value() }\n";

	QString path(const QString& name) const { return this->config.filePath(name); }

	// Loads a copy of the config the way EngineGeneration does and returns its value.
	int load(const QByteArray& bundle, const QByteArray& main) {
		gMessages.clear();
		// Loaded bundles stay referenced for the process lifetime, so use a new root each time.
		const auto& dir = this->roots.emplace_back(std::make_unique<QTemporaryDir>());
		const auto root = QDir(dir->path());
		if (!root.mkpath(".qmlcache") || !write(root.filePath("Main.qml"), main)
		    || !write(root.filePath("logic.js"), read(this->path("logic.js")))
		    || !write(root.filePath(".qmlcache/bundle.bin"), bundle))
			return -1;

		const QHash<QString, QString> intercepts;
		qs::qmlcache::preload(root);
		qs::qmlcache::activate(root, {}, intercepts);

		QsUrlInterceptor interceptor(root);
		QsInterceptNetworkAccessManagerFactory network(root, intercepts);
		QQmlEngine engine;
		engine.addUrlInterceptor(&interceptor);
		engine.setNetworkAccessManagerFactory(&network);

		QQmlComponent component(&engine, QUrl("qs:@/qs/Main.qml"));
		if (!QTest::qWaitFor([&] { return !component.isLoading(); })) return -2;
		const std::unique_ptr<QObject> object(component.create());
		if (!object) {
			qWarning() << component.errors();
			return -3;
		}
		return object->property("value").toInt();
	}

	QTemporaryDir config;
	QByteArray bundle;
	std::vector<std::unique_ptr<QTemporaryDir>> roots;
};

QTEST_GUILESS_MAIN(TestQmlCache)

#include "qmlcache_test.moc"
