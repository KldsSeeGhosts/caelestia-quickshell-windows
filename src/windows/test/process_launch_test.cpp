#include <array>
#include <tuple>

#include <qbuffer.h>
#include <qcoreapplication.h>
#include <qdir.h>
#include <qfile.h>
#include <qprocess.h>
#include <qscopeguard.h>
#include <qstringlist.h>
#include <qtemporarydir.h>
#include <qtest.h>
#include <qtenvironmentvariables.h>

#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include "../core/common.hpp"
#include "../process_launch.hpp"
#include "../system/app_exec_alias.hpp"
#include "../system/appx_manifest.hpp"
#include "../system/shell_action_request.hpp"


namespace {

void appendUtf16Le(QByteArray& data, const QString& value) {
	const auto* utf16 = value.utf16();
	for (qsizetype i = 0; i < value.size(); ++i) {
		const auto unit = static_cast<quint16>(utf16[i]);
		data.append(static_cast<char>(unit & 0xff));
		data.append(static_cast<char>(unit >> 8));
	}
	data.append('\0');
	data.append('\0');
}

QByteArray appExecPayload(
    const QString& family,
    const QString& aumid,
    const QString& target,
    quint32 version = 3
) {
	auto data = QByteArray();
	for (auto shift: {0, 8, 16, 24}) data.append(static_cast<char>((version >> shift) & 0xff));
	appendUtf16Le(data, family);
	appendUtf16Le(data, aumid);
	appendUtf16Le(data, target);
	appendUtf16Le(data, QStringLiteral("0"));
	return data;
}

bool createShortcut(const QString& shortcutPath, const QString& target) {
	const auto com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	if (FAILED(com)) return false;

	auto ok = false;
	Microsoft::WRL::ComPtr<IShellLinkW> link;
	if (SUCCEEDED(CoCreateInstance(
	        CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)
	    )))
	{
		const auto wideTarget = QDir::toNativeSeparators(target).toStdWString();
		if (SUCCEEDED(link->SetPath(wideTarget.c_str()))) {
			Microsoft::WRL::ComPtr<IPersistFile> persist;
			const auto query = link->QueryInterface(IID_PPV_ARGS(&persist));
			if (SUCCEEDED(query)) {
				const auto wideShortcut = QDir::toNativeSeparators(shortcutPath).toStdWString();
				ok = SUCCEEDED(persist->Save(wideShortcut.c_str(), TRUE));
			}
		}
	}

	link.Reset();
	CoUninitialize();
	return ok;
}

} // namespace

using qs::windows::process::LaunchStatus;
using qs::windows::process::ProgramKind;

class ProcessLaunchTest: public QObject {
	Q_OBJECT

private slots:
	void commandQuotingPreservesSpaces() {
		using qs::windows::process::joinCommandArguments;
		using qs::windows::process::joinCommandLine;
		using qs::windows::process::quoteCommandArgument;

		QCOMPARE(quoteCommandArgument(QStringLiteral("plain")), QStringLiteral("plain"));
		QCOMPARE(quoteCommandArgument(QStringLiteral("two words")), QStringLiteral("\"two words\""));
		const auto line = joinCommandLine(
		    QStringLiteral("C:/Program Files/tool.exe"),
		    {QStringLiteral("argument one"), QStringLiteral("plain")}
		);
		QCOMPARE(line, QStringLiteral("\"C:/Program Files/tool.exe\" \"argument one\" plain"));
		QCOMPARE(joinCommandArguments({}), QString());
	}

