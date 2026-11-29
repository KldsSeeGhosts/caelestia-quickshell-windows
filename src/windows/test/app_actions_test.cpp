#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>

#include <qcoreapplication.h>
#include <qdir.h>
#include <qelapsedtimer.h>
#include <qfile.h>
#include <qsignalspy.h>
#include <qtemporarydir.h>
#include <qtest.h>
#include <qthread.h>
#include <qvector.h>

#include <qt_windows.h>

#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <winioctl.h>
#include <wrl/client.h>

#include "../process_launch.hpp"
#include "../system/app_actions.hpp"

using Microsoft::WRL::ComPtr;

using ShellExecuteInvoker = std::function<qs::windows::process::LaunchResult(
    const QString&,
    const QString&,
    const QString&,
    const QString&,
    HWND,
    bool,
    bool
)>;
using OpenFileLocationInvoker = std::function<qs::windows::process::LaunchResult(
    const qs::windows::process::FileLocationRequest&,
    const qs::windows::LaunchDeadline&
)>;
using KnownFolderPathInvoker = std::function<HRESULT(const GUID&, DWORD, QString*)>;
using ReparsePointInvoker = std::function<bool(const QString&, DWORD*, QString*, bool*)>;

namespace qs::windows::sys::test {
void setParsingNameForId(const QString& id, const QString& token);
void setLinkTargetForId(const QString& id, const QString& target);
void setShortcutPathForId(const QString& id, const QString& path);
void clearParsingNames();
void setPropertiesInvokerForTest(const std::function<DWORD(const QString&, HWND, DWORD)>& invoker);
void setShortcutRootsForTest(const QStringList& roots);
void setDriveTypeInvokerForTest(const std::function<UINT(const QString&)>& invoker);
void setFileAttributesInvokerForTest(const std::function<DWORD(const QString&)>& invoker);
void setKnownFolderPathInvokerForTest(const KnownFolderPathInvoker& invoker);
void setReparsePointInvokerForTest(const ReparsePointInvoker& invoker);
void setDirectoryScanObserverForTest(const std::function<void(const QString&)>& observer);
void setLinkReaderObserverForTest(const std::function<void(const QString&)>& observer);
void setNegativeShortcutCacheTtlMsForTest(int ttlMs);
bool waitForShortcutDiscoveryIdleForTest(int timeoutMs);
void notifyApplicationsChangedForTest();
void setShellExecuteTargetInvokerForTest(const ShellExecuteInvoker& invoker);
void setOpenFileLocationInvokerForTest(const OpenFileLocationInvoker& invoker);
void resetPropertiesTestHooks();
} // namespace qs::windows::sys::test

using qs::windows::sys::AppActions;

namespace {

struct InvokeLog {
	int calls = 0;
	QString path;
	DWORD flags = 0;
	DWORD error = ERROR_SUCCESS;
};

struct ShellExecuteLog {
	int calls = 0;
	QString target;
	QString verb;
	bool invokeIdList = false;
};

QString writeFile(QTemporaryDir& directory, const QString& name) {
	const auto path = directory.filePath(name);
	QFile file(path);
	if (!file.open(QFile::WriteOnly)) return {};
	file.write("fixture");
	return QDir::toNativeSeparators(path);
}

bool createShortcut(const QString& shortcutPath, const QString& target) {
	const auto com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	if (FAILED(com)) return false;

	auto ok = false;
	ComPtr<IShellLinkW> link;
	if (SUCCEEDED(CoCreateInstance(
	        CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)
	    )))
	{
		if (target.startsWith(QStringLiteral("shell::"), Qt::CaseInsensitive)) {
			PIDLIST_ABSOLUTE pidl = nullptr;
			if (SUCCEEDED(SHParseDisplayName(target.toStdWString().c_str(), nullptr, &pidl, 0, nullptr))) {
				ok = SUCCEEDED(link->SetIDList(pidl));
				ILFree(pidl);
			}
		} else {
			ok = SUCCEEDED(link->SetPath(target.toStdWString().c_str()));
		}

		if (ok) {
			ComPtr<IPersistFile> persist;
			const auto query = link->QueryInterface(IID_PPV_ARGS(&persist));
			auto save = HRESULT(E_FAIL);
			if (SUCCEEDED(query)) save = persist->Save(shortcutPath.toStdWString().c_str(), TRUE);
			ok = SUCCEEDED(query) && SUCCEEDED(save);
		}
	}

	link.Reset();
	CoUninitialize();
	return ok;
}

class AppActionsTest: public QObject {
	Q_OBJECT;

	void installInvoker(InvokeLog& log) {
		qs::windows::sys::test::setPropertiesInvokerForTest([&log](const QString& path, HWND, DWORD flags) {
			log.calls++;
			log.path = path;
			log.flags = flags;
			return log.error;
		});
	}

	void verifySynchronousFlags(DWORD flags) {
		QVERIFY((flags & SEE_MASK_ASYNCOK) == 0);
		QVERIFY((flags & SEE_MASK_INVOKEIDLIST) != 0);
		QVERIFY((flags & SEE_MASK_FLAG_NO_UI) != 0);
	}

	bool resolveInfo(AppActions& actions, const QString& entryId, QVariantMap& out) {
		QSignalSpy updated(&actions, &AppActions::appInfoUpdated);
		auto info = actions.info(entryId);
		if (!info.value(QStringLiteral("propertiesPending")).toBool()) {
			out = info;
			return true;
		}
		const auto requestId = info.value(QStringLiteral("requestId")).toULongLong();
		const auto generation = info.value(QStringLiteral("catalogGeneration")).toULongLong();
		const auto normalizedId = entryId.toLower();
		const auto matched = QTest::qWaitFor(
		    [&]() {
			    for (const auto& call: updated) {
				    if (call.size() == 4 && call.at(0).toString() == normalizedId
				        && call.at(1).toULongLong() == requestId
				        && call.at(2).toULongLong() == generation)
				    {
					    out = call.at(3).toMap();
					    return true;
				    }
			    }
			    return false;
		    },
		    5000
		);
		return matched;
	}

private slots:
	void init() {
		qs::windows::sys::test::resetPropertiesTestHooks();
		qs::windows::sys::test::clearParsingNames();
		qs::windows::sys::test::setShellExecuteTargetInvokerForTest({});
		qs::windows::sys::test::setOpenFileLocationInvokerForTest({});
		qs::windows::sys::test::setShortcutRootsForTest({});
	}

	void cleanup() {
		qs::windows::sys::test::resetPropertiesTestHooks();
		qs::windows::sys::test::clearParsingNames();
		qs::windows::sys::test::setShellExecuteTargetInvokerForTest({});
		qs::windows::sys::test::setOpenFileLocationInvokerForTest({});
	}

	void unknownEntryRejectsProperties() {
		AppActions actions;
		QSignalSpy errors(&actions, &AppActions::lastErrorChanged);

		QVERIFY(!actions.openProperties(QStringLiteral("missing-fixture-entry")));
		QCOMPARE(actions.lastError(), QStringLiteral("The application entry is not available"));
		QCOMPARE(errors.size(), 1);
		QCOMPARE(
		    actions.info(QStringLiteral("missing-fixture-entry"))
		        .value(QStringLiteral("canOpenProperties"))
		        .toBool(),
		    false
		);
	}

