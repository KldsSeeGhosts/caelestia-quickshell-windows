#include "app_actions.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <qcoreapplication.h>
#include <qdir.h>
#include <qdiriterator.h>
#include <qfile.h>
#include <qfileinfo.h>
#include <qfuturewatcher.h>
#include <qhash.h>
#include <qlogging.h>
#include <qloggingcategory.h>
#include <qmetaobject.h>
#include <qmutex.h>
#include <qobject.h>
#include <qpromise.h>
#include <qquickitem.h>
#include <qquickwindow.h>
#include <qstring.h>
#include <qstringlist.h>
#include <quuid.h>
#include <qvariant.h>

#include <qt_windows.h>

#include <appmodel.h>
#include <objbase.h>
#include <propkey.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <winioctl.h>
#include <wrl/client.h>

#include "../../core/desktopentry.hpp"
#include "../../core/logcat.hpp"
#include "../desktopentry_backend.hpp"
#include "../process_launch.hpp"
#include "../redact.hpp"
#include "../util.hpp"
#include "app_exec_alias.hpp"
#include "appx_manifest.hpp"
#include "shell_action_request.hpp"

using Microsoft::WRL::ComPtr;

namespace qs::windows::sys {

namespace {
QS_LOGGING_CATEGORY(logAppActions, "quickshell.windows.appactions", QtWarningMsg);

const auto INSTALLED_APPS_URI = QStringLiteral("ms-settings:appsfeatures");
const auto APP_SETTINGS_URI = QStringLiteral("ms-settings:appsfeatures-app?");
constexpr qsizetype PUBLISHER_ID_LENGTH = 13;

QString takeComString(PWSTR raw) {
	if (raw == nullptr) return QString();
	auto str = QString::fromWCharArray(raw);
	CoTaskMemFree(raw);
	return str;
}

const QString& windowsDirectory() {
	static const auto dir = []() {
		wchar_t buffer[MAX_PATH] = {};
		auto length = GetSystemWindowsDirectoryW(buffer, MAX_PATH);
		if (length == 0 || length >= MAX_PATH) return QString();
		return QString::fromWCharArray(buffer, static_cast<qsizetype>(length));
	}();

	return dir;
}

bool isUnderWindows(const QString& path) {
	const auto& dir = windowsDirectory();
	if (dir.isEmpty() || path.size() <= dir.size()) return false;
	return path.startsWith(dir, Qt::CaseInsensitive) && path[dir.size()] == u'\\';
}

bool isUncFilesystemPath(const QString& path) {
	if (path.startsWith(QStringLiteral("\\\\?\\UNC\\"), Qt::CaseInsensitive)
	    || path.startsWith(QStringLiteral("\\\\.\\UNC\\"), Qt::CaseInsensitive))
	{
		return true;
	}
	if (!path.startsWith(QStringLiteral("\\\\"))) return false;
	return !path.startsWith(QStringLiteral("\\\\?\\"))
	    && !path.startsWith(QStringLiteral("\\\\.\\"));
}

std::optional<QChar> driveLetterOfFilesystemPath(const QString& path) {
	qsizetype offset = 0;
	if (path.startsWith(QStringLiteral("\\\\?\\"))) offset = 4;
	if (path.size() < offset + 3) return std::nullopt;

	const auto letter = path[offset];
	if (!letter.isLetter() || path[offset + 1] != u':' || path[offset + 2] != u'\\') {
		return std::nullopt;
	}
	return letter;
}

bool malformedFilesystemPath(const QString& path) {
	for (const auto c: path) {
		if (c.unicode() < 0x20 || c.unicode() == 0x7f) return true;
	}
	return false;
}

std::optional<QString> validFilesystemPath(const QString& path) {
	if (malformedFilesystemPath(path)) return std::nullopt;
	const auto native = QDir::toNativeSeparators(path);
	if (!driveLetterOfFilesystemPath(native).has_value() && !isUncFilesystemPath(native)) {
		return std::nullopt;
	}
	return native;
}

#ifndef SYMLINK_FLAG_RELATIVE
constexpr ULONG SYMLINK_FLAG_RELATIVE = 0x00000001UL;
#endif
#ifndef IO_REPARSE_TAG_WOF
constexpr DWORD IO_REPARSE_TAG_WOF = 0x80000017UL;
#endif

struct ReparsePointInfo {
	DWORD tag = 0;
	QString substituteTarget;
	bool relative = false;
};

#ifdef QS_TEST
using PropertiesInvoker = std::function<DWORD(const QString&, HWND, DWORD)>;
using DriveTypeInvoker = std::function<UINT(const QString&)>;
using FileAttributesInvoker = std::function<DWORD(const QString&)>;
using KnownFolderPathInvoker = std::function<HRESULT(const GUID&, DWORD, QString*)>;
using ReparsePointInvoker = std::function<bool(const QString&, DWORD*, QString*, bool*)>;
using DirectoryScanObserver = std::function<void(const QString&)>;
using LinkReaderObserver = std::function<void(const QString&)>;

struct TestHooks {
	QMutex mutex;
	PropertiesInvoker propertiesInvoker;
	DriveTypeInvoker driveTypeInvoker;
	FileAttributesInvoker fileAttributesInvoker;
	KnownFolderPathInvoker knownFolderPathInvoker;
	ReparsePointInvoker reparsePointInvoker;
	DirectoryScanObserver directoryScanObserver;
	LinkReaderObserver linkReaderObserver;
	std::optional<QStringList> shortcutRoots;
	std::optional<std::chrono::milliseconds> negativeCacheTtl;
};

TestHooks& testHooks() {
	static auto* hooks = new TestHooks(); // NOLINT
	return *hooks;
}
#endif

UINT driveTypeForRoot(const QString& root) {
#ifdef QS_TEST
	DriveTypeInvoker invoker;
	{
		auto& hooks = testHooks();
		QMutexLocker locker(&hooks.mutex);
		invoker = hooks.driveTypeInvoker;
	}
	if (invoker) return invoker(root);
#endif
	const auto wide = root.toStdWString();
	return GetDriveTypeW(wide.c_str());
}

bool isLocalDriveType(UINT driveType) {
	switch (driveType) {
	case DRIVE_FIXED:
	case DRIVE_REMOVABLE:
	case DRIVE_CDROM:
	case DRIVE_RAMDISK: return true;
	default: return false;
	}
}

DWORD fileAttributes(const QString& path) {
#ifdef QS_TEST
	FileAttributesInvoker invoker;
	{
		auto& hooks = testHooks();
		QMutexLocker locker(&hooks.mutex);
		invoker = hooks.fileAttributesInvoker;
	}
	if (invoker) return invoker(path);
#endif
	const auto wide = path.toStdWString();
	return GetFileAttributesW(wide.c_str());
}

std::optional<ReparsePointInfo> readReparsePoint(const QString& path) {
#ifdef QS_TEST
	ReparsePointInvoker invoker;
	{
		auto& hooks = testHooks();
		QMutexLocker locker(&hooks.mutex);
		invoker = hooks.reparsePointInvoker;
	}
	if (invoker) {
		auto info = ReparsePointInfo();
		if (!invoker(path, &info.tag, &info.substituteTarget, &info.relative)) {
			return std::nullopt;
		}
		return info;
	}
#endif
	const auto wide = path.toStdWString();
	auto* handle = CreateFileW(
	    wide.c_str(),
	    0,
	    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
	    nullptr,
	    OPEN_EXISTING,
	    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
	    nullptr
	);
	if (handle == INVALID_HANDLE_VALUE) return std::nullopt;

	auto buffer = QByteArray(MAXIMUM_REPARSE_DATA_BUFFER_SIZE, '\0');
	DWORD returned = 0;
	const auto ok = DeviceIoControl(
	    handle,
	    FSCTL_GET_REPARSE_POINT,
	    nullptr,
	    0,
	    buffer.data(),
	    static_cast<DWORD>(buffer.size()),
	    &returned,
	    nullptr
	);
	CloseHandle(handle);
	if (!ok || returned < 8) return std::nullopt;

	DWORD tag = 0;
	USHORT dataLength = 0;
	std::memcpy(&tag, buffer.constData(), sizeof(tag));
	std::memcpy(&dataLength, buffer.constData() + 4, sizeof(dataLength));
	const auto totalLength = DWORD(dataLength) + 8;
	if (totalLength > returned) return std::nullopt;

	auto info = ReparsePointInfo();
	info.tag = tag;
	if (tag == IO_REPARSE_TAG_SYMLINK || tag == IO_REPARSE_TAG_MOUNT_POINT) {
		const auto headerSize = DWORD(tag == IO_REPARSE_TAG_SYMLINK ? 20 : 16);
		if (totalLength < headerSize) return std::nullopt;

		USHORT subOffset = 0;
		USHORT subLength = 0;
		std::memcpy(&subOffset, buffer.constData() + 8, sizeof(subOffset));
		std::memcpy(&subLength, buffer.constData() + 10, sizeof(subLength));
		if ((subOffset % 2) != 0 || (subLength % 2) != 0) return std::nullopt;

		const auto start = headerSize + DWORD(subOffset);
		if (start > totalLength || DWORD(subLength) > totalLength - start) return std::nullopt;

		if (tag == IO_REPARSE_TAG_SYMLINK) {
			ULONG flags = 0;
			std::memcpy(&flags, buffer.constData() + 16, sizeof(flags));
			info.relative = (flags & SYMLINK_FLAG_RELATIVE) != 0;
		}
		info.substituteTarget = QString::fromUtf16(
		    reinterpret_cast<const char16_t*>(buffer.constData() + start),
		    static_cast<qsizetype>(subLength / 2)
		);
	}
	return info;
}

QString normalizeReparseTarget(const QString& parentDir, const ReparsePointInfo& info) {
	auto target = info.substituteTarget;
	if (target.isEmpty()) return {};

	if (info.relative) {
		const auto combined = parentDir + QStringLiteral("\\") + target;
		return QDir::toNativeSeparators(QDir::cleanPath(combined));
	}

	if (target.startsWith(QStringLiteral("\\??\\UNC\\"), Qt::CaseInsensitive)) {
		return QStringLiteral("\\\\?\\UNC\\") + target.mid(8);
	}
	if (target.startsWith(QStringLiteral("\\??\\"))) {
		target = target.mid(4);
	}
	return QDir::toNativeSeparators(target);
}

bool isAmbiguousPathSegment(const QString& segment) {
	if (segment.isEmpty() || malformedFilesystemPath(segment)) return true;
	return segment == QStringLiteral("..") || segment.endsWith(u' ') || segment.endsWith(u'.')
	    || segment.contains(u':') || segment.contains(u'\\') || segment.contains(u'/');
}

std::optional<QString> resolveLocalFilesystemPath(const QString& path, int depth) {
	constexpr int MAX_REPARSE_DEPTH = 8;
	if (depth > MAX_REPARSE_DEPTH) return std::nullopt;

	const auto valid = validFilesystemPath(path);
	if (!valid.has_value()) return std::nullopt;
	if (isUncFilesystemPath(*valid)) return std::nullopt;

	const auto letter = driveLetterOfFilesystemPath(*valid);
	if (!letter.has_value()) return std::nullopt;
	const auto driveRoot = QString(*letter) + QStringLiteral(":\\");
	if (!isLocalDriveType(driveTypeForRoot(driveRoot))) return std::nullopt;

	const auto rootLength = valid->startsWith(QStringLiteral("\\\\?\\")) ? qsizetype(7) : qsizetype(3);
	auto current = valid->left(rootLength);
	const auto remainder = valid->mid(rootLength);
	const auto segments = remainder.split(u'\\', Qt::SkipEmptyParts);

	if (segments.isEmpty()) {
		return fileAttributes(current) != INVALID_FILE_ATTRIBUTES ? std::optional<QString>(current)
		                                                          : std::nullopt;
	}

	for (const auto& segment: segments) {
		if (segment == QStringLiteral(".")) continue;
		if (isAmbiguousPathSegment(segment)) return std::nullopt;
	}

	for (const auto& segment: segments) {
		if (segment == QStringLiteral(".")) continue;

		const auto parentDir = current;
		current = current.endsWith(u'\\') ? (current + segment) : (current + QStringLiteral("\\") + segment);

		const auto attrs = fileAttributes(current);
		if (attrs == INVALID_FILE_ATTRIBUTES) return std::nullopt;
		if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0) continue;

		const auto reparse = readReparsePoint(current);
		if (!reparse.has_value()) return std::nullopt;

		if (reparse->tag == IO_REPARSE_TAG_SYMLINK || reparse->tag == IO_REPARSE_TAG_MOUNT_POINT) {
			if (!reparse->relative
			    && reparse->substituteTarget.startsWith(QStringLiteral("\\??\\Volume{"), Qt::CaseInsensitive))
			{
				const auto closeBrace = reparse->substituteTarget.indexOf(u'}');
				if (closeBrace < 0) return std::nullopt;
				const auto volumeEnd = closeBrace + 1;
				const auto trailing = reparse->substituteTarget.mid(volumeEnd);
				if (!trailing.isEmpty() && trailing != QStringLiteral("\\")) return std::nullopt;
				const auto volumeRoot = QStringLiteral("\\\\?\\")
				    + reparse->substituteTarget.mid(4, volumeEnd - 4) + QStringLiteral("\\");
				if (!isLocalDriveType(driveTypeForRoot(volumeRoot))) return std::nullopt;
				continue;
			}

			const auto target = normalizeReparseTarget(parentDir, *reparse);
			const auto resolved = resolveLocalFilesystemPath(target, depth + 1);
			if (!resolved.has_value()) return std::nullopt;
			current = *resolved;
			continue;
		}

		const auto localFileTag = (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0
		    && (reparse->tag == IO_REPARSE_TAG_WOF || reparse->tag == IO_REPARSE_TAG_APPEXECLINK
		        || reparse->tag == IO_REPARSE_TAG_DEDUP);
		if (!localFileTag) return std::nullopt;
	}

	return current;
}

std::optional<QString> validLocalFilesystemPath(const QString& path) {
	const auto valid = validFilesystemPath(path);
	if (!valid.has_value()) return std::nullopt;
	return resolveLocalFilesystemPath(*valid, 0).has_value() ? valid : std::nullopt;
}

bool existingFilesystemPath(const QString& path) {
	return fileAttributes(path) != INVALID_FILE_ATTRIBUTES;
}

QString existingLocalFilesystemPath(const QString& path) {
	return validLocalFilesystemPath(path).value_or(QString());
}

enum class ShortcutLookupMode : quint8 { Unfiltered, LocalOnly };

QString existingCandidatePath(const QString& path, ShortcutLookupMode mode) {
	if (mode == ShortcutLookupMode::LocalOnly) return existingLocalFilesystemPath(path);
	const auto valid = validFilesystemPath(path);
	return valid.has_value() && existingFilesystemPath(*valid) ? *valid : QString();
}

HRESULT knownFolderPath(const KNOWNFOLDERID& folderId, DWORD flags, QString* path) {
#ifdef QS_TEST
	KnownFolderPathInvoker invoker;
	{
		auto& hooks = testHooks();
		QMutexLocker locker(&hooks.mutex);
		invoker = hooks.knownFolderPathInvoker;
	}
	if (invoker) return invoker(folderId, flags, path);
#endif
	PWSTR raw = nullptr;
	const auto hr = SHGetKnownFolderPath(folderId, flags, nullptr, &raw);
	*path = takeComString(raw);
	return hr;
}

bool canElevate(const QString& path) {
	static const auto suffixes = QStringList {"exe", "bat", "cmd", "com", "msc"};
	return !path.isEmpty() && suffixes.contains(QFileInfo(path).suffix(), Qt::CaseInsensitive);
}

QString packageFamilyOf(const QString& token) {
	auto bang = token.indexOf(u'!');
	if (bang <= 0) return QString();

	auto family = token.left(bang);
	auto underscore = family.lastIndexOf(u'_');
	if (underscore <= 0) return QString();

	auto publisher = QStringView(family).sliced(underscore + 1);
	if (publisher.size() != PUBLISHER_ID_LENGTH) return QString();

	for (auto c: publisher) {
		if (c.unicode() > 0x7f || !c.isLetterOrNumber()) return QString();
	}

	return family;
}

struct PackageInstallInfo {
	QString path;
	bool allowElevation = false;
	QString executionAlias;
	QString elevationTarget;
};

std::optional<AppExecAliasInfo> verifiedPackageAlias(
    const QString& family,
    const QStringList& aliases,
    const QString& aumid,
    const QString& installRoot
) {
	if (aliases.isEmpty()) return std::nullopt;

	PWSTR raw = nullptr;
	const auto hr = SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &raw);
	const auto localAppData = takeComString(raw);
	if (FAILED(hr) || localAppData.isEmpty()) return std::nullopt;

