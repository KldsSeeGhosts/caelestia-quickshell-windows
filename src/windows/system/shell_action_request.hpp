#pragma once

#include <qchar.h>
#include <qstring.h>
#include <qtypes.h>
#include <qvariant.h>

#include "../launch_request.hpp"
#include "../process_launch.hpp"

namespace qs::windows::sys::detail {

inline quint64 nextShellActionRequestId() {
	return nextLaunchRequestId();
}

inline void addShellActionRequestId(QVariantMap& result, quint64 requestId) {
	result.insert(QStringLiteral("requestId"), QVariant::fromValue(requestId));
}

inline bool containsEmbeddedNul(const QString& value) {
	return value.contains(QChar(0));
}

template <typename ShellFn, typename ActivateFn>
inline DWORD launchAppsFolderTokenWithFallback(
    const QString& token,
    const QString& workingDirectory,
    const QString& arguments,
    ShellFn&& runShell,
    ActivateFn&& runActivate
) {
	if (token.isEmpty()) return ERROR_FILE_NOT_FOUND;
	if (containsEmbeddedNul(token) || containsEmbeddedNul(workingDirectory)
	    || containsEmbeddedNul(arguments)) {
		return ERROR_INVALID_PARAMETER;
	}

	const process::LaunchResult shell = runShell();
	if (shell.status != process::LaunchStatus::Failed || shell.error == ERROR_INVALID_PARAMETER) {
		return shell.error;
	}
	return runActivate() ? DWORD(ERROR_SUCCESS) : shell.error;
}

} // namespace qs::windows::sys::detail