	void propertiesStartMenuRootsDoNotVerifyKnownFolders() {
		qs::windows::sys::test::resetPropertiesTestHooks();
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		const auto target = writeFile(directory, QStringLiteral("fixture.exe"));
		QVERIFY(!target.isEmpty());
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-known-folder"), target);

		std::mutex flagsMutex;
		QVector<DWORD> folderFlags;
		qs::windows::sys::test::setKnownFolderPathInvokerForTest(
		    [&](const GUID&, DWORD flags, QString*) {
			    std::lock_guard lock(flagsMutex);
			    folderFlags.append(flags);
			    return E_FAIL;
		    }
		);

		AppActions actions;
		QVariantMap info;
		QVERIFY(resolveInfo(actions, QStringLiteral("fixture-known-folder"), info));
		QVERIFY(qs::windows::sys::test::waitForShortcutDiscoveryIdleForTest(5000));
		QCOMPARE(folderFlags.size(), 2);
		for (const auto flags: folderFlags) QCOMPARE(flags, DWORD(KF_FLAG_DONT_VERIFY));
	}

	void existingFilePublishesAndInvokesPropertiesSynchronously() {
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		const auto target = writeFile(directory, QStringLiteral("fixture.exe"));
		QVERIFY(!target.isEmpty());
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-win32"), target);

		InvokeLog invoke;
		installInvoker(invoke);
		AppActions actions;
		QVariantMap info;
		QVERIFY(resolveInfo(actions, QStringLiteral("fixture-win32"), info));
		QCOMPARE(info.value(QStringLiteral("packaged")).toBool(), false);
		QCOMPARE(info.value(QStringLiteral("canOpenLocation")).toBool(), true);
		QCOMPARE(info.value(QStringLiteral("canOpenProperties")).toBool(), true);
		QCOMPARE(info.value(QStringLiteral("propertiesPending")).toBool(), false);

		QVERIFY(actions.openProperties(QStringLiteral("fixture-win32")));
		QCOMPARE(invoke.calls, 1);
		QCOMPARE(invoke.path, target);
		verifySynchronousFlags(invoke.flags);
		QCOMPARE(actions.lastError(), QString());
	}

	void fileLocationDiscoveryIsDelegatedToTheIsolatedHelper() {
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		const auto target = writeFile(directory, QStringLiteral("fixture.exe"));
		QVERIFY(!target.isEmpty());
		const auto scanRoot = QDir::toNativeSeparators(directory.path());
		const auto discovered = QDir::toNativeSeparators(
		    directory.filePath(QStringLiteral("Fixture.lnk"))
		);
		QVERIFY(createShortcut(discovered, target));

		QStringList scannedPatterns;
		qs::windows::sys::test::setDirectoryScanObserverForTest([&](const QString& pattern) {
			scannedPatterns.append(pattern);
		});
		qs::windows::sys::test::setShortcutRootsForTest({scanRoot});
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-location"), target);
		qs::windows::sys::test::setLinkTargetForId(QStringLiteral("fixture-location"), target);

		auto calls = 0;
		auto request = qs::windows::process::FileLocationRequest();
		qs::windows::sys::test::setOpenFileLocationInvokerForTest(
		    [&](const qs::windows::process::FileLocationRequest& value, const qs::windows::LaunchDeadline&) {
			    calls++;
			    request = value;
			    return qs::windows::process::LaunchResult {
			        .status = qs::windows::process::LaunchStatus::Started, .error = ERROR_SUCCESS
			    };
		    }
		);

		AppActions actions;
		QVERIFY(actions.openFileLocation(QStringLiteral("fixture-location")));
		QCOMPARE(calls, 1);
		QCOMPARE(scannedPatterns.size(), 0);
		QVERIFY(request.discoverShortcut);
		QVERIFY(!request.useDefaultShortcutRoots);
		QCOMPARE(request.shortcutRoots, QStringList({scanRoot}));
		QCOMPARE(request.targetPath, target);
		QCOMPARE(request.linkTarget, target);
		QVERIFY(request.shortcutPath.isEmpty());
		QVERIFY(request.cachedShortcutPath.isEmpty());
	}

	void deletionAndRecreationAreResolvedLiveOnTheSameInstance() {
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		const auto target = writeFile(directory, QStringLiteral("fixture.exe"));
		QVERIFY(!target.isEmpty());
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-live"), target);

		InvokeLog invoke;
		installInvoker(invoke);
		AppActions actions;
		const auto id = QStringLiteral("fixture-live");
		QVariantMap info;
		QVERIFY(resolveInfo(actions, id, info));
		QCOMPARE(info.value(QStringLiteral("canOpenProperties")).toBool(), true);

		QVERIFY(QFile::remove(target));
		const auto removedInfo = actions.info(id);
		QCOMPARE(removedInfo.value(QStringLiteral("propertiesPending")).toBool(), false);
		QCOMPARE(removedInfo.value(QStringLiteral("canOpenProperties")).toBool(), false);
		QVERIFY(!actions.openProperties(id));
		QCOMPARE(invoke.calls, 0);

		QCOMPARE(writeFile(directory, QStringLiteral("fixture.exe")), target);
		const auto recreatedInfo = actions.info(id);
		QCOMPARE(recreatedInfo.value(QStringLiteral("propertiesPending")).toBool(), false);
		QCOMPARE(recreatedInfo.value(QStringLiteral("canOpenProperties")).toBool(), true);
		QVERIFY(actions.openProperties(id));
		QCOMPARE(invoke.calls, 1);
		QCOMPARE(invoke.path, target);
		verifySynchronousFlags(invoke.flags);
	}

	void registeredShortcutIsPreferredOverItsDestination() {
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		const auto target = writeFile(directory, QStringLiteral("fixture.exe"));
		const auto shortcut = QDir::toNativeSeparators(directory.filePath(QStringLiteral("Fixture.lnk")));
		QVERIFY(!target.isEmpty());
		QVERIFY(createShortcut(shortcut, target));
		qs::windows::sys::test::setShortcutRootsForTest({QDir::toNativeSeparators(directory.path())});
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-shortcut"), target);
		qs::windows::sys::test::setLinkTargetForId(QStringLiteral("fixture-shortcut"), target);

		InvokeLog invoke;
		installInvoker(invoke);
		AppActions actions;
		QVariantMap info;
		QVERIFY(resolveInfo(actions, QStringLiteral("fixture-shortcut"), info));
		QCOMPARE(info.value(QStringLiteral("canOpenProperties")).toBool(), true);
		QVERIFY(actions.openProperties(QStringLiteral("fixture-shortcut")));
		QCOMPARE(invoke.calls, 1);
		QCOMPARE(invoke.path, shortcut);
		verifySynchronousFlags(invoke.flags);
	}

