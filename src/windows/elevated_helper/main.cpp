#include <array>
#include <utility>

#include "native.hpp"
#include "pipe_io.hpp"
#include "relay.hpp"

namespace qs::windows::elevated_helper {
namespace {

constexpr ULONG_PTR InjectionMarker = 0x5153484B; // Same mask marker as the Medium hook.
constexpr WORD MaskKey = 0xE8;
constexpr DWORD WaitForShellMs = 30000;

struct Foreground {
	HWND hwnd = nullptr;
	DWORD pid = 0;
	DWORD tid = 0;
	bool operator==(const Foreground&) const = default;
};

Foreground foreground() {
	Foreground f {.hwnd = GetForegroundWindow()};
	f.tid = GetWindowThreadProcessId(f.hwnd, &f.pid);
	return f;
}

INPUT keyInput(WORD key, WORD scan, DWORD flags) {
	INPUT input {};
	input.type = INPUT_KEYBOARD;
	input.ki = {key, scan, flags, 0, InjectionMarker};
	return input;
}

bool mask(const KBDLLHOOKSTRUCT* release = nullptr) {
	INPUT keys[] {
	    keyInput(MaskKey, 0, 0),
	    keyInput(MaskKey, 0, KEYEVENTF_KEYUP),
	    release ? keyInput(static_cast<WORD>(release->vkCode), static_cast<WORD>(release->scanCode),
	                       KEYEVENTF_KEYUP | ((release->flags & LLKHF_EXTENDED) ? KEYEVENTF_EXTENDEDKEY : 0))
	            : INPUT {},
	};
	const UINT count = release ? 3 : 2;
	return SendInput(count, keys, sizeof(INPUT)) == count;
}

bool down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

uint8_t otherModifiers(DWORD vk) {
	uint8_t mods = 0;
	for (auto key: {VK_LCONTROL, VK_RCONTROL, VK_LMENU, VK_RMENU, VK_LSHIFT, VK_RSHIFT, VK_LWIN, VK_RWIN})
		if (DWORD(key) != vk && down(key)) mods |= modifier(key);
	return mods;
}

class Session;
Session* session = nullptr; // Set and read only on the helper's message thread.

class Session {
public:
	Session(HANDLE pipe, HANDLE peer, const Identity& user, Snapshot initial)
	    : peer(peer), user(user), snapshot(std::move(initial)), read(pipe), write(pipe) {}

	~Session() {
		if (hook) UnhookWindowsHookEx(hook);
		if (foregroundHook) UnhookWinEvent(foregroundHook);
		if (desktopHook) UnhookWinEvent(desktopHook);
		session = nullptr;
	}

	int run() {
		if (!read.event() || !write.event() || !onInputDesktop()) return ERROR_NOT_SUPPORTED;
		MSG msg {};
		PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);
		session = this;
		foregroundHook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
		    nullptr, &foregroundChanged, 0, 0, WINEVENT_OUTOFCONTEXT);
		desktopHook = SetWinEventHook(EVENT_SYSTEM_DESKTOPSWITCH, EVENT_SYSTEM_DESKTOPSWITCH,
		    nullptr, &foregroundChanged, 0, 0, WINEVENT_OUTOFCONTEXT);
		if (!foregroundHook || !desktopHook) return ERROR_NOT_SUPPORTED;
		refreshForeground();
		hook = SetWindowsHookExW(WH_KEYBOARD_LL, &keyboard, GetModuleHandleW(nullptr), 0);
		if (!hook) return GetLastError();

		queue(Ready {snapshot.serial});
		read.read();
		HANDLE events[] {read.event(), write.event(), peer};
		ULONGLONG writeDeadline = 0;
		while (!overflow) {
			if (!write.busy() && count != 0) {
				const auto frame = encode(outgoing[head]);
				head = (head + 1) % outgoing.size();
				--count;
				if (frame.empty()) return ERROR_INVALID_DATA;
				write.write(frame);
				writeDeadline = GetTickCount64() + WriteTimeoutMs;
			}

			const auto timeout = write.busy() ? remaining(writeDeadline) : INFINITE;
			const auto result = MsgWaitForMultipleObjectsEx(DWORD(std::size(events)), events, timeout,
			    QS_ALLINPUT, MWMO_INPUTAVAILABLE);
			if (write.busy() && remaining(writeDeadline) == 0) return ERROR_TIMEOUT;
			if (result == WAIT_OBJECT_0 + 2) return ERROR_SUCCESS;
			if (result == WAIT_OBJECT_0) {
				if (read.finish() != ERROR_SUCCESS) return ERROR_SUCCESS;
				if (WaitForSingleObject(peer, 0) != WAIT_TIMEOUT) return ERROR_SUCCESS;
				auto message = read.message();
				if (!message) return ERROR_INVALID_DATA;
				if (auto* next = std::get_if<Snapshot>(&*message)) {
					const auto hadPress = relay.reset();
					if (hadPress && next->serial == snapshot.serial) queue(Reset {snapshot.serial});
					snapshot = std::move(*next);
				} else if (const auto* request = std::get_if<Place>(&*message)) {
					queue(Placed {request->id, placeWindow(*request, user)});
				} else {
					return ERROR_INVALID_DATA;
				}
				read.read();
			} else if (result == WAIT_OBJECT_0 + 1) {
				if (write.finish() != ERROR_SUCCESS) return ERROR_SUCCESS;
			} else if (result != WAIT_OBJECT_0 + 3) {
				return ERROR_TIMEOUT;
			}
			// A continuously writing peer must not starve foreground events
			// or keyboard callbacks, and vice versa.
			for (int i = 0; i < 32 && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE); ++i) {
				if (msg.message == WM_QUIT) return ERROR_SUCCESS;
				DispatchMessageW(&msg);
			}
		}
		return ERROR_BUFFER_OVERFLOW;
	}

