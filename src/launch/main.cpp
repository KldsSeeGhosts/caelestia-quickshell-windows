#include "main.hpp"
#include <cerrno>

#include <qcoreapplication.h>
#include <qdatetime.h>
#include <qdebug.h>
#include <qlogging.h>
#include <qtenvironmentvariables.h>

#ifdef QS_WINDOWS_GUI_EXE
#include <cstdio>
#endif

#ifdef _WIN32
#include <windows.h>
#endif

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

#include "../core/logscrub.hpp"
#include "build.hpp"
#include "launch_p.hpp"

#ifdef QS_WINDOWS_BACKEND
#include "../windows/process_launch.hpp"
#endif

namespace qs::launch {

namespace {

void checkCrashRelaunch() {
#if CRASH_HANDLER
	if (qEnvironmentVariableIsSet("__QUICKSHELL_CRASH_RELAUNCH")) {
		auto launchTimeMs = qEnvironmentVariable("__QUICKSHELL_CRASH_LAUNCH_TIME").toLongLong();
		auto nowMs = QDateTime::currentDateTimeUtc().toMSecsSinceEpoch();

		// The log handler is not installed yet, so scrub the dump path here.
		qCritical().noquote() << qs::log::scrubLogText(
		    QStringLiteral("Quickshell has crashed (%1). Dump saved to %2")
		        .arg(
		            qEnvironmentVariable("__QUICKSHELL_CRASH_REASON"),
		            qEnvironmentVariable("__QUICKSHELL_CRASH_DUMP_PATH")
		        )
		);

		qunsetenv("__QUICKSHELL_CRASH_RELAUNCH");
		qunsetenv("__QUICKSHELL_CRASH_LAUNCH_TIME");
		qunsetenv("__QUICKSHELL_CRASH_REASON");
		qunsetenv("__QUICKSHELL_CRASH_DUMP_PATH");

		if (launchTimeMs != 0 && nowMs - launchTimeMs < 10000) {
			qCritical() << "Quickshell crashed within 10 seconds of launching. Not restarting to avoid "
			               "a crash loop.";
			exit(-1); // NOLINT
		} else {
			qCritical() << "Quickshell has been restarted.";
		}
	}
#endif
}

} // namespace

#ifndef _WIN32
int DAEMON_PIPE = -1; // NOLINT

void exitDaemon(int code) {
	if (DAEMON_PIPE == -1) return;

	if (write(DAEMON_PIPE, &code, sizeof(int)) == -1) {
		qCritical().nospace() << "Failed to write daemon exit command with error code " << errno << ": "
		                      << qt_error_string();
	}

	close(DAEMON_PIPE);

	auto fd = open("/dev/null", O_RDWR);
	if (fd == -1) {
		qCritical().nospace() << "Failed to open /dev/null for daemon stdio" << errno << ": "
		                      << qt_error_string();
		return;
	}

	if (dup2(fd, STDIN_FILENO) != STDIN_FILENO) { // NOLINT
		qCritical().nospace() << "Failed to set daemon stdin to /dev/null" << errno << ": "
		                      << qt_error_string();
	}

	if (dup2(fd, STDOUT_FILENO) != STDOUT_FILENO) { // NOLINT
		qCritical().nospace() << "Failed to set daemon stdout to /dev/null" << errno << ": "
		                      << qt_error_string();
	}

	if (dup2(fd, STDERR_FILENO) != STDERR_FILENO) { // NOLINT
		qCritical().nospace() << "Failed to set daemon stderr to /dev/null" << errno << ": "
		                      << qt_error_string();
	}

	close(fd);
}
#endif

int main(int argc, char** argv) {
#ifdef QS_WINDOWS_BACKEND
	if (const auto result = windows::process::runShellOpenHelper(argc, argv)) {
		return static_cast<int>(*result);
	}
#endif

#ifdef QS_WINDOWS_GUI_EXE
	if (AttachConsole(ATTACH_PARENT_PROCESS)) {
		FILE* stream = nullptr;
		freopen_s(&stream, "CONIN$", "r", stdin);
		freopen_s(&stream, "CONOUT$", "w", stdout);
		freopen_s(&stream, "CONOUT$", "w", stderr);
	}
#endif

#ifdef _WIN32
	// The supervisor supplies redirected standard handles. ShellExecute and
	// other launch paths must not pass those pipe handles to applications.
	for (auto id: {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE}) {
		auto handle = GetStdHandle(id);
		if (handle && handle != INVALID_HANDLE_VALUE)
			SetHandleInformation(handle, HANDLE_FLAG_INHERIT, 0);
	}
#endif

	QCoreApplication::setApplicationName("quickshell");

	checkCrashRelaunch();
	auto code = runCommand(argc, argv);

	exitDaemon(code);

#ifdef _WIN32
	fflush(nullptr);
	TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
#endif

	return code;
}

} // namespace qs::launch