	void registeredShortcutOutsideStartMenuRootsIsUsedExactly() {
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		QVERIFY(QDir(directory.path()).mkpath(QStringLiteral("outside")));
		const auto target = writeFile(directory, QStringLiteral("fixture.exe"));
		const auto shortcut = QDir::toNativeSeparators(
		    directory.filePath(QStringLiteral("outside/Fixture Registered.lnk"))
		);
		QVERIFY(!target.isEmpty());
		QVERIFY(createShortcut(shortcut, target));
		qs::windows::sys::test::setShortcutRootsForTest({});
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-registered"), target);
		qs::windows::sys::test::setLinkTargetForId(QStringLiteral("fixture-registered"), target);
		qs::windows::sys::test::setShortcutPathForId(QStringLiteral("fixture-registered"), shortcut);

		InvokeLog invoke;
		installInvoker(invoke);
		AppActions actions;
		const auto id = QStringLiteral("fixture-registered");
		const auto info = actions.info(id);
		QCOMPARE(info.value(QStringLiteral("propertiesPending")).toBool(), false);
		QCOMPARE(info.value(QStringLiteral("requestId")).toULongLong(), quint64(0));
		QCOMPARE(info.value(QStringLiteral("canOpenProperties")).toBool(), true);
		QVERIFY(actions.openProperties(id));
		QCOMPARE(invoke.calls, 1);
		QCOMPARE(invoke.path, shortcut);
	}

	void registeredShortcutWinsOverAnotherShortcutToTheSameDestination() {
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		QVERIFY(QDir(directory.path()).mkpath(QStringLiteral("scan")));
		QVERIFY(QDir(directory.path()).mkpath(QStringLiteral("registered")));
		const auto target = writeFile(directory, QStringLiteral("fixture.exe"));
		const auto decoy = QDir::toNativeSeparators(
		    directory.filePath(QStringLiteral("scan/Fixture Decoy.lnk"))
		);
		const auto registered = QDir::toNativeSeparators(
		    directory.filePath(QStringLiteral("registered/Fixture Registered.lnk"))
		);
		QVERIFY(!target.isEmpty());
		QVERIFY(createShortcut(decoy, target));
		QVERIFY(createShortcut(registered, target));
		qs::windows::sys::test::setShortcutRootsForTest(
		    {QDir::toNativeSeparators(directory.filePath(QStringLiteral("scan")))}
		);
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-duplicate"), target);
		qs::windows::sys::test::setLinkTargetForId(QStringLiteral("fixture-duplicate"), target);
		qs::windows::sys::test::setShortcutPathForId(QStringLiteral("fixture-duplicate"), registered);

		InvokeLog invoke;
		installInvoker(invoke);
		AppActions actions;
		const auto id = QStringLiteral("fixture-duplicate");
		const auto info = actions.info(id);
		QCOMPARE(info.value(QStringLiteral("propertiesPending")).toBool(), false);
		QCOMPARE(info.value(QStringLiteral("requestId")).toULongLong(), quint64(0));
		QCOMPARE(info.value(QStringLiteral("canOpenProperties")).toBool(), true);
		QVERIFY(actions.openProperties(id));
		QCOMPARE(invoke.calls, 1);
		QCOMPARE(invoke.path, registered);
	}

	void shortcutToShellNamespaceTargetKeepsShortcutProperties() {
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		const auto shellTarget = QStringLiteral("shell:::{26EE0668-A00A-44D7-9371-BEB064C98683}");
		const auto shortcut = QDir::toNativeSeparators(directory.filePath(QStringLiteral("Namespace Fixture.lnk")));
		QVERIFY(createShortcut(shortcut, shellTarget));
		qs::windows::sys::test::setShortcutRootsForTest({QDir::toNativeSeparators(directory.path())});
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-namespace"), shellTarget);
		qs::windows::sys::test::setLinkTargetForId(QStringLiteral("fixture-namespace"), shellTarget);

		InvokeLog invoke;
		installInvoker(invoke);
		AppActions actions;
		QVariantMap info;
		QVERIFY(resolveInfo(actions, QStringLiteral("fixture-namespace"), info));
		QCOMPARE(info.value(QStringLiteral("canOpenProperties")).toBool(), true);
		QVERIFY(actions.openProperties(QStringLiteral("fixture-namespace")));
		QCOMPARE(invoke.calls, 1);
		QCOMPARE(invoke.path, shortcut);
	}

	void nonexistentExecutableDoesNotPublishProperties() {
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		const auto missing = QDir::toNativeSeparators(directory.filePath(QStringLiteral("missing.exe")));
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-missing"), missing);

		AppActions actions;
		QVariantMap info;
		QVERIFY(resolveInfo(actions, QStringLiteral("fixture-missing"), info));
		QCOMPARE(info.value(QStringLiteral("canOpenProperties")).toBool(), false);
		QVERIFY(!actions.openProperties(QStringLiteral("fixture-missing")));
	}

	void malformedAndNonFilesystemTargetsDoNotPublishProperties_data() {
		QTest::addColumn<QString>("target");
		QTest::newRow("uri") << QStringLiteral("https://example.invalid/app.exe");
		QTest::newRow("shell namespace") << QStringLiteral("shell:AppsFolder\\Fixture.App_123456789abcd!App");
		QTest::newRow("control character") << QStringLiteral("C:\\Fixture\nApp.exe");
		QTest::newRow("embedded nul") << QString::fromUtf16(u"C:\\Fixture\0App.exe");
	}

	void malformedAndNonFilesystemTargetsDoNotPublishProperties() {
		QFETCH(QString, target);
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-invalid"), target);

		AppActions actions;
		QVariantMap info;
		QVERIFY(resolveInfo(actions, QStringLiteral("fixture-invalid"), info));
		QCOMPARE(info.value(QStringLiteral("canOpenProperties")).toBool(), false);
	}

	void uncTargetsAreRejectedBeforeAnyFilesystemProbe_data() {
		QTest::addColumn<QString>("target");
		QTest::newRow("unc") << QStringLiteral("\\\\nonexistent-network-host.invalid\\share\\app.exe");
		QTest::newRow("extended unc")
		    << QStringLiteral("\\\\?\\UNC\\nonexistent-network-host.invalid\\share\\app.exe");
		QTest::newRow("device unc")
		    << QStringLiteral("\\\\.\\UNC\\nonexistent-network-host.invalid\\share\\app.exe");
		QTest::newRow("slash unc") << QStringLiteral("//nonexistent-network-host.invalid/share/app.exe");
	}

	void uncTargetsAreRejectedBeforeAnyFilesystemProbe() {
		QFETCH(QString, target);
		std::atomic<int> driveCalls {0};
		std::atomic<int> filesystemProbes {0};
		qs::windows::sys::test::setDriveTypeInvokerForTest([&](const QString&) {
			driveCalls.fetch_add(1);
			return DRIVE_FIXED;
		});
		qs::windows::sys::test::setFileAttributesInvokerForTest([&](const QString&) {
			filesystemProbes.fetch_add(1);
			return DWORD(FILE_ATTRIBUTE_NORMAL);
		});
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-unc"), target);

		AppActions actions;
		const auto id = QStringLiteral("fixture-unc");
		QVariantMap info;
		QVERIFY(resolveInfo(actions, id, info));
		QCOMPARE(info.value(QStringLiteral("canOpenProperties")).toBool(), false);
		QVERIFY(!actions.openProperties(id));
		QVERIFY(qs::windows::sys::test::waitForShortcutDiscoveryIdleForTest(5000));
		QCOMPARE(driveCalls.load(), 0);
		QCOMPARE(filesystemProbes.load(), 0);
	}

	void mappedNetworkDrivesAreRejectedBeforeTheTargetIsProbed_data() {
		QTest::addColumn<QString>("target");
		QTest::newRow("drive") << QStringLiteral("Z:\\fixture\\app.exe");
		QTest::newRow("extended drive") << QStringLiteral("\\\\?\\Z:\\fixture\\app.exe");
	}

