#include <functional>

#include <qhash.h>
#include <qstring.h>
#include <qstringlist.h>

#include "../core/desktopentry.hpp"
#include "../desktopentry_backend.hpp"
#include "../process_launch.hpp"
#include "../util.hpp"

namespace {

QHash<QString, QString> gParsingNames;
QHash<QString, QString> gLinkTargets;
QHash<QString, QString> gShortcutPaths;

using ShellExecuteInvoker = std::function<qs::windows::process::LaunchResult(
    const QString&,
    const QString&,
    const QString&,
    const QString&,
    HWND,
    bool,
    bool
)>;
ShellExecuteInvoker gShellExecuteInvoker;

using OpenFileLocationInvoker = std::function<qs::windows::process::LaunchResult(
    const qs::windows::process::FileLocationRequest&,
    const qs::windows::LaunchDeadline&
)>;
OpenFileLocationInvoker gOpenFileLocationInvoker;

} // namespace

namespace qs::windows::sys::test {

void setParsingNameForId(const QString& id, const QString& token) {
	gParsingNames.insert(id, token);
}

void setLinkTargetForId(const QString& id, const QString& target) {
	gLinkTargets.insert(id, target);
}

void setShortcutPathForId(const QString& id, const QString& path) {
	gShortcutPaths.insert(id, path);
}

void clearParsingNames() {
	gParsingNames.clear();
	gLinkTargets.clear();
	gShortcutPaths.clear();
}

void setShellExecuteTargetInvokerForTest(const ShellExecuteInvoker& invoker) {
	gShellExecuteInvoker = invoker;
}

void setOpenFileLocationInvokerForTest(const OpenFileLocationInvoker& invoker) {
	gOpenFileLocationInvoker = invoker;
}

void notifyApplicationsChangedForTest() {
	emit DesktopEntryManager::instance()->applicationsChanged();
}

} // namespace qs::windows::sys::test

DesktopEntryManager::DesktopEntryManager() {}

DesktopEntryManager* DesktopEntryManager::instance() {
	static auto* instance = new DesktopEntryManager(); // NOLINT
	return instance;
}

DesktopEntry* DesktopEntryManager::byId(const QString&) { return nullptr; }
DesktopEntry* DesktopEntryManager::heuristicLookup(const QString&) { return nullptr; }
ObjectModel<DesktopEntry>* DesktopEntryManager::applications() { return &this->mApplications; }
void DesktopEntryManager::handleFileChanges() {}
void DesktopEntryManager::onScanCompleted(const QList<ParsedDesktopEntryData>&) {}

void DesktopEntry::execute() const {}
QVector<DesktopAction*> DesktopEntry::actions() const { return this->mActions; }
void DesktopAction::execute() const {}

DesktopEntries::DesktopEntries() = default;
DesktopEntry* DesktopEntries::byId(const QString& id) { return DesktopEntryManager::instance()->byId(id); }
DesktopEntry* DesktopEntries::heuristicLookup(const QString& name) {
	return DesktopEntryManager::instance()->heuristicLookup(name);
}
ObjectModel<DesktopEntry>* DesktopEntries::applications() {
	return DesktopEntryManager::instance()->applications();
}

