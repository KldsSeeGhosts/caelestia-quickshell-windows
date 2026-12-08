#pragma once

#include <qt_windows.h>

#include <functional>
#include <optional>
#include <string>
#include <utility>

#include <qstring.h>
#include <qstringlist.h>
#include <qtypes.h>

#include "launch_deadline.hpp"

namespace qs::windows::process {

enum class LaunchStatus : quint8 {
	Started,
	Cancelled,
	Failed,
	Indeterminate,     // Explorer disconnected after receiving the request; do not retry.
	TimedOut,          // The deadline expired before activation was dispatched.
	ElevationRequired, // Internal handoff marker; never a terminal scheduler outcome.
};

struct LaunchResult {
	LaunchStatus status = LaunchStatus::Failed;
	DWORD error = ERROR_GEN_FAILURE;
	bool usedExplorer = false;
	bool usedProcess = false;
	bool usedShell = false;

	[[nodiscard]] bool started() const { return this->status == LaunchStatus::Started; }
};

enum class ProgramKind : quint8 {
	Unresolved,
	Shell,
	Gui,
	Console,
};

struct LaunchCommand {
	QString program;
	QString argumentTail;
	QString executable;
	ProgramKind kind = ProgramKind::Unresolved;
	DWORD error = ERROR_FILE_NOT_FOUND;
	bool quotedProgram = false;