private:
	bool queue(Message message) {
		if (count == outgoing.size()) {
			overflow = true;
			return false;
		}
		outgoing[(head + count) % outgoing.size()] = std::move(message);
		++count;
		return true;
	}

	void loseForeground() {
		allowed = {};
		if (relay.reset()) queue(Reset {snapshot.serial});
	}

	void refreshForeground() {
		const auto current = foreground();
		if (current == allowed) return;
		loseForeground();
		if (onInputDesktop() && elevatedWindow(current.hwnd, current.pid, user)) allowed = current;
	}

	static void CALLBACK foregroundChanged(HWINEVENTHOOK, DWORD event, HWND, LONG, LONG, DWORD, DWORD) {
		if (event == EVENT_SYSTEM_DESKTOPSWITCH) session->loseForeground();
		session->refreshForeground();
	}

	static LRESULT CALLBACK keyboard(int code, WPARAM wparam, LPARAM lparam) {
		auto pass = [&] { return CallNextHookEx(nullptr, code, wparam, lparam); };
		if (code != HC_ACTION || session->overflow) return pass();
		const auto* key = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lparam);
		if ((key->flags & LLKHF_INJECTED) != 0 || key->vkCode >= 0xff) return pass();
		if (session->allowed.hwnd == nullptr || session->allowed != foreground()) {
			if (session->allowed.hwnd != nullptr) session->loseForeground();
			return pass();
		}
		const auto vk = static_cast<uint8_t>(key->vkCode);
		const auto up = (key->flags & LLKHF_UP) != 0;
		const auto swallow = session->relay.handle(
		    session->snapshot, {vk, otherModifiers(vk), up, down(vk), true, key->time},
		    [](Trigger trigger) { return session->queue(trigger); },
		    [key] { return session->allowed == foreground() && mask(key); },
		    [] { if (session->allowed == foreground()) mask(); }
		);
		return swallow ? 1 : pass();
	}

	HANDLE peer;
	const Identity& user;
	Snapshot snapshot;
	PipeOperation read, write;
	Relay relay;
	Foreground allowed {};
	HHOOK hook = nullptr;
	HWINEVENTHOOK foregroundHook = nullptr;
	HWINEVENTHOOK desktopHook = nullptr;
	std::array<Message, MaxPending> outgoing;
	size_t head = 0;
	size_t count = 0;
	bool overflow = false;
};

std::optional<int> trySession(HANDLE pipe, const Identity& user, ULONGLONG deadline) {
	PipeOperation input(pipe);
	if (!input.event()) return ERROR_NOT_ENOUGH_MEMORY;
	input.accept();
	if (WaitForSingleObject(input.event(), remaining(deadline)) != WAIT_OBJECT_0) return ERROR_TIMEOUT;
	if (input.finish() != ERROR_SUCCESS) return ERROR_PIPE_NOT_CONNECTED;

	input.read();
	const auto wait = std::min(remaining(deadline), HandshakeMs);
	if (WaitForSingleObject(input.event(), wait) != WAIT_OBJECT_0 || input.finish() != ERROR_SUCCESS)
		return {};
	auto peer = verifyPeer(pipe, user, Peer::Shell);
	auto message = input.message();
	if (!peer || !message || !std::holds_alternative<Snapshot>(*message)) return {};
	return Session(pipe, peer.get(), user, std::get<Snapshot>(std::move(*message))).run();
}

int run() {
	const auto user = processIdentity(GetCurrentProcess());
	// No CLI arguments, environment variables or runtime switches bypass this check.
	if (!allowedPeer(user, user, Peer::Helper)) return ERROR_ELEVATION_REQUIRED;
	if (!onInputDesktop()) return ERROR_NOT_SUPPORTED;
	auto pipe = servePipe(user);
	if (!pipe) return ERROR_ACCESS_DENIED;
	const auto deadline = GetTickCount64() + WaitForShellMs;
	do {
		if (auto result = trySession(pipe.get(), user, deadline)) return *result;
		DisconnectNamedPipe(pipe.get());
	} while (remaining(deadline) != 0);
	return ERROR_TIMEOUT;
}

} // namespace
} // namespace qs::windows::elevated_helper

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
	return qs::windows::elevated_helper::run();
}
