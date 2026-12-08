// The COM shell headers use the Windows SDK's interface macro, which
// qt_windows.h undefines. Include them before process_launch.hpp pulls it in.
#include <windows.h>

#include <objbase.h>
#include <exdisp.h>
#include <propkey.h>
#include <propvarutil.h>
#include <shellapi.h>
#include <shldisp.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include "process_launch.hpp"

#include <algorithm>
#include <cwchar>
#include <functional>

#include <qcoreapplication.h>
#include <qdir.h>
#include <qdiriterator.h>
#include <qendian.h>
#include <qfile.h>
#include <qfileinfo.h>
#include <qloggingcategory.h>
#include <qstandardpaths.h>
#include <qtenvironmentvariables.h>

#include "../core/common.hpp"
#include "known_folders.hpp"

using Microsoft::WRL::ComPtr;

namespace qs::windows::process {

namespace {


#ifndef IO_REPARSE_TAG_APPEXECLINK
constexpr DWORD IO_REPARSE_TAG_APPEXECLINK = 0x8000001BL;
#endif

constexpr auto SHELL_OPEN_HELPER_ARG = "--internal-windows-shell-open";
constexpr auto EXPLORER_OPEN_HELPER_ARG = "--internal-windows-explorer-open";
constexpr auto ACTIVATE_TOKEN_HELPER_ARG = "--internal-windows-activate-token";
constexpr auto OPEN_LOCATION_HELPER_ARG = "--internal-windows-open-location";
constexpr auto START_MENU_SHORTCUT_ARG = L"start-menu-shortcut";
constexpr DWORD HELPER_REAP_TIMEOUT_MS = 1000;

#ifdef QS_TEST
std::function<void()> shellExecuteExSetupHookForTest;
#endif

bool looksLikePath(QStringView program) {
	return program.contains(u'/') || program.contains(u'\\')
	    || (program.size() >= 2 && program.at(0).isLetter() && program.at(1) == u':');
}

bool isShellName(QStringView program) {
	const auto colon = program.indexOf(u':');
	if (colon < 2 || !program.front().isLetter()) return false;
	return std::ranges::all_of(program.first(colon), [](QChar c) {
		return c.isLetterOrNumber() || c == u'+' || c == u'-' || c == u'.';
	});
}

bool isCommandSpace(QChar c) {
	return c == u' ' || c == u'\t';
}

qsizetype skipCommandSpace(QStringView line, qsizetype position) {
	while (position < line.size() && isCommandSpace(line[position])) ++position;
	return position;
}

qsizetype endOfWord(QStringView line, qsizetype position) {
	while (position < line.size() && !isCommandSpace(line[position])) ++position;
	return position;
}

bool hasFileExtension(QStringView path) {
	const auto separator = std::max(path.lastIndexOf(u'\\'), path.lastIndexOf(u'/'));
	const auto dot = path.lastIndexOf(u'.');
	return dot > separator && dot + 1 < path.size();
}

bool hasExecutableExtension(QStringView path) {
	const auto separator = std::max(path.lastIndexOf(u'\\'), path.lastIndexOf(u'/'));
	const auto dot = path.lastIndexOf(u'.');
	if (dot <= separator || dot + 1 >= path.size()) return false;
	const auto extension = path.sliced(dot + 1);
	return extension.compare(u"exe", Qt::CaseInsensitive) == 0
	    || extension.compare(u"com", Qt::CaseInsensitive) == 0
	    || extension.compare(u"bat", Qt::CaseInsensitive) == 0
	    || extension.compare(u"cmd", Qt::CaseInsensitive) == 0;
}

bool isSeparateArgument(QStringView word) {
	if (word.startsWith(u'-') || word.startsWith(u'/')) {
		const auto option = word.sliced(1);
		return option.contains(u'=') || (!looksLikePath(option) && !hasFileExtension(option));
	}
	return word.startsWith(u'"') || word.startsWith(QStringLiteral("\\\\"))
	    || (word.size() >= 2 && word[0].isLetter() && word[1] == u':') || isShellName(word);
}

bool hasAmbiguousRelativePath(QStringView line, qsizetype firstEnd) {
	for (auto start = skipCommandSpace(line, firstEnd); start < line.size();) {
		const auto end = endOfWord(line, start);
		const auto word = line.sliced(start, end - start);
		if (isSeparateArgument(word)) break;
		if (looksLikePath(word)) {
			if (word.startsWith(QStringLiteral(".\\")) || word.startsWith(QStringLiteral("..\\"))
			    || word.startsWith(QStringLiteral("./")) || word.startsWith(QStringLiteral("../")))
			{
				break;
			}
			// "Program Files\tool.exe" could be a relative target or a
			// bare executable followed by a relative path. Require quotes.
			return true;
		}
		start = skipCommandSpace(line, end);
	}
	return false;
}

// An unquoted path with spaces needs an identifiable end. A file extension
// supplies that end. Anything after it is the argument tail; a longer path
// containing spaces must be quoted instead. Never use file existence to
// shorten an explicit path.
qsizetype explicitPathEnd(QStringView line, qsizetype firstEnd) {
	if (hasFileExtension(line.first(firstEnd))) return firstEnd;

	auto lastEnd = firstEnd;
	for (auto start = skipCommandSpace(line, firstEnd); start < line.size();
	     start = skipCommandSpace(line, lastEnd)) {
		const auto end = endOfWord(line, start);
		const auto word = line.sliced(start, end - start);
		if (isSeparateArgument(word) || word.contains(u'"')) return -1;
		if (hasFileExtension(word)) return end;
		lastEnd = end;
	}
	return lastEnd;
}

bool hasUnquotedPathSeparator(QStringView tail) {
	auto quoted = false;
	for (auto i = qsizetype(0); i < tail.size();) {
		const auto c = tail[i];
		if (c == u'\\') {
			auto slashes = qsizetype(0);
			while (i + slashes < tail.size() && tail[i + slashes] == u'\\') ++slashes;
			const auto escapedQuote = i + slashes < tail.size() && tail[i + slashes] == u'"'
			                       && slashes % 2 != 0;
			if (!quoted && !escapedQuote) return true;
			i += slashes + (escapedQuote ? 1 : 0);
			continue;
		}
		if (c == u'"') quoted = !quoted;
		if (!quoted && c == u'/') return true;
		++i;
	}
	return false;
}

QString normalizedExistingFile(const QString& path) {
	const auto absolute = QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath());
	// Check the .lnk itself, even if its target is a folder or namespace item.
	const auto attributes = GetFileAttributesW(absolute.toStdWString().c_str());
	if ((attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
	    || isAppExecutionAlias(absolute))
	{
		return absolute;
	}
	return {};
}

QString normalizedExistingDirectory(const QString& path) {
	const auto absolute = QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath());
	const auto attributes = GetFileAttributesW(absolute.toStdWString().c_str());
	if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
		return absolute;
	}
	return {};
}

QStringList executableExtensions() {
	auto extensions = QStringList();
	const auto pathext = qEnvironmentVariable("PATHEXT");
	for (const auto& extension: pathext.split(u';', Qt::SkipEmptyParts)) {
		extensions.append(extension.toLower());
	}
	for (const auto* extension: {".exe", ".com", ".bat", ".cmd"}) {
		const auto value = QString::fromLatin1(extension);
		if (!extensions.contains(value)) extensions.append(value);
	}
	return extensions;
}

QString resolvePathCandidate(const QString& candidate) {
	if (auto existing = normalizedExistingFile(candidate); !existing.isEmpty()) return existing;
	if (hasFileExtension(candidate)) return QString();

	// Allow omitted PATHEXT only on a target without a named extension.
	for (const auto& extension: executableExtensions()) {
		if (auto existing = normalizedExistingFile(candidate + extension); !existing.isEmpty()) {
			return existing;
		}
	}

	return QString();
}

