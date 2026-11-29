#include "native.hpp"

#include <array>
#include <limits>
#include <utility>

#include <dwmapi.h>
#include <sddl.h>

namespace qs::windows::elevated_helper {
namespace {

struct LocalFreeDeleter {
	void operator()(HLOCAL value) const { LocalFree(value); }
};
using Local = std::unique_ptr<void, LocalFreeDeleter>;

std::wstring sidString(PSID sid) {
	LPWSTR text = nullptr;
	if (!IsValidSid(sid) || !ConvertSidToStringSidW(sid, &text)) return {};
	Local owned(text);
	return text;
}

Identity tokenIdentity(HANDLE token) {
	alignas(TOKEN_USER) std::array<BYTE, sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE> user {};
	alignas(TOKEN_MANDATORY_LABEL)
	    std::array<BYTE, sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE> label {};
	TOKEN_ELEVATION elevation {};
	Identity id;
	DWORD size = 0;
	if (!GetTokenInformation(token, TokenUser, user.data(), DWORD(user.size()), &size)
	    || !GetTokenInformation(token, TokenIntegrityLevel, label.data(), DWORD(label.size()), &size)
	    || !GetTokenInformation(token, TokenSessionId, &id.session, sizeof(id.session), &size)
	    || !GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size))
		return {};
	auto sid = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(label.data())->Label.Sid;
	if (!IsValidSid(sid)) return {};
	auto count = *GetSidSubAuthorityCount(sid);
	if (count == 0) return {};
	id.integrity = *GetSidSubAuthority(sid, count - 1);
	id.elevated = elevation.TokenIsElevated != 0;
	id.sid = sidString(reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid);
	return id;
}

std::wstring desktopName(HDESK desktop) {
	wchar_t name[256] {};
	DWORD size = 0;
	if (desktop == nullptr || !GetUserObjectInformationW(desktop, UOI_NAME, name, sizeof(name), &size))
		return {};
	return name;
}

bool onDesktop(HWND hwnd, HDESK desktop) {
	struct Search {
		HWND hwnd;
		bool found = false;
	} search {hwnd};
	EnumDesktopWindows(desktop, [](HWND candidate, LPARAM data) -> BOOL {
		auto& search = *reinterpret_cast<Search*>(data);
		if (candidate != search.hwnd) return TRUE;
		search.found = true;
		return FALSE;
	}, reinterpret_cast<LPARAM>(&search));
	return search.found;
}

bool excludedWindow(HWND hwnd) {
	if (hwnd == GetDesktopWindow() || hwnd == GetShellWindow()) return true;
	wchar_t name[256] {};
	if (!GetClassNameW(hwnd, name, int(std::size(name)))) return true;
	for (const auto* denied: {L"#32769", L"Progman", L"WorkerW", L"Shell_TrayWnd",
	                          L"Shell_SecondaryTrayWnd", L"Credential Dialog Xaml Host"})
	{
		if (CompareStringOrdinal(name, -1, denied, -1, TRUE) == CSTR_EQUAL) return true;
	}
	return false;
}

bool siblingShell(HANDLE process) {
	const auto imagePath = [](HANDLE target) -> std::wstring {
		wchar_t path[32768];
		DWORD length = DWORD(std::size(path));
		if (!QueryFullProcessImageNameW(target, 0, path, &length)) return {};
		return {path, length};
	};
	auto expected = imagePath(GetCurrentProcess());
	const auto separator = expected.find_last_of(L'\\');
	if (separator == std::wstring::npos) return false;
	expected.replace(separator + 1, std::wstring::npos, L"qs.exe");
	const auto actual = imagePath(process);
	return !actual.empty() && CompareStringOrdinal(
	    actual.c_str(), -1, expected.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool protectedProcess(HANDLE process) {
	BOOL critical = FALSE;
	if (!IsProcessCritical(process, &critical) || critical) return true;
	wchar_t path[32768] {};
	DWORD length = DWORD(std::size(path));
	if (!QueryFullProcessImageNameW(process, 0, path, &length)) return true;
	auto name = std::wstring_view(path, length);
	name.remove_prefix(name.find_last_of(L"\\") + 1);
	for (const auto* denied: {L"consent.exe", L"LogonUI.exe", L"winlogon.exe", L"csrss.exe",
	                          L"dwm.exe", L"CredentialUIBroker.exe", L"explorer.exe",
	                          L"ShellExperienceHost.exe", L"StartMenuExperienceHost.exe"})
	{
		if (CompareStringOrdinal(name.data(), int(name.size()), denied, -1, TRUE) == CSTR_EQUAL)
			return true;
	}
	return false;
}

struct CloseDesktopDeleter {
	void operator()(HDESK desktop) const { CloseDesktop(desktop); }
};
using Desktop = std::unique_ptr<std::remove_pointer_t<HDESK>, CloseDesktopDeleter>;

struct PhysicalDpi {
	DPI_AWARENESS_CONTEXT previous =
	    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	~PhysicalDpi() { if (previous != nullptr) SetThreadDpiAwarenessContext(previous); }
};

} // namespace

Identity processIdentity(HANDLE process) {
	HANDLE raw = nullptr;
	if (!OpenProcessToken(process, TOKEN_QUERY, &raw)) return {};
	Handle token(raw);
	return tokenIdentity(token.get());
}

bool sameUser(const Identity& local, const Identity& remote) {
	return !local.sid.empty() && local.sid == remote.sid && local.session == remote.session;
}

bool allowedPeer(const Identity& local, const Identity& remote, Peer role) {
	if (!sameUser(local, remote)) return false;
	if (role == Peer::Helper)
		return remote.elevated && remote.integrity >= SECURITY_MANDATORY_HIGH_RID
		    && remote.integrity < SECURITY_MANDATORY_SYSTEM_RID;
	return !remote.elevated && remote.integrity >= SECURITY_MANDATORY_MEDIUM_RID
	    && remote.integrity < SECURITY_MANDATORY_HIGH_RID;
}

std::wstring pipeName(const Identity& user) {
	if (user.sid.empty() || user.session == 0) return {};
	uint64_t hash = 14695981039346656037ULL;
	for (auto c: user.sid) hash = (hash ^ uint64_t(c)) * 1099511628211ULL;
	wchar_t hex[17] {};
	for (size_t i = 16; i > 0; --i, hash >>= 4) hex[i - 1] = L"0123456789abcdef"[hash & 15];
	return L"\\\\.\\pipe\\caelestia-elevated-helper-v1-" + std::to_wstring(user.session) + L"-" + hex;
}

std::wstring pipeSddl(std::wstring_view sid) {
	PSID raw = nullptr;
	if (!ConvertStringSidToSidW(std::wstring(sid).c_str(), &raw)) return {};
	Local validated(raw);
	auto canonical = sidString(raw);
	if (canonical != sid) return {};
	// Explicit Medium mandatory label permits the intended Medium writer.
	// The only DACL entries have exactly PipeAccess (0x00100183), not GA/GW.
	return L"O:BAD:P(A;;0x00100183;;;BA)(A;;0x00100183;;;" + canonical + L")S:(ML;;NW;;;ME)";
}

Handle servePipe(const Identity& user) {
	auto name = pipeName(user);
	auto sddl = pipeSddl(user.sid);
	PSECURITY_DESCRIPTOR raw = nullptr;
	if (name.empty() || sddl.empty()
	    || !ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &raw, nullptr))
		return {};
	Local descriptor(raw);
	SECURITY_ATTRIBUTES security {sizeof(security), descriptor.get(), FALSE};
	return fileHandle(CreateNamedPipeW(
	    name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
	    PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
	    1, MaxFrame * 2, MaxFrame * 2, 0, &security
	));
}

Handle openPipe(const Identity& user) {
	auto name = pipeName(user);
	if (name.empty()) return {};
	auto pipe = fileHandle(CreateFileW(
	    name.c_str(), PipeAccess, 0, nullptr, OPEN_EXISTING,
	    FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr
	));
	DWORD mode = PIPE_READMODE_MESSAGE;
	if (!pipe || !SetNamedPipeHandleState(pipe.get(), &mode, nullptr, nullptr)) return {};
	return pipe;
}

Handle verifyPeer(HANDLE pipe, const Identity& user, Peer role) {
	ULONG pid = 0;
	const auto getPid = role == Peer::Helper ? GetNamedPipeServerProcessId : GetNamedPipeClientProcessId;
	if (!getPid(pipe, &pid) || pid == 0) return {};
	Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid));
	if (!process || !allowedPeer(user, processIdentity(process.get()), role)) return {};
	if (role == Peer::Shell) {
		if (!siblingShell(process.get())) return {};
		// The first read has completed. Check the token associated with that
		// message as well as the process that opened the client endpoint.
		if (!ImpersonateNamedPipeClient(pipe)) return {};
		HANDLE raw = nullptr;
		const bool opened = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &raw) != FALSE;
		if (!RevertToSelf()) TerminateProcess(GetCurrentProcess(), ERROR_CANNOT_IMPERSONATE);
		Handle token(raw);
		if (!opened || !allowedPeer(user, tokenIdentity(token.get()), role)) return {};
	}
	if (WaitForSingleObject(process.get(), 0) != WAIT_TIMEOUT) return {};
	ULONG current = 0;
	if (!getPid(pipe, &current) || current != pid) return {};
	return process;
}