	void mappedNetworkDrivesAreRejectedBeforeTheTargetIsProbed() {
		QFETCH(QString, target);
		std::atomic<int> driveCalls {0};
		std::atomic<int> filesystemProbes {0};
		qs::windows::sys::test::setDriveTypeInvokerForTest([&](const QString& root) {
			driveCalls.fetch_add(1);
			if (root.compare(QStringLiteral("Z:\\"), Qt::CaseInsensitive) == 0) return UINT(DRIVE_REMOTE);
			const auto wide = root.toStdWString();
			return GetDriveTypeW(wide.c_str());
		});
		qs::windows::sys::test::setFileAttributesInvokerForTest([&](const QString&) {
			filesystemProbes.fetch_add(1);
			return DWORD(FILE_ATTRIBUTE_NORMAL);
		});
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-mapped-network"), target);

		AppActions actions;
		const auto id = QStringLiteral("fixture-mapped-network");
		QVariantMap info;
		QVERIFY(resolveInfo(actions, id, info));
		QCOMPARE(info.value(QStringLiteral("canOpenProperties")).toBool(), false);
		QVERIFY(!actions.openProperties(id));
		QVERIFY(qs::windows::sys::test::waitForShortcutDiscoveryIdleForTest(5000));
		QCOMPARE(filesystemProbes.load(), 0);
		QVERIFY(driveCalls.load() > 0);
	}

	void redirectedShortcutRootsAreSkippedBeforeEnumeration() {
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		const auto target = writeFile(directory, QStringLiteral("fixture.exe"));
		QVERIFY(!target.isEmpty());
		qs::windows::sys::test::setShortcutRootsForTest(
		    {QStringLiteral("\\\\nonexistent-network-host.invalid\\startmenu")}
		);
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-redirected-root"), target);

		AppActions actions;
		const auto id = QStringLiteral("fixture-redirected-root");
		QVariantMap info;
		QVERIFY(resolveInfo(actions, id, info));
		QCOMPARE(info.value(QStringLiteral("canOpenProperties")).toBool(), true);
	}

	void networkShortcutRootIsRejectedBeforeEnumeration() {
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		const auto target = writeFile(directory, QStringLiteral("fixture.exe"));
		const auto shortcut = QDir::toNativeSeparators(directory.filePath(QStringLiteral("Fixture.lnk")));
		QVERIFY(!target.isEmpty());
		QVERIFY(createShortcut(shortcut, target));
		QVERIFY(QFile::remove(target));

		const auto nativeRoot = QDir::toNativeSeparators(directory.path());
		const auto driveRoot = nativeRoot.left(2) + QStringLiteral("\\");
		std::atomic<int> rootValidationCalls {0};
		qs::windows::sys::test::setDriveTypeInvokerForTest([&](const QString& root) {
			if (root.compare(driveRoot, Qt::CaseInsensitive) == 0 && rootValidationCalls.fetch_add(1) == 0) {
				return UINT(DRIVE_REMOTE);
			}
			const auto wide = root.toStdWString();
			return GetDriveTypeW(wide.c_str());
		});
		qs::windows::sys::test::setShortcutRootsForTest({nativeRoot});
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-network-root"), target);
		qs::windows::sys::test::setLinkTargetForId(QStringLiteral("fixture-network-root"), target);

		AppActions actions;
		const auto id = QStringLiteral("fixture-network-root");
		QVariantMap info;
		QVERIFY(resolveInfo(actions, id, info));
		QVERIFY(qs::windows::sys::test::waitForShortcutDiscoveryIdleForTest(5000));
		QCOMPARE(info.value(QStringLiteral("canOpenProperties")).toBool(), false);
		QVERIFY(rootValidationCalls.load() > 0);
	}

	void directorySymlinkToUncIsRejectedBeforeProbingBelowIt() {
		const auto redirectedAncestor = QStringLiteral("C:\\Redirected");
		const auto redirectedRoot = QStringLiteral("C:\\Redirected\\Start Menu");
		const auto redirectedTarget = QStringLiteral("C:\\Redirected\\Start Menu\\app.exe");
		std::atomic<int> ancestorChecked {0};
		std::atomic<int> probedBelowSymlink {0};

		qs::windows::sys::test::setDriveTypeInvokerForTest([](const QString& root) {
			if (root.compare(QStringLiteral("C:\\"), Qt::CaseInsensitive) == 0) return UINT(DRIVE_FIXED);
			return UINT(DRIVE_NO_ROOT_DIR);
		});
		qs::windows::sys::test::setFileAttributesInvokerForTest([&](const QString& path) {
			if (path.compare(redirectedAncestor, Qt::CaseInsensitive) == 0) {
				ancestorChecked.fetch_add(1);
				return DWORD(FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT);
			}
			if (path.startsWith(redirectedAncestor + QStringLiteral("\\"), Qt::CaseInsensitive)) {
				probedBelowSymlink.fetch_add(1);
			}
			return DWORD(INVALID_FILE_ATTRIBUTES);
		});
		qs::windows::sys::test::setReparsePointInvokerForTest(
		    [&](const QString& path, DWORD* tag, QString* target, bool* relative) {
			    if (path.compare(redirectedAncestor, Qt::CaseInsensitive) != 0) return false;
			    *tag = IO_REPARSE_TAG_SYMLINK;
			    *target = QStringLiteral("\\??\\UNC\\nonexistent-network-host.invalid\\share");
			    *relative = false;
			    return true;
		    }
		);
		qs::windows::sys::test::setShortcutRootsForTest({redirectedRoot});
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-symlink-unc"), redirectedTarget);
		qs::windows::sys::test::setLinkTargetForId(QStringLiteral("fixture-symlink-unc"), redirectedTarget);

		AppActions actions;
		const auto id = QStringLiteral("fixture-symlink-unc");
		QVariantMap info;
		QVERIFY(resolveInfo(actions, id, info));
		QCOMPARE(info.value(QStringLiteral("canOpenProperties")).toBool(), false);
		QVERIFY(!actions.openProperties(id));
		QVERIFY(qs::windows::sys::test::waitForShortcutDiscoveryIdleForTest(5000));
		QVERIFY(ancestorChecked.load() > 0);
		QCOMPARE(probedBelowSymlink.load(), 0);
	}

	void directorySymlinkToLocalTargetStillAllowsProperties() {
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		const auto realTarget = writeFile(directory, QStringLiteral("fixture.exe"));
		QVERIFY(!realTarget.isEmpty());

		const auto aliasAncestor = QStringLiteral("C:\\LocalAlias");
		const auto aliasTarget = aliasAncestor + QStringLiteral("\\fixture.exe");
		const auto realDir = QDir::toNativeSeparators(directory.path());

		qs::windows::sys::test::setFileAttributesInvokerForTest([&](const QString& path) {
			if (path.compare(aliasAncestor, Qt::CaseInsensitive) == 0) {
				return DWORD(FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT);
			}
			const auto wide = path.toStdWString();
			return GetFileAttributesW(wide.c_str());
		});
		qs::windows::sys::test::setReparsePointInvokerForTest(
		    [&](const QString& path, DWORD* tag, QString* target, bool* relative) {
			    if (path.compare(aliasAncestor, Qt::CaseInsensitive) != 0) return false;
			    *tag = IO_REPARSE_TAG_MOUNT_POINT;
			    *target = QStringLiteral("\\??\\") + realDir;
			    *relative = false;
			    return true;
		    }
		);
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-symlink-local"), aliasTarget);

		InvokeLog invoke;
		installInvoker(invoke);
		AppActions actions;
		const auto id = QStringLiteral("fixture-symlink-local");
		QVariantMap info;
		QVERIFY(resolveInfo(actions, id, info));
		QCOMPARE(info.value(QStringLiteral("canOpenProperties")).toBool(), true);
		QVERIFY(actions.openProperties(id));
		QVERIFY(qs::windows::sys::test::waitForShortcutDiscoveryIdleForTest(5000));
		QCOMPARE(invoke.calls, 1);
		QCOMPARE(invoke.path, aliasTarget);
	}