bool underWindowsApps(const QString& path) {
	const auto native = QDir::toNativeSeparators(path).toLower();
	return native.contains(QStringLiteral("\\microsoft\\windowsapps\\"));
}

class ComApartment {
public:
	explicit ComApartment(DWORD coinit): hr(CoInitializeEx(nullptr, coinit)) {}
	ComApartment(const ComApartment&) = delete;
	ComApartment& operator=(const ComApartment&) = delete;
	~ComApartment() {
		if (SUCCEEDED(this->hr)) CoUninitialize();
	}

	HRESULT hr;
};

class Bstr {
public:
	explicit Bstr(const QString& text): value(SysAllocStringLen(nullptr, static_cast<UINT>(text.size()))) {
		if (this->value != nullptr && !text.isEmpty()) {
			std::copy_n(reinterpret_cast<const wchar_t*>(text.utf16()), text.size(), this->value);
		}
	}
	Bstr(const Bstr&) = delete;
	Bstr& operator=(const Bstr&) = delete;
	~Bstr() {
		if (this->value != nullptr) SysFreeString(this->value);
	}

	BSTR get() const { return this->value; }

private:
	BSTR value;
};

struct Variant {
	Variant() { VariantInit(&this->value); }
	Variant(const Variant&) = delete;
	Variant& operator=(const Variant&) = delete;
	~Variant() { VariantClear(&this->value); }

	void setString(const QString& text) {
		VariantClear(&this->value);
		this->value.vt = VT_BSTR;
		auto wide = text.toStdWString();
		this->value.bstrVal = SysAllocStringLen(wide.data(), static_cast<UINT>(wide.size()));
	}

	void setInt(long number) {
		VariantClear(&this->value);
		this->value.vt = VT_I4;
		this->value.lVal = number;
	}

	VARIANT value;
};

bool explorerRpcMayHaveStarted(HRESULT hr);

HRESULT explorerShellExecute(
    const QString& target,
    const QString& arguments,
    const QString& workingDirectory,
    bool& mayHaveStarted
) {
	auto com = ComApartment(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	if (FAILED(com.hr)) return com.hr;

	ComPtr<IShellWindows> windows;
	auto hr = CoCreateInstance(
	    CLSID_ShellWindows,
	    nullptr,
	    CLSCTX_ALL,
	    IID_PPV_ARGS(&windows)
	);
	if (FAILED(hr)) return hr;

	VARIANT location;
	VariantInit(&location);
	location.vt = VT_I4;
	location.lVal = CSIDL_DESKTOP;
	VARIANT empty;
	VariantInit(&empty);

	ComPtr<IDispatch> windowDispatch;
	long hwnd = 0;
	hr = windows->FindWindowSW(
	    &location,
	    &empty,
	    SWC_DESKTOP,
	    &hwnd,
	    SWFO_NEEDDISPATCH,
	    &windowDispatch
	);
	if (FAILED(hr) || windowDispatch == nullptr) return FAILED(hr) ? hr : E_FAIL;

	ComPtr<IServiceProvider> provider;
	hr = windowDispatch->QueryInterface(IID_PPV_ARGS(&provider));
	if (FAILED(hr)) return hr;

	ComPtr<IShellBrowser> browser;
	hr = provider->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser));
	if (FAILED(hr) || browser == nullptr) return FAILED(hr) ? hr : E_FAIL;

	ComPtr<IShellView> view;
	hr = browser->QueryActiveShellView(&view);
	if (FAILED(hr) || view == nullptr) return FAILED(hr) ? hr : E_FAIL;

	ComPtr<IDispatch> viewDispatch;
	hr = view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&viewDispatch));
	if (FAILED(hr) || viewDispatch == nullptr) return FAILED(hr) ? hr : E_FAIL;

	ComPtr<IShellFolderViewDual> folderView;
	hr = viewDispatch->QueryInterface(IID_PPV_ARGS(&folderView));
	if (FAILED(hr) || folderView == nullptr) return FAILED(hr) ? hr : E_FAIL;

	ComPtr<IDispatch> applicationDispatch;
	hr = folderView->get_Application(&applicationDispatch);
	if (FAILED(hr) || applicationDispatch == nullptr) return FAILED(hr) ? hr : E_FAIL;

	ComPtr<IShellDispatch2> shell;
	hr = applicationDispatch->QueryInterface(IID_PPV_ARGS(&shell));
	if (FAILED(hr) || shell == nullptr) return FAILED(hr) ? hr : E_FAIL;

	Bstr file(target);
	if (file.get() == nullptr) return E_OUTOFMEMORY;

	Variant args;
	if (!arguments.isEmpty()) args.setString(arguments);
	Variant directory;
	if (!workingDirectory.isEmpty()) directory.setString(workingDirectory);
	Variant operation;
	operation.setString(QStringLiteral("open"));
	Variant show;
	show.setInt(SW_SHOWNORMAL);

	hr = shell->ShellExecute(file.get(), args.value, directory.value, operation.value, show.value);
	// A disconnect during the call is not proof that Explorer did not launch
	// the target. Failures during discovery, before ShellExecute, are retryable.
	mayHaveStarted = explorerRpcMayHaveStarted(hr);
	return hr;
}

LaunchResult shellExecuteExTarget(
    const QString& target,
    const QString& arguments,
    const QString& workingDirectory,
    const QString& verb,
    HWND owner,
    bool invokeIdList,
    const LaunchDeadline* deadline
) {
	auto wtarget = target.toStdWString();
	auto warguments = arguments.toStdWString();
	auto wdirectory = workingDirectory.toStdWString();
	auto wverb = verb.toStdWString();

	auto info = SHELLEXECUTEINFOW {};
	info.cbSize = sizeof(info);
	info.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
	if (invokeIdList) info.fMask |= SEE_MASK_INVOKEIDLIST;
	info.hwnd = owner;
	info.lpVerb = wverb.empty() ? nullptr : wverb.c_str();
	info.lpFile = wtarget.c_str();
	info.lpParameters = warguments.empty() ? nullptr : warguments.c_str();
	info.lpDirectory = wdirectory.empty() ? nullptr : wdirectory.c_str();
	info.nShow = SW_SHOWNORMAL;

#ifdef QS_TEST
	if (shellExecuteExSetupHookForTest) shellExecuteExSetupHookForTest();
#endif
	if (deadline != nullptr && deadline->expired()) {
		return {.status = LaunchStatus::TimedOut, .error = ERROR_TIMEOUT};
	}

	auto error = DWORD(ERROR_SUCCESS);
	if (!ShellExecuteExW(&info)) {
		error = GetLastError();
		if (error == ERROR_SUCCESS) error = ERROR_GEN_FAILURE;
	}
	auto result = detail::launchResultForError(error);
	result.usedShell = true;
	return result;
}

DWORD errorForHresult(HRESULT hr) {
	if (SUCCEEDED(hr)) return ERROR_SUCCESS;
	if (HRESULT_FACILITY(hr) == FACILITY_WIN32) return static_cast<DWORD>(HRESULT_CODE(hr));
	return ERROR_GEN_FAILURE;
}

bool explorerRpcMayHaveStarted(HRESULT hr) {
	return hr == RPC_E_SERVER_DIED || hr == RPC_E_DISCONNECTED || hr == RPC_E_CALL_CANCELED
	    || hr == HRESULT_FROM_WIN32(RPC_S_CALL_FAILED);
}

HRESULT activateApplicationTokenInProcess(const QString& token, const QString& arguments) {
	ComPtr<IApplicationActivationManager> activationManager;
	auto hr = CoCreateInstance(
	    CLSID_ApplicationActivationManager,
	    nullptr,
	    CLSCTX_INPROC_SERVER,
	    IID_PPV_ARGS(&activationManager)
	);
	if (FAILED(hr)) return hr;

	DWORD pid = 0;
	const auto wtoken = token.toStdWString();
	const auto warguments = arguments.toStdWString();
	return activationManager->ActivateApplication(
	    wtoken.c_str(),
	    arguments.isEmpty() ? nullptr : warguments.c_str(),
	    AO_NONE,
	    &pid
	);
}