bool onInputDesktop() {
	Desktop input(OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS));
	auto name = desktopName(input.get());
	return !name.empty() && name == desktopName(GetThreadDesktop(GetCurrentThreadId()));
}

bool elevatedWindow(HWND hwnd, DWORD pid, const Identity& local) {
	if (hwnd == nullptr || pid == 0 || excludedWindow(hwnd)) return false;
	DWORD current = 0;
	if (GetWindowThreadProcessId(hwnd, &current) == 0 || current != pid) return false;
	Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
	return process && allowedPeer(local, processIdentity(process.get()), Peer::Helper)
	    && !protectedProcess(process.get());
}

DWORD placeWindow(const Place& request, const Identity& local) {
	if (request.hwnd > std::numeric_limits<uintptr_t>::max()) return ERROR_INVALID_WINDOW_HANDLE;
	auto* hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(request.hwnd));
	DWORD pid = 0;
	const auto tid = GetWindowThreadProcessId(hwnd, &pid);
	if (!tid || pid != request.pid || !IsWindow(hwnd)) return ERROR_INVALID_WINDOW_HANDLE;

	PhysicalDpi dpi;
	if (dpi.previous == nullptr) return ERROR_NOT_SUPPORTED;
	Rect screen {GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
	             GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN)};
	if (!inside(request.rect, screen)) return ERROR_INVALID_PARAMETER;

	DWORD cloak = 0;
	Desktop input(OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS));
	auto name = desktopName(input.get());
	WindowFacts facts {
	    .topLevel = GetAncestor(hwnd, GA_ROOT) == hwnd && (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD) == 0,
	    .visible = IsWindowVisible(hwnd) != FALSE,
	    .onDesktop = !name.empty() && name == desktopName(GetThreadDesktop(GetCurrentThreadId()))
	        && onDesktop(hwnd, input.get()),
	    .excluded = excludedWindow(hwnd),
	    .elevatedUserWindow = elevatedWindow(hwnd, pid, local),
	    .cloaked = FAILED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloak, sizeof(cloak))) || cloak != 0,
	};
	if (!allowedTarget(facts, request.rect, screen)) return ERROR_ACCESS_DENIED;
	if (IsIconic(hwnd) && request.show == Show::None) return ERROR_ACCESS_DENIED;

	auto rect = request.rect;
	if (request.geometry == Geometry::Frame) {
		RECT raw {}, frame {};
		if (!GetWindowRect(hwnd, &raw)) return GetLastError();
		if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame)))) {
			// Only the OS-measured non-client margins may extend the raw rect
			// outside the requested, on-screen visible frame.
			const auto left = int64_t(frame.left) - raw.left;
			const auto top = int64_t(frame.top) - raw.top;
			const auto right = int64_t(raw.right) - frame.right;
			const auto bottom = int64_t(raw.bottom) - frame.bottom;
			for (auto margin: {left, top, right, bottom})
				if (margin < -128 || margin > 128) return ERROR_INVALID_PARAMETER;
			if (!std::in_range<int32_t>(rect.x - left) || !std::in_range<int32_t>(rect.y - top)
			    || !std::in_range<int32_t>(rect.width + left + right)
			    || !std::in_range<int32_t>(rect.height + top + bottom)
			    || rect.width + left + right <= 0 || rect.height + top + bottom <= 0)
				return ERROR_INVALID_PARAMETER;
			rect = {int32_t(rect.x - left), int32_t(rect.y - top),
			        int32_t(rect.width + left + right), int32_t(rect.height + top + bottom)};
		}
	}

	// Recheck the window identity immediately before touching it.
	DWORD current = 0;
	if (GetWindowThreadProcessId(hwnd, &current) != tid || current != pid || !onInputDesktop())
		return ERROR_INVALID_WINDOW_HANDLE;
	if (request.show == Show::RestoreNoActivate && !ShowWindowAsync(hwnd, SW_SHOWNOACTIVATE))
		return ERROR_ACCESS_DENIED;
	constexpr UINT flags = SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS;
	if (!SetWindowPos(hwnd, nullptr, rect.x, rect.y, rect.width, rect.height, flags))
		return GetLastError();
	return ERROR_SUCCESS;
}

} // namespace qs::windows::elevated_helper
