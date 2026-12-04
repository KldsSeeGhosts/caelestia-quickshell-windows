#pragma once

#include <cstdint>

#include <windows.h>

namespace qs::windows {

struct SuperDragHookState {
	bool active = false;
	bool resize = false;
	DWORD lastProbe = 0;
	uint64_t keyboardGeneration = 0;
	uint64_t winInputGap = 0;

	[[nodiscard]] WPARAM pressMessage() const {
		return resize ? WM_RBUTTONDOWN : WM_LBUTTONDOWN;
	}
	[[nodiscard]] WPARAM releaseMessage() const {
		return resize ? WM_RBUTTONUP : WM_LBUTTONUP;
	}
	[[nodiscard]] static bool canStart(WPARAM message, bool superAlone, bool buttonAlreadyDown) {
		return (message == WM_LBUTTONDOWN || message == WM_RBUTTONDOWN) && superAlone
		    && !buttonAlreadyDown;
	}
};

} // namespace qs::windows