	// The unscoped alias can belong to a different package. Prefer the
	// package-scoped alias, then verify package identity and install target
	// inside the reparse payload before accepting either location.
	const auto root = QDir(localAppData + QStringLiteral("/Microsoft/WindowsApps"));
	const auto scoped = QDir(root.filePath(family));
	for (const auto& alias: aliases) {
		// Prefer the package-scoped alias. Also accept the legacy unscoped alias
		// only after its reparse payload proves the same family and AUMID.
		for (const auto& path:
		     {QDir::toNativeSeparators(scoped.filePath(alias)),
		      QDir::toNativeSeparators(root.filePath(alias))})
		{
			if (auto info = verifiedAppExecAlias(path, family, aumid, installRoot)) return info;
		}
	}
	return std::nullopt;
}

std::optional<PackageInstallInfo> packageInstall(const QString& family, QStringView applicationId) {
	auto wfamily = family.toStdWString();
	UINT32 count = 0;
	UINT32 length = 0;

	auto rc = GetPackagesByPackageFamily(wfamily.c_str(), &count, nullptr, &length, nullptr);
	if (rc != ERROR_INSUFFICIENT_BUFFER || count == 0) return std::nullopt;

	auto names = std::vector<PWSTR>(count);
	auto buffer = std::vector<wchar_t>(length);
	rc = GetPackagesByPackageFamily(wfamily.c_str(), &count, names.data(), &length, buffer.data());
	if (rc != ERROR_SUCCESS || count == 0) return std::nullopt;

	auto firstInstall = std::optional<PackageInstallInfo>();
	for (UINT32 i = 0; i < count; ++i) {
		UINT32 pathLength = 0;
		if (GetPackagePathByFullName(names[i], &pathLength, nullptr) != ERROR_INSUFFICIENT_BUFFER) {
			continue;
		}

		auto path = std::vector<wchar_t>(pathLength);
		if (GetPackagePathByFullName(names[i], &pathLength, path.data()) != ERROR_SUCCESS) continue;

		auto install = PackageInstallInfo();
		install.path = QDir::toNativeSeparators(QString::fromWCharArray(path.data()));
		if (!firstInstall) firstInstall = install;
		QFile file(QDir(install.path).filePath(QStringLiteral("AppxManifest.xml")));
		if (!file.open(QFile::ReadOnly)) continue;

		const auto manifest = readAppxManifest(&file, applicationId);
		if (!manifest.applicationFound) continue;
		install.allowElevation = manifest.allowElevation;
		const auto aumid = family + u'!' + applicationId.toString();
		if (const auto alias = verifiedPackageAlias(family, manifest.desktopExecutionAliases, aumid, install.path)) {
			install.executionAlias = alias->aliasName;
			install.elevationTarget = alias->targetPath;
		}
		return install;
	}
	return firstInstall;
}

QString knownFolderTarget(const QString& token) {
	if (!token.startsWith(u'{')) return QString();

	auto close = token.indexOf(u'}');
	if (close < 0 || close + 1 >= token.size() || token[close + 1] != u'\\') return QString();

	auto folderId = QUuid::fromString(QStringView(token).first(close + 1));
	if (folderId.isNull()) return QString();

	PWSTR raw = nullptr;
	auto hr = SHGetKnownFolderPath(static_cast<GUID>(folderId), KF_FLAG_DONT_VERIFY, nullptr, &raw);
	auto folder = takeComString(raw);
	if (FAILED(hr) || folder.isEmpty()) return QString();

	return folder + token.sliced(close + 1);
}

QString win32Target(const QString& id, const QString& token, QString* registeredTarget = nullptr) {
	auto target = WindowsDesktopEntryBackend::linkTargetForId(id);
	if (registeredTarget != nullptr) *registeredTarget = QDir::toNativeSeparators(target);
	if (target.isEmpty()) target = knownFolderTarget(token);
	if (target.isEmpty()) target = token;

	target = QDir::toNativeSeparators(target);
	return validFilesystemPath(target).value_or(QString());
}

struct LinkIdentity {
	QString aumid;
	QString target;
};

QString normalizedNamespaceTarget(const QString& target) {
	auto normalized = target;
	if (normalized.startsWith(QStringLiteral("shell:::"), Qt::CaseInsensitive)) {
		normalized.remove(0, QStringLiteral("shell:").size());
	}
	return normalized.startsWith(QStringLiteral("::{")) ? normalized.toLower() : QString();
}

bool sameLinkTarget(const QString& left, const QString& right) {
	if (left.compare(right, Qt::CaseInsensitive) == 0) return true;
	const auto leftNamespace = normalizedNamespaceTarget(left);
	return !leftNamespace.isEmpty() && leftNamespace == normalizedNamespaceTarget(right);
}

LinkIdentity readLink(const QString& path) {
#ifdef QS_TEST
	LinkReaderObserver observer;
	{
		auto& hooks = testHooks();
		QMutexLocker locker(&hooks.mutex);
		observer = hooks.linkReaderObserver;
	}
	if (observer) observer(path);
#endif
	const auto com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	if (FAILED(com) && com != RPC_E_CHANGED_MODE) return {};

	auto wpath = path.toStdWString();
	auto link = LinkIdentity();
	ComPtr<IShellItem2> item;
	if (SUCCEEDED(SHCreateItemFromParsingName(wpath.c_str(), nullptr, IID_PPV_ARGS(&item)))) {
		PWSTR raw = nullptr;
		if (SUCCEEDED(item->GetString(PKEY_AppUserModel_ID, &raw))) link.aumid = takeComString(raw);

		raw = nullptr;
		if (SUCCEEDED(item->GetString(PKEY_Link_TargetParsingPath, &raw))) {
			link.target = QDir::toNativeSeparators(takeComString(raw));
		}
	}

	ComPtr<IShellLinkW> shellLink;
	if (SUCCEEDED(CoCreateInstance(
	        CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shellLink)
	    )))
	{
		ComPtr<IPersistFile> persist;
		if (SUCCEEDED(shellLink->QueryInterface(IID_PPV_ARGS(&persist)))
		    && SUCCEEDED(persist->Load(wpath.c_str(), STGM_READ)))
		{
			PIDLIST_ABSOLUTE pidl = nullptr;
			if (SUCCEEDED(shellLink->GetIDList(&pidl)) && pidl != nullptr) {
				PWSTR parsingName = nullptr;
				if (SUCCEEDED(SHGetNameFromIDList(pidl, SIGDN_DESKTOPABSOLUTEPARSING, &parsingName))) {
					link.target = takeComString(parsingName);
				}
				CoTaskMemFree(pidl);
			}

			wchar_t target[MAX_PATH] = {};
			if (link.target.isEmpty()
			    && SUCCEEDED(shellLink->GetPath(target, MAX_PATH, nullptr, SLGP_RAWPATH)))
			{
				link.target = QDir::toNativeSeparators(QString::fromWCharArray(target));
			}
		}
	}