LaunchResult explorerResultForHresult(HRESULT hr) {
	if (explorerRpcMayHaveStarted(hr)) {
		return {.status = LaunchStatus::Indeterminate, .error = ERROR_GEN_FAILURE};
	}
	if (FAILED(hr)) return detail::launchResultForError(errorForHresult(hr));
	return {.status = LaunchStatus::Started, .error = ERROR_SUCCESS, .usedExplorer = true};
}

LaunchResult activationResultForHresult(HRESULT hr) {
	if (FAILED(hr)) return detail::launchResultForError(errorForHresult(hr));
	return {.status = LaunchStatus::Started, .error = ERROR_SUCCESS};
}

HRESULT selectFileLocationInProcess(const QString& path) {
#ifdef QS_TEST
	const auto tracePath = qEnvironmentVariable("QS_TEST_OPEN_LOCATION_TRACE");
	if (!tracePath.isEmpty()) {
		QFile trace(tracePath);
		if (trace.open(QIODevice::WriteOnly | QIODevice::Append)) {
			trace.write(QDir::toNativeSeparators(path).toUtf8());
			trace.write("\n");
		}

		const auto mode = qEnvironmentVariable("QS_TEST_OPEN_LOCATION_MODE");
		if (mode == QStringLiteral("success")) return S_OK;
		return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
	}
#endif

	auto wpath = path.toStdWString();
	PIDLIST_ABSOLUTE pidl = nullptr;
	auto hr = SHParseDisplayName(wpath.c_str(), nullptr, &pidl, 0, nullptr);
	if (FAILED(hr)) return hr;

	AllowSetForegroundWindow(ASFW_ANY);
	hr = SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
	ILFree(pidl);
	return hr;
}

QString takeLocationComString(PWSTR raw) {
	if (raw == nullptr) return QString();
	auto str = QString::fromWCharArray(raw);
	CoTaskMemFree(raw);
	return str;
}

bool unambiguousDosPath(QStringView path) {
	if (path.size() < 4 || path[1] != u':' || path[2] != u'/' || !path[0].isLetter()) return false;
	for (const auto& part: path.sliced(3).split(u'/')) {
		if (part.isEmpty() || part.endsWith(u'.') || part.endsWith(u' ')) return false;
		for (const auto ch: part) {
			if (ch.unicode() < 32 || QStringView(u"<>:\"\\|?*").contains(ch)) return false;
		}
	}
	return true;
}

QString testStartMenuRoot() {
#ifdef QS_TEST
	return qEnvironmentVariable("QS_TEST_START_MENU_ROOT");
#else
	return {};
#endif
}

DWORD validateStartMenuShortcut(const QString& path) {
	const auto testRoot = testStartMenuRoot();
	const auto roots = testRoot.isEmpty()
	    ? QStringList {knownFolderPath(FOLDERID_Programs), knownFolderPath(FOLDERID_CommonPrograms)}
	    : QStringList {testRoot};
	if (!detail::isStartMenuShortcutPath(path, roots)) return ERROR_INVALID_NAME;

	const auto dosPath = QDir::fromNativeSeparators(path);
	const auto wide = dosPath.toStdWString();
	auto component = wide.substr(0, 3);
	component[2] = L'\\';
	if (GetDriveTypeW(component.c_str()) != DRIVE_FIXED) return ERROR_ACCESS_DENIED;
	// Check the link and every ancestor before allowing ShellExecute to see the
	// path. Do not follow junctions, symlinks, or a redirected network menu.
	for (const auto& part: dosPath.sliced(3).split(u'/')) {
		if (component.back() != L'\\') component += L'\\';
		component += part.toStdWString();
		const auto attrs = GetFileAttributesW(component.c_str());
		if (attrs == INVALID_FILE_ATTRIBUTES) return GetLastError();
		const auto isLast = component.size() == wide.size();
		if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0
		    || ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) == isLast)
		{
			return ERROR_ACCESS_DENIED;
		}
	}

	ComPtr<IShellLinkW> link;
	ComPtr<IPersistFile> persist;
	ComPtr<IPropertyStore> store;
	if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))
	    || FAILED(link.As(&persist)) || FAILED(persist->Load(component.c_str(), STGM_READ))
	    || FAILED(link.As(&store)))
	{
		return ERROR_INVALID_DATA;
	}

	// The same path may be rewritten, but it must still represent a desktop
	// shortcut without an explicit AppUserModelID. Leave custom and packaged
	// identities to their existing AppsFolder routes.
	PROPVARIANT explicitId {};
	const auto hr = store->GetValue(PKEY_AppUserModel_ID, &explicitId);
	const auto isImplicit = SUCCEEDED(hr) && explicitId.vt == VT_EMPTY;
	PropVariantClear(&explicitId);
	return isImplicit ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}

bool hasUnelevatedLaunchToken() {
	HANDLE token = nullptr;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
	TOKEN_ELEVATION elevation {};
	DWORD size = 0;
	const auto ok = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size);
	CloseHandle(token);
	return ok && elevation.TokenIsElevated == 0;
}

struct LocationLinkIdentity {
	QString aumid;
	QString target;
};

QString normalizedLocationNamespaceTarget(const QString& target) {
	auto normalized = target;
	if (normalized.startsWith(QStringLiteral("shell:::"), Qt::CaseInsensitive)) {
		normalized.remove(0, QStringLiteral("shell:").size());
	}
	return normalized.startsWith(QStringLiteral("::{")) ? normalized.toLower() : QString();
}

bool sameLocationLinkTarget(const QString& left, const QString& right) {
	if (left.compare(right, Qt::CaseInsensitive) == 0) return true;
	const auto leftNamespace = normalizedLocationNamespaceTarget(left);
	return !leftNamespace.isEmpty() && leftNamespace == normalizedLocationNamespaceTarget(right);
}

