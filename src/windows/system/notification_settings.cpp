#include "notification_settings.hpp"

#include <qt_windows.h>

#include <shellapi.h>

#include <qlogging.h>
#include <qloggingcategory.h>

#include "../../core/logcat.hpp"
#include "../redact.hpp"
#include "../util.hpp"

namespace qs::windows::sys {

namespace {
QS_LOGGING_CATEGORY(logNotificationSettings, "quickshell.windows.notificationsettings", QtWarningMsg);

void openUri(const wchar_t* uri) {
	const auto target = QString::fromWCharArray(uri);
	runLauncher([target](const LaunchDeadline& deadline) {
		const auto result = process::shellExecuteTargetWithin(
		    target, {}, {}, QStringLiteral("open"), nullptr, false, true, deadline
		);
		if (!result.started()) {
			qCWarning(logNotificationSettings) << "Could not open"
			                                   << qs::windows::logPath(target) << ":" << result.error;
		}
	}, launchRequestKey(QStringLiteral("shell-open"), target));
}

} // namespace

void NotificationSettings::openSettings() { openUri(L"ms-settings:notifications"); }
void NotificationSettings::openAccessSettings() { openUri(L"ms-settings:privacy-notifications"); }

} // namespace qs::windows::sys
