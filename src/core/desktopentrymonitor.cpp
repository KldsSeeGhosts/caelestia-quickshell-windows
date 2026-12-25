#include "desktopentrymonitor.hpp"

#include <qcoreapplication.h>
#include <qdir.h>
#include <qfileinfo.h>
#include <qfilesystemwatcher.h>
#include <qmetaobject.h>
#include <qobject.h>
#include <qpointer.h>
#include <qrunnable.h>
#include <qstring.h>
#include <qstringlist.h>
#include <qthreadpool.h>
#include <qtmetamacros.h>

#include "backgroundpool.hpp"
#include "desktopentry.hpp"

#ifdef Q_OS_WIN
#include "wintreewatcher.hpp"
#endif

namespace {
#ifndef Q_OS_WIN
void addPathAndParents(QStringList& paths, const QString& path) {
	paths.append(path);

	auto p = QFileInfo(path).absolutePath();
	while (!p.isEmpty()) {
		paths.append(p);
		const auto parent = QFileInfo(p).dir().absolutePath();
		if (parent == p) break;
		p = parent;
	}
}
#endif

constexpr int DEBOUNCE_MS = 100;
constexpr int BACKEND_DEBOUNCE_MS = 1000;
// A backend reads an index the system updates some time after the change it
// reports, so scan once more when changes have stopped.
constexpr int BACKEND_SETTLE_MS = 10000;
} // namespace

DesktopEntryMonitor::DesktopEntryMonitor(QObject* parent): QObject(parent) {
	this->debounceTimer.setSingleShot(true);
	this->debounceTimer.setInterval(
	    DesktopEntryManager::backend() != nullptr ? BACKEND_DEBOUNCE_MS : DEBOUNCE_MS
	);

	QObject::connect(
	    &this->debounceTimer,
	    &QTimer::timeout,
	    this,
	    &DesktopEntryMonitor::desktopEntriesChanged
	);

	this->settleTimer.setSingleShot(true);
	this->settleTimer.setInterval(BACKEND_SETTLE_MS);
	QObject::connect(
	    &this->settleTimer,
	    &QTimer::timeout,
	    this,
	    &DesktopEntryMonitor::desktopEntriesChanged
	);
	this->debounceTimer.setObjectName("debounce");
	this->settleTimer.setObjectName("settle");

	this->startMonitoring();
}

#ifdef Q_OS_WIN
void DesktopEntryMonitor::startMonitoring() {
	// The first scan must not start before these exist: a change between the
	// two would be neither scanned nor reported.
	for (const auto& path: DesktopEntryManager::desktopPaths()) {
		auto* watcher = new WinTreeWatcher(path, this);
		QObject::connect(watcher, &WinTreeWatcher::changed, this, &DesktopEntryMonitor::notifyChanged);
	}
}
#else
void DesktopEntryMonitor::startMonitoring() {
	QObject::connect(
	    &this->watcher,
	    &QFileSystemWatcher::directoryChanged,
	    this,
	    &DesktopEntryMonitor::notifyChanged
	);

	auto guard = QPointer(this);

	auto watchParents = DesktopEntryManager::backend() == nullptr;

	BackgroundThreadPool::instance()->start(QRunnable::create([guard, watchParents] {
		QStringList paths;
		for (const auto& path: DesktopEntryManager::desktopPaths()) {
			if (!QDir(path).exists()) continue;
			if (watchParents) addPathAndParents(paths, path);
			DesktopEntryMonitor::scanAndWatch(paths, path);
		}
		paths.removeDuplicates();

		QMetaObject::invokeMethod(
		    QCoreApplication::instance(),
		    [guard, paths] {
			    if (guard != nullptr && !paths.isEmpty()) guard->watcher.addPaths(paths);
		    },
		    Qt::QueuedConnection
		);
	}));
}

void DesktopEntryMonitor::scanAndWatch(QStringList& paths, const QString& dirPath) {
	auto dir = QDir(dirPath);
	if (!dir.exists()) return;

	paths.append(dirPath);

	auto subdirs = dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks);
	for (const auto& subdir: subdirs) paths.append(subdir.absoluteFilePath());
}

#endif

void DesktopEntryMonitor::notifyChanged() {
	this->debounceTimer.start();
	if (DesktopEntryManager::backend() != nullptr) this->settleTimer.start();
}