	item.Reset();
	shellLink.Reset();
	if (SUCCEEDED(com)) CoUninitialize();
	return link;
}

struct ShortcutDiscoveryOutcome {
	QString path;
	bool skippedNonLocal = false;
};

QStringList startMenuRoots(
    ShortcutLookupMode mode,
    bool* skippedNonLocal = nullptr,
    const std::optional<QStringList>& overrideRoots = std::nullopt
) {
	auto candidates = QStringList();
	auto useOverrideRoots = overrideRoots.has_value();
	if (useOverrideRoots) {
		candidates = *overrideRoots;
	}
#ifdef QS_TEST
	if (!useOverrideRoots) {
		auto& hooks = testHooks();
		QMutexLocker locker(&hooks.mutex);
		if (hooks.shortcutRoots.has_value()) {
			useOverrideRoots = true;
			candidates = *hooks.shortcutRoots;
		}
	}
#endif

	if (!useOverrideRoots) {
		const auto localOnly = mode == ShortcutLookupMode::LocalOnly;
		const auto flags = localOnly ? DWORD(KF_FLAG_DONT_VERIFY) : DWORD(KF_FLAG_DEFAULT);
		for (const auto& folderId: {FOLDERID_StartMenu, FOLDERID_CommonStartMenu}) {
			auto root = QString();
			const auto hr = knownFolderPath(folderId, flags, &root);
			if (SUCCEEDED(hr) && !root.isEmpty()) candidates.append(root);
		}
	}

	if (mode == ShortcutLookupMode::Unfiltered) return candidates;

	auto roots = QStringList();
	for (const auto& root: candidates) {
		if (const auto local = resolveLocalFilesystemPath(root, 0)) {
			roots.append(*local);
		} else if (skippedNonLocal != nullptr) {
			*skippedNonLocal = true;
		}
	}
	return roots;
}

