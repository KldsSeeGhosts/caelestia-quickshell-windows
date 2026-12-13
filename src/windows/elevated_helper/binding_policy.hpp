#pragma once

#include <windows.h>

#include "protocol.hpp"

namespace qs::windows::elevated_helper {

// Keep system, language switching, and accessibility gestures native.
// Check virtual keys so aliases and raw VK values cannot bypass the policy.
[[nodiscard]] constexpr bool reservedCombo(uint8_t mods, uint8_t vk) {
	const auto super = (mods & Super) != 0;
	const auto ctrl = (mods & Ctrl) != 0;
	const auto alt = (mods & Alt) != 0;
	const auto shift = (mods & Shift) != 0;

	if (vk == VK_CONTROL || vk == VK_MENU || vk == VK_SHIFT || vk == VK_LWIN || vk == VK_RWIN
	    || (vk >= VK_LSHIFT && vk <= VK_RMENU) || vk == VK_CAPITAL || vk == VK_NUMLOCK
	    || vk == VK_SCROLL || vk == VK_KANA || vk == VK_IME_ON || vk == VK_JUNJA
	    || vk == VK_FINAL || vk == VK_HANJA || vk == VK_IME_OFF
	    || (vk >= VK_CONVERT && vk <= VK_MODECHANGE) || vk == VK_PROCESSKEY || vk == VK_PACKET)
	{
		return true;
	}
	if (ctrl && alt && vk == VK_DELETE) return true;
	if (ctrl && vk == VK_SPACE) return true;
	if (ctrl && shift && vk == VK_ESCAPE) return true;
	if (alt && (vk == VK_TAB || vk == VK_ESCAPE || vk == VK_F4)) return true;
	if (alt && shift && vk == VK_SNAPSHOT) return true;
	if (super) {
		if ((vk == 'L' && !(shift && !ctrl && !alt)) || vk == 'U' || vk == 'H' || vk == VK_SPACE
		    || vk == VK_RETURN || vk == VK_ESCAPE || vk == VK_ADD || vk == VK_SUBTRACT || vk == VK_OEM_PLUS
		    || vk == VK_OEM_MINUS)
		{
			return true;
		}
		if (ctrl && (vk == 'C' || vk == 'O' || vk == 'N' || vk == 'S' || (shift && vk == 'B')))
			return true;
	}
	return false;
}

[[nodiscard]] constexpr bool relayComboAllowed(uint8_t mods, uint8_t vk) {
	if (vk < VK_BACK || vk == 0xff || reservedCombo(mods, vk)) return false;
	if (mods & (Ctrl | Alt | Super)) return true;
	// No printable input, including Shift-modified text, can be relayed.
	return (vk >= VK_F13 && vk <= VK_F24) || (vk >= VK_VOLUME_MUTE && vk <= VK_MEDIA_PLAY_PAUSE);
}

} // namespace qs::windows::elevated_helper
