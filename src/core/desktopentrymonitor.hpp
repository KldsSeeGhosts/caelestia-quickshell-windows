#pragma once

#include <qfilesystemwatcher.h>
#include <qobject.h>
#include <qstringlist.h>
#include <qtimer.h>

class DesktopEntryMonitor: public QObject {
	Q_OBJECT

public:
	explicit DesktopEntryMonitor(QObject* parent = nullptr);
	~DesktopEntryMonitor() override = default;
	DesktopEntryMonitor(const DesktopEntryMonitor&) = delete;
	DesktopEntryMonitor& operator=(const DesktopEntryMonitor&) = delete;
	DesktopEntryMonitor(DesktopEntryMonitor&&) = delete;
	DesktopEntryMonitor& operator=(DesktopEntryMonitor&&) = delete;

public slots:
	/// Schedule a rescan. Must be called on the monitor's thread.
	void notifyChanged();

signals:
	void desktopEntriesChanged();

private:
	void startMonitoring();

#ifndef Q_OS_WIN
	static void scanAndWatch(QStringList& paths, const QString& dirPath);

	QFileSystemWatcher watcher;
#endif
	QTimer debounceTimer {this};
	QTimer settleTimer {this};
};