	void trailingSpaceOrDotSegmentsAreRejectedBeforeProbing_data() {
		QTest::addColumn<QString>("root");
		QTest::addColumn<QString>("target");
		QTest::newRow("trailing space segment")
		    << QStringLiteral("C:\\Redirected \\Start Menu")
		    << QStringLiteral("C:\\Redirected \\Start Menu\\app.exe");
		QTest::newRow("trailing dot segment")
		    << QStringLiteral("C:\\Redirected.\\Start Menu")
		    << QStringLiteral("C:\\Redirected.\\Start Menu\\app.exe");
	}

	void trailingSpaceOrDotSegmentsAreRejectedBeforeProbing() {
		QFETCH(QString, root);
		QFETCH(QString, target);
		std::atomic<int> filesystemProbes {0};

		qs::windows::sys::test::setDriveTypeInvokerForTest([](const QString&) {
			return UINT(DRIVE_FIXED);
		});
		qs::windows::sys::test::setFileAttributesInvokerForTest([&](const QString&) {
			filesystemProbes.fetch_add(1);
			return DWORD(FILE_ATTRIBUTE_DIRECTORY);
		});
		qs::windows::sys::test::setShortcutRootsForTest({root});
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-trimmed-segment"), target);
		qs::windows::sys::test::setLinkTargetForId(QStringLiteral("fixture-trimmed-segment"), target);

		AppActions actions;
		const auto id = QStringLiteral("fixture-trimmed-segment");
		QVariantMap info;
		QVERIFY(resolveInfo(actions, id, info));
		QCOMPARE(info.value(QStringLiteral("canOpenProperties")).toBool(), false);
		QVERIFY(!actions.openProperties(id));
		QVERIFY(qs::windows::sys::test::waitForShortcutDiscoveryIdleForTest(5000));
		QCOMPARE(filesystemProbes.load(), 0);
	}

	void ambiguousEnumeratedDirectoriesAreSkippedDuringLocalShortcutScan_data() {
		QTest::addColumn<QString>("subdirName");
		QTest::newRow("trailing dot directory") << QStringLiteral("Ambiguous.");
		QTest::newRow("trailing space directory") << QStringLiteral("Ambiguous ");
	}

	void ambiguousEnumeratedDirectoriesAreSkippedDuringLocalShortcutScan() {
		QFETCH(QString, subdirName);
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		const auto target = writeFile(directory, QStringLiteral("fixture.exe"));
		QVERIFY(!target.isEmpty());

		const auto tempShortcut = QDir::toNativeSeparators(directory.filePath(QStringLiteral("Fixture.lnk")));
		QVERIFY(createShortcut(tempShortcut, target));

		const auto nativeRoot = QDir::toNativeSeparators(directory.path());
		const auto extendedDir = (QStringLiteral("\\\\?\\") + nativeRoot + QStringLiteral("\\") + subdirName)
		                             .toStdWString();
		const auto extendedShortcut =
		    (QStringLiteral("\\\\?\\") + nativeRoot + QStringLiteral("\\") + subdirName
		     + QStringLiteral("\\Fixture.lnk"))
		        .toStdWString();

		struct ExtendedDirCleanup {
			std::wstring shortcutPath;
			std::wstring dirPath;
			~ExtendedDirCleanup() {
				if (!shortcutPath.empty()) DeleteFileW(shortcutPath.c_str());
				if (!dirPath.empty()) RemoveDirectoryW(dirPath.c_str());
			}
		} cleanup;

		QVERIFY(CreateDirectoryW(extendedDir.c_str(), nullptr) != FALSE);
		cleanup.dirPath = extendedDir;
		const auto tempShortcutWide = tempShortcut.toStdWString();
		QVERIFY(MoveFileW(tempShortcutWide.c_str(), extendedShortcut.c_str()) != FALSE);
		cleanup.shortcutPath = extendedShortcut;
		QVERIFY(QFile::remove(target));

		std::mutex patternsMutex;
		QStringList scannedPatterns;
		qs::windows::sys::test::setDirectoryScanObserverForTest([&](const QString& pattern) {
			std::lock_guard lock(patternsMutex);
			scannedPatterns.append(pattern);
		});
		qs::windows::sys::test::setShortcutRootsForTest({nativeRoot});
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-ambiguous-subdir"), target);
		qs::windows::sys::test::setLinkTargetForId(QStringLiteral("fixture-ambiguous-subdir"), target);

		AppActions actions;
		const auto id = QStringLiteral("fixture-ambiguous-subdir");
		QVariantMap info;
		QVERIFY(resolveInfo(actions, id, info));
		QCOMPARE(info.value(QStringLiteral("canOpenProperties")).toBool(), false);
		QVERIFY(!actions.openProperties(id));
		QVERIFY(qs::windows::sys::test::waitForShortcutDiscoveryIdleForTest(5000));
		QVERIFY(!scannedPatterns.isEmpty());
		const auto expectedRootPattern = nativeRoot + QStringLiteral("\\*");
		for (const auto& pattern: scannedPatterns) {
			QCOMPARE(pattern, expectedRootPattern);
		}
	}

	void remoteStartMenuShortcutIsRejectedForPropertiesButUsedForElevation() {
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		const auto target = writeFile(directory, QStringLiteral("fixture.exe"));
		const auto shortcut = QDir::toNativeSeparators(directory.filePath(QStringLiteral("Fixture.lnk")));
		QVERIFY(!target.isEmpty());
		QVERIFY(createShortcut(shortcut, target));

		const auto nativeRoot = QDir::toNativeSeparators(directory.path());
		const auto driveRoot = nativeRoot.left(2) + QStringLiteral("\\");
		qs::windows::sys::test::setDriveTypeInvokerForTest([&](const QString& root) {
			if (root.compare(driveRoot, Qt::CaseInsensitive) == 0) return UINT(DRIVE_REMOTE);
			const auto wide = root.toStdWString();
			return GetDriveTypeW(wide.c_str());
		});
		qs::windows::sys::test::setShortcutRootsForTest({nativeRoot});
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-remote-shortcut"), target);
		qs::windows::sys::test::setLinkTargetForId(QStringLiteral("fixture-remote-shortcut"), target);

		InvokeLog properties;
		installInvoker(properties);
		ShellExecuteLog shell;
		qs::windows::sys::test::setShellExecuteTargetInvokerForTest(
		    [&](const QString& shellTarget,
		        const QString&,
		        const QString&,
		        const QString& verb,
		        HWND,
		        bool invokeIdList,
		        bool) {
			    shell.calls++;
			    shell.target = shellTarget;
			    shell.verb = verb;
			    shell.invokeIdList = invokeIdList;
			    return qs::windows::process::detail::launchResultForError(ERROR_SUCCESS);
		    }
		);

		AppActions actions;
		const auto id = QStringLiteral("fixture-remote-shortcut");
		QVariantMap info;
		QVERIFY(resolveInfo(actions, id, info));
		QCOMPARE(info.value(QStringLiteral("canOpenProperties")).toBool(), false);
		QVERIFY(!actions.openProperties(id));
		QCOMPARE(properties.calls, 0);

		QVERIFY(actions.runAsAdmin(id));
		QVERIFY(qs::windows::sys::test::waitForShortcutDiscoveryIdleForTest(5000));
		QCOMPARE(shell.calls, 1);
		QCOMPARE(shell.target, shortcut);
		QCOMPARE(shell.verb, QStringLiteral("runas"));
		QVERIFY(shell.invokeIdList);
	}

