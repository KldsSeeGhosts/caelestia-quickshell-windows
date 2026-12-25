#include <atomic>
#include <thread>

#include <qcoreapplication.h>
#include <qdir.h>
#include <qfile.h>
#include <qscopeguard.h>
#include <qsemaphore.h>
#include <qsignalspy.h>
#include <qtemporarydir.h>
#include <qtest.h>
#include <qthread.h>
#include <qtimer.h>
#include <qt_windows.h>

#include "../../core/desktopentry.hpp"
#include "../../core/logcat.hpp"
#include "../../core/qmlglobal.hpp"
#include "../../core/wintreewatcher.hpp"

void qs::log::initLogCategoryLevel(const char*, QtMsgType) {}
void QuickshellGlobal::execDetached(const qs::io::process::ProcessContext&) {
	qFatal("Unexpected process launch");
}

namespace {

// Lists *.app files. Qt hides an empty .lnk as a dangling link.
class FakeCatalog: public DesktopEntryBackend {
public:
	QList<ParsedDesktopEntryData> scan() override {
		QList<ParsedDesktopEntryData> results;
		this->list(this->root, results);
		if (this->packaged) results.append(entry(QStringLiteral("packaged")));
		this->scans.fetch_add(1);
		if (this->hold.exchange(false)) {
			this->listed.release();
			this->resume.acquire();
		}
		return results;
	}

	QStringList watchPaths() override { return {this->root}; }
	void execute(const QVector<QString>&, const QString&) override {}

	using DesktopEntryBackend::notifyChanged;

	QString root;
	std::atomic<int> scans = 0;
	std::atomic<bool> packaged = false;
	std::atomic<bool> hold = false;
	QSemaphore listed;
	QSemaphore resume;

private:
	static ParsedDesktopEntryData entry(const QString& id) {
		ParsedDesktopEntryData data;
		data.id = id;
		data.name = id;
		return data;
	}

	void list(const QString& path, QList<ParsedDesktopEntryData>& results) {
		for (const auto& item:
		     QDir(path).entryInfoList(QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot))
		{
			if (item.isDir()) this->list(item.filePath(), results);
			else if (item.suffix() == QStringLiteral("app"))
				results.append(entry(item.completeBaseName()));
		}
	}
};

FakeCatalog catalog; // NOLINT

} // namespace

class DesktopEntryMonitorTest: public QObject {
	Q_OBJECT;

private:
	QTemporaryDir temp {QCoreApplication::applicationDirPath() + QStringLiteral("/monitor-XXXXXX")};
	DesktopEntryManager* manager = nullptr;

	[[nodiscard]] QString path(const QString& name) const { return catalog.root + u'/' + name; }

	[[nodiscard]] bool add(const QString& name) const {
		QFile file(this->path(name));
		return file.open(QIODevice::WriteOnly);
	}

	[[nodiscard]] bool has(const QString& id) const { return this->manager->byId(id) != nullptr; }

	// No event is pending and no scan is running, so only a new change can help.
	void settle() const {
		auto last = -1;
		while (last != catalog.scans) {
			last = catalog.scans;
			QTest::qWait(200);
		}
	}

private slots:
	void initTestCase() {
		QVERIFY(this->temp.isValid());
		catalog.root = this->temp.filePath(QStringLiteral("Start Menu/Programs"));
		QVERIFY(QDir().mkpath(this->path(QStringLiteral("Vendor/Suite/Tools"))));
		QVERIFY(this->add(QStringLiteral("base.app")));
		DesktopEntryManager::installBackend(&catalog);
	}

	// Must run first: it constructs the manager. The GUI thread stays busy, as
	// it is during startup, until the first scan has already listed the folder.
	void changeAfterFirstScanBeforeEventLoop() {
		this->manager = DesktopEntryManager::instance();
		// Shorten the debounce and disable the second scan, which could hide a miss.
		if (auto* timer = this->manager->findChild<QTimer*>(QStringLiteral("debounce")))
			timer->setInterval(20);
		if (auto* timer = this->manager->findChild<QTimer*>(QStringLiteral("settle")))
			timer->setInterval(3600000);

		while (catalog.scans == 0) QThread::msleep(1);
		QVERIFY(this->add(QStringLiteral("startup.app")));
		QTRY_VERIFY(this->has(QStringLiteral("startup")));
	}

	void deeplyNestedFolder() {
		this->settle();
		QVERIFY(this->add(QStringLiteral("Vendor/Suite/Tools/deep.app")));
		QTRY_VERIFY(this->has(QStringLiteral("deep")));
		this->settle();
		QVERIFY(QFile::remove(this->path(QStringLiteral("Vendor/Suite/Tools/deep.app"))));
		QTRY_VERIFY(!this->has(QStringLiteral("deep")));
	}

	void folderCreatedLater() {
		QVERIFY(QDir().mkpath(this->path(QStringLiteral("Later/Inner"))));
		this->settle();
		QVERIFY(this->add(QStringLiteral("Later/Inner/later.app")));
		QTRY_VERIFY(this->has(QStringLiteral("later")));
	}

	void folderDeletedAndRecreated() {
		QVERIFY(QDir(this->path(QStringLiteral("Vendor"))).removeRecursively());
		this->settle();
		QTRY_VERIFY(QDir().mkpath(this->path(QStringLiteral("Vendor"))));
		this->settle();
		QVERIFY(this->add(QStringLiteral("Vendor/recreated.app")));
		QTRY_VERIFY(this->has(QStringLiteral("recreated")));
	}

