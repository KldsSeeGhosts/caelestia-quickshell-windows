#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <type_traits>

#include <windows.h>

#include "protocol.hpp"

namespace qs::windows::elevated_helper {

struct CloseHandleDeleter {
	void operator()(HANDLE handle) const { CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, CloseHandleDeleter>;
[[nodiscard]] inline Handle fileHandle(HANDLE handle) {
	return Handle(handle == INVALID_HANDLE_VALUE ? nullptr : handle);
}

struct Identity {
	std::wstring sid;
	DWORD session = 0;
	DWORD integrity = 0;
	bool elevated = false;
};

enum class Peer { Shell, Helper };

constexpr ULONG_PTR RelayInjectionMarker = 0x43454831;

// Do not use GENERIC_WRITE: it includes FILE_CREATE_PIPE_INSTANCE.
constexpr DWORD PipeAccess = FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES
                           | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE;
static_assert((PipeAccess & FILE_CREATE_PIPE_INSTANCE) == 0);

[[nodiscard]] Identity processIdentity(HANDLE process);
[[nodiscard]] bool sameUser(const Identity& local, const Identity& remote);
[[nodiscard]] bool allowedPeer(const Identity& local, const Identity& remote, Peer role);
[[nodiscard]] std::wstring pipeName(const Identity& user);
[[nodiscard]] std::wstring pipeSddl(std::wstring_view sid);
[[nodiscard]] Handle servePipe(const Identity& user);
[[nodiscard]] Handle openPipe(const Identity& user);
[[nodiscard]] Handle verifyPeer(HANDLE pipe, const Identity& user, Peer role);

struct WindowFacts {
	bool topLevel = false;
	bool visible = false;
	bool onDesktop = false;
	bool excluded = true;
	bool elevatedUserWindow = false;
	bool cloaked = true;
};

[[nodiscard]] constexpr bool allowedTarget(WindowFacts facts, Rect rect, Rect screen) {
	return facts.topLevel && facts.visible && facts.onDesktop && !facts.excluded
	    && facts.elevatedUserWindow && !facts.cloaked && inside(rect, screen);
}

[[nodiscard]] bool onInputDesktop();
[[nodiscard]] bool elevatedWindow(HWND hwnd, DWORD pid, const Identity& local);
[[nodiscard]] DWORD placeWindow(const Place& request, const Identity& local);

} // namespace qs::windows::elevated_helper