ShortcutDiscoveryOutcome findShortcut(
    const AppActionInfo& app,
    ShortcutLookupMode mode,
    const std::optional<QStringList>& overrideRoots = std::nullopt
) {
	auto outcome = ShortcutDiscoveryOutcome();
	auto named = QStringList();
	auto others = QStringList();

	for (const auto& root: startMenuRoots(mode, &outcome.skippedNonLocal, overrideRoots)) {
		if (mode == ShortcutLookupMode::LocalOnly) {
			auto pending = QStringList {root};
			while (!pending.isEmpty()) {
				const auto dir = pending.takeLast();
				const auto prefix = dir.endsWith(u'\\') ? dir : (dir + QStringLiteral("\\"));
				const auto patternString = prefix + QStringLiteral("*");
#ifdef QS_TEST
				DirectoryScanObserver scanObserver;
				{
					auto& hooks = testHooks();
					QMutexLocker locker(&hooks.mutex);
					scanObserver = hooks.directoryScanObserver;
				}
				if (scanObserver) scanObserver(patternString);
#endif
				const auto pattern = patternString.toStdWString();
				WIN32_FIND_DATAW entry {};
				auto* handle = FindFirstFileExW(
				    pattern.c_str(),
				    FindExInfoBasic,
				    &entry,
				    FindExSearchNameMatch,
				    nullptr,
				    FIND_FIRST_EX_LARGE_FETCH
				);
				if (handle == INVALID_HANDLE_VALUE) continue;

				do {
					const auto name = QString::fromWCharArray(entry.cFileName);
					if (name == QStringLiteral(".") || name == QStringLiteral("..")) continue;
					if (isAmbiguousPathSegment(name)) {
						outcome.skippedNonLocal = true;
						continue;
					}
					const auto entryPath = prefix + name;
					const auto attrs = entry.dwFileAttributes;
					if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
						if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
							outcome.skippedNonLocal = true;
							continue;
						}
						pending.append(entryPath);
						continue;
					}
					if (!name.endsWith(QStringLiteral(".lnk"), Qt::CaseInsensitive)) continue;
					if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0
					    && !validLocalFilesystemPath(entryPath).has_value())
					{
						outcome.skippedNonLocal = true;
						continue;
					}
					const auto baseName = QFileInfo(name).completeBaseName();
					const auto isNamed = baseName.compare(app.name, Qt::CaseInsensitive) == 0;
					(isNamed ? named : others).append(entryPath);
				} while (FindNextFileW(handle, &entry));
				FindClose(handle);
			}
			continue;
		}

		auto iter = QDirIterator(
		    root,
		    {QStringLiteral("*.lnk")},
		    QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoSymLinks,
		    QDirIterator::Subdirectories
		);

		while (iter.hasNext()) {
			auto path = QDir::toNativeSeparators(iter.next());
			auto baseName = iter.fileInfo().completeBaseName();
			auto isNamed = baseName.compare(app.name, Qt::CaseInsensitive) == 0;
			(isNamed ? named : others).append(path);
		}
	}

	auto fallback = QString();

	for (const auto* list: {&named, &others}) {
		for (const auto& path: *list) {
			auto link = readLink(path);

			if (!link.aumid.isEmpty()) {
				if (link.aumid.compare(app.token, Qt::CaseInsensitive) == 0) {
					outcome.path = path;
					return outcome;
				}
				continue;
			}

			const auto matchesTarget = !link.target.isEmpty()
			    && (sameLinkTarget(link.target, app.target)
			        || (!app.linkTarget.isEmpty() && sameLinkTarget(link.target, app.linkTarget)));
			if (!matchesTarget) continue;

			if (list == &named) {
				outcome.path = path;
				return outcome;
			}
			if (fallback.isEmpty()) fallback = path;
		}
	}

	outcome.path = fallback;
	return outcome;
}

constexpr auto DEFAULT_NEGATIVE_SHORTCUT_CACHE_TTL = std::chrono::seconds(60);
constexpr qsizetype MAX_SHORTCUT_CACHE_ENTRIES = 512;
constexpr int SHORTCUT_DISCOVERY_WORKERS = 2;
constexpr std::size_t SHORTCUT_DISCOVERY_QUEUE_CAPACITY = 64;

std::chrono::milliseconds negativeShortcutCacheTtl() {
#ifdef QS_TEST
	auto& hooks = testHooks();
	QMutexLocker locker(&hooks.mutex);
	if (hooks.negativeCacheTtl.has_value()) return *hooks.negativeCacheTtl;
#endif
	return std::chrono::duration_cast<std::chrono::milliseconds>(
	    DEFAULT_NEGATIVE_SHORTCUT_CACHE_TTL
	);
}

struct ShortcutCacheEntry {
	QString path;
	quint64 generation = 0;
	std::chrono::steady_clock::time_point cachedAt {};
};

struct ShortcutCache {
	QMutex mutex;
	quint64 generation = 1;
	QHash<QString, ShortcutCacheEntry> paths;
	QHash<QString, ShortcutCacheEntry> localPaths;
};

ShortcutCache& shortcutCache() {
	static auto* cache = new ShortcutCache(); // NOLINT
	return *cache;
}

quint64 currentCatalogGeneration() {
	auto& cache = shortcutCache();
	QMutexLocker locker(&cache.mutex);
	return cache.generation;
}

void insertBoundedCacheEntry(
    QHash<QString, ShortcutCacheEntry>& map,
    const QString& key,
    ShortcutCacheEntry entry
) {
	if (!map.contains(key) && map.size() >= MAX_SHORTCUT_CACHE_ENTRIES) {
		map.clear();
	}
	map.insert(key, std::move(entry));
}

struct ShortcutDiscoveryTask {
	quint64 catalogGeneration = 0;
	std::function<void()> run;
	std::function<void()> onDropped;
};

class ShortcutDiscoveryPool {
public:
	ShortcutDiscoveryPool() {
		for (int i = 0; i < SHORTCUT_DISCOVERY_WORKERS; ++i) {
			try {
				std::thread([state = this->state] { workerLoop(state); }).detach();
			} catch (const std::system_error&) {
				if (i == 0) throw;
				break;
			}
		}
	}

	void submit(ShortcutDiscoveryTask task) {
		std::vector<ShortcutDiscoveryTask> dropped;
		{
			std::lock_guard lock(this->state->mutex);
			dropStaleLocked(currentCatalogGeneration(), dropped);
			while (this->state->queue.size() >= SHORTCUT_DISCOVERY_QUEUE_CAPACITY) {
				dropped.push_back(std::move(this->state->queue.front()));
				this->state->queue.pop_front();
			}
			this->state->queue.push_back(std::move(task));
		}
		this->state->ready.notify_one();
		for (auto& stale: dropped) {
			if (stale.onDropped) stale.onDropped();
		}
	}

	void dropOlderThan(quint64 minGeneration) {
		std::vector<ShortcutDiscoveryTask> dropped;
		{
			std::lock_guard lock(this->state->mutex);
			dropStaleLocked(minGeneration, dropped);
		}
		for (auto& stale: dropped) {
			if (stale.onDropped) stale.onDropped();
		}
	}

#ifdef QS_TEST
	bool waitForIdle(int timeoutMs) {
		std::unique_lock lock(this->state->mutex);
		return this->state->idle.wait_for(
		    lock,
		    std::chrono::milliseconds(timeoutMs),
		    [this] { return this->state->queue.empty() && this->state->active == 0; }
		);
	}
#endif

private:
	struct State {
		std::mutex mutex;
		std::condition_variable ready;
		std::condition_variable idle;
		std::deque<ShortcutDiscoveryTask> queue;
		std::size_t active = 0;
	};

	void dropStaleLocked(quint64 minGeneration, std::vector<ShortcutDiscoveryTask>& dropped) {
		for (auto it = this->state->queue.begin(); it != this->state->queue.end();) {
			if (it->catalogGeneration < minGeneration) {
				dropped.push_back(std::move(*it));
				it = this->state->queue.erase(it);
			} else {
				++it;
			}
		}
	}

	static void workerLoop(const std::shared_ptr<State>& state) {
		const auto com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
		for (;;) {
			ShortcutDiscoveryTask task;
			{
				std::unique_lock lock(state->mutex);
				state->ready.wait(lock, [&] { return !state->queue.empty(); });
				task = std::move(state->queue.front());
				state->queue.pop_front();
				++state->active;
			}

			if (task.catalogGeneration < currentCatalogGeneration()) {
				if (task.onDropped) task.onDropped();
			} else if (task.run) {
				try {
					task.run();
				} catch (...) {
					// Keep process-lifetime shortcut discovery workers alive.
				}
			}

			{
				std::lock_guard lock(state->mutex);
				--state->active;
				if (state->queue.empty() && state->active == 0) state->idle.notify_all();
			}
		}
		if (SUCCEEDED(com)) CoUninitialize();
	}