namespace qs::windows {

QString WindowsDesktopEntryBackend::parsingNameForId(const QString& id) {
	return gParsingNames.value(id);
}

QString WindowsDesktopEntryBackend::linkTargetForId(const QString& id) { return gLinkTargets.value(id); }

QString WindowsDesktopEntryBackend::shortcutPathForId(const QString& id) {
	return gShortcutPaths.value(id);
}

unsigned long WindowsDesktopEntryBackend::launchSync(
    const QString&,
    const QString&,
    const QString&
) {
	return ERROR_NOT_SUPPORTED;
}

HWND hwndOf(const QWindow*) { return nullptr; }

void runLauncher(qs::windows::LauncherTask, const QString&) {}

quint64 nextLaunchRequestId() {
	static quint64 next = 1;
	return next++;
}

QString launchOutcomeName(LaunchOutcome outcome) {
	switch (outcome) {
	case LaunchOutcome::Started: return QStringLiteral("started");
	case LaunchOutcome::Refused: return QStringLiteral("refused");
	case LaunchOutcome::Cancelled: return QStringLiteral("cancelled");
	case LaunchOutcome::TimedOut: return QStringLiteral("timed_out");
	case LaunchOutcome::OutcomeUnknown: return QStringLiteral("outcome_unknown");
	}
	return QStringLiteral("refused");
}

QString launchRequestKey(
    const QString& kind,
    const QString& target,
    const QString& arguments,
    const QString& workingDirectory
) {
	return kind + u'\x1f' + target + u'\x1f' + arguments + u'\x1f' + workingDirectory;
}

LaunchAdmission submitLaunchRequest(
    const QString&,
    LaunchOperation operation,
    LaunchCompletionCallback completion,
    qint64 timeoutMs
) {
	if (!operation) {
		return {
		    .accepted = false,
		    .requestId = nextLaunchRequestId(),
		    .refusal = LaunchAdmissionRefusal::Invalid,
		    .error = ERROR_INVALID_PARAMETER,
		};
	}

	const auto requestId = nextLaunchRequestId();
	const auto result = operation(LaunchDeadline::afterMilliseconds(timeoutMs));
	if (completion) {
		auto outcome = LaunchOutcome::Refused;
		if (result.status == process::LaunchStatus::Started) outcome = LaunchOutcome::Started;
		else if (result.status == process::LaunchStatus::Cancelled) outcome = LaunchOutcome::Cancelled;
		else if (result.status == process::LaunchStatus::TimedOut) outcome = LaunchOutcome::TimedOut;
		else if (result.status == process::LaunchStatus::Indeterminate) outcome = LaunchOutcome::OutcomeUnknown;
		completion({requestId, outcome, result.error});
	}
	return {
	    .accepted = true,
	    .requestId = requestId,
	    .refusal = LaunchAdmissionRefusal::None,
	    .error = ERROR_SUCCESS,
	};
}

DesktopEntryLaunchRoute WindowsDesktopEntryBackend::launchRoute(const QString& token) {
	return {.token = token};
}

process::LaunchResult WindowsDesktopEntryBackend::launchSyncWithin(
    const DesktopEntryLaunchRoute&,
    const QString&,
    const QString&,
    const LaunchDeadline&
) {
	return process::detail::launchResultForError(ERROR_NOT_SUPPORTED);
}

namespace process {

LaunchResult shellExecuteTargetWithin(
    const QString& target,
    const QString& arguments,
    const QString& workingDirectory,
    const QString& verb,
    HWND owner,
    bool invokeIdList,
    bool useExplorer,
    const LaunchDeadline&
) {
	return shellExecuteTarget(target, arguments, workingDirectory, verb, owner, invokeIdList, useExplorer);
}

LaunchResult openFileLocationWithin(const FileLocationRequest& request, const LaunchDeadline& deadline) {
	if (gOpenFileLocationInvoker) return gOpenFileLocationInvoker(request, deadline);
	return detail::launchResultForError(ERROR_NOT_SUPPORTED);
}

LaunchResult openFileLocationWithin(const QString&, const QString&, const LaunchDeadline&) {
	return detail::launchResultForError(ERROR_NOT_SUPPORTED);
}

LaunchResult shellExecuteTarget(
    const QString& target,
    const QString& arguments,
    const QString& workingDirectory,
    const QString& verb,
    HWND owner,
    bool invokeIdList,
    bool useExplorer
) {
	if (gShellExecuteInvoker) {
		return gShellExecuteInvoker(
		    target, arguments, workingDirectory, verb, owner, invokeIdList, useExplorer
		);
	}
	return detail::launchResultForError(ERROR_NOT_SUPPORTED);
}

QString joinCommandArguments(const QStringList& arguments) { return arguments.join(u' '); }

} // namespace process

} // namespace qs::windows
