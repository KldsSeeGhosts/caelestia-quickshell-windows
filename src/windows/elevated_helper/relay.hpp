#pragma once

#include <array>
#include <utility>

#include <windows.h>

#include "protocol.hpp"

namespace qs::windows::elevated_helper {

[[nodiscard]] constexpr uint8_t modifier(DWORD key) {
	switch (key) {
	case VK_LCONTROL: case VK_RCONTROL: case VK_CONTROL: return Ctrl;
	case VK_LMENU: case VK_RMENU: case VK_MENU: return Alt;
	case VK_LSHIFT: case VK_RSHIFT: case VK_SHIFT: return Shift;
	case VK_LWIN: case VK_RWIN: return Super;
	default: return 0;
	}
}

struct KeyEvent {
	uint8_t vk;
	uint8_t otherMods; // System state before this edge, excluding this key.
	bool up;
	bool alreadyDown;
	bool elevatedForeground;
	uint32_t time;
};

// No pipe calls, dynamic allocation, or token queries in the hook path.
class Relay {
public:
	// Emit returns false if the transport can no longer queue the event.
	// MaskRelease replays only the current physical modifier release.
	template <typename Emit, typename MaskRelease, typename Mask>
	bool handle(const Snapshot& snapshot, KeyEvent key, Emit emit, MaskRelease maskRelease, Mask mask) {
		if (!key.elevatedForeground) return false;
		const auto mod = modifier(key.vk);
		const auto find = [&](Kind kind, uint8_t mods, uint8_t vk = 0) -> const Binding* {
			for (const auto& b: snapshot.bindings)
				if (b.kind == kind && b.mods == mods && b.key == vk) return &b;
			return nullptr;
		};
		const auto fire = [&](const Binding& b, Phase phase) {
			return emit(Trigger {snapshot.serial, b.id, phase});
		};

		if (mod != 0) {
			if (!key.up) {
				if (key.alreadyDown) return false;
				tapKey = tapKey == 0 && key.otherMods == 0 && find(Kind::Tap, mod) ? key.vk : 0;
				tapStart = key.time;
				if ((key.otherMods & mod) == 0) {
					if (auto* b = find(Kind::Hold, mod); b && fire(*b, Phase::Press)) holds |= mod;
				}
				return false;
			}
			const auto tap = tapKey == key.vk && key.time - tapStart <= TapTimeoutMs;
			if (tapKey == key.vk) tapKey = 0;
			if ((key.otherMods & mod) != 0) return false;
			if ((holds & mod) != 0) {
				holds &= ~mod;
				if (auto* b = find(Kind::Hold, mod)) fire(*b, Phase::Release);
			}
			const auto consumed = mod == Super && std::exchange(superChord, false);
			auto* binding = tap && !(mod == Super && snapshot.nativeSuperTap) ? find(Kind::Tap, mod) : nullptr;
			const auto masked = (consumed || (binding && (mod == Alt || mod == Super))) && maskRelease();
			if (binding && (mod != Alt && mod != Super ? true : masked)) fire(*binding, Phase::Tap);
			return masked;
		}

		auto& held = keys[key.vk];
		if (key.up) {
			if (!held.active) return false;
			held.active = false;
			return emit(Trigger {snapshot.serial, held.id, Phase::Release});
		}
		tapKey = 0;
		if (held.active) {
			if (key.time - held.time < 1200) {
				held.time = key.time;
				return !held.repeat || emit(Trigger {snapshot.serial, held.id, Phase::Repeat});
			}
			held.active = false;
			// A missed release cannot leave the shell's pressed state behind.
			if (!emit(Trigger {snapshot.serial, held.id, Phase::Release})) return false;
		}
		if (key.alreadyDown) return false;
		if (auto* b = find(Kind::Combo, key.otherMods, key.vk); b && fire(*b, Phase::Press)) {
			held = {b->id, key.time, b->repeat, true};
			if ((key.otherMods & Super) != 0) superChord = true;
			if ((key.otherMods & (Alt | Super)) != 0) mask();
			return true;
		}
		return false;
	}

	// Focus loss, desktop switch, snapshot replacement and disconnect all
	// discard press ownership. The shell balances any outstanding presses.
	[[nodiscard]] bool reset() {
		bool pressed = holds != 0;
		for (auto& key: keys) {
			pressed |= key.active;
			key.active = false;
		}
		holds = 0;
		tapKey = 0;
		superChord = false;
		return pressed;
	}

private:
	struct Held {
		uint32_t id = 0;
		uint32_t time = 0;
		bool repeat = false;
		bool active = false;
	};
	std::array<Held, 256> keys {};
	uint32_t tapStart = 0;
	uint8_t tapKey = 0;
	uint8_t holds = 0;
	bool superChord = false;
};

} // namespace qs::windows::elevated_helper
