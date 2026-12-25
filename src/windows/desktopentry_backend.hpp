#pragma once

#include <qbytearrayview.h>
#include <qhash.h>
#include <qlist.h>
#include <qmutex.h>
#include <qstring.h>
#include <qstringlist.h>
#include <qvector.h>

#include "../core/desktopentry.hpp"
#include "launch_request.hpp"
#include "process_launch.hpp"

namespace qs::windows {

// One AppsFolder item as the alias index sees it: its desktop-entry id, the
// executable a shortcut points at (empty for packaged apps), and the AppsFolder
// token. Kept separate from COM so the index can be tested offscreen.
struct DesktopEntryAliasCandidate {
	QString id;
	QString target;
	QString token;
};

struct DesktopEntryAliasMaps {
	QHash<QString, QString> targets;  // normalized executable path -> id
	QHash<QString, QString> exeNames; // executable basename -> id
};

namespace desktopentry_detail {
struct ShortcutSource {
	enum class Status { Present, Unavailable, Conflict };
	QString path;
	Status status = Status::Present;
	bool operator==(const ShortcutSource&) const = default;
};

using ShortcutSources = QHash<QString, ShortcutSource>;

// Windows supplies a serialized absolute PIDL for the exact AppsFolder item's
// source shortcut. A target executable or display name cannot substitute for it.
QString generatedShortcutPath(
    const QString& token,
    const QString& registeredId,
    QByteArrayView bestShortcut,
    const QStringList& programRoots
);
void recordShortcut(ShortcutSources& paths, const QString& token, ShortcutSource source);
} // namespace desktopentry_detail

struct DesktopEntryLaunchRoute {
	QString token;
	QString shortcut;
	bool ambiguous = false;

	[[nodiscard]] QString requestKey(const QString& arguments, const QString& directory) const {
		if (this->shortcut.isEmpty()) {
			return launchRequestKey(QStringLiteral("appsfolder"), this->token, arguments, directory);
		}
		return launchRequestKey(QStringLiteral("start-menu-shortcut"), this->shortcut, arguments, directory);
	}
};

class WindowsDesktopEntryBackend: public DesktopEntryBackend {
public:
	QList<ParsedDesktopEntryData> scan() override;
	QStringList watchPaths() override;
	void execute(const QVector<QString>& command, const QString& workingDirectory) override;
	QString aliasFor(const QString& name) override;

	static void install();

	static QString parsingNameForId(const QString& id);
	static QString idForParsingName(const QString& token);
	static QString linkTargetForId(const QString& id);
	static QString shortcutPathForId(const QString& id);
	static QString aliasForAppId(const QString& name);
	static DesktopEntryLaunchRoute launchRoute(const QString& token);
	static void launch(const QString& token, const QString& workingDirectory = QString());
	static unsigned long launchSync(
	    const QString& token,
	    const QString& workingDirectory = QString(),
	    const QString& arguments = QString()
	);
	static process::LaunchResult launchSyncWithin(
	    const DesktopEntryLaunchRoute& route,
	    const QString& workingDirectory,
	    const QString& arguments,
	    const LaunchDeadline& deadline
	);
	static DesktopEntryAliasMaps buildAliasMaps(const QList<DesktopEntryAliasCandidate>& entries);

	static void noteWindowExe(const QString& appId, const QString& exePath);
	static QString exeForAppId(const QString& appId);

protected:
	static void publishLaunchShortcuts(desktopentry_detail::ShortcutSources paths);

private:
	void watchPackages();

	bool watchingPackages = false;

	static QMutex sRegistryMutex;
	static QHash<QString, QString> sRegistry;
	static QHash<QString, QString> sTargets;
	static QHash<QString, QString> sLinkTargets;
	static QHash<QString, QString> sShortcutPaths;
	static desktopentry_detail::ShortcutSources sLaunchShortcuts;
	static desktopentry_detail::ShortcutSources sPreviousLaunchShortcuts;
	static QHash<QString, QString> sExeNames;
	static QMutex sWindowExeMutex;
	static QHash<QString, QString> sWindowExes;
};

} // namespace qs::windows