	[[nodiscard]] bool useProcess() const
	{
		return this->kind == ProgramKind::Gui || this->kind == ProgramKind::Console;
	}
};

// Parsing and classification are exposed for the offscreen fixtures. They are
// pure apart from executable lookup/inspection and never launch a process.
[[nodiscard]] LaunchCommand parseLaunchCommand(const QString& command);
// Elevated raw commands do not guess at ambiguous unquoted path boundaries.
[[nodiscard]] LaunchCommand parseElevatedLaunchCommand(const QString& command);
// True when a parsed raw command has an unambiguous executable boundary for elevation.
[[nodiscard]] bool canElevateParsedCommand(const LaunchCommand& command);
// True when normal, non-elevated shell open cannot cross a UAC boundary.
[[nodiscard]] bool canUseNormalShellOpen(const LaunchCommand& command);
[[nodiscard]] bool canUseAutomaticElevation(const LaunchCommand& command, DWORD processError);
// Validation for structured elevation targets whose executable/argument boundary is explicit.
[[nodiscard]] DWORD validateElevatedTarget(const QString& target);
[[nodiscard]] QString quoteCommandArgument(const QString& argument);
[[nodiscard]] QString joinCommandArguments(const QStringList& arguments);
[[nodiscard]] QString joinCommandLine(const QString& program, const QStringList& arguments);
[[nodiscard]] QString resolveExecutable(const QString& program);
[[nodiscard]] bool isAppExecutionAlias(const QString& path);
[[nodiscard]] ProgramKind classifyProgram(const QString& path);

// UTF-16 environment block for a process detached from the shell. The block
// starts from Common::INITIAL_ENVIRONMENT and always strips supervisor credentials.
[[nodiscard]] std::wstring cleanEnvironmentBlock();

// Shell target launch. Open verbs try Explorer's IShellDispatch2 first so the
// child receives Explorer's environment and parentage. The local fallback
// runs ShellExecuteExW in a helper with the original environment.
[[nodiscard]] LaunchResult shellExecuteTarget(
    const QString& target,
    const QString& arguments = QString(),
    const QString& workingDirectory = QString(),
    const QString& verb = QStringLiteral("open"),
    HWND owner = nullptr,
    bool invokeIdList = false,
    bool useExplorer = true
);
[[nodiscard]] LaunchResult shellExecuteTargetWithin(
    const QString& target,
    const QString& arguments,
    const QString& workingDirectory,
    const QString& verb,
    HWND owner,
    bool invokeIdList,
    bool useExplorer,
    const LaunchDeadline& deadline
);

// Ordinary open of a catalog-proven Start Menu link. Each launch helper validates
// the source again before handing it to the shell. Windows reads the link's
// arguments and working directory, not values cached from its old target.
[[nodiscard]] LaunchResult openStartMenuShortcutWithin(
    const QString& path,
    const QString& arguments,
    const QString& workingDirectory,
    const LaunchDeadline& deadline
);

// Packaged-app activation is isolated for the same reason as Explorer and
// ShellExecute: a hung activation helper is terminated instead of occupying a
// launcher worker forever.
[[nodiscard]] LaunchResult activateApplicationToken(
    const QString& token,
    const QString& arguments,
    const LaunchDeadline& deadline
);

struct FileLocationRequest {
	QString shortcutPath;
	QString cachedShortcutPath;
	QString targetPath;
	QString token;
	QString name;
	QString linkTarget;
	QStringList shortcutRoots;
	bool discoverShortcut = false;
	bool useDefaultShortcutRoots = true;
};

// Explorer file-location selection uses the same replaceable helper boundary.
// The helper validates known shortcut candidates, performs any requested Start
// Menu discovery, and then falls back to the target path.
[[nodiscard]] LaunchResult openFileLocationWithin(
    const FileLocationRequest& request,
    const LaunchDeadline& deadline
);
[[nodiscard]] LaunchResult openFileLocationWithin(
    const QString& shortcutPath,
    const QString& targetPath,
    const LaunchDeadline& deadline
);

// Internal early-entry mode for launch helpers. An ordinary invocation returns
// nullopt so it can continue through the normal CLI.
[[nodiscard]] std::optional<DWORD> runShellOpenHelper(int argc, char** argv);

// Unified command launch shared by keybinds and dispatch exec.
[[nodiscard]] LaunchResult launchCommand(
    const QString& command,
    const QString& workingDirectory = QString(),
    HWND owner = nullptr
);
[[nodiscard]] LaunchResult launchCommandWithin(
    const QString& command,
    const QString& workingDirectory,
    HWND owner,
    const LaunchDeadline& deadline
);
[[nodiscard]] LaunchResult launchElevatedCommand(
    const QString& command,
    const QString& workingDirectory = QString(),
    HWND owner = nullptr
);
[[nodiscard]] LaunchResult launchElevatedCommandWithin(
    const QString& command,
    const QString& workingDirectory,
    HWND owner,
    const LaunchDeadline& deadline
);

namespace detail {

[[nodiscard]] bool isStartMenuShortcutPath(const QString& path, const QStringList& programRoots);

#ifdef QS_TEST
void setValidateElevatedTargetHookForTest(const std::function<void()>& hook);
void setShellExecuteExSetupHookForTest(const std::function<void()>& hook);
#endif

enum class IsolatedProcessOutcome : quint8 {
	Exited,
	TimedOut,
	Failed,
	NotStarted,
};

struct IsolatedProcessResult {
	IsolatedProcessOutcome outcome = IsolatedProcessOutcome::Failed;
	DWORD error = ERROR_GEN_FAILURE;
	DWORD exitCode = ERROR_GEN_FAILURE;
	DWORD processId = 0;
	bool terminationSucceeded = false;
	DWORD terminationError = ERROR_SUCCESS;
	bool reapSucceeded = false;
	DWORD reapError = ERROR_SUCCESS;
};

// Small process boundary shared by production launch helpers and the launch
// regression fixtures. It never inherits handles and never waits without a
// deadline; a timed-out child is terminated and reaped with a bounded wait.
[[nodiscard]] IsolatedProcessResult runIsolatedLaunchProcess(
    const QString& executable,
    const QStringList& arguments,
    std::wstring& environment,
    const LaunchDeadline& deadline,
    const QString& processWorkingDirectory = QString()
);

// Production helpers answer with a tagged status word. Anything missing or
// malformed after process creation is indeterminate and must not be retried.
[[nodiscard]] DWORD encodeHelperLaunchReply(LaunchStatus status, DWORD error);
[[nodiscard]] bool decodeHelperLaunchReply(DWORD exitCode, LaunchResult& result);
[[nodiscard]] LaunchResult isolatedHelperLaunchResult(const IsolatedProcessResult& isolated);

[[nodiscard]] inline LaunchResult launchResultForError(DWORD error) {
	return {
	    .status = error == ERROR_SUCCESS ? LaunchStatus::Started
	                                      : error == ERROR_CANCELLED ? LaunchStatus::Cancelled
	                                                                 : LaunchStatus::Failed,
	    .error = error,
	};
}

template <typename Fallback>
[[nodiscard]] LaunchResult fallbackOnFailure(LaunchResult result, Fallback&& fallback) {
	return result.status == LaunchStatus::Failed ? fallback() : result;
}

template <typename ExplorerLaunch, typename CleanLaunch>
[[nodiscard]] LaunchResult openWithFallback(ExplorerLaunch&& explorer, CleanLaunch&& clean) {
	return fallbackOnFailure(explorer(), [&] { return clean(cleanEnvironmentBlock()); });
}

struct ProcessRouteResult {
	LaunchResult result;
	bool allowShellFallback = false;
};

template <typename ExplorerOpen, typename ProcessLaunch, typename ShellFallback>
[[nodiscard]] LaunchResult routeLaunchCommand(
    const LaunchCommand& command,
    ExplorerOpen&& explorerOpen,
    ProcessLaunch&& processLaunch,
    ShellFallback&& shellFallback
) {
	if (!canUseNormalShellOpen(command)) {
		if (!command.useProcess()) return launchResultForError(ERROR_INVALID_PARAMETER);
		auto environment = cleanEnvironmentBlock();
		return processLaunch(false, environment).result;
	}
	return openWithFallback(std::forward<ExplorerOpen>(explorerOpen), [&](std::wstring environment) {
		if (command.useProcess()) {
			const auto processResult = processLaunch(true, environment);
			if (processResult.result.status != LaunchStatus::Failed || !processResult.allowShellFallback) {
				return processResult.result;
			}
		}
		return shellFallback(environment);
	});
}

} // namespace detail

} // namespace qs::windows::process