	void synchronousInvocationFailureIsReported() {
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		const auto target = writeFile(directory, QStringLiteral("fixture.exe"));
		QVERIFY(!target.isEmpty());
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-failure"), target);

		InvokeLog invoke;
		invoke.error = ERROR_ACCESS_DENIED;
		installInvoker(invoke);
		AppActions actions;
		QVERIFY(!actions.openProperties(QStringLiteral("fixture-failure")));
		QCOMPARE(invoke.calls, 1);
		verifySynchronousFlags(invoke.flags);
		QVERIFY(!actions.lastError().isEmpty());
	}

	void packagedEntryRejectsPropertiesWithoutShellUi() {
		qs::windows::sys::test::setParsingNameForId(
		    QStringLiteral("fixture-packaged"),
		    QStringLiteral("Fixture.App_123456789abcd!App")
		);

		AppActions actions;
		const auto info = actions.info(QStringLiteral("fixture-packaged"));
		QCOMPARE(info.value(QStringLiteral("packaged")).toBool(), true);
		QCOMPARE(info.value(QStringLiteral("propertiesPending")).toBool(), false);
		QCOMPARE(info.value(QStringLiteral("canOpenProperties")).toBool(), false);

		QVERIFY(!actions.openProperties(QStringLiteral("fixture-packaged")));
		QCOMPARE(
		    actions.lastError(),
		    QStringLiteral("Properties is not supported for this application")
		);
	}

	void missingShortcutIsNegativelyCachedPerCatalogGeneration() {
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		const auto unrelatedTarget = writeFile(directory, QStringLiteral("unrelated.exe"));
		const auto target = writeFile(directory, QStringLiteral("fixture.exe"));
		QVERIFY(!unrelatedTarget.isEmpty());
		QVERIFY(!target.isEmpty());
		const auto unrelatedShortcut = QDir::toNativeSeparators(
		    directory.filePath(QStringLiteral("Unrelated.lnk"))
		);
		QVERIFY(createShortcut(unrelatedShortcut, unrelatedTarget));

		std::atomic<int> directoryScans {0};
		std::atomic<int> linkReads {0};
		qs::windows::sys::test::setDirectoryScanObserverForTest([&](const QString&) {
			directoryScans.fetch_add(1);
		});
		qs::windows::sys::test::setLinkReaderObserverForTest([&](const QString&) {
			linkReads.fetch_add(1);
		});
		qs::windows::sys::test::setShortcutRootsForTest({QDir::toNativeSeparators(directory.path())});
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-no-shortcut"), target);

		InvokeLog invoke;
		installInvoker(invoke);
		AppActions actions;
		const auto id = QStringLiteral("fixture-no-shortcut");

		QVariantMap firstInfo;
		QVERIFY(resolveInfo(actions, id, firstInfo));
		QCOMPARE(firstInfo.value(QStringLiteral("propertiesPending")).toBool(), false);
		QCOMPARE(firstInfo.value(QStringLiteral("canOpenProperties")).toBool(), true);
		QCOMPARE(directoryScans.load(), 1);
		QCOMPARE(linkReads.load(), 1);

		// Repeated info() and openProperties() calls in the same generation must
		// hit the negative shortcut cache without rescanning or re-reading links.
		for (int i = 0; i < 4; ++i) {
			const auto cachedInfo = actions.info(id);
			QCOMPARE(cachedInfo.value(QStringLiteral("propertiesPending")).toBool(), false);
			QCOMPARE(cachedInfo.value(QStringLiteral("requestId")).toULongLong(), quint64(0));
			QCOMPARE(cachedInfo.value(QStringLiteral("canOpenProperties")).toBool(), true);
		}
		QVERIFY(actions.openProperties(id));
		QVERIFY(qs::windows::sys::test::waitForShortcutDiscoveryIdleForTest(5000));
		QCOMPARE(directoryScans.load(), 1);
		QCOMPARE(linkReads.load(), 1);
		QCOMPARE(invoke.calls, 1);
		QCOMPARE(invoke.path, target);
	}

	void catalogRefreshAndShortcutRemovalInvalidateCache() {
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		const auto target = writeFile(directory, QStringLiteral("fixture.exe"));
		QVERIFY(!target.isEmpty());
		QVERIFY(QFile::remove(target));
		const auto nativeRoot = QDir::toNativeSeparators(directory.path());

		std::atomic<int> directoryScans {0};
		qs::windows::sys::test::setDirectoryScanObserverForTest([&](const QString&) {
			directoryScans.fetch_add(1);
		});
		qs::windows::sys::test::setShortcutRootsForTest({nativeRoot});
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-refresh"), target);
		qs::windows::sys::test::setLinkTargetForId(QStringLiteral("fixture-refresh"), target);

		InvokeLog invoke;
		installInvoker(invoke);
		AppActions actions;
		const auto id = QStringLiteral("fixture-refresh");
		const auto initialGeneration = actions.catalogGeneration();

		// First lookup finds no shortcut and negatively caches the miss.
		QVariantMap firstInfo;
		QVERIFY(resolveInfo(actions, id, firstInfo));
		QCOMPARE(firstInfo.value(QStringLiteral("canOpenProperties")).toBool(), false);
		QCOMPARE(directoryScans.load(), 1);

		// Install a matching shortcut, then refresh the catalog.
		const auto shortcut = QDir::toNativeSeparators(directory.filePath(QStringLiteral("Fixture.lnk")));
		QVERIFY(createShortcut(shortcut, target));

		// Before catalog refresh, negative cache suppresses repeated scans.
		const auto cachedMiss = actions.info(id);
		QCOMPARE(cachedMiss.value(QStringLiteral("propertiesPending")).toBool(), false);
		QCOMPARE(cachedMiss.value(QStringLiteral("canOpenProperties")).toBool(), false);
		QCOMPARE(directoryScans.load(), 1);

		// Catalog refresh advances generation and invalidates the negative cache.
		QSignalSpy generationSpy(&actions, &AppActions::catalogGenerationChanged);
		qs::windows::sys::test::notifyApplicationsChangedForTest();
		QCOMPARE(generationSpy.size(), 1);
		QVERIFY(actions.catalogGeneration() > initialGeneration);

		QVariantMap installedInfo;
		QVERIFY(resolveInfo(actions, id, installedInfo));
		QCOMPARE(installedInfo.value(QStringLiteral("canOpenProperties")).toBool(), true);
		QCOMPARE(directoryScans.load(), 2);
		QVERIFY(actions.openProperties(id));
		QCOMPARE(invoke.calls, 1);
		QCOMPARE(invoke.path, shortcut);

		// Removing the cached shortcut on disk invalidates the positive cache
		// entry immediately even before another catalog refresh arrives.
		QVERIFY(QFile::remove(shortcut));
		QVariantMap removedInfo;
		QVERIFY(resolveInfo(actions, id, removedInfo));
		QCOMPARE(removedInfo.value(QStringLiteral("canOpenProperties")).toBool(), false);
		QCOMPARE(directoryScans.load(), 3);
		QVERIFY(!actions.openProperties(id));
		QCOMPARE(invoke.calls, 1);
		QVERIFY(qs::windows::sys::test::waitForShortcutDiscoveryIdleForTest(5000));
	}

