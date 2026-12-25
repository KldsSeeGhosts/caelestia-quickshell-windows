#include "wintreewatcher.hpp"

#include <qdir.h>
#include <qfileinfo.h>
#include <qloggingcategory.h>
#include <qobject.h>
#include <qstring.h>
#include <qt_windows.h>
#include <qtmetamacros.h>
#include <qwineventnotifier.h>

#include "logcat.hpp"

namespace {
QS_LOGGING_CATEGORY(logTreeWatcher, "quickshell.wintreewatcher", QtWarningMsg);

void close(QWinEventNotifier& notifier) {
	auto* handle = notifier.handle();
	if (handle == nullptr) return;
	notifier.setEnabled(false);
	notifier.setHandle(nullptr);
	FindCloseChangeNotification(handle);
}

bool open(QWinEventNotifier& notifier, const QString& path, bool subtree, DWORD filter) {
	auto* handle = FindFirstChangeNotificationW(
	    reinterpret_cast<const wchar_t*>(QDir::toNativeSeparators(path).utf16()), // NOLINT
	    subtree,
	    filter
	);
	if (handle == INVALID_HANDLE_VALUE) return false;
	notifier.setHandle(handle);
	notifier.setEnabled(true);
	return true;
}
} // namespace

WinTreeWatcher::WinTreeWatcher(const QString& root, QObject* parent)
    : QObject(parent)
    , root(QDir::cleanPath(QFileInfo(root).absoluteFilePath())) {
	QObject::connect(
	    &this->tree,
	    &QWinEventNotifier::activated,
	    this,
	    &WinTreeWatcher::onTreeChanged
	);
	QObject::connect(
	    &this->anchor,
	    &QWinEventNotifier::activated,
	    this,
	    &WinTreeWatcher::onAnchorChanged
	);
	this->arm();
}

WinTreeWatcher::~WinTreeWatcher() {
	close(this->tree);
	close(this->anchor);
}

void WinTreeWatcher::arm() {
	// Anchor first: a root created before the tree is opened is then either
	// opened here or reported by the anchor.
	this->armAnchor();
	close(this->tree);
	auto watching = open(
	    this->tree,
	    this->root,
	    true,
	    FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_ATTRIBUTES
	);
	if (!watching && QFileInfo(this->root).isDir()) {
		qCWarning(logTreeWatcher) << "Could not watch a directory for changes:" << GetLastError();
	}
}

void WinTreeWatcher::armAnchor() {
	close(this->anchor);

	auto child = this->root;
	auto retries = 3;
	while (true) {
		auto path = QFileInfo(child).absolutePath();
		if (path == child) return;

		if (!open(this->anchor, path, false, FILE_NOTIFY_CHANGE_DIR_NAME)) {
			child = path;
			continue;
		}

		// The directory below may have appeared before this handle was opened. It may also
		// exist but refuse to be watched, so keep this handle after a few attempts.
		if (child == this->root || !QFileInfo(child).isDir() || retries-- == 0) return;
		close(this->anchor);
		child = this->root;
	}
}

void WinTreeWatcher::onTreeChanged() {
	// Rearm before reporting, so a change during the resulting scan signals again.
	// This fails once the directory itself is deleted.
	if (!FindNextChangeNotification(this->tree.handle())) this->arm();
	emit this->changed();
}

void WinTreeWatcher::onAnchorChanged() {
	auto existed = this->tree.handle() != nullptr;
	this->arm();
	if (existed || this->tree.handle() != nullptr) emit this->changed();
}