	std::shared_ptr<State> state = std::make_shared<State>();
};

ShortcutDiscoveryPool& shortcutDiscoveryPool() {
	static auto* pool = new ShortcutDiscoveryPool(); // NOLINT
	return *pool;
}

quint64 clearShortcutCache() {
	quint64 generation = 0;
	{
		auto& cache = shortcutCache();
		QMutexLocker locker(&cache.mutex);
		++cache.generation;
		generation = cache.generation;
		cache.paths.clear();
		cache.localPaths.clear();
	}
	shortcutDiscoveryPool().dropOlderThan(generation);
	return generation;
}

QString cachedStartMenuShortcut(const AppActionInfo& app) {
	auto& cache = shortcutCache();
	QMutexLocker locker(&cache.mutex);
	const auto it = cache.paths.constFind(app.token);
	if (it != cache.paths.constEnd() && it->generation == cache.generation && !it->path.isEmpty()) {
		return it->path;
	}
	const auto localIt = cache.localPaths.constFind(app.token);
	if (localIt != cache.localPaths.constEnd() && localIt->generation == cache.generation
	    && !localIt->path.isEmpty())
	{
		return localIt->path;
	}
	return {};
}

enum class CacheLookupStatus : quint8 {
	Miss,
	HitPositive,
	HitNegative,
};

struct ShortcutCacheLookup {
	CacheLookupStatus status = CacheLookupStatus::Miss;
	QString path;
	quint64 generation = 0;
};

ShortcutCacheLookup lookupCachedShortcut(const AppActionInfo& app, ShortcutLookupMode mode) {
	auto& cache = shortcutCache();
	auto* map = mode == ShortcutLookupMode::LocalOnly ? &cache.localPaths : &cache.paths;
	auto generation = quint64(0);
	auto candidate = QString();
	auto found = false;

	{
		QMutexLocker locker(&cache.mutex);
		generation = cache.generation;
		const auto it = map->find(app.token);
		if (it != map->end()) {
			if (it->generation != generation) {
				map->erase(it);
			} else if (it->path.isEmpty()) {
				const auto age = std::chrono::steady_clock::now() - it->cachedAt;
				if (age >= negativeShortcutCacheTtl()) {
					map->erase(it);
				} else {
					return {CacheLookupStatus::HitNegative, {}, generation};
				}
			} else {
				found = true;
				candidate = it->path;
			}
		}
	}

	if (!found) return {CacheLookupStatus::Miss, {}, generation};

	const auto existing = existingCandidatePath(candidate, mode);
	if (!existing.isEmpty()) {
		return {CacheLookupStatus::HitPositive, existing, generation};
	}

	// The cached shortcut disappeared from disk or no longer satisfies mode;
	// invalidate it so the next lookup rediscovers cleanly.
	QMutexLocker locker(&cache.mutex);
	if (cache.generation == generation) {
		const auto it = map->find(app.token);
		if (it != map->end() && it->generation == generation && it->path == candidate) {
			map->erase(it);
		}
		if (mode == ShortcutLookupMode::LocalOnly) {
			const auto pathIt = cache.paths.find(app.token);
			if (pathIt != cache.paths.end() && pathIt->generation == generation
			    && pathIt->path == candidate)
			{
				cache.paths.erase(pathIt);
			}
		}
	}
	return {CacheLookupStatus::Miss, {}, generation};
}

void storeShortcutCacheResult(
    const QString& token,
    ShortcutLookupMode mode,
    quint64 expectedGeneration,
    const ShortcutDiscoveryOutcome& outcome
) {
	auto& cache = shortcutCache();
	QMutexLocker locker(&cache.mutex);
	if (cache.generation != expectedGeneration) return;

	const auto now = std::chrono::steady_clock::now();
	const auto entry = ShortcutCacheEntry {outcome.path, expectedGeneration, now};
	if (mode == ShortcutLookupMode::LocalOnly) {
		insertBoundedCacheEntry(cache.localPaths, token, entry);
		if (!outcome.path.isEmpty()) {
			insertBoundedCacheEntry(cache.paths, token, entry);
		} else if (!outcome.skippedNonLocal) {
			const auto existing = cache.paths.constFind(token);
			if (existing == cache.paths.constEnd() || existing->generation != expectedGeneration
			    || existing->path.isEmpty())
			{
				insertBoundedCacheEntry(cache.paths, token, entry);
			}
		}
		return;
	}

	insertBoundedCacheEntry(cache.paths, token, entry);
}

QString startMenuShortcut(const AppActionInfo& app, ShortcutLookupMode mode) {
	const auto registered = existingCandidatePath(app.shortcutPath, mode);
	if (!registered.isEmpty()) return registered;

	const auto cached = lookupCachedShortcut(app, mode);
	if (cached.status == CacheLookupStatus::HitPositive) return cached.path;
	if (cached.status == CacheLookupStatus::HitNegative) return {};

	const auto outcome = findShortcut(app, mode);
	storeShortcutCacheResult(app.token, mode, cached.generation, outcome);
	return outcome.path;
}

QString resolvePropertiesTarget(const AppActionInfo& app) {
	if (app.token.isEmpty() || app.packaged) return {};

	for (const auto& candidate:
	     {startMenuShortcut(app, ShortcutLookupMode::LocalOnly), app.target})
	{
		const auto existing = existingLocalFilesystemPath(candidate);
		if (!existing.isEmpty()) return existing;
	}
	return {};
}

std::atomic<quint64> gNextDiscoveryRequestId {1}; // NOLINT

quint64 nextDiscoveryRequestId() {
	return gNextDiscoveryRequestId.fetch_add(1, std::memory_order_relaxed);
}

QVariantMap makeInfoMap(
    const AppActionInfo& app,
    bool canOpenProperties,
    bool propertiesPending,
    quint64 requestId,
    quint64 catalogGeneration
) {
	return {
	    {QStringLiteral("packaged"), app.packaged},
	    {QStringLiteral("canRunAsAdmin"), app.canRunAsAdmin},
	    {QStringLiteral("canOpenLocation"), app.canOpenLocation},
	    {QStringLiteral("canOpenProperties"), canOpenProperties},
	    {QStringLiteral("propertiesPending"), propertiesPending},
	    {QStringLiteral("requestId"), QVariant::fromValue(requestId)},
	    {QStringLiteral("catalogGeneration"), QVariant::fromValue(catalogGeneration)},
	    {QStringLiteral("canUninstall"), app.canUninstall},
	    {QStringLiteral("packageFamilyName"), app.packageFamilyName},
	};
}

DWORD runElevated(const QString& id, const AppActionInfo& app, HWND owner) {
	const auto launch = [&](const QString& target, bool invokeIdList, const QString& directory = {}) {
		return process::shellExecuteTarget(
		    target, {}, directory, QStringLiteral("runas"), owner, invokeIdList
		);
	};
	auto result = process::detail::launchResultForError(ERROR_FILE_NOT_FOUND);

	if (app.packaged) {
		if (app.allowAppsFolderElevation) {
			result = launch(QStringLiteral("shell:AppsFolder\\") + app.token, true);
		}
		result = process::detail::fallbackOnFailure(result, [&] {
			if (app.executionAlias.isEmpty()) return result;
			// Resolve the registered package install directory and re-read the
			// mutable alias immediately before launch. The launch target is the
			// verified canonical regular file inside that registered directory.
			const auto applicationId = QStringView(app.token).sliced(app.packageFamilyName.size() + 1);
			const auto install = packageInstall(app.packageFamilyName, applicationId);
			if (!install || install->executionAlias != app.executionAlias
			    || install->elevationTarget.isEmpty())
			{
				return process::detail::launchResultForError(ERROR_ACCESS_DENIED);
			}
			return launch(install->elevationTarget, false);
		});
	} else {
		const auto shortcut = startMenuShortcut(app, ShortcutLookupMode::Unfiltered);
		if (!shortcut.isEmpty()) result = launch(shortcut, true);
		result = process::detail::fallbackOnFailure(result, [&] {
			const auto directory = QDir::toNativeSeparators(QFileInfo(app.target).absolutePath());
			return launch(app.target, true, directory);
		});
	}

	const auto error = result.error;
	if (error == ERROR_CANCELLED) {
		qCDebug(logAppActions) << "Elevation of" << qs::windows::logId(id) << "was cancelled";
	} else if (error != ERROR_SUCCESS) {
		qCWarning(logAppActions) << "Could not run" << qs::windows::logId(id)
		                         << "as administrator:" << error;
	}

	return error;
}