	void delayedLinkReaderDoesNotBlockGuiThreadInfo() {
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		const auto shellTarget = QStringLiteral("shell:::{26EE0668-A00A-44D7-9371-BEB064C98683}");
		const auto shortcut = QDir::toNativeSeparators(directory.filePath(QStringLiteral("Delayed.lnk")));
		QVERIFY(createShortcut(shortcut, shellTarget));

		const auto* guiThread = QThread::currentThread();
		std::mutex gateMutex;
		std::condition_variable gateCv;
		bool readerEntered = false;
		bool releaseReader = false;
		std::atomic<bool> ranOffGuiThread {false};
		std::atomic<int> readCalls {0};

		struct GateGuard {
			std::mutex& mutex;
			std::condition_variable& cv;
			bool& release;
			~GateGuard() {
				{
					std::lock_guard lock(mutex);
					release = true;
				}
				cv.notify_all();
				(void)qs::windows::sys::test::waitForShortcutDiscoveryIdleForTest(5000);
			}
		} gateGuard {gateMutex, gateCv, releaseReader};

		qs::windows::sys::test::setLinkReaderObserverForTest([&](const QString&) {
			readCalls.fetch_add(1);
			ranOffGuiThread.store(QThread::currentThread() != guiThread);
			std::unique_lock lock(gateMutex);
			readerEntered = true;
			gateCv.notify_all();
			gateCv.wait_for(lock, std::chrono::seconds(5), [&] { return releaseReader; });
		});
		qs::windows::sys::test::setShortcutRootsForTest({QDir::toNativeSeparators(directory.path())});
		qs::windows::sys::test::setParsingNameForId(QStringLiteral("fixture-delayed"), shellTarget);
		qs::windows::sys::test::setLinkTargetForId(QStringLiteral("fixture-delayed"), shellTarget);

		AppActions actions;
		const auto id = QStringLiteral("fixture-delayed");
		QSignalSpy updated(&actions, &AppActions::appInfoUpdated);

		QElapsedTimer elapsed;
		elapsed.start();
		const auto initial = actions.info(id);
		const auto infoMs = elapsed.elapsed();
		QVERIFY2(infoMs < 200, "AppActions::info blocked on delayed link reader");
		QCOMPARE(initial.value(QStringLiteral("propertiesPending")).toBool(), true);
		QCOMPARE(initial.value(QStringLiteral("canOpenProperties")).toBool(), false);
		const auto requestId = initial.value(QStringLiteral("requestId")).toULongLong();
		const auto generation = initial.value(QStringLiteral("catalogGeneration")).toULongLong();
		QVERIFY(requestId > 0);
		QVERIFY(generation > 0);

		// Wait until the worker thread is actively blocked in readLink.
		{
			std::unique_lock lock(gateMutex);
			QVERIFY(gateCv.wait_for(lock, std::chrono::seconds(5), [&] { return readerEntered; }));
		}
		QVERIFY(ranOffGuiThread.load());

		// Querying again while discovery is in flight coalesces to the same
		// request ID without blocking or scheduling a duplicate scan.
		const auto coalesced = actions.info(id);
		QCOMPARE(coalesced.value(QStringLiteral("propertiesPending")).toBool(), true);
		QCOMPARE(coalesced.value(QStringLiteral("requestId")).toULongLong(), requestId);
		QCOMPARE(updated.size(), 0);

		// Unblock the link reader and verify the async update delivers Properties.
		{
			std::lock_guard lock(gateMutex);
			releaseReader = true;
		}
		gateCv.notify_all();

		QVERIFY(QTest::qWaitFor([&]() { return updated.size() == 1; }, 5000));
		QCOMPARE(updated.at(0).at(0).toString(), id);
		QCOMPARE(updated.at(0).at(1).toULongLong(), requestId);
		QCOMPARE(updated.at(0).at(2).toULongLong(), generation);
		const auto resolved = updated.at(0).at(3).toMap();
		QCOMPARE(resolved.value(QStringLiteral("propertiesPending")).toBool(), false);
		QCOMPARE(resolved.value(QStringLiteral("canOpenProperties")).toBool(), true);
		QCOMPARE(readCalls.load(), 1);

		InvokeLog invoke;
		installInvoker(invoke);
		QVERIFY(actions.openProperties(id));
		QCOMPARE(invoke.calls, 1);
		QCOMPARE(invoke.path, shortcut);
		QCOMPARE(readCalls.load(), 1);
	}

