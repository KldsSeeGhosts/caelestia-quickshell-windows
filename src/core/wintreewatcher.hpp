#pragma once

#include <qobject.h>
#include <qstring.h>
#include <qtmetamacros.h>
#include <qwineventnotifier.h>

/// Reports changes anywhere below a directory, including one that is missing,
/// deleted or replaced. Windows reports the whole tree through one handle, so
/// folders need no watch of their own and new ones leave no gap.
///
/// The watch is active when the constructor returns. A scan started after that
/// sees every earlier change, and changed() reports every later one.
class WinTreeWatcher: public QObject {
	Q_OBJECT;

public:
	explicit WinTreeWatcher(const QString& root, QObject* parent = nullptr);
	~WinTreeWatcher() override;
	Q_DISABLE_COPY_MOVE(WinTreeWatcher);

signals:
	void changed();

private:
	void arm();
	void armAnchor();
	void onTreeChanged();
	void onAnchorChanged();

	QString root;
	QWinEventNotifier tree;
	// A handle follows its directory when that is renamed, so the path itself
	// is watched from the nearest existing parent.
	QWinEventNotifier anchor;
};