LocationLinkIdentity readLocationLink(const QString& path) {
	const auto com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	if (FAILED(com) && com != RPC_E_CHANGED_MODE) return {};

	auto wpath = path.toStdWString();
	auto link = LocationLinkIdentity();
	ComPtr<IShellItem2> item;
	if (SUCCEEDED(SHCreateItemFromParsingName(wpath.c_str(), nullptr, IID_PPV_ARGS(&item)))) {
		PWSTR raw = nullptr;
		if (SUCCEEDED(item->GetString(PKEY_AppUserModel_ID, &raw))) {
			link.aumid = takeLocationComString(raw);
		}

		raw = nullptr;
		if (SUCCEEDED(item->GetString(PKEY_Link_TargetParsingPath, &raw))) {
			link.target = QDir::toNativeSeparators(takeLocationComString(raw));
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
					link.target = takeLocationComString(parsingName);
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

QStringList locationShortcutRoots(const FileLocationRequest& request) {
	if (!request.useDefaultShortcutRoots) return request.shortcutRoots;

	auto roots = QStringList();
	for (const auto& folderId: {FOLDERID_StartMenu, FOLDERID_CommonStartMenu}) {
		PWSTR raw = nullptr;
		const auto hr = SHGetKnownFolderPath(folderId, KF_FLAG_DEFAULT, nullptr, &raw);
		auto root = takeLocationComString(raw);
		if (SUCCEEDED(hr) && !root.isEmpty()) roots.append(QDir::toNativeSeparators(root));
	}
	return roots;
}

QString discoverLocationShortcut(const FileLocationRequest& request) {
	auto named = QStringList();
	auto others = QStringList();

	for (const auto& root: locationShortcutRoots(request)) {
		auto iter = QDirIterator(
		    root,
		    {QStringLiteral("*.lnk")},
		    QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoSymLinks,
		    QDirIterator::Subdirectories
		);

		while (iter.hasNext()) {
			auto path = QDir::toNativeSeparators(iter.next());
			auto baseName = iter.fileInfo().completeBaseName();
			auto isNamed = baseName.compare(request.name, Qt::CaseInsensitive) == 0;
			(isNamed ? named : others).append(path);
		}
	}

	auto fallback = QString();
	for (const auto* list: {&named, &others}) {
		for (const auto& path: *list) {
			auto link = readLocationLink(path);

			if (!link.aumid.isEmpty()) {
				if (link.aumid.compare(request.token, Qt::CaseInsensitive) == 0) return path;
				continue;
			}

			const auto matchesTarget = !link.target.isEmpty()
			    && (sameLocationLinkTarget(link.target, request.targetPath)
			        || (!request.linkTarget.isEmpty() && sameLocationLinkTarget(link.target, request.linkTarget)));
			if (!matchesTarget) continue;

			if (list == &named) return path;
			if (fallback.isEmpty()) fallback = path;
		}
	}

	return fallback;
}

bool locationFileExists(const QString& path) {
	const auto wide = QDir::toNativeSeparators(path).toStdWString();
	return GetFileAttributesW(wide.c_str()) != INVALID_FILE_ATTRIBUTES;
}

QString resolveLocationShortcut(const FileLocationRequest& request) {
	for (const auto* candidate: {&request.shortcutPath, &request.cachedShortcutPath}) {
		if (!candidate->isEmpty() && locationFileExists(*candidate)) return *candidate;
	}
	if (!request.discoverShortcut) return {};
	return discoverLocationShortcut(request);
}

LaunchResult selectLocationPaths(const QString& shortcutPath, const QString& targetPath) {
	auto lastError = DWORD(ERROR_FILE_NOT_FOUND);
	for (const auto& path: {shortcutPath, targetPath}) {
		if (path.isEmpty()) continue;
		const auto hr = selectFileLocationInProcess(path);
		if (SUCCEEDED(hr)) return {.status = LaunchStatus::Started, .error = ERROR_SUCCESS};
		if (explorerRpcMayHaveStarted(hr)) {
			return {.status = LaunchStatus::Indeterminate, .error = ERROR_GEN_FAILURE};
		}
		lastError = errorForHresult(hr);
	}
	return detail::launchResultForError(lastError);
}

LaunchResult openLocationInProcess(const FileLocationRequest& request) {
	return selectLocationPaths(resolveLocationShortcut(request), request.targetPath);
}

LaunchResult cleanShellExecute(
    const QString& target,
    const QString& arguments,
    const QString& workingDirectory,
    bool invokeIdList,
    std::wstring& environment,
    const LaunchDeadline& deadline,
    bool startMenuShortcut = false
) {
	// ShellExecuteExW cannot take an environment block. Re-enter the same
	// executable before CLI/GUI initialization, with no inherited handles, and
	// terminate that replaceable helper when the request deadline expires.
	const auto executable = QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
	if (executable.isEmpty()) return detail::launchResultForError(ERROR_FILE_NOT_FOUND);
	const auto helperDirectory = QDir::toNativeSeparators(QFileInfo(executable).absolutePath());
	const auto isolated = detail::runIsolatedLaunchProcess(
	    executable,
	    {QString::fromLatin1(SHELL_OPEN_HELPER_ARG),
	     startMenuShortcut ? QString::fromWCharArray(START_MENU_SHORTCUT_ARG)
	                       : invokeIdList ? QStringLiteral("1") : QStringLiteral("0"),
	     target,
	     arguments,
	     workingDirectory},
	    environment,
	    deadline,
	    helperDirectory
	);

	auto result = detail::isolatedHelperLaunchResult(isolated);
	if (isolated.outcome != detail::IsolatedProcessOutcome::NotStarted) result.usedShell = true;
	return result;
}

LaunchResult createProcess(
    const LaunchCommand& command,
    const QString& workingDirectory,
    std::wstring& environment
) {
	auto result = LaunchResult();
	result.usedProcess = true;

	if (command.executable.isEmpty()) {
		result.error = ERROR_FILE_NOT_FOUND;
		return result;
	}

	auto application = command.executable.toStdWString();
	auto commandLineText = quoteCommandArgument(command.executable);
	if (!command.argumentTail.isEmpty()) commandLineText += u' ' + command.argumentTail;
	auto commandLine = commandLineText.toStdWString();
	auto directory = workingDirectory.toStdWString();

	STARTUPINFOW startup {};
	startup.cb = sizeof(startup);
	PROCESS_INFORMATION processInformation {};

	DWORD flags = CREATE_UNICODE_ENVIRONMENT | CREATE_NEW_PROCESS_GROUP;
	if (command.kind == ProgramKind::Console) {
		flags |= CREATE_NEW_CONSOLE;
	} else {
		flags |= CREATE_NO_WINDOW;
	}

	const auto ok = CreateProcessW(
	    application.c_str(),
	    commandLine.data(),
	    nullptr,
	    nullptr,
	    FALSE,
	    flags,
	    environment.data(),
	    directory.empty() ? nullptr : directory.c_str(),
	    &startup,
	    &processInformation
	);

	if (!ok) {
		result.error = GetLastError();
		result.status = result.error == ERROR_CANCELLED ? LaunchStatus::Cancelled : LaunchStatus::Failed;
		return result;
	}

	CloseHandle(processInformation.hProcess);
	CloseHandle(processInformation.hThread);
	result.status = LaunchStatus::Started;
	result.error = ERROR_SUCCESS;
	return result;
}

QString targetFor(const LaunchCommand& command) {
	return command.executable.isEmpty() ? command.program : command.executable;
}

QString defaultWorkingDirectory(const QString& workingDirectory) {
	return workingDirectory.isEmpty() ? QDir::toNativeSeparators(QDir::homePath()) : workingDirectory;
}

LaunchResult explorerOpen(
    const QString& target,
    const QString& args,
    const QString& directory,
    const LaunchDeadline& deadline,
    bool startMenuShortcut = false
) {
	const auto executable = QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
	if (executable.isEmpty()) return detail::launchResultForError(ERROR_FILE_NOT_FOUND);
	auto environment = cleanEnvironmentBlock();
	const auto helperDirectory = QDir::toNativeSeparators(QFileInfo(executable).absolutePath());
	QStringList request {QString::fromLatin1(EXPLORER_OPEN_HELPER_ARG), target, args, directory};
	if (startMenuShortcut) request.append(QString::fromWCharArray(START_MENU_SHORTCUT_ARG));
	const auto isolated = detail::runIsolatedLaunchProcess(
	    executable,
	    request,
	    environment,
	    deadline,
	    helperDirectory
	);
	auto result = detail::isolatedHelperLaunchResult(isolated);
	if (isolated.outcome != detail::IsolatedProcessOutcome::NotStarted) result.usedExplorer = true;
	return result;
}

} // namespace

namespace detail {

bool isStartMenuShortcutPath(const QString& path, const QStringList& programRoots) {
	const auto normalized = QDir::fromNativeSeparators(path);
	if (!normalized.endsWith(QStringLiteral(".lnk"), Qt::CaseInsensitive)
	    || !unambiguousDosPath(normalized))
	{
		return false;
	}
	return std::ranges::any_of(programRoots, [&normalized](const QString& root) {
		const auto prefix = QDir::fromNativeSeparators(root);
		return unambiguousDosPath(prefix) && normalized.startsWith(prefix + u'/', Qt::CaseInsensitive);
	});
}

namespace {

constexpr DWORD HELPER_REPLY_TAGGED_MASK = 0xfff00000;
constexpr DWORD HELPER_REPLY_TAGGED_VALUE = 0x51100000;
constexpr DWORD HELPER_REPLY_ERROR_MASK = 0x0000ffff;
constexpr DWORD HELPER_REPLY_STATUS_SHIFT = 16;
constexpr DWORD HELPER_REPLY_STATUS_MASK = 0x0f;
constexpr DWORD HELPER_STATUS_STARTED = 1;
constexpr DWORD HELPER_STATUS_FAILED = 2;
constexpr DWORD HELPER_STATUS_CANCELLED = 3;
constexpr DWORD HELPER_STATUS_INDETERMINATE = 4;

DWORD helperStatusCode(LaunchStatus status) {
	switch (status) {
	case LaunchStatus::Started: return HELPER_STATUS_STARTED;
	case LaunchStatus::Cancelled: return HELPER_STATUS_CANCELLED;
	case LaunchStatus::Indeterminate: return HELPER_STATUS_INDETERMINATE;
	case LaunchStatus::Failed:
	case LaunchStatus::TimedOut:
	case LaunchStatus::ElevationRequired: return HELPER_STATUS_FAILED;
	}
	return HELPER_STATUS_FAILED;
}

} // namespace

DWORD encodeHelperLaunchReply(LaunchStatus status, DWORD error) {
	const auto protocolError = error <= HELPER_REPLY_ERROR_MASK ? error : DWORD(ERROR_GEN_FAILURE);
	return HELPER_REPLY_TAGGED_VALUE | (helperStatusCode(status) << HELPER_REPLY_STATUS_SHIFT)
	    | protocolError;
}

bool decodeHelperLaunchReply(DWORD exitCode, LaunchResult& result) {
	if ((exitCode & HELPER_REPLY_TAGGED_MASK) != HELPER_REPLY_TAGGED_VALUE) return false;
	const auto statusCode = (exitCode >> HELPER_REPLY_STATUS_SHIFT) & HELPER_REPLY_STATUS_MASK;
	const auto error = exitCode & HELPER_REPLY_ERROR_MASK;

	switch (statusCode) {
	case HELPER_STATUS_STARTED:
		if (error != ERROR_SUCCESS) return false;
		result = {.status = LaunchStatus::Started, .error = ERROR_SUCCESS};
		return true;
	case HELPER_STATUS_FAILED:
		if (error == ERROR_SUCCESS) return false;
		result = {.status = LaunchStatus::Failed, .error = error};
		return true;
	case HELPER_STATUS_CANCELLED:
		if (error != ERROR_CANCELLED) return false;
		result = {.status = LaunchStatus::Cancelled, .error = ERROR_CANCELLED};
		return true;
	case HELPER_STATUS_INDETERMINATE:
		if (error == ERROR_SUCCESS) return false;
		result = {.status = LaunchStatus::Indeterminate, .error = error};
		return true;
	default: return false;
	}
}

LaunchResult isolatedHelperLaunchResult(const IsolatedProcessResult& isolated) {
	if (isolated.outcome == IsolatedProcessOutcome::NotStarted) {
		return {.status = LaunchStatus::TimedOut, .error = ERROR_TIMEOUT};
	}
	if (isolated.outcome == IsolatedProcessOutcome::Failed && isolated.processId == 0) {
		return launchResultForError(isolated.error);
	}
	if (isolated.outcome == IsolatedProcessOutcome::Exited) {
		auto result = LaunchResult();
		if (decodeHelperLaunchReply(isolated.exitCode, result)) return result;
	}
	return {
	    .status = LaunchStatus::Indeterminate,
	    .error = isolated.error == ERROR_SUCCESS ? DWORD(ERROR_GEN_FAILURE) : isolated.error,
	};
}

IsolatedProcessResult runIsolatedLaunchProcess(
    const QString& executable,
    const QStringList& arguments,
    std::wstring& environment,
    const LaunchDeadline& deadline,
    const QString& processWorkingDirectory
) {
	auto result = IsolatedProcessResult();
	if (executable.isEmpty()) {
		result.error = ERROR_FILE_NOT_FOUND;
		return result;
	}
	if (deadline.expired()) {
		result.outcome = IsolatedProcessOutcome::NotStarted;
		result.error = ERROR_TIMEOUT;
		return result;
	}

	const auto application = executable.toStdWString();
	auto commandLineText = joinCommandLine(executable, arguments);
	auto commandLine = commandLineText.toStdWString();
	const auto directory = processWorkingDirectory.toStdWString();

	STARTUPINFOW startup {};
	startup.cb = sizeof(startup);
	PROCESS_INFORMATION process {};
	const auto created = CreateProcessW(
	    application.c_str(),
	    commandLine.data(),
	    nullptr,
	    nullptr,
	    FALSE,
	    CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW,
	    environment.empty() ? nullptr : environment.data(),
	    directory.empty() ? nullptr : directory.c_str(),
	    &startup,
	    &process
	);
	if (!created) {
		result.error = GetLastError();
		return result;
	}

	result.processId = process.dwProcessId;
	CloseHandle(process.hThread);
	const auto remaining = deadline.remainingMilliseconds();
	const auto waitMs = static_cast<DWORD>(std::min<qint64>(remaining, 0xfffffffeLL));
	const auto wait = WaitForSingleObject(process.hProcess, waitMs);
	if (wait == WAIT_OBJECT_0) {
		DWORD exitCode = ERROR_GEN_FAILURE;
		if (GetExitCodeProcess(process.hProcess, &exitCode)) {
			result.outcome = IsolatedProcessOutcome::Exited;
			result.error = ERROR_SUCCESS;
			result.exitCode = exitCode;
		} else {
			result.error = GetLastError();
		}
	} else if (wait == WAIT_TIMEOUT) {
		result.outcome = IsolatedProcessOutcome::TimedOut;
		result.error = ERROR_TIMEOUT;
	} else {
		result.error = GetLastError();
	}

	if (result.outcome != IsolatedProcessOutcome::Exited) {
		if (TerminateProcess(process.hProcess, ERROR_TIMEOUT)) {
			result.terminationSucceeded = true;
		} else {
			result.terminationError = GetLastError();
		}

		const auto reap = WaitForSingleObject(process.hProcess, HELPER_REAP_TIMEOUT_MS);
		if (reap == WAIT_OBJECT_0) {
			result.reapSucceeded = true;
		} else if (reap == WAIT_FAILED) {
			result.reapError = GetLastError();
		} else if (reap == WAIT_TIMEOUT) {
			result.reapError = ERROR_TIMEOUT;
		} else {
			result.reapError = ERROR_GEN_FAILURE;
		}

		if (!result.terminationSucceeded || !result.reapSucceeded) {
			qWarning() << "Could not confirm launch helper cleanup for pid"
			                          << result.processId << "termination error" << result.terminationError
			                          << "reap error" << result.reapError;
		}
	}
	CloseHandle(process.hProcess);
	return result;
}

} // namespace detail

std::optional<DWORD> runShellOpenHelper(int argc, char** argv) {
	if (argc < 2) return std::nullopt;
	const auto shellMode = qstrcmp(argv[1], SHELL_OPEN_HELPER_ARG) == 0;
	const auto explorerMode = qstrcmp(argv[1], EXPLORER_OPEN_HELPER_ARG) == 0;
	const auto activateMode = qstrcmp(argv[1], ACTIVATE_TOKEN_HELPER_ARG) == 0;
	const auto locationMode = qstrcmp(argv[1], OPEN_LOCATION_HELPER_ARG) == 0;
	if (!shellMode && !explorerMode && !activateMode && !locationMode) return std::nullopt;

	const auto failure = [](DWORD error) {
		return detail::encodeHelperLaunchReply(LaunchStatus::Failed, error);
	};

	int count = 0;
	auto* args = CommandLineToArgvW(GetCommandLineW(), &count);
	if (args == nullptr) return failure(ERROR_INVALID_PARAMETER);

	QString target;
	QString parameters;
	QString directory;
	auto locationRequest = FileLocationRequest();
	auto invokeIdList = false;
	auto startMenuShortcut = false;
	auto valid = false;
	if (shellMode) {
		startMenuShortcut = count == 6 && std::wcscmp(args[2], START_MENU_SHORTCUT_ARG) == 0;
		valid = count == 6 && args[3][0] != L'\0'
		    && (startMenuShortcut || std::wcscmp(args[2], L"0") == 0 || std::wcscmp(args[2], L"1") == 0);
		if (valid) {
			invokeIdList = args[2][0] == L'1';
			target = QString::fromWCharArray(args[3]);
			parameters = QString::fromWCharArray(args[4]);
			directory = QString::fromWCharArray(args[5]);
		}
	} else if (locationMode) {
		valid = count == 11 && (std::wcscmp(args[8], L"0") == 0 || std::wcscmp(args[8], L"1") == 0)
		    && (std::wcscmp(args[9], L"0") == 0 || std::wcscmp(args[9], L"1") == 0)
		    && (args[2][0] != L'\0' || args[3][0] != L'\0' || args[4][0] != L'\0');
		if (valid) {
			locationRequest.shortcutPath = QString::fromWCharArray(args[2]);
			locationRequest.cachedShortcutPath = QString::fromWCharArray(args[3]);
			locationRequest.targetPath = QString::fromWCharArray(args[4]);
			locationRequest.token = QString::fromWCharArray(args[5]);
			locationRequest.name = QString::fromWCharArray(args[6]);
			locationRequest.linkTarget = QString::fromWCharArray(args[7]);
			locationRequest.discoverShortcut = args[8][0] == L'1';
			locationRequest.useDefaultShortcutRoots = args[9][0] == L'1';
			const auto roots = QString::fromWCharArray(args[10]);
			if (!roots.isEmpty()) {
				locationRequest.shortcutRoots = roots.split(u'|', Qt::SkipEmptyParts);
			}
		}
	} else {
		const auto expected = activateMode ? 4 : 5;
		startMenuShortcut = explorerMode && count == 6 && std::wcscmp(args[5], START_MENU_SHORTCUT_ARG) == 0;
		valid = (count == expected || startMenuShortcut) && args[2][0] != L'\0';
		if (valid) {
			target = QString::fromWCharArray(args[2]);
			parameters = QString::fromWCharArray(args[3]);
			if (!activateMode) directory = QString::fromWCharArray(args[4]);
		}
	}
	LocalFree(args);
	if (!valid) return failure(ERROR_INVALID_PARAMETER);

	auto com = ComApartment(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	if (FAILED(com.hr)) return failure(errorForHresult(com.hr));

	if (startMenuShortcut) {
		// A user can rewrite their Start Menu link at any time. An elevated
		// launcher may hand it to the user's Explorer, but must not open it
		// with the launcher's own elevated token if that route fails.
		if (shellMode && !hasUnelevatedLaunchToken()) return failure(ERROR_ACCESS_DENIED);
		if (const auto error = validateStartMenuShortcut(target); error != ERROR_SUCCESS) return failure(error);
	}

	auto result = LaunchResult();
	if (shellMode) {
		result = shellExecuteExTarget(
		    target, parameters, directory, QStringLiteral("open"), nullptr, invokeIdList, nullptr
		);
	} else if (explorerMode) {
		auto mayHaveStarted = false;
		result = explorerResultForHresult(explorerShellExecute(target, parameters, directory, mayHaveStarted));
	} else if (locationMode) {
		result = openLocationInProcess(locationRequest);
	} else {
		result = activationResultForHresult(activateApplicationTokenInProcess(target, parameters));
	}
	return detail::encodeHelperLaunchReply(result.status, result.error);
}

QString quoteCommandArgument(const QString& argument) {
	if (!argument.isEmpty()
	    && std::ranges::none_of(argument, [](QChar c) { return c.isSpace() || c == u'"'; }))
	{
		return argument;
	}

	QString quoted;
	quoted.reserve(argument.size() + 2);
	quoted.append(u'"');

	auto backslashes = 0;
	for (const auto c: argument) {
		if (c == u'\\') {
			backslashes++;
			continue;
		}

		if (c == u'"') {
			quoted.append(QString((backslashes * 2) + 1, u'\\'));
			quoted.append(u'"');
		} else {
			if (backslashes != 0) quoted.append(QString(backslashes, u'\\'));
			quoted.append(c);
		}
		backslashes = 0;
	}

	if (backslashes != 0) quoted.append(QString(backslashes * 2, u'\\'));
	quoted.append(u'"');
	return quoted;
}

QString joinCommandArguments(const QStringList& arguments) {
	QStringList quoted;
	quoted.reserve(arguments.size());
	for (const auto& argument: arguments) quoted.append(quoteCommandArgument(argument));
	return quoted.join(u' ');
}

QString joinCommandLine(const QString& program, const QStringList& arguments) {
	auto line = quoteCommandArgument(program);
	const auto tail = joinCommandArguments(arguments);
	if (!tail.isEmpty()) line += u' ' + tail;
	return line;
}

QString resolveExecutable(const QString& program) {
	if (program.isEmpty()) return QString();

	if (looksLikePath(program)) {
		if (auto directory = normalizedExistingDirectory(program); !directory.isEmpty()) return directory;
		return resolvePathCandidate(program);
	}

	// A file beside the shell wins over PATH, matching the keybind behavior that
	// shipped before the unified launcher.
	if (!QCoreApplication::applicationDirPath().isEmpty()) {
		const auto candidate = QDir(QCoreApplication::applicationDirPath()).filePath(program);
		if (auto existing = resolvePathCandidate(candidate); !existing.isEmpty()) return existing;
	}

	auto found = QStandardPaths::findExecutable(program);
	if (found.isEmpty() && QFileInfo(program).suffix().isEmpty()) {
		for (const auto& extension: executableExtensions()) {
			found = QStandardPaths::findExecutable(program + extension);
			if (!found.isEmpty()) break;
		}
	}

	return found.isEmpty() ? QString() : QDir::toNativeSeparators(found);
}

bool isAppExecutionAlias(const QString& path) {
	const auto name = QFileInfo(path).fileName();
	if (name.contains(u'*') || name.contains(u'?')) return false;
	const auto wide = QDir::toNativeSeparators(path).toStdWString();
	WIN32_FIND_DATAW data {};
	auto* find = FindFirstFileW(wide.c_str(), &data);
	if (find == INVALID_HANDLE_VALUE) return false;

	const auto isAlias = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0
	                  && data.dwReserved0 == IO_REPARSE_TAG_APPEXECLINK;
	FindClose(find);
	return isAlias;
}

ProgramKind classifyProgram(const QString& path) {
	if (path.isEmpty()) return ProgramKind::Unresolved;
	if (isAppExecutionAlias(path)) return ProgramKind::Console;

	QFile file(path);
	if (!file.open(QIODevice::ReadOnly)) {
		// App execution aliases are reparse points and some builds cannot open
		// the link target through QFile. Aliases under WindowsApps launch console
		// entry points often enough that hiding their console is never correct.
		if (underWindowsApps(path)) return ProgramKind::Console;
		return ProgramKind::Shell;
	}

	const auto dos = file.read(0x40);
	if (dos.size() < 0x40 || !dos.startsWith("MZ")) return ProgramKind::Shell;
	const auto peOffset = qFromLittleEndian<quint32>(dos.constData() + 0x3c);
	if (!file.seek(peOffset)) return ProgramKind::Shell;

	const auto header = file.read(4 + 20 + 70);
	if (header.size() < 4 + 20 + 70 || !header.startsWith(QByteArray("PE\0\0", 4))) {
		return ProgramKind::Shell;
	}

	const auto subsystem = qFromLittleEndian<quint16>(header.constData() + 4 + 20 + 68);
	return subsystem == IMAGE_SUBSYSTEM_WINDOWS_CUI ? ProgramKind::Console : ProgramKind::Gui;
}

LaunchCommand parseLaunchCommand(const QString& command) {
	auto parsed = LaunchCommand();
	const auto line = QStringView(command).sliced(skipCommandSpace(command, 0));
	if (line.isEmpty()) return parsed;

	parsed.error = ERROR_INVALID_PARAMETER;
	if (line.contains(QChar::Null)) return parsed;
	auto end = qsizetype(0);
	if (line.startsWith(u'"')) {
		const auto close = line.indexOf(u'"', 1);
		if (close < 0 || (close + 1 < line.size() && !isCommandSpace(line[close + 1]))) {
			return parsed;
		}
		parsed.program = line.sliced(1, close - 1).toString();
		parsed.quotedProgram = true;
		end = close + 1;
	} else {
		end = endOfWord(line, 0);
		const auto first = line.first(end);
		if (first.contains(u'"')) return parsed;
		if (!isShellName(first)) {
			if (looksLikePath(first)) {
				end = explicitPathEnd(line, end);
				if (end < 0) return parsed;
			} else if (!hasExecutableExtension(first) && resolveExecutable(first.toString()).isEmpty()
			           && hasAmbiguousRelativePath(line, end))
			{
				return parsed;
			}
		}
		parsed.program = line.first(end).toString();
	}
	if (parsed.program.isEmpty()) return parsed;

	// Do not parse or rebuild the argument tail. Windows applications may use
	// their own parser; even empty arguments and escaped quotes must survive.
	parsed.argumentTail = line.sliced(skipCommandSpace(line, end)).toString();
	parsed.error = ERROR_SUCCESS;
	if (isShellName(parsed.program)) return parsed;

	parsed.executable = resolveExecutable(parsed.program);
	if (parsed.executable.isEmpty() && looksLikePath(parsed.program)) {
		parsed.error = ERROR_FILE_NOT_FOUND;
		return parsed;
	}
	parsed.kind = classifyProgram(parsed.executable);
	return parsed;
}

std::wstring cleanEnvironmentBlock() {
	auto environment = Common::INITIAL_ENVIRONMENT;

	// Defense in depth: the launch path also removes these before capturing the
	// snapshot, but no process created through this helper may receive them.
	environment.remove(QStringLiteral("CAELESTIA_SUPERVISOR_PIPE"));
	environment.remove(QStringLiteral("CAELESTIA_SUPERVISOR_TOKEN"));

	auto keys = environment.keys();
	keys.sort(Qt::CaseInsensitive);

	std::wstring block;
	for (const auto& key: keys) {
		if (key.isEmpty() || key.contains(u'=')) continue;
		const auto line = key + u'=' + environment.value(key);
		const auto wide = line.toStdWString();
		block.append(wide);
		block.push_back(L'\0');
	}
	if (block.empty()) block.push_back(L'\0');
	block.push_back(L'\0');
	return block;
}

LaunchResult activateApplicationToken(
    const QString& token,
    const QString& arguments,
    const LaunchDeadline& deadline
) {
	if (token.isEmpty()) return detail::launchResultForError(ERROR_FILE_NOT_FOUND);
	if (token.contains(QChar::Null) || arguments.contains(QChar::Null)) {
		return detail::launchResultForError(ERROR_INVALID_PARAMETER);
	}
	const auto executable = QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
	if (executable.isEmpty()) return detail::launchResultForError(ERROR_FILE_NOT_FOUND);
	auto environment = cleanEnvironmentBlock();
	const auto helperDirectory = QDir::toNativeSeparators(QFileInfo(executable).absolutePath());
	const auto isolated = detail::runIsolatedLaunchProcess(
	    executable,
	    {QString::fromLatin1(ACTIVATE_TOKEN_HELPER_ARG), token, arguments},
	    environment,
	    deadline,
	    helperDirectory
	);
	return detail::isolatedHelperLaunchResult(isolated);
}

LaunchResult openFileLocationWithin(
    const FileLocationRequest& request,
    const LaunchDeadline& deadline
) {
	const auto invalidText = [](const QString& value) { return value.contains(QChar::Null); };
	auto invalid = invalidText(request.shortcutPath) || invalidText(request.cachedShortcutPath)
	    || invalidText(request.targetPath) || invalidText(request.token) || invalidText(request.name)
	    || invalidText(request.linkTarget);
	for (const auto& root: request.shortcutRoots) {
		invalid = invalid || root.contains(QChar::Null) || root.contains(u'|');
	}
	if (invalid
	    || (request.shortcutPath.isEmpty() && request.cachedShortcutPath.isEmpty()
	        && request.targetPath.isEmpty()))
	{
		return detail::launchResultForError(ERROR_INVALID_PARAMETER);
	}

	const auto executable = QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
	if (executable.isEmpty()) return detail::launchResultForError(ERROR_FILE_NOT_FOUND);
	auto environment = cleanEnvironmentBlock();
	const auto helperDirectory = QDir::toNativeSeparators(QFileInfo(executable).absolutePath());
	const auto isolated = detail::runIsolatedLaunchProcess(
	    executable,
	    {QString::fromLatin1(OPEN_LOCATION_HELPER_ARG),
	     request.shortcutPath,
	     request.cachedShortcutPath,
	     request.targetPath,
	     request.token,
	     request.name,
	     request.linkTarget,
	     request.discoverShortcut ? QStringLiteral("1") : QStringLiteral("0"),
	     request.useDefaultShortcutRoots ? QStringLiteral("1") : QStringLiteral("0"),
	     request.shortcutRoots.join(u'|')},
	    environment,
	    deadline,
	    helperDirectory
	);
	auto result = detail::isolatedHelperLaunchResult(isolated);
	if (isolated.outcome != detail::IsolatedProcessOutcome::NotStarted) result.usedExplorer = true;
	return result;
}

LaunchResult openFileLocationWithin(
    const QString& shortcutPath,
    const QString& targetPath,
    const LaunchDeadline& deadline
) {
	auto request = FileLocationRequest();
	request.shortcutPath = shortcutPath;
	request.targetPath = targetPath;
	return openFileLocationWithin(request, deadline);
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
	return shellExecuteTargetWithin(
	    target,
	    arguments,
	    workingDirectory,
	    verb,
	    owner,
	    invokeIdList,
	    useExplorer,
	    LaunchDeadline::afterMilliseconds(LAUNCH_REQUEST_TIMEOUT_MS)
	);
}

LaunchResult shellExecuteTargetWithin(
    const QString& target,
    const QString& arguments,
    const QString& workingDirectory,
    const QString& verb,
    HWND owner,
    bool invokeIdList,
    bool useExplorer,
    const LaunchDeadline& deadline
) {
	if (target.isEmpty()) {
		return detail::launchResultForError(ERROR_FILE_NOT_FOUND);
	}
	if (target.contains(QChar::Null) || arguments.contains(QChar::Null)
	    || workingDirectory.contains(QChar::Null))
	{
		return detail::launchResultForError(ERROR_INVALID_PARAMETER);
	}

	const auto directory = defaultWorkingDirectory(workingDirectory);
	if (verb == QStringLiteral("open")) {
		return detail::openWithFallback(
		    [&] { return useExplorer ? explorerOpen(target, arguments, directory, deadline) : LaunchResult(); },
		    [&](std::wstring environment) {
			    return cleanShellExecute(target, arguments, directory, invokeIdList, environment, deadline);
		    }
		);
	}
	if (verb == QStringLiteral("runas")) {
		if (deadline.expired()) return {.status = LaunchStatus::TimedOut, .error = ERROR_TIMEOUT};
		if (const auto error = validateElevatedTarget(target); error != ERROR_SUCCESS) {
			return detail::launchResultForError(error);
		}
		if (deadline.expired()) return {.status = LaunchStatus::TimedOut, .error = ERROR_TIMEOUT};
		if (deadline.executionContext() == LaunchExecutionContext::GeneralWorker) {
			return {.status = LaunchStatus::ElevationRequired, .error = ERROR_ELEVATION_REQUIRED};
		}
		// Runas intentionally stays synchronous so consent.exe keeps the caller's
		// foreground owner. Scheduled work reaches this point only on the dedicated
		// elevation worker; direct callers keep their existing caller-owned path.
		return shellExecuteExTarget(target, arguments, directory, verb, owner, invokeIdList, &deadline);
	}
	return detail::launchResultForError(ERROR_NOT_SUPPORTED);
}

LaunchResult openStartMenuShortcutWithin(
    const QString& path,
    const QString& arguments,
    const QString& workingDirectory,
    const LaunchDeadline& deadline
) {
	if (path.isEmpty() || path.contains(QChar::Null) || arguments.contains(QChar::Null)
	    || workingDirectory.contains(QChar::Null))
	{
		return detail::launchResultForError(ERROR_INVALID_PARAMETER);
	}
	const auto directory = defaultWorkingDirectory(workingDirectory);
	return detail::openWithFallback(
	    [&] {
		    // The native fixture exercises the clean helper without sending to the live desktop.
		    return testStartMenuRoot().isEmpty()
		        ? explorerOpen(path, arguments, directory, deadline, true)
		        : LaunchResult();
	    },
	    [&](std::wstring environment) {
		    return cleanShellExecute(path, arguments, directory, false, environment, deadline, true);
	    }
	);
}

LaunchResult launchCommand(const QString& command, const QString& workingDirectory, HWND owner) {
	return launchCommandWithin(
	    command,
	    workingDirectory,
	    owner,
	    LaunchDeadline::afterMilliseconds(LAUNCH_REQUEST_TIMEOUT_MS)
	);
}

LaunchResult launchCommandWithin(
    const QString& command,
    const QString& workingDirectory,
    HWND owner,
    const LaunchDeadline& deadline
) {
	const auto parsed = parseLaunchCommand(command);
	if (parsed.error != ERROR_SUCCESS) return detail::launchResultForError(parsed.error);
	if (deadline.expired()) return {.status = LaunchStatus::TimedOut, .error = ERROR_TIMEOUT};

	const auto directory = defaultWorkingDirectory(workingDirectory);
	const auto target = targetFor(parsed);
	return detail::routeLaunchCommand(
	    parsed,
	    [&] { return explorerOpen(target, parsed.argumentTail, directory, deadline); },
	    [&](bool allowAutomaticElevation, std::wstring& environment) {
		    if (deadline.expired()) {
			    return detail::ProcessRouteResult {
			        .result = {.status = LaunchStatus::TimedOut, .error = ERROR_TIMEOUT},
			    };
		    }
		    const auto result = createProcess(parsed, directory, environment);
		    if (result.error != ERROR_ELEVATION_REQUIRED) {
			    return detail::ProcessRouteResult {
			        .result = result,
			        .allowShellFallback = result.status == LaunchStatus::Failed,
			    };
		    }
		    if (!allowAutomaticElevation || !canUseAutomaticElevation(parsed, result.error)) {
			    return detail::ProcessRouteResult {
			        .result = detail::launchResultForError(ERROR_INVALID_PARAMETER),
			    };
		    }
		    return detail::ProcessRouteResult {
		        .result = shellExecuteTargetWithin(
		            target, parsed.argumentTail, directory, QStringLiteral("runas"), owner, false, true, deadline
		        ),
		    };
	    },
	    [&](std::wstring& environment) {
		    return cleanShellExecute(target, parsed.argumentTail, directory, false, environment, deadline);
	    }
	);
}

bool canUseAutomaticElevation(const LaunchCommand& command, DWORD processError) {
	return processError == ERROR_ELEVATION_REQUIRED && canElevateParsedCommand(command);
}

#ifdef QS_TEST
namespace {
std::function<void()> validateElevatedTargetHookForTest;
}

namespace detail {
void setValidateElevatedTargetHookForTest(const std::function<void()>& hook) {
	validateElevatedTargetHookForTest = hook;
}

void setShellExecuteExSetupHookForTest(const std::function<void()>& hook) {
	shellExecuteExSetupHookForTest = hook;
}
} // namespace detail
#endif

DWORD validateElevatedTarget(const QString& target) {
	if (target.isEmpty()) return ERROR_FILE_NOT_FOUND;
	if (target.contains(QChar::Null)) return ERROR_INVALID_PARAMETER;

	const auto isDirectory = QFileInfo(target).isDir();
#ifdef QS_TEST
	if (validateElevatedTargetHookForTest) validateElevatedTargetHookForTest();
#endif
	return isDirectory ? ERROR_INVALID_PARAMETER : ERROR_SUCCESS;
}

bool canElevateParsedCommand(const LaunchCommand& command) {
	if (command.error != ERROR_SUCCESS) return false;
	if (command.quotedProgram || command.argumentTail.isEmpty()) return true;
	// A bare command name is resolved through PATH and cannot be a prefix of a
	// longer drive or relative path. A path-like unquoted first token with any
	// trailing text is ambiguous and must be quoted for elevation.
	if (looksLikePath(command.program) && !isShellName(command.program)) return false;
	// A bare command is still ambiguous when its unquoted trailing text could
	// instead be the next component of a space-containing relative path.
	return !hasUnquotedPathSeparator(command.argumentTail);
}

bool canUseNormalShellOpen(const LaunchCommand& command) {
	if (canElevateParsedCommand(command)) return true;
	if (command.error != ERROR_SUCCESS || command.quotedProgram || command.kind != ProgramKind::Shell
	    || command.executable.isEmpty() || looksLikePath(command.program) || isShellName(command.program))
	{
		return false;
	}

	// A PATH/PATHEXT-resolved batch script has no PE manifest and therefore no
	// ShellExecute open route that can produce a UAC prompt. This relaxation is
	// deliberately unavailable to parseElevatedLaunchCommand and runas.
	const auto extension = QFileInfo(command.executable).suffix();
	return extension.compare(QStringLiteral("cmd"), Qt::CaseInsensitive) == 0
	    || extension.compare(QStringLiteral("bat"), Qt::CaseInsensitive) == 0;
}

LaunchCommand parseElevatedLaunchCommand(const QString& command) {
	auto parsed = parseLaunchCommand(command);
	if (parsed.error != ERROR_SUCCESS) return parsed;
	if (!canElevateParsedCommand(parsed)
	    || (!parsed.executable.isEmpty() && QFileInfo(parsed.executable).isDir()))
	{
		parsed.executable.clear();
		parsed.kind = ProgramKind::Unresolved;
		parsed.error = ERROR_INVALID_PARAMETER;
	}
	return parsed;
}

LaunchResult launchElevatedCommand(
    const QString& command,
    const QString& workingDirectory,
    HWND owner
) {
	return launchElevatedCommandWithin(
	    command,
	    workingDirectory,
	    owner,
	    LaunchDeadline::afterMilliseconds(LAUNCH_REQUEST_TIMEOUT_MS)
	);
}

LaunchResult launchElevatedCommandWithin(
    const QString& command,
    const QString& workingDirectory,
    HWND owner,
    const LaunchDeadline& deadline
) {
	const auto parsed = parseElevatedLaunchCommand(command);
	if (parsed.error != ERROR_SUCCESS) return detail::launchResultForError(parsed.error);
	if (deadline.expired()) return {.status = LaunchStatus::TimedOut, .error = ERROR_TIMEOUT};

	return shellExecuteTargetWithin(
	    targetFor(parsed),
	    parsed.argumentTail,
	    defaultWorkingDirectory(workingDirectory),
	    QStringLiteral("runas"),
	    owner,
	    false,
	    true,
	    deadline
	);
}

} // namespace qs::windows::process