QString windowsErrorString(DWORD error) {
	if (error == ERROR_SUCCESS) return QString();

	wchar_t buffer[1024] = {};
	const auto length = FormatMessageW(
	    FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
	    nullptr,
	    error,
	    MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
	    buffer,
	    static_cast<DWORD>(std::size(buffer)),
	    nullptr
	);
	if (length == 0) return QStringLiteral("Windows error %1").arg(error);
	return QString::fromWCharArray(buffer, static_cast<qsizetype>(length)).trimmed();
}

AppActions::ActionResult actionResultForError(DWORD error) {
	if (error == ERROR_SUCCESS) return AppActions::ActionResult::Started;
	if (error == ERROR_CANCELLED) return AppActions::ActionResult::Cancelled;
	return AppActions::ActionResult::Refused;
}

QString actionStatus(AppActions::ActionResult result) {
	switch (result) {
	case AppActions::ActionResult::Started: return QStringLiteral("started");
	case AppActions::ActionResult::Cancelled: return QStringLiteral("cancelled");
	case AppActions::ActionResult::Refused: return QStringLiteral("refused");
	case AppActions::ActionResult::NotSupported: return QStringLiteral("notSupported");
	case AppActions::ActionResult::Queued: return QStringLiteral("queued");
	}
	Q_UNREACHABLE_RETURN(QString());
}

QString shellActionCompletionMessage(const LaunchCompletion& completion) {
	if (completion.outcome == LaunchOutcome::TimedOut && completion.error == ERROR_TIMEOUT) {
		return QStringLiteral("The launch request expired before it could start");
	}
	if (completion.outcome == LaunchOutcome::OutcomeUnknown && completion.error == ERROR_TIMEOUT) {
		return QStringLiteral("Windows did not answer before the launch deadline; the app may already have started");
	}
	return windowsErrorString(completion.error);
}

QString shellActionRefusalMessage(const LaunchAdmission& admission) {
	if (admission.refusal == LaunchAdmissionRefusal::Duplicate) {
		return QStringLiteral("A launch for this target is already pending");
	}
	if (admission.refusal == LaunchAdmissionRefusal::QueueFull) {
		return QStringLiteral("Too many launch requests are already pending");
	}
	return windowsErrorString(admission.error);
}

QVariantMap actionResultMap(AppActions::ActionResult result, DWORD error, const QString& message) {
	return {
	    {QStringLiteral("status"), actionStatus(result)},
	    {QStringLiteral("code"), static_cast<int>(result)},
	    {QStringLiteral("error"), message.isEmpty() ? windowsErrorString(error) : message},
	};
}

HWND hwndForObject(QObject* object) {
	if (object == nullptr) return nullptr;

	auto* window = qobject_cast<QWindow*>(object);
	if (window == nullptr) {
		if (auto* item = qobject_cast<QQuickItem*>(object)) {
			window = item->window();
		} else if (auto* content = qobject_cast<QQuickItem*>(
		               object->property("contentItem").value<QObject*>()
		           )) {
			window = content->window();
		}
	}

	return hwndOf(window);
}

DWORD showProperties(const QString& path, HWND owner) {
	constexpr DWORD flags = SEE_MASK_INVOKEIDLIST | SEE_MASK_FLAG_NO_UI;
#ifdef QS_TEST
	PropertiesInvoker invoker;
	{
		auto& hooks = testHooks();
		QMutexLocker locker(&hooks.mutex);
		invoker = hooks.propertiesInvoker;
	}
	if (invoker) return invoker(path, owner, flags);
#endif

	const auto com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	if (FAILED(com)) return ERROR_INVALID_PARAMETER;

	auto wpath = path.toStdWString();
	auto info = SHELLEXECUTEINFOW {};
	info.cbSize = sizeof(info);
	info.fMask = flags;
	info.hwnd = owner;
	info.lpVerb = L"properties";
	info.lpFile = wpath.c_str();
	info.nShow = SW_SHOWNORMAL;

	auto error = DWORD(ERROR_SUCCESS);
	if (!ShellExecuteExW(&info)) {
		error = GetLastError();
		if (error == ERROR_SUCCESS) error = ERROR_GEN_FAILURE;
	}
	CoUninitialize();
	return error;
}

process::LaunchResult openLocation(const QString& id, const AppActionInfo& app, const LaunchDeadline& deadline) {
	auto request = process::FileLocationRequest();
	request.shortcutPath = app.shortcutPath;
	request.cachedShortcutPath = cachedStartMenuShortcut(app);
	request.targetPath = app.target;
	request.token = app.token;
	request.name = app.name;
	request.linkTarget = app.linkTarget;
	request.discoverShortcut = true;
#ifdef QS_TEST
	{
		auto& hooks = testHooks();
		QMutexLocker locker(&hooks.mutex);
		if (hooks.shortcutRoots.has_value()) {
			request.useDefaultShortcutRoots = false;
			request.shortcutRoots = *hooks.shortcutRoots;
		}
	}
#endif

	const auto result = process::openFileLocationWithin(request, deadline);
	if (!result.started()) {
		qCWarning(logAppActions) << "Could not open the file location of"
		                         << qs::windows::logId(id) << ":" << result.error;
	}
	return result;
}

void openSettings(const QString& id, const QString& uri) {
	runLauncher([id, uri](const LaunchDeadline& deadline) {
		const auto result = process::shellExecuteTargetWithin(
		    uri, {}, {}, QStringLiteral("open"), nullptr, false, true, deadline
		);
		if (!result.started()) {
			qCWarning(logAppActions) << "Could not open Settings for"
			                         << qs::windows::logId(id) << ":" << result.error;
		}
	});
}

} // namespace

#ifdef QS_TEST
namespace test {

void setPropertiesInvokerForTest(const std::function<DWORD(const QString&, HWND, DWORD)>& invoker) {
	auto& hooks = testHooks();
	QMutexLocker locker(&hooks.mutex);
	hooks.propertiesInvoker = invoker;
}

void setShortcutRootsForTest(const QStringList& roots) {
	{
		auto& hooks = testHooks();
		QMutexLocker locker(&hooks.mutex);
		hooks.shortcutRoots = roots;
	}
	clearShortcutCache();
}

void setDriveTypeInvokerForTest(const DriveTypeInvoker& invoker) {
	auto& hooks = testHooks();
	QMutexLocker locker(&hooks.mutex);
	hooks.driveTypeInvoker = invoker;
}

void setFileAttributesInvokerForTest(const FileAttributesInvoker& invoker) {
	auto& hooks = testHooks();
	QMutexLocker locker(&hooks.mutex);
	hooks.fileAttributesInvoker = invoker;
}

void setKnownFolderPathInvokerForTest(const KnownFolderPathInvoker& invoker) {
	auto& hooks = testHooks();
	QMutexLocker locker(&hooks.mutex);
	hooks.knownFolderPathInvoker = invoker;
}

void setReparsePointInvokerForTest(const ReparsePointInvoker& invoker) {
	auto& hooks = testHooks();
	QMutexLocker locker(&hooks.mutex);
	hooks.reparsePointInvoker = invoker;
}

void setDirectoryScanObserverForTest(const DirectoryScanObserver& observer) {
	auto& hooks = testHooks();
	QMutexLocker locker(&hooks.mutex);
	hooks.directoryScanObserver = observer;
}

void setLinkReaderObserverForTest(const LinkReaderObserver& observer) {
	auto& hooks = testHooks();
	QMutexLocker locker(&hooks.mutex);
	hooks.linkReaderObserver = observer;
}

void setNegativeShortcutCacheTtlMsForTest(int ttlMs) {
	auto& hooks = testHooks();
	QMutexLocker locker(&hooks.mutex);
	if (ttlMs < 0) hooks.negativeCacheTtl.reset();
	else hooks.negativeCacheTtl = std::chrono::milliseconds(ttlMs);
}

bool waitForShortcutDiscoveryIdleForTest(int timeoutMs) {
	return shortcutDiscoveryPool().waitForIdle(timeoutMs);
}

void resetPropertiesTestHooks() {
	clearShortcutCache();
	(void)shortcutDiscoveryPool().waitForIdle(5000);
	{
		auto& hooks = testHooks();
		QMutexLocker locker(&hooks.mutex);
		hooks.propertiesInvoker = {};
		hooks.driveTypeInvoker = {};
		hooks.fileAttributesInvoker = {};
		hooks.knownFolderPathInvoker = {};
		hooks.reparsePointInvoker = {};
		hooks.directoryScanObserver = {};
		hooks.linkReaderObserver = {};
		hooks.shortcutRoots.reset();
		hooks.negativeCacheTtl.reset();
	}
	clearShortcutCache();
}

} // namespace test
#endif