	void folderSwappedByRename() {
		QVERIFY(
		    QDir().rename(
		        this->path(QStringLiteral("Vendor")),
		        this->temp.filePath(QStringLiteral("old"))
		    )
		);
		QVERIFY(QDir().mkpath(this->path(QStringLiteral("Vendor"))));
		this->settle();
		QVERIFY(this->add(QStringLiteral("Vendor/swapped.app")));
		QTRY_VERIFY(this->has(QStringLiteral("swapped")));
		QVERIFY(!this->has(QStringLiteral("recreated")));
	}

	void rootReplaced_data() {
		QTest::addColumn<bool>("rename");
		QTest::newRow("deleted") << false;
		QTest::newRow("renamed") << true;
	}

	void rootReplaced() {
		QFETCH(bool, rename);
		if (rename)
			QVERIFY(QDir().rename(catalog.root, this->temp.filePath(QStringLiteral("old root"))));
		else QVERIFY(QDir(catalog.root).removeRecursively());
		QTRY_VERIFY(!this->has(QStringLiteral("swapped")) && !this->has(QStringLiteral("replaced")));
		this->settle();
		QTRY_VERIFY(QDir().mkpath(catalog.root));
		this->settle();
		QVERIFY(this->add(QStringLiteral("replaced.app")));
		QTRY_VERIFY(this->has(QStringLiteral("replaced")));
	}

	// Another program can hold the parent folder without sharing it.
	void parentCannotBeWatched() {
		const auto parent = this->temp.filePath(QStringLiteral("Locked"));
		const auto root = parent + QStringLiteral("/Programs");
		QVERIFY(QDir().mkpath(root));
		auto* lock = CreateFileW(
		    reinterpret_cast<const wchar_t*>(QDir::toNativeSeparators(parent).utf16()), // NOLINT
		    FILE_LIST_DIRECTORY,
		    0,
		    nullptr,
		    OPEN_EXISTING,
		    FILE_FLAG_BACKUP_SEMANTICS,
		    nullptr
		);
		QVERIFY(lock != INVALID_HANDLE_VALUE);
		auto unlock = qScopeGuard([lock] { CloseHandle(lock); });

		WinTreeWatcher watcher(root);
		QSignalSpy spy(&watcher, &WinTreeWatcher::changed);
		QFile file(root + QStringLiteral("/locked.app"));
		QVERIFY(file.open(QIODevice::WriteOnly));
		QTRY_VERIFY(!spy.isEmpty());
	}

	void changeDuringScan() {
		for (auto i = 0; i < 10; i++) {
			this->settle();
			const auto id = QStringLiteral("during%1").arg(i);
			catalog.hold = true;
			auto release = qScopeGuard([] { catalog.resume.release(); });
			QVERIFY(this->add(QStringLiteral("trigger%1.app").arg(i)));
			// Not QTRY_VERIFY, which evaluates a successful condition twice.
			QVERIFY(QTest::qWaitFor([] { return catalog.listed.tryAcquire(); }));
			// This scan has listed the folder already and cannot see the change.
			QVERIFY(this->add(id + QStringLiteral(".app")));
			QTest::qWait(100);
			QVERIFY(!this->has(id));
			release.dismiss();
			catalog.resume.release();
			QTRY_VERIFY(this->has(id));
		}
	}

	void burst() {
		this->settle();
		const auto before = catalog.scans.load();
		for (auto i = 0; i < 60; i++) {
			QVERIFY(QDir().mkpath(this->path(QStringLiteral("Burst/%1").arg(i))));
			QVERIFY(this->add(QStringLiteral("Burst/%1/burst%1.app").arg(i)));
		}
		for (auto i = 0; i < 60; i++) QTRY_VERIFY(this->has(QStringLiteral("burst%1").arg(i)));
		this->settle();
		qInfo("60 adds took %d scans", catalog.scans.load() - before);
		QVERIFY(QDir(this->path(QStringLiteral("Burst"))).removeRecursively());
		for (auto i = 0; i < 60; i++) QTRY_VERIFY(!this->has(QStringLiteral("burst%1").arg(i)));
	}

	void consecutiveAddsAndRemovals() {
		const QStringList folders = {
		    QStringLiteral("."),
		    QStringLiteral("Cycle"),
		    QStringLiteral("Cycle/One/Two"),
		};
		for (auto i = 0; i < 60; i++) {
			const auto& folder = folders.at(i % folders.size());
			const auto id = QStringLiteral("cycle%1").arg(i);
			const auto file = folder + u'/' + id + QStringLiteral(".app");
			QVERIFY(QDir().mkpath(this->path(folder)));
			QVERIFY(this->add(file));
			QTRY_VERIFY2(this->has(id), qPrintable(QStringLiteral("missed add %1").arg(i)));
			QVERIFY(QFile::remove(this->path(file)));
			QTRY_VERIFY2(!this->has(id), qPrintable(QStringLiteral("missed removal %1").arg(i)));
		}
	}

	// Packaged apps have no file. Windows reports them on another thread.
	void backendReportedChange() {
		this->settle();
		catalog.packaged = true;
		std::thread([] { catalog.notifyChanged(); }).join();
		QTRY_VERIFY(this->has(QStringLiteral("packaged")));
	}

	void settledChangesAreScannedAgain() {
		auto* timer = this->manager->findChild<QTimer*>(QStringLiteral("settle"));
		QVERIFY(timer != nullptr);
		this->settle();
		timer->setInterval(600);
		const auto before = catalog.scans.load();
		catalog.notifyChanged();
		QTRY_COMPARE(catalog.scans.load(), before + 2);
		QTest::qWait(1000);
		QCOMPARE(catalog.scans.load(), before + 2);
	}
};

QTEST_GUILESS_MAIN(DesktopEntryMonitorTest)

#include "desktopentry_monitor_test.moc"