	void unquotedSpacedPathUsesNamedExecutable() {
		QTemporaryDir root;
		QVERIFY(root.isValid());
		QVERIFY(QDir(root.path()).mkpath(QStringLiteral("bin dir")));
		const auto directory = QDir(root.path()).filePath(QStringLiteral("bin dir"));
		const auto executable = QDir(directory).filePath(QStringLiteral("tool copy.exe"));
		QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), executable));

		const auto command = QDir::toNativeSeparators(executable)
		    + QStringLiteral(" --flag value");
		const auto parsed = qs::windows::process::parseLaunchCommand(command);

		QCOMPARE(parsed.executable, QDir::toNativeSeparators(executable));
		QCOMPARE(parsed.argumentTail, QStringLiteral("--flag value"));
		QCOMPARE(parsed.kind, ProgramKind::Console);
	}

	void missingOrAmbiguousPathNeverLaunchesShorterPrefix() {
		using namespace qs::windows::process;
		QTemporaryDir root;
		QVERIFY(root.isValid());
		QDir directory(root.path());
		QVERIFY(directory.mkpath(QStringLiteral("Program Files/Vendor")));
		QVERIFY(QFile::copy(
		    QCoreApplication::applicationFilePath(), directory.filePath(QStringLiteral("Program.exe"))
		));

		// Same ambiguity as C:\Program Files\Vendor\Missing.exe when C:\Program.exe exists.
		const auto missing = QDir::toNativeSeparators(
		    directory.filePath(QStringLiteral("Program Files/Vendor/Missing.exe"))
		);
		const auto parsed = parseLaunchCommand(missing + QStringLiteral(" --flag"));
		QCOMPARE(parsed.program, missing);
		QVERIFY(parsed.executable.isEmpty());
		QCOMPARE(parsed.error, DWORD(ERROR_FILE_NOT_FOUND));

		const auto withoutExtension = missing.chopped(4) + QStringLiteral(" argument");
		QCOMPARE(parseLaunchCommand(withoutExtension).error, DWORD(ERROR_FILE_NOT_FOUND));

		const auto ambiguous = QDir::toNativeSeparators(
		    directory.filePath(QStringLiteral("Program.exe Files/Vendor/Missing.exe"))
		);
		const auto ambiguousParsed = parseLaunchCommand(ambiguous);
		QCOMPARE(ambiguousParsed.error, DWORD(ERROR_SUCCESS));
		QCOMPARE(
		    ambiguousParsed.executable,
		    QDir::toNativeSeparators(directory.filePath(QStringLiteral("Program.exe")))
		);
		QCOMPARE(ambiguousParsed.argumentTail, QStringLiteral("Files\\Vendor\\Missing.exe"));
		QCOMPARE(parseElevatedLaunchCommand(ambiguous).error, DWORD(ERROR_INVALID_PARAMETER));

		const auto switchLike = QDir::toNativeSeparators(
		    directory.filePath(QStringLiteral("Program -Files/Vendor/Missing.exe"))
		);
		const auto switchLikeParsed = parseLaunchCommand(switchLike);
		QCOMPARE(switchLikeParsed.program, switchLike);
		QCOMPARE(switchLikeParsed.error, DWORD(ERROR_FILE_NOT_FOUND));
		const auto extensionless = directory.filePath(QStringLiteral("Program --switch value"));
		QCOMPARE(parseLaunchCommand(extensionless).error, DWORD(ERROR_INVALID_PARAMETER));
		QCOMPARE(
		    parseLaunchCommand(QStringLiteral("Program Files\\Vendor\\Missing.exe")).error,
		    DWORD(ERROR_INVALID_PARAMETER)
		);
	}

	void quotedSpacedPathKeepsArgumentsSeparate() {
		QTemporaryDir root;
		QVERIFY(root.isValid());
		const auto executable = QDir(root.path()).filePath(QStringLiteral("tool copy.exe"));
		QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), executable));

		const auto parsed = qs::windows::process::parseLaunchCommand(
		    QStringLiteral("\"") + QDir::fromNativeSeparators(executable)
		    + QStringLiteral("\" --flag \"two words\"")
		);

		QCOMPARE(parsed.executable, QDir::toNativeSeparators(executable));
		QCOMPARE(parsed.argumentTail, QStringLiteral("--flag \"two words\""));
	}

	void preservesEmptyArgumentsEscapedQuotesAndTrailingBackslashes() {
		using qs::windows::process::parseLaunchCommand;
		const auto tail = QStringLiteral("\"\" \"say \\\"hi\\\"\" \"two words\\\\\" tail  ");
		const auto bare = parseLaunchCommand(QStringLiteral("tool.exe  \t") + tail);
		QCOMPARE(bare.program, QStringLiteral("tool.exe"));
		QCOMPARE(bare.argumentTail, tail);

		QTemporaryDir root;
		QVERIFY(root.isValid());
		const auto executable = QDir(root.path()).filePath(QStringLiteral("tool copy.exe"));
		QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), executable));
		const auto parsed = parseLaunchCommand(executable + u' ' + tail);
		QCOMPARE(parsed.executable, QDir::toNativeSeparators(executable));
		QCOMPARE(parsed.argumentTail, tail);
	}

	void nonPeTargetsUseTheShell() {
		QTemporaryDir root;
		QVERIFY(root.isValid());
		const auto document = QDir(root.path()).filePath(QStringLiteral("notes.txt"));
		QFile file(document);
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write("notes");
		file.close();

		const auto parsed = qs::windows::process::parseLaunchCommand(QDir::fromNativeSeparators(document));
		QCOMPARE(parsed.kind, ProgramKind::Shell);
		QVERIFY(!parsed.useProcess());
	}

	void missingProgramsStayUnresolved() {
		const auto parsed = qs::windows::process::parseLaunchCommand(
		    QStringLiteral("qs-launch-fixture-missing-program-7f31 --flag")
		);
		QCOMPARE(parsed.program, QStringLiteral("qs-launch-fixture-missing-program-7f31"));
		QVERIFY(parsed.executable.isEmpty());
		QCOMPARE(parsed.kind, ProgramKind::Unresolved);
	}

	void explorerFailureFallsBackOnceWithCleanEnvironment() {
		using namespace qs::windows::process;
		const auto saved = qs::Common::INITIAL_ENVIRONMENT;
		const auto originalQpa = qgetenv("QT_QPA_PLATFORM");
		qs::Common::INITIAL_ENVIRONMENT.insert(
		    QStringLiteral("CAELESTIA_SUPERVISOR_PIPE"), QStringLiteral("pipe")
		);
		qs::Common::INITIAL_ENVIRONMENT.insert(
		    QStringLiteral("CAELESTIA_SUPERVISOR_TOKEN"), QStringLiteral("token")
		);
		qs::Common::INITIAL_ENVIRONMENT.insert(
		    QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("original")
		);
		qs::Common::INITIAL_ENVIRONMENT.insert(QStringLiteral("PATH"), QStringLiteral("original-path"));
		qputenv("QT_QPA_PLATFORM", "shell-pragma");

		auto calls = QStringList();
		auto entries = QStringList();
		auto cleanLaunch = [&](const std::wstring& environment) {
			calls.append(QStringLiteral("clean"));
			auto* cursor = environment.data();
			while (*cursor != L'\0') {
				const auto entry = QString::fromWCharArray(cursor);
				entries.append(entry);
				cursor += entry.size() + 1;
			}
			return detail::launchResultForError(ERROR_SUCCESS);
		};
		const auto result = detail::openWithFallback(
		    [&] {
			    calls.append(QStringLiteral("explorer"));
			    return detail::launchResultForError(ERROR_GEN_FAILURE);
		    },
		    cleanLaunch
		);
		qs::Common::INITIAL_ENVIRONMENT = saved;
		if (originalQpa.isNull()) qunsetenv("QT_QPA_PLATFORM");
		else qputenv("QT_QPA_PLATFORM", originalQpa);

		QVERIFY(result.started());
		QCOMPARE(calls, QStringList({QStringLiteral("explorer"), QStringLiteral("clean")}));
		QVERIFY(entries.contains(QStringLiteral("QT_QPA_PLATFORM=original")));
		QVERIFY(entries.contains(QStringLiteral("PATH=original-path")));
		for (const auto& entry: entries) {
			QVERIFY(!entry.startsWith(QStringLiteral("CAELESTIA_SUPERVISOR_PIPE=")));
			QVERIFY(!entry.startsWith(QStringLiteral("CAELESTIA_SUPERVISOR_TOKEN=")));
		}

		calls.clear();
		const auto explorerResult = detail::openWithFallback(
		    [&] {
			    calls.append(QStringLiteral("explorer"));
			    return detail::launchResultForError(ERROR_SUCCESS);
		    },
		    cleanLaunch
		);
		QVERIFY(explorerResult.started());
		QCOMPARE(calls, QStringList({QStringLiteral("explorer")}));

		calls.clear();
		const auto unknownResult = detail::openWithFallback(
		    [&] {
			    calls.append(QStringLiteral("explorer"));
			    return LaunchResult {
			        .status = LaunchStatus::Indeterminate, .error = ERROR_GEN_FAILURE,
			    };
		    },
		    cleanLaunch
		);
		QCOMPARE(unknownResult.status, LaunchStatus::Indeterminate);
		QCOMPARE(calls, QStringList({QStringLiteral("explorer")}));
	}

	void uacCancellationDoesNotRetry() {
		using namespace qs::windows::process;
		int fallbackCalls = 0;
		auto fallback = [&] {
			++fallbackCalls;
			return detail::launchResultForError(ERROR_SUCCESS);
		};

		const auto cancelled = detail::fallbackOnFailure(
		    detail::launchResultForError(ERROR_CANCELLED), fallback
		);
		QCOMPARE(cancelled.status, LaunchStatus::Cancelled);
		QCOMPARE(cancelled.error, DWORD(ERROR_CANCELLED));
		QCOMPARE(fallbackCalls, 0);

		const auto refused = detail::fallbackOnFailure(
		    detail::launchResultForError(ERROR_ACCESS_DENIED), fallback
		);
		QVERIFY(refused.started());
		QCOMPARE(fallbackCalls, 1);
	}

	void packagedDesktopAliasMustMatchApplicationId() {
		const auto manifest = QByteArray(R"xml(
<Package xmlns="urn:appx-test" xmlns:uap3="urn:uap3-test" xmlns:desktop="urn:desktop-test"
         xmlns:rescap="urn:rescap-test">
  <Applications>
    <Application Id="Other" EntryPoint="Windows.FullTrustApplication">
      <Extensions>
        <uap3:Extension Category="windows.appExecutionAlias"><uap3:AppExecutionAlias>
          <desktop:ExecutionAlias Alias="other.exe"/>
        </uap3:AppExecutionAlias></uap3:Extension>
      </Extensions>
    </Application>
    <Application Id="App" EntryPoint="Windows.FullTrustApplication">
      <Extensions>
        <uap3:Extension Category="windows.appExecutionAlias"><uap3:AppExecutionAlias>
          <desktop:ExecutionAlias Alias="..\bad.exe"/>
          <desktop:ExecutionAlias Alias="wt.exe"/>
        </uap3:AppExecutionAlias></uap3:Extension>
      </Extensions>
    </Application>
    <Application Id="Uwp">
      <Extensions>
        <uap3:Extension Category="windows.appExecutionAlias"><uap3:AppExecutionAlias>
          <desktop:ExecutionAlias Alias="uwp.exe"/>
        </uap3:AppExecutionAlias></uap3:Extension>
      </Extensions>
    </Application>
  </Applications>
  <Capabilities/>
</Package>)xml");
		auto read = [](const QByteArray& xml, QStringView id) {
			auto data = QBuffer();
			data.setData(xml);
			data.open(QIODevice::ReadOnly);
			return qs::windows::sys::readAppxManifest(&data, id);
		};
		const auto terminal = read(manifest, u"App");
		QVERIFY(terminal.applicationFound);
		QVERIFY(!terminal.allowElevation);
		QCOMPARE(terminal.desktopExecutionAliases, QStringList({QStringLiteral("wt.exe")}));
		const auto other = read(manifest, u"Other");
		QCOMPARE(other.desktopExecutionAliases, QStringList({QStringLiteral("other.exe")}));
		QVERIFY(!read(manifest, u"app").applicationFound);
		QVERIFY(read(manifest, u"Uwp").desktopExecutionAliases.isEmpty());

		auto allowed = manifest;
		allowed.replace(
		    "<Capabilities/>",
		    "<Capabilities><rescap:Capability Name=\"allowElevation\"/></Capabilities>"
		);
		QVERIFY(read(allowed, u"App").allowElevation);
		QVERIFY(!read(allowed + "<broken", u"App").applicationFound);
	}
	void executableTokenEndsBeforeArgumentPaths() {
		using namespace qs::windows::process;
		QTemporaryDir root;
		QVERIFY(root.isValid());
		QVERIFY(QDir(root.path()).mkpath(QStringLiteral("tools")));
		const auto executable = QDir::toNativeSeparators(
		    QDir(root.path()).filePath(QStringLiteral("tools/editor.exe"))
		);
		QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), executable));

		const auto withDocument = parseLaunchCommand(executable + QStringLiteral(" notes.txt"));
		QCOMPARE(withDocument.error, DWORD(ERROR_SUCCESS));
		QCOMPARE(withDocument.executable, executable);
		QCOMPARE(withDocument.argumentTail, QStringLiteral("notes.txt"));

		const auto withRelativePath = parseLaunchCommand(QStringLiteral("tool.exe src\\file.cpp"));
		QCOMPARE(withRelativePath.error, DWORD(ERROR_SUCCESS));
		QCOMPARE(withRelativePath.program, QStringLiteral("tool.exe"));
		QCOMPARE(withRelativePath.argumentTail, QStringLiteral("src\\file.cpp"));
	}

	void elevatedParsingRejectsAmbiguousUnquotedPrefixes() {
		using namespace qs::windows::process;
		QTemporaryDir root;
		QVERIFY(root.isValid());
		const auto bin = QDir::toNativeSeparators(QDir(root.path()).filePath(QStringLiteral("Bin.exe")));
		QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), bin));

		const auto ambiguous = parseElevatedLaunchCommand(
		    bin + QStringLiteral(" - staging\\Target.exe")
		);
		QCOMPARE(ambiguous.error, DWORD(ERROR_INVALID_PARAMETER));
		QVERIFY(ambiguous.executable.isEmpty());

		QVERIFY(QDir(root.path()).mkpath(QStringLiteral("bin dir")));
		const auto target = QDir::toNativeSeparators(
		    QDir(root.path()).filePath(QStringLiteral("bin dir/target.exe"))
		);
		QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), target));
		const auto quoted = parseElevatedLaunchCommand(
		    u'"' + target + QStringLiteral("\" --flag")
		);
		QCOMPARE(quoted.error, DWORD(ERROR_SUCCESS));
		QCOMPARE(quoted.executable, target);
		QCOMPARE(quoted.argumentTail, QStringLiteral("--flag"));
	}

	void appExecAliasPayloadMatchesExactPackageIdentity() {
		using namespace qs::windows::sys;
		const auto family = QStringLiteral("Microsoft.WindowsTerminal_8wekyb3d8bbwe");
		const auto aumid = family + QStringLiteral("!App");
		const auto target = QStringLiteral(
		    "C:\\Program Files\\WindowsApps\\Microsoft.WindowsTerminal_1.0_x64__8wekyb3d8bbwe\\wt.exe"
		);
		const auto parsed = parseAppExecAliasPayload(appExecPayload(family, aumid, target));
		QVERIFY(parsed.has_value());
		QCOMPARE(parsed->packageFamilyName, family);
		QCOMPARE(parsed->aumid, aumid);
		QCOMPARE(parsed->targetPath, QDir::toNativeSeparators(target));
		QVERIFY(appExecAliasMatches(*parsed, family, aumid));
		QVERIFY(!appExecAliasMatches(*parsed, family, family + QStringLiteral("!Other")));
		QVERIFY(!appExecAliasMatches(
		    *parsed, QStringLiteral("Microsoft.Other_8wekyb3d8bbwe"), aumid
		));
		QVERIFY(!parseAppExecAliasPayload(appExecPayload(family, aumid, target, 2)).has_value());
		QVERIFY(!parseAppExecAliasPayload(appExecPayload(family, aumid, target).chopped(3)).has_value());
	}


	void elevatedBoundaryRulesAreSharedByExplicitAndAutomaticElevation() {
		using namespace qs::windows::process;
		QTemporaryDir root;
		QVERIFY(root.isValid());
		const auto bin = QDir::toNativeSeparators(QDir(root.path()).filePath(QStringLiteral("Bin.exe")));
		QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), bin));

		const auto ambiguous = bin + QStringLiteral(" Staging Target.exe");
		const auto parsed = parseLaunchCommand(ambiguous);
		QCOMPARE(parsed.error, DWORD(ERROR_SUCCESS));
		QVERIFY(!canElevateParsedCommand(parsed));
		QVERIFY(!canUseAutomaticElevation(parsed, ERROR_ELEVATION_REQUIRED));
		QCOMPARE(parseElevatedLaunchCommand(ambiguous).error, DWORD(ERROR_INVALID_PARAMETER));

		const auto quoted = parseElevatedLaunchCommand(
		    u'"' + bin + QStringLiteral("\" Staging Target.exe")
		);
		QCOMPARE(quoted.error, DWORD(ERROR_SUCCESS));
		QVERIFY(canElevateParsedCommand(quoted));

		const auto bare = parseElevatedLaunchCommand(QStringLiteral("wt.exe -p PowerShell"));
		QCOMPARE(bare.error, DWORD(ERROR_SUCCESS));
		QVERIFY(canElevateParsedCommand(bare));
		QCOMPARE(
		    parseElevatedLaunchCommand(QStringLiteral("wt.exe src\\file.cpp")).error,
		    DWORD(ERROR_INVALID_PARAMETER)
		);
		const auto quotedArgument = parseElevatedLaunchCommand(
		    QStringLiteral("wt.exe \"src\\file.cpp\"")
		);
		QCOMPARE(quotedArgument.error, DWORD(ERROR_SUCCESS));

		// A structured target has an explicit executable boundary, so trailing
		// arguments cannot make it part of a longer unquoted path.
		QCOMPARE(validateElevatedTarget(bin), DWORD(ERROR_SUCCESS));
		QCOMPARE(validateElevatedTarget(root.path()), DWORD(ERROR_INVALID_PARAMETER));
	}

	void ambiguousCommandsUseOnlyNonElevatingCreateProcessRoute() {
		using namespace qs::windows::process;
		QTemporaryDir root;
		QVERIFY(root.isValid());
		const auto bin = QDir::toNativeSeparators(QDir(root.path()).filePath(QStringLiteral("Bin.exe")));
		QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), bin));
		const auto parsed = parseLaunchCommand(bin + QStringLiteral(" Staging Target.exe"));
		QCOMPARE(parsed.error, DWORD(ERROR_SUCCESS));
		QVERIFY(parsed.useProcess());

		auto explorerCalls = 0;
		auto processCalls = 0;
		auto shellCalls = 0;
		auto automaticElevationAllowed = true;
		const auto result = detail::routeLaunchCommand(
		    parsed,
		    [&] {
			    ++explorerCalls;
			    return LaunchResult {.status = LaunchStatus::Started};
		    },
		    [&](bool allowAutomaticElevation, std::wstring&) {
			    ++processCalls;
			    automaticElevationAllowed = allowAutomaticElevation;
			    return detail::ProcessRouteResult {
			        .result = detail::launchResultForError(ERROR_INVALID_PARAMETER),
			    };
		    },
		    [&](std::wstring&) {
			    ++shellCalls;
			    return LaunchResult {.status = LaunchStatus::Started};
		    }
		);
		QCOMPARE(result.error, DWORD(ERROR_INVALID_PARAMETER));
		QCOMPARE(explorerCalls, 0);
		QCOMPARE(processCalls, 1);
		QCOMPARE(shellCalls, 0);
		QVERIFY(!automaticElevationAllowed);
	}

	void bareCommandLooksUpPathBeforeRejectingPathArguments() {
		using namespace qs::windows::process;
		QTemporaryDir root;
		QVERIFY(root.isValid());
		const auto tool = QDir::toNativeSeparators(QDir(root.path()).filePath(QStringLiteral("tool.exe")));
		QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), tool));

		const auto oldPath = qgetenv("PATH");
		qputenv("PATH", QDir::toNativeSeparators(root.path()).toUtf8() + ';' + oldPath);
		const auto parsed = parseLaunchCommand(QStringLiteral("tool src\\file.cpp"));
		if (oldPath.isNull()) qunsetenv("PATH");
		else qputenv("PATH", oldPath);

		QCOMPARE(parsed.error, DWORD(ERROR_SUCCESS));
		QCOMPARE(parsed.program, QStringLiteral("tool"));
		QCOMPARE(parsed.executable, tool);
		QCOMPARE(parsed.argumentTail, QStringLiteral("src\\file.cpp"));
	}

	void bareBatchScriptUsesNonElevatingNormalShellRoute() {
		using namespace qs::windows::process;
		QTemporaryDir root;
		QVERIFY(root.isValid());
		const auto tool = QDir::toNativeSeparators(QDir(root.path()).filePath(QStringLiteral("tool.cmd")));
		QFile file(tool);
		QVERIFY(file.open(QIODevice::WriteOnly));
		QVERIFY(file.write("@echo off\r\n") != -1);
		file.close();

		const auto command = QStringLiteral("tool src\\file.cpp");
		const auto oldPath = qgetenv("PATH");
		qputenv("PATH", QDir::toNativeSeparators(root.path()).toUtf8() + ';' + oldPath);
		const auto parsed = parseLaunchCommand(command);
		const auto elevated = parseElevatedLaunchCommand(command);
		if (oldPath.isNull()) qunsetenv("PATH");
		else qputenv("PATH", oldPath);

		QCOMPARE(parsed.error, DWORD(ERROR_SUCCESS));
		QCOMPARE(parsed.program, QStringLiteral("tool"));
		QCOMPARE(parsed.executable, tool);
		QCOMPARE(parsed.kind, ProgramKind::Shell);
		QVERIFY(!parsed.useProcess());
		QVERIFY(!canElevateParsedCommand(parsed));
		QVERIFY(canUseNormalShellOpen(parsed));
		QCOMPARE(elevated.error, DWORD(ERROR_INVALID_PARAMETER));

		auto explorerCalls = 0;
		auto processCalls = 0;
		auto shellCalls = 0;
		const auto result = detail::routeLaunchCommand(
		    parsed,
		    [&] {
			    ++explorerCalls;
			    return LaunchResult {.status = LaunchStatus::Started};
		    },
		    [&](bool, std::wstring&) {
			    ++processCalls;
			    return detail::ProcessRouteResult {
			        .result = detail::launchResultForError(ERROR_INVALID_PARAMETER),
			    };
		    },
		    [&](std::wstring&) {
			    ++shellCalls;
			    return LaunchResult {.status = LaunchStatus::Started};
		    }
		);
		QCOMPARE(result.status, LaunchStatus::Started);
		QCOMPARE(explorerCalls, 1);
		QCOMPARE(processCalls, 0);
		QCOMPARE(shellCalls, 0);
	}

	void existingDirectoryTargetsUseShellOpenButNeverElevation() {
		using namespace qs::windows::process;
		QTemporaryDir root;
		QVERIFY(root.isValid());
		const auto directory = QDir::toNativeSeparators(root.path());
		const auto quoted = parseLaunchCommand(u'"' + directory + u'"');
		QCOMPARE(quoted.error, DWORD(ERROR_SUCCESS));
		QCOMPARE(quoted.executable, directory);
		QCOMPARE(quoted.kind, ProgramKind::Shell);
		QCOMPARE(parseElevatedLaunchCommand(u'"' + directory + u'"').error, DWORD(ERROR_INVALID_PARAMETER));
		QCOMPARE(validateElevatedTarget(directory), DWORD(ERROR_INVALID_PARAMETER));
	}

	void extendedPathPrefixesAreStrippedBeforeShellExecution() {
		using namespace qs::windows::sys;
		QCOMPARE(
		    stripExtendedPathPrefix(QStringLiteral("\\\\?\\C:\\Temp\\app.exe")),
		    QStringLiteral("C:\\Temp\\app.exe")
		);
		QCOMPARE(
		    stripExtendedPathPrefix(QStringLiteral("\\\\?\\UNC\\server\\share\\file.exe")),
		    QStringLiteral("\\\\server\\share\\file.exe")
		);
		QVERIFY(!stripExtendedPathPrefix(QStringLiteral("\\\\?\\C:\\Temp\\app.exe"))
		            .startsWith(QStringLiteral("\\\\?\\"), Qt::CaseInsensitive));
	}

	void packageTargetsAreCanonicalAndConfinedToInstallRoot() {
		using namespace qs::windows::sys;
		QTemporaryDir root;
		QVERIFY(root.isValid());
		QVERIFY(QDir(root.path()).mkpath(QStringLiteral("package")));
		QVERIFY(QDir(root.path()).mkpath(QStringLiteral("outside")));
		const auto packageRoot = QDir::toNativeSeparators(
		    QDir(root.path()).filePath(QStringLiteral("package"))
		);
		const auto inside = QDir::toNativeSeparators(
		    QDir(packageRoot).filePath(QStringLiteral("app.exe"))
		);
		const auto outside = QDir::toNativeSeparators(
		    QDir(root.path()).filePath(QStringLiteral("outside/evil.exe"))
		);
		QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), inside));
		QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), outside));

		const auto canonicalInside = canonicalPackageTargetInsideRoot(inside, packageRoot);
		QVERIFY(canonicalInside.has_value());
		QCOMPARE(*canonicalInside, canonicalFilesystemPath(inside));
		QVERIFY(!canonicalInside->startsWith(
		    QStringLiteral("\\\\?\\"), Qt::CaseInsensitive
		));
		QCOMPARE(canonicalInside->at(1), u':');
		QVERIFY(!canonicalPackageTargetInsideRoot(outside, packageRoot).has_value());

		// Create a real NTFS junction inside the package root. Junction creation
		// does not require elevation, and the final-path resolver must follow it.
		const auto outsideRoot = QDir::toNativeSeparators(
		    QDir(root.path()).filePath(QStringLiteral("outside"))
		);
		const auto junctionRoot = QDir::toNativeSeparators(
		    QDir(packageRoot).filePath(QStringLiteral("junction"))
		);
		const auto linkExit = QProcess::execute(
		    QStringLiteral("cmd.exe"),
		    {QStringLiteral("/c"), QStringLiteral("mklink"), QStringLiteral("/J"), junctionRoot, outsideRoot}
		);
		QCOMPARE(linkExit, 0);
		const auto junctionInput = QDir::toNativeSeparators(
		    QDir(junctionRoot).filePath(QStringLiteral("evil.exe"))
		);
		QVERIFY(QFileInfo::exists(junctionInput));
		const auto junctionCanonical = canonicalFilesystemPath(junctionInput);
		const auto outsideCanonicalPath = canonicalFilesystemPath(outside);
		QVERIFY(!junctionCanonical.isEmpty());
		QVERIFY(!outsideCanonicalPath.isEmpty());
		QCOMPARE(junctionCanonical, outsideCanonicalPath);
		QVERIFY(!canonicalPackageTargetInsideRoot(junctionInput, packageRoot).has_value());

		// The injected resolver seam still covers canonicalization failures and
		// exact target mismatches without depending on machine state.
		const auto outsideCanonical = canonicalFilesystemPath(outside);
		const CanonicalPathProvider resolver = [&](const QString& path) {
			if (QDir::toNativeSeparators(path) == junctionInput) return outsideCanonical;
			return canonicalFilesystemPath(path);
		};
		QVERIFY(!canonicalPackageTargetInsideRoot(junctionInput, packageRoot, resolver).has_value());
	}

	void helperReplyProtocolSeparatesFailureFromUncertainty() {
		using namespace qs::windows::process;
		const auto isolated = [](detail::IsolatedProcessOutcome outcome, DWORD error, DWORD exitCode, DWORD pid) {
			auto result = detail::IsolatedProcessResult();
			result.outcome = outcome;
			result.error = error;
			result.exitCode = exitCode;
			result.processId = pid;
			return result;
		};

		const auto preCreateFailure = detail::isolatedHelperLaunchResult(
		    isolated(detail::IsolatedProcessOutcome::Failed, ERROR_ACCESS_DENIED, 0, 0)
		);
		QCOMPARE(preCreateFailure.status, LaunchStatus::Failed);
		QCOMPARE(preCreateFailure.error, DWORD(ERROR_ACCESS_DENIED));

		for (const auto& uncertain: {
		         isolated(detail::IsolatedProcessOutcome::Failed, ERROR_GEN_FAILURE, 0, 123),
		         isolated(detail::IsolatedProcessOutcome::TimedOut, ERROR_TIMEOUT, 0, 123),
		         isolated(detail::IsolatedProcessOutcome::Exited, ERROR_SUCCESS, 42, 123),
		         isolated(detail::IsolatedProcessOutcome::Exited, ERROR_SUCCESS, DWORD(0xc0000005), 123),
		     }) {
			QCOMPARE(detail::isolatedHelperLaunchResult(uncertain).status, LaunchStatus::Indeterminate);
		}

		const auto failed = detail::isolatedHelperLaunchResult(isolated(
		    detail::IsolatedProcessOutcome::Exited,
		    ERROR_SUCCESS,
		    detail::encodeHelperLaunchReply(LaunchStatus::Failed, ERROR_FILE_NOT_FOUND),
		    123
		));
		QCOMPARE(failed.status, LaunchStatus::Failed);
		QCOMPARE(failed.error, DWORD(ERROR_FILE_NOT_FOUND));

		const auto started = detail::isolatedHelperLaunchResult(isolated(
		    detail::IsolatedProcessOutcome::Exited,
		    ERROR_SUCCESS,
		    detail::encodeHelperLaunchReply(LaunchStatus::Started, ERROR_SUCCESS),
		    123
		));
		QCOMPARE(started.status, LaunchStatus::Started);

		const auto cancelled = detail::isolatedHelperLaunchResult(isolated(
		    detail::IsolatedProcessOutcome::Exited,
		    ERROR_SUCCESS,
		    detail::encodeHelperLaunchReply(LaunchStatus::Cancelled, ERROR_CANCELLED),
		    123
		));
		QCOMPARE(cancelled.status, LaunchStatus::Cancelled);
	}

	void generalWorkerRunasRequestsElevationHandoff() {
		using namespace qs::windows::process;
		QTemporaryDir root;
		QVERIFY(root.isValid());
		const auto missingExe = QDir::toNativeSeparators(root.filePath(QStringLiteral("missing-fixture.exe")));

		const auto generalDeadline = qs::windows::LaunchDeadline::afterMilliseconds(1000)
		    .forExecutionContext(qs::windows::LaunchExecutionContext::GeneralWorker);
		const auto handoff = shellExecuteTargetWithin(
		    missingExe,
		    {},
		    {},
		    QStringLiteral("runas"),
		    nullptr,
		    false,
		    false,
		    generalDeadline
		);
		QCOMPARE(handoff.status, LaunchStatus::ElevationRequired);
		QCOMPARE(handoff.error, DWORD(ERROR_ELEVATION_REQUIRED));

		const auto callerDeadline = qs::windows::LaunchDeadline::afterMilliseconds(1000);
		const auto caller = shellExecuteTargetWithin(
		    missingExe,
		    {},
		    {},
		    QStringLiteral("runas"),
		    nullptr,
		    false,
		    false,
		    callerDeadline
		);
		QCOMPARE(caller.status, LaunchStatus::Failed);
		QCOMPARE(caller.error, DWORD(ERROR_FILE_NOT_FOUND));
	}

	void runasDeadlineIsRecheckedAfterTargetValidation() {
		using namespace qs::windows::process;
		QTemporaryDir root;
		QVERIFY(root.isValid());
		const auto missingExe = QDir::toNativeSeparators(root.filePath(QStringLiteral("missing-fixture.exe")));
		const auto deadline = qs::windows::LaunchDeadline::afterMilliseconds(100)
		    .forExecutionContext(qs::windows::LaunchExecutionContext::ElevationWorker);

		detail::setValidateElevatedTargetHookForTest([deadline] {
			while (!deadline.expired()) Sleep(1);
		});
		const auto resetHook = qScopeGuard([] { detail::setValidateElevatedTargetHookForTest({}); });
		const auto result = shellExecuteTargetWithin(
		    missingExe,
		    {},
		    {},
		    QStringLiteral("runas"),
		    nullptr,
		    false,
		    false,
		    deadline
		);
		QCOMPARE(result.status, LaunchStatus::TimedOut);
		QCOMPARE(result.error, DWORD(ERROR_TIMEOUT));
	}

	void runasDeadlineIsRecheckedInsideShellExecuteEx() {
		using namespace qs::windows::process;
		QTemporaryDir root;
		QVERIFY(root.isValid());
		const auto missingExe = QDir::toNativeSeparators(root.filePath(QStringLiteral("missing-fixture.exe")));
		const auto deadline = qs::windows::LaunchDeadline::afterMilliseconds(100)
		    .forExecutionContext(qs::windows::LaunchExecutionContext::ElevationWorker);

		auto setupReached = false;
		detail::setShellExecuteExSetupHookForTest([deadline, &setupReached] {
			setupReached = true;
			while (!deadline.expired()) Sleep(1);
		});
		const auto resetHook = qScopeGuard([] { detail::setShellExecuteExSetupHookForTest({}); });
		const auto result = shellExecuteTargetWithin(
		    missingExe,
		    {},
		    {},
		    QStringLiteral("runas"),
		    nullptr,
		    false,
		    false,
		    deadline
		);
		QVERIFY(setupReached);
		QCOMPARE(result.status, LaunchStatus::TimedOut);
		QCOMPARE(result.error, DWORD(ERROR_TIMEOUT));
	}

	void fileLocationSelectionHonorsAnExpiredDeadline() {
		using namespace qs::windows::process;
		const auto expired = qs::windows::LaunchDeadline::afterMilliseconds(0);
		const auto result = openFileLocationWithin(
		    QStringLiteral("C:\\missing-fixture.lnk"), QStringLiteral("C:\\missing-fixture.exe"), expired
		);
		QCOMPARE(result.status, LaunchStatus::TimedOut);
		QCOMPARE(result.error, DWORD(ERROR_TIMEOUT));
	}

	void fileLocationShortcutScanRunsInsideRealHelper() {
		using namespace qs::windows::process;
		QTemporaryDir root;
		QVERIFY(root.isValid());
		QVERIFY(QDir(root.path()).mkpath(QStringLiteral("scan")));
		const auto scanRoot = QDir::toNativeSeparators(root.filePath(QStringLiteral("scan")));
		const auto target = QDir::toNativeSeparators(root.filePath(QStringLiteral("fixture target.exe")));
		QFile targetFile(target);
		QVERIFY(targetFile.open(QIODevice::WriteOnly));
		targetFile.write("fixture");
		targetFile.close();

		const auto discovered = QDir::toNativeSeparators(
		    QDir(scanRoot).filePath(QStringLiteral("Fixture.lnk"))
		);
		QVERIFY(createShortcut(discovered, target));
		const auto missingPreferred = QDir::toNativeSeparators(
		    root.filePath(QStringLiteral("missing-preferred.lnk"))
		);
		const auto tracePath = QDir::toNativeSeparators(
		    root.filePath(QStringLiteral("location-trace.txt"))
		);

		const auto savedEnvironment = qs::Common::INITIAL_ENVIRONMENT;
		const auto restoreEnvironment = qScopeGuard([&] {
			qs::Common::INITIAL_ENVIRONMENT = savedEnvironment;
		});
		qs::Common::INITIAL_ENVIRONMENT = QProcessEnvironment::systemEnvironment();
		qs::Common::INITIAL_ENVIRONMENT.insert(QStringLiteral("QS_PORTABLE_SUITE"), QStringLiteral("process_launch"));
		qs::Common::INITIAL_ENVIRONMENT.insert(QStringLiteral("QS_TEST_OPEN_LOCATION_TRACE"), tracePath);
		qs::Common::INITIAL_ENVIRONMENT.insert(QStringLiteral("QS_TEST_OPEN_LOCATION_MODE"), QStringLiteral("success"));

		auto request = FileLocationRequest();
		request.shortcutPath = missingPreferred;
		request.targetPath = target;
		request.name = QStringLiteral("Fixture");
		request.discoverShortcut = true;
		request.useDefaultShortcutRoots = false;
		request.shortcutRoots = {scanRoot};

		const auto result = openFileLocationWithin(request, qs::windows::LaunchDeadline::afterMilliseconds(5000));
		QCOMPARE(result.status, LaunchStatus::Started);
		QCOMPARE(result.error, DWORD(ERROR_SUCCESS));

		QFile trace(tracePath);
		QVERIFY(trace.open(QIODevice::ReadOnly));
		const auto attempts = QString::fromUtf8(trace.readAll()).split(u'\n', Qt::SkipEmptyParts);
		QCOMPARE(attempts, QStringList({discovered}));
	}

	void shellActionRequestIdsAreMonotonic() {
		const auto first = qs::windows::sys::detail::nextShellActionRequestId();
		const auto second = qs::windows::sys::detail::nextShellActionRequestId();
		const auto third = qs::windows::sys::detail::nextShellActionRequestId();
		QVERIFY(second > first);
		QVERIFY(third > second);
		auto queued = QVariantMap();
		qs::windows::sys::detail::addShellActionRequestId(queued, second);
		QCOMPARE(queued.value(QStringLiteral("requestId")).value<quint64>(), second);
	}

	void appsFolderFallbackPreservesActivationManagerRoute() {
		using qs::windows::process::LaunchResult;
		using qs::windows::process::LaunchStatus;
		using qs::windows::sys::detail::launchAppsFolderTokenWithFallback;

		const auto validToken = QStringLiteral("Microsoft.WindowsTerminal_8wekyb3d8bbwe!App");
		const auto validDir = QStringLiteral("C:\\Users\\Public");
		const auto validArgs = QStringLiteral("--new-tab");

		// Invalid inputs (empty token or embedded NUL in any field) never reach shell or activation.
		int shellCalls = 0;
		int activateCalls = 0;
		const auto nulToken = QStringLiteral("App") + QChar(0) + QStringLiteral("Extra");
		const auto nulDir = QStringLiteral("C:\\Dir") + QChar(0) + QStringLiteral("Extra");
		const auto nulArgs = QStringLiteral("--flag") + QChar(0) + QStringLiteral("Extra");
		QCOMPARE(
		    launchAppsFolderTokenWithFallback(
		        QString(),
		        validDir,
		        validArgs,
		        [&] {
			        ++shellCalls;
			        return LaunchResult {.status = LaunchStatus::Started, .error = ERROR_SUCCESS};
		        },
		        [&] {
			        ++activateCalls;
			        return true;
		        }
		    ),
		    static_cast<DWORD>(ERROR_FILE_NOT_FOUND)
		);
		for (const auto& [tok, dir, args]: std::array<std::tuple<QString, QString, QString>, 3> {{
		         {nulToken, validDir, validArgs},
		         {validToken, nulDir, validArgs},
		         {validToken, validDir, nulArgs},
		     }}) {
			QCOMPARE(
			    launchAppsFolderTokenWithFallback(
			        tok,
			        dir,
			        args,
			        [&] {
				        ++shellCalls;
				        return LaunchResult {.status = LaunchStatus::Failed, .error = ERROR_INVALID_PARAMETER};
			        },
			        [&] {
				        ++activateCalls;
				        return true;
			        }
			    ),
			    static_cast<DWORD>(ERROR_INVALID_PARAMETER)
			);
		}
		QCOMPARE(shellCalls, 0);
		QCOMPARE(activateCalls, 0);

		// ShellExecute success skips activation fallback.
		const auto started = launchAppsFolderTokenWithFallback(
		    validToken,
		    validDir,
		    validArgs,
		    [] { return LaunchResult {.status = LaunchStatus::Started, .error = ERROR_SUCCESS}; },
		    [&] {
			    ++activateCalls;
			    return true;
		    }
		);
		QCOMPARE(started, static_cast<DWORD>(ERROR_SUCCESS));
		QCOMPARE(activateCalls, 0);

		// ShellExecute failure falls back to IApplicationActivationManager and succeeds.
		const auto activated = launchAppsFolderTokenWithFallback(
		    validToken,
		    validDir,
		    validArgs,
		    [] { return LaunchResult {.status = LaunchStatus::Failed, .error = ERROR_FILE_NOT_FOUND}; },
		    [&] {
			    ++activateCalls;
			    return true;
		    }
		);
		QCOMPARE(activated, static_cast<DWORD>(ERROR_SUCCESS));
		QCOMPARE(activateCalls, 1);

		// Both routes failing preserves the shell error code.
		const auto failed = launchAppsFolderTokenWithFallback(
		    validToken,
		    validDir,
		    validArgs,
		    [] { return LaunchResult {.status = LaunchStatus::Failed, .error = ERROR_ACCESS_DENIED}; },
		    [&] {
			    ++activateCalls;
			    return false;
		    }
		);
		QCOMPARE(failed, static_cast<DWORD>(ERROR_ACCESS_DENIED));
		QCOMPARE(activateCalls, 2);

		// Cancelled, indeterminate, and invalid-parameter rejections do not retry activation.
		for (const auto& rejected: std::array<LaunchResult, 3> {{
		         {.status = LaunchStatus::Cancelled, .error = ERROR_CANCELLED},
		         {.status = LaunchStatus::Indeterminate, .error = ERROR_GEN_FAILURE},
		         {.status = LaunchStatus::Failed, .error = ERROR_INVALID_PARAMETER},
		     }}) {
			QCOMPARE(
			    launchAppsFolderTokenWithFallback(
			        validToken,
			        validDir,
			        validArgs,
			        [&] { return rejected; },
			        [&] {
				        ++activateCalls;
				        return true;
			        }
			    ),
			    rejected.error
			);
		}
		QCOMPARE(activateCalls, 2);
	}

};

int main(int argc, char** argv) {
	if (const auto result = qs::windows::process::runShellOpenHelper(argc, argv)) {
		return static_cast<int>(*result);
	}

	QCoreApplication app(argc, argv);
	ProcessLaunchTest test;
	return QTest::qExec(&test, argc, argv);
}

#include "process_launch_test.moc"