struct AppActions::DiscoveryBridge {
	std::mutex mutex;
	QObject* receiver = nullptr;
	AppActions* owner = nullptr;

	void close() {
		std::lock_guard lock(this->mutex);
		this->receiver = nullptr;
		this->owner = nullptr;
	}
};

namespace {

struct DiscoverySnapshot {
	QString entryId;
	quint64 requestId = 0;
	quint64 catalogGeneration = 0;
	AppActionInfo app;
	std::optional<QStringList> testShortcutRoots;
};

} // namespace

AppActions::AppActions(QObject* parent)
    : QObject(parent)
    , mDiscoveryBridge(std::make_shared<DiscoveryBridge>())
    , mCatalogGeneration(currentCatalogGeneration()) {
	this->mDiscoveryBridge->receiver = new QObject(this);
	this->mDiscoveryBridge->owner = this;
	if (auto* app = QCoreApplication::instance()) {
		QObject::connect(app, &QCoreApplication::aboutToQuit, this, [bridge = this->mDiscoveryBridge]() {
			bridge->close();
		});
	}

	QObject::connect(
	    DesktopEntryManager::instance(),
	    &DesktopEntryManager::applicationsChanged,
	    this,
	    [this]() { this->invalidateCatalog(); }
	);
}

AppActions::~AppActions() { this->mDiscoveryBridge->close(); }

void AppActions::syncCatalogGeneration() {
	const auto generation = currentCatalogGeneration();
	if (generation == this->mCatalogGeneration) return;
	this->mCatalogGeneration = generation;
	this->mCache.clear();
	this->mInFlightDiscoveries.clear();
	emit this->catalogGenerationChanged();
}

void AppActions::invalidateCatalog() {
	this->mCache.clear();
	this->mInFlightDiscoveries.clear();
	const auto generation = clearShortcutCache();
	if (this->mCatalogGeneration != generation) {
		this->mCatalogGeneration = generation;
		emit this->catalogGenerationChanged();
	}
}

quint64 AppActions::schedulePropertiesDiscovery(const QString& entryId, const AppActionInfo& app) {
	const auto existing = this->mInFlightDiscoveries.constFind(entryId);
	if (existing != this->mInFlightDiscoveries.constEnd()
	    && existing->catalogGeneration == this->mCatalogGeneration
	    && existing->token == app.token)
	{
		return existing->requestId;
	}

	const auto requestId = nextDiscoveryRequestId();
	const auto generation = this->mCatalogGeneration;
	this->mInFlightDiscoveries.insert(entryId, {requestId, generation, app.token});

	auto snapshot = DiscoverySnapshot {
	    .entryId = entryId,
	    .requestId = requestId,
	    .catalogGeneration = generation,
	    .app = app,
	    .testShortcutRoots = std::nullopt,
	};
#ifdef QS_TEST
	{
		auto& hooks = testHooks();
		QMutexLocker locker(&hooks.mutex);
		snapshot.testShortcutRoots = hooks.shortcutRoots;
	}
#endif

	const auto deliver = [weakBridge = std::weak_ptr(this->mDiscoveryBridge)](DiscoveryResult result) {
		const auto bridge = weakBridge.lock();
		if (!bridge) return;
		std::lock_guard lock(bridge->mutex);
		if (bridge->receiver == nullptr || bridge->owner == nullptr) return;
		auto* owner = bridge->owner;
		QMetaObject::invokeMethod(
		    bridge->receiver,
		    [owner, result = std::move(result)]() { owner->handleDiscoveryFinished(result); },
		    Qt::QueuedConnection
		);
	};

	auto run = [snapshot, deliver]() {
		if (currentCatalogGeneration() != snapshot.catalogGeneration) return;
		const auto outcome = findShortcut(
		    snapshot.app, ShortcutLookupMode::LocalOnly, snapshot.testShortcutRoots
		);
		if (currentCatalogGeneration() != snapshot.catalogGeneration) return;
		storeShortcutCacheResult(
		    snapshot.app.token, ShortcutLookupMode::LocalOnly, snapshot.catalogGeneration, outcome
		);

		auto resolvedTarget = QString();
		if (!outcome.path.isEmpty()) {
			resolvedTarget = existingLocalFilesystemPath(outcome.path);
		}
		if (resolvedTarget.isEmpty()) {
			resolvedTarget = existingLocalFilesystemPath(snapshot.app.target);
		}
		if (currentCatalogGeneration() != snapshot.catalogGeneration) return;

		deliver(
		    DiscoveryResult {
		        .entryId = snapshot.entryId,
		        .token = snapshot.app.token,
		        .requestId = snapshot.requestId,
		        .catalogGeneration = snapshot.catalogGeneration,
		        .canOpenProperties = !resolvedTarget.isEmpty(),
		        .evicted = false,
		    }
		);
	};

	auto onDropped = [snapshot, deliver]() {
		if (currentCatalogGeneration() != snapshot.catalogGeneration) return;
		deliver(
		    DiscoveryResult {
		        .entryId = snapshot.entryId,
		        .token = snapshot.app.token,
		        .requestId = snapshot.requestId,
		        .catalogGeneration = snapshot.catalogGeneration,
		        .canOpenProperties = false,
		        .evicted = true,
		    }
		);
	};

	try {
		shortcutDiscoveryPool().submit(
		    ShortcutDiscoveryTask {
		        .catalogGeneration = generation,
		        .run = std::move(run),
		        .onDropped = std::move(onDropped),
		    }
		);
	} catch (const std::system_error&) {
		this->mInFlightDiscoveries.remove(entryId);
		return 0;
	}

	return requestId;
}

void AppActions::handleDiscoveryFinished(const DiscoveryResult& result) {
	this->syncCatalogGeneration();
	if (result.catalogGeneration != this->mCatalogGeneration) return;

	const auto it = this->mInFlightDiscoveries.find(result.entryId);
	if (it == this->mInFlightDiscoveries.end() || it->requestId != result.requestId
	    || it->catalogGeneration != result.catalogGeneration || it->token != result.token)
	{
		return;
	}
	this->mInFlightDiscoveries.erase(it);

	const auto app = this->details(result.entryId);
	if (app.token != result.token || app.packaged) return;

	const auto infoMap = makeInfoMap(
	    app,
	    result.evicted ? false : result.canOpenProperties,
	    false,
	    result.requestId,
	    result.catalogGeneration
	);
	emit this->appInfoUpdated(result.entryId, result.requestId, result.catalogGeneration, infoMap);
}

AppActionInfo AppActions::details(const QString& entryId) {
	this->syncCatalogGeneration();
	auto id = entryId.toLower();
	auto token = WindowsDesktopEntryBackend::parsingNameForId(id);
	if (token.isEmpty()) return AppActionInfo();

	auto cached = this->mCache.constFind(id);
	if (cached != this->mCache.constEnd() && cached->token == token) return *cached;

	auto app = AppActionInfo();
	app.token = token;
	app.packageFamilyName = packageFamilyOf(token);
	app.packaged = !app.packageFamilyName.isEmpty();

	if (app.packaged) {
		const auto install = packageInstall(
		    app.packageFamilyName, QStringView(token).sliced(app.packageFamilyName.size() + 1)
		);
		if (install.has_value()) {
			app.canUninstall = !isUnderWindows(install->path);
			app.allowAppsFolderElevation = install->allowElevation;
			app.executionAlias = install->executionAlias;
			app.elevationTarget = install->elevationTarget;
			app.canRunAsAdmin = app.allowAppsFolderElevation || !app.elevationTarget.isEmpty();
		} else {
			// Preserve the old failure behavior: metadata lookup failure did not
			// prove that the package is a system package.
			app.canUninstall = true;
		}
	} else {
		app.target = win32Target(id, token, &app.linkTarget);
		app.shortcutPath = QDir::toNativeSeparators(WindowsDesktopEntryBackend::shortcutPathForId(id));

		auto* entry = DesktopEntryManager::instance()->byId(id);
		if (entry != nullptr) app.name = entry->bindableName().value();

		app.canRunAsAdmin = canElevate(app.target);
		app.canOpenLocation = !app.target.isEmpty();
		app.canUninstall = !app.target.isEmpty() && !isUnderWindows(app.target);
	}

	this->mCache.insert(id, app);
	return app;
}