	void lateMetadataReplyForOlderGenerationAndRequestIdIsIgnored() {
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		const auto shellTarget = QStringLiteral("shell:::{26EE0668-A00A-44D7-9371-BEB064C98683}");
		const auto shortcut = QDir::toNativeSeparators(directory.filePath(QStringLiteral("Stale.lnk")));
		QVERIFY(createShortcut(shortcut, shellTarget));

		std::mutex gateMutex;
		std::condition_variable gateCv;
		bool blockFirstRead = true;
		bool firstEntered = false;
		bool releaseFirst = false;

		struct GateGuard {
			std::mutex& mutex;
			std::condition_variable& cv;
			bool& release;
			~GateGuard() {
				{
					std::lock_guard lock(mutex);
					release = true;
				}
				cv.notify_all();
				(void)qs::windows::sys::test::waitForShortcutDiscoveryIdleForTest(5000);
			}
		} gateGuard {gateMutex, gateCv, releaseFirst};

		qs::windows::sys::test::setLinkReaderObserverForTest([&](const QString&) {
			std::unique_lock lock(gateMutex);
			if (!blockFirstRead) return;
			blockFirstRead = false;
			firstEntered = true;
			gateCv.notify_all();
			gateCv.wait_for(lock, std::chrono::seconds(5), [&] { return releaseFirst; });
		});
		qs::windows::sys::test::setShortcutRootsForTest({QDir::toNativeSeparators(directory.path())});
		const auto id = QStringLiteral("fixture-stale-gen");
		qs::windows::sys::test::setParsingNameForId(id, shellTarget);
		qs::windows::sys::test::setLinkTargetForId(id, shellTarget);

		AppActions actions;
		QSignalSpy updated(&actions, &AppActions::appInfoUpdated);

		// Part 1: older catalog generation reply is ignored and does not pollute cache.
		const auto gen1Info = actions.info(id);
		QCOMPARE(gen1Info.value(QStringLiteral("propertiesPending")).toBool(), true);
		const auto gen1RequestId = gen1Info.value(QStringLiteral("requestId")).toULongLong();
		const auto gen1 = gen1Info.value(QStringLiteral("catalogGeneration")).toULongLong();

		{
			std::unique_lock lock(gateMutex);
			QVERIFY(gateCv.wait_for(lock, std::chrono::seconds(5), [&] { return firstEntered; }));
		}

		// Remove the shortcut and advance the catalog generation while gen1 is in flight.
		QVERIFY(QFile::remove(shortcut));
		qs::windows::sys::test::notifyApplicationsChangedForTest();
		const auto gen2 = actions.catalogGeneration();
		QVERIFY(gen2 > gen1);

		// Release the gen1 worker and verify its late reply is dropped cleanly.
		{
			std::lock_guard lock(gateMutex);
			releaseFirst = true;
		}
		gateCv.notify_all();
		QVERIFY(qs::windows::sys::test::waitForShortcutDiscoveryIdleForTest(5000));
		QCoreApplication::processEvents();
		QCOMPARE(updated.size(), 0);

		// A fresh gen2 query resolves accurately to false (cache was not polluted).
		QVariantMap gen2Resolved;
		QVERIFY(resolveInfo(actions, id, gen2Resolved));
		QCOMPARE(gen2Resolved.value(QStringLiteral("catalogGeneration")).toULongLong(), gen2);
		QCOMPARE(gen2Resolved.value(QStringLiteral("canOpenProperties")).toBool(), false);
		QVERIFY(gen2Resolved.value(QStringLiteral("requestId")).toULongLong() != gen1RequestId);

		// Part 2: superseded request ID for the same entry (token changed) is ignored.
		QVERIFY(createShortcut(shortcut, shellTarget));
		qs::windows::sys::test::notifyApplicationsChangedForTest();
		{
			std::lock_guard lock(gateMutex);
			blockFirstRead = true;
			firstEntered = false;
			releaseFirst = false;
		}
		updated.clear();

		const auto oldReq = actions.info(id);
		QCOMPARE(oldReq.value(QStringLiteral("propertiesPending")).toBool(), true);
		const auto oldRequestId = oldReq.value(QStringLiteral("requestId")).toULongLong();
		{
			std::unique_lock lock(gateMutex);
			QVERIFY(gateCv.wait_for(lock, std::chrono::seconds(5), [&] { return firstEntered; }));
		}

		// Replace the entry token so the same entryId gets a newer request ID.
		const auto newTarget = writeFile(directory, QStringLiteral("replacement.exe"));
		QVERIFY(!newTarget.isEmpty());
		qs::windows::sys::test::setParsingNameForId(id, newTarget);
		qs::windows::sys::test::setLinkTargetForId(id, newTarget);

		const auto newReq = actions.info(id);
		QCOMPARE(newReq.value(QStringLiteral("propertiesPending")).toBool(), true);
		const auto newRequestId = newReq.value(QStringLiteral("requestId")).toULongLong();
		QVERIFY(newRequestId != oldRequestId);

		{
			std::lock_guard lock(gateMutex);
			releaseFirst = true;
		}
		gateCv.notify_all();

		QVERIFY(QTest::qWaitFor([&]() { return updated.size() >= 1; }, 5000));
		QVERIFY(qs::windows::sys::test::waitForShortcutDiscoveryIdleForTest(5000));
		QCoreApplication::processEvents();
		QCOMPARE(updated.size(), 1);
		QCOMPARE(updated.at(0).at(1).toULongLong(), newRequestId);
		QCOMPARE(updated.at(0).at(3).toMap().value(QStringLiteral("canOpenProperties")).toBool(), true);
	}

	void elevationAndPropertiesReuseCachedDiscoveryAndPreserveUacCancellation() {
		QTemporaryDir directory;
		QVERIFY(directory.isValid());
		const auto target = writeFile(directory, QStringLiteral("fixture.exe"));
		QVERIFY(!target.isEmpty());
		const auto shortcut = QDir::toNativeSeparators(directory.filePath(QStringLiteral("Fixture.lnk")));
		QVERIFY(createShortcut(shortcut, target));

		std::atomic<int> directoryScans {0};
		std::atomic<int> linkReads {0};
		qs::windows::sys::test::setDirectoryScanObserverForTest([&](const QString&) {
			directoryScans.fetch_add(1);
		});
		qs::windows::sys::test::setLinkReaderObserverForTest([&](const QString&) {
			linkReads.fetch_add(1);
		});
		qs::windows::sys::test::setShortcutRootsForTest({QDir::toNativeSeparators(directory.path())});
		const auto id = QStringLiteral("fixture-elevate-cache");
		qs::windows::sys::test::setParsingNameForId(id, target);
		qs::windows::sys::test::setLinkTargetForId(id, target);

		ShellExecuteLog shell;
		DWORD shellError = ERROR_SUCCESS;
		qs::windows::sys::test::setShellExecuteTargetInvokerForTest(
		    [&](const QString& shellTarget,
		        const QString&,
		        const QString&,
		        const QString& verb,
		        HWND,
		        bool invokeIdList,
		        bool) {
			    shell.calls++;
			    shell.target = shellTarget;
			    shell.verb = verb;
			    shell.invokeIdList = invokeIdList;
			    return qs::windows::process::detail::launchResultForError(shellError);
		    }
		);

		AppActions actions;
		// Cheap elevation capability is available synchronously before discovery completes.
		const auto immediate = actions.info(id);
		QCOMPARE(immediate.value(QStringLiteral("canRunAsAdmin")).toBool(), true);
		QCOMPARE(immediate.value(QStringLiteral("canOpenLocation")).toBool(), true);
		QCOMPARE(immediate.value(QStringLiteral("propertiesPending")).toBool(), true);

		QVariantMap resolved;
		QVERIFY(resolveInfo(actions, id, resolved));
		QCOMPARE(resolved.value(QStringLiteral("canOpenProperties")).toBool(), true);
		QCOMPARE(directoryScans.load(), 1);
		QCOMPARE(linkReads.load(), 1);

		// Normal elevation reuses the discovered shortcut with zero extra scans.
		const auto started = actions.runAsAdminDetailed(id);
		QCOMPARE(started.value(QStringLiteral("status")).toString(), QStringLiteral("started"));
		QCOMPARE(shell.calls, 1);
		QCOMPARE(shell.target, shortcut);
		QCOMPARE(shell.verb, QStringLiteral("runas"));
		QVERIFY(shell.invokeIdList);
		QCOMPARE(directoryScans.load(), 1);
		QCOMPARE(linkReads.load(), 1);

		// UAC cancellation preserves cancelled status and error reporting.
		shellError = ERROR_CANCELLED;
		const auto cancelled = actions.runAsAdminDetailed(id);
		QCOMPARE(cancelled.value(QStringLiteral("status")).toString(), QStringLiteral("cancelled"));
		QCOMPARE(shell.calls, 2);
		QCOMPARE(directoryScans.load(), 1);
		QCOMPARE(linkReads.load(), 1);
	}
};

} // namespace

int main(int argc, char** argv) {
	QCoreApplication app(argc, argv);
	AppActionsTest test;
	return QTest::qExec(&test, argc, argv);
}

#include "app_actions_test.moc"