QVariantMap AppActions::info(const QString& entryId) {
	this->syncCatalogGeneration();
	const auto id = entryId.toLower();
	const auto app = this->details(id);
	const auto generation = this->mCatalogGeneration;

	if (app.token.isEmpty() || app.packaged) {
		return makeInfoMap(app, false, false, 0, generation);
	}

	// Fast path: catalog already supplied a validated local shortcut identity.
	if (!existingLocalFilesystemPath(app.shortcutPath).isEmpty()) {
		return makeInfoMap(app, true, false, 0, generation);
	}

	// Fast path: generation-scoped shortcut cache hit (positive or negative).
	const auto cached = lookupCachedShortcut(app, ShortcutLookupMode::LocalOnly);
	this->syncCatalogGeneration();
	if (cached.generation == this->mCatalogGeneration) {
		if (cached.status == CacheLookupStatus::HitPositive) {
			return makeInfoMap(app, true, false, 0, this->mCatalogGeneration);
		}
		if (cached.status == CacheLookupStatus::HitNegative) {
			const auto canOpenProperties = !existingLocalFilesystemPath(app.target).isEmpty();
			return makeInfoMap(app, canOpenProperties, false, 0, this->mCatalogGeneration);
		}
	}

	// Cache miss: never block the GUI thread scanning Start Menu roots or parsing
	// COM shortcuts. Return immediately in a loading/disabled Properties state and
	// publish the resolved result via appInfoUpdated when the worker completes.
	const auto requestId = this->schedulePropertiesDiscovery(id, app);
	return makeInfoMap(app, false, requestId != 0, requestId, this->mCatalogGeneration);
}

void AppActions::setLastError(const QString& error) {
	if (this->mLastError == error) return;
	this->mLastError = error;
	emit this->lastErrorChanged();
}

bool AppActions::runAsAdmin(const QString& entryId, QObject* parentWindow) {
	const auto result = this->runAsAdminDetailed(entryId, parentWindow);
	return result.value(QStringLiteral("status")).toString() == QStringLiteral("started");
}

QVariantMap AppActions::runAsAdminDetailed(const QString& entryId, QObject* parentWindow) {
	auto app = this->details(entryId);
	if (!app.canRunAsAdmin) {
		const auto message = app.token.isEmpty()
		    ? QStringLiteral("The application entry is not available")
		    : QStringLiteral("The application does not support elevation");
		this->setLastError(message);
		return actionResultMap(
		    ActionResult::NotSupported,
		    ERROR_NOT_SUPPORTED,
		    message
		);
	}

	// ShellExecuteExW stays on the caller thread up to the UAC handoff. The
	// caller can pass its panel window so consent.exe receives that foreground
	// ownership before the panel is hidden.
	const auto error = runElevated(entryId, app, hwndForObject(parentWindow));
	const auto result = actionResultForError(error);
	this->setLastError(windowsErrorString(error));
	return actionResultMap(result, error, QString());
}

QVariantMap AppActions::launchShellAction(const QVariantMap& spec, QObject* parentWindow) {
	const auto verb = spec.value(QStringLiteral("verb"), QStringLiteral("open")).toString();
	if (verb != QStringLiteral("open") && verb != QStringLiteral("runas")) {
		const auto message = QStringLiteral("Only the open and runas verbs are supported");
		this->setLastError(message);
		return actionResultMap(ActionResult::NotSupported, ERROR_NOT_SUPPORTED, message);
	}

	auto target = spec.value(QStringLiteral("target")).toString();
	auto aumid = spec.value(QStringLiteral("aumid")).toString();
	if (aumid.startsWith(QStringLiteral("shell:AppsFolder\\"), Qt::CaseInsensitive)) {
		aumid = aumid.sliced(17);
	}
	auto invokeIdList = false;
	if (!aumid.isEmpty()) {
		target = QStringLiteral("shell:AppsFolder\\") + aumid;
		invokeIdList = true;
	} else if (const auto uri = spec.value(QStringLiteral("uri")).toString(); !uri.isEmpty()) {
		target = uri;
	}

	if (target.isEmpty()) {
		const auto message = QStringLiteral("A shell action needs a target, aumid, or uri");
		this->setLastError(message);
		return actionResultMap(ActionResult::NotSupported, ERROR_FILE_NOT_FOUND, message);
	}

	auto arguments = QString();
	const auto argsValue = spec.value(QStringLiteral("args"));
	if (argsValue.metaType().id() == QMetaType::QString) {
		arguments = argsValue.toString();
	} else if (argsValue.canConvert<QStringList>()) {
		arguments = process::joinCommandArguments(argsValue.toStringList());
	}

	const auto directory = spec.value(QStringLiteral("workingDir")).toString();
	if (verb == QStringLiteral("open")) {
		auto promise = std::make_shared<QPromise<LaunchCompletion>>();
		promise->start();
		auto* watcher = new QFutureWatcher<LaunchCompletion>(this);
		connect(watcher, &QFutureWatcher<LaunchCompletion>::finished, this, [this, watcher] {
			const auto completion = watcher->result();
			watcher->deleteLater();
			const auto message = shellActionCompletionMessage(completion);
			this->setLastError(message);
			emit this->shellActionFinished(
			    completion.requestId, launchOutcomeName(completion.outcome), message
			);
		});
		watcher->setFuture(promise->future());

		const auto route = WindowsDesktopEntryBackend::launchRoute(aumid);
		const auto key = !aumid.isEmpty()
		    ? route.requestKey(arguments, directory)
		    : launchRequestKey(QStringLiteral("shell-open"), target, arguments, directory);
		const auto admission = submitLaunchRequest(
		    key,
		    [target, route, arguments, directory, invokeIdList](const LaunchDeadline& deadline) {
			    return !route.token.isEmpty()
			        ? WindowsDesktopEntryBackend::launchSyncWithin(route, directory, arguments, deadline)
			        : process::shellExecuteTargetWithin(
			              target, arguments, directory, QStringLiteral("open"), nullptr, invokeIdList, true, deadline
			          );
		    },
		    [promise](const LaunchCompletion& completion) {
			    promise->addResult(completion);
			    promise->finish();
		    }
		);
		if (!admission.accepted) {
			watcher->deleteLater();
			const auto message = shellActionRefusalMessage(admission);
			this->setLastError(message);
			auto refused = actionResultMap(ActionResult::Refused, admission.error, message);
			detail::addShellActionRequestId(refused, admission.requestId);
			return refused;
		}
		this->setLastError({});
		auto queued = actionResultMap(ActionResult::Queued, ERROR_SUCCESS, {});
		detail::addShellActionRequestId(queued, admission.requestId);
		return queued;
	}

	const auto result = process::shellExecuteTarget(
	    target, arguments, directory, verb, hwndForObject(parentWindow), invokeIdList
	);
	const auto message = windowsErrorString(result.error);
	this->setLastError(message);
	return actionResultMap(actionResultForError(result.error), result.error, message);
}

bool AppActions::isInlineSudoEnabled() const {
	DWORD enabled = 0;
	DWORD size = sizeof(enabled);
	const auto rc = RegGetValueW(
	    HKEY_LOCAL_MACHINE,
	    L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Sudo",
	    L"Enabled",
	    RRF_RT_REG_DWORD,
	    nullptr,
	    &enabled,
	    &size
	);
	return rc == ERROR_SUCCESS && enabled == 3;
}

bool AppActions::openFileLocation(const QString& entryId) {
	auto app = this->details(entryId);
	if (!app.canOpenLocation) return false;

	submitLaunchRequest(
	    launchRequestKey(QStringLiteral("open-location"), entryId),
	    [id = entryId, app](const LaunchDeadline& deadline) { return openLocation(id, app, deadline); }
	);
	return true;
}

bool AppActions::openProperties(const QString& entryId, QObject* parentWindow) {
	auto app = this->details(entryId);
	if (app.token.isEmpty()) {
		this->setLastError(QStringLiteral("The application entry is not available"));
		return false;
	}
	if (app.packaged) {
		this->setLastError(QStringLiteral("Properties is not supported for this application"));
		return false;
	}

	const auto target = resolvePropertiesTarget(app);
	if (target.isEmpty()) {
		this->setLastError(QStringLiteral("Properties is not supported for this application"));
		return false;
	}

	const auto error = showProperties(target, hwndForObject(parentWindow));
	this->setLastError(windowsErrorString(error));
	return error == ERROR_SUCCESS;
}

bool AppActions::openAppSettings(const QString& entryId) {
	auto app = this->details(entryId);
	if (!app.packaged) return false;

	openSettings(entryId, APP_SETTINGS_URI + app.packageFamilyName);
	return true;
}

bool AppActions::uninstall(const QString& entryId) {
	auto app = this->details(entryId);
	if (!app.canUninstall) return false;

	openSettings(
	    entryId,
	    app.packaged ? APP_SETTINGS_URI + app.packageFamilyName : INSTALLED_APPS_URI
	);
	return true;
}

} // namespace qs::windows::sys
