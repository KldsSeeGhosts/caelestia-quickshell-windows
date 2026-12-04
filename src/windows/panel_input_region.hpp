#pragma once

#include <optional>

#include <qregion.h>
#include <qt_windows.h>

namespace qs::windows {

// A nonempty partial mask must be native: Windows can test the region while
// the window thread is busy. WM_NCHITTEST and cross-thread GWL_EXSTYLE writes
// can both wait for that thread. The region also clips drawing.
class PanelInputRegion {
public:
	// An absent region leaves the whole window drawable. Use transparency for
	// visual-only panels and closing animations, not an empty drawing region.
	[[nodiscard]] bool
	needsUpdate(HWND hwnd, const std::optional<QRegion>& region, bool through) const {
		auto wasThrough = this->hwnd == hwnd && this->transparent;
		return (this->hwnd == hwnd ? this->region != region : region.has_value())
		    || wasThrough != through || (through && !isTransparent(hwnd));
	}

	[[nodiscard]] bool apply(HWND hwnd, const std::optional<QRegion>& region, bool through) {
		if (this->hwnd != hwnd) {
			this->hwnd = hwnd;
			this->region.reset();
			this->transparent = false;
		}

		// First enable whole-window passthrough, or install the partial mask
		// before making the window interactive. Neither transition exposes the
		// unmasked window to input.
		if (through) {
			this->transparent = true;
			if (!setTransparent(hwnd, true)) return false;
		}

		if (this->region != region) {
			auto* native = region ? makeRegion(*region) : nullptr;
			if (region && native == nullptr) return false;
			if (SetWindowRgn(hwnd, native, TRUE) == 0) {
				if (native != nullptr) DeleteObject(native);
				return false;
			}
			this->region = region; // Windows owns native now.
		}

		if (!through && this->transparent) {
			if (!setTransparent(hwnd, false)) return false;
			this->transparent = false;
		}
		return true;
	}

private:
	static HRGN makeRegion(const QRegion& region) {
		auto* result = CreateRectRgn(0, 0, 0, 0);
		if (result == nullptr) return nullptr;

		for (const auto& rect: region) {
			auto* part =
			    CreateRectRgn(rect.x(), rect.y(), rect.x() + rect.width(), rect.y() + rect.height());
			auto combined = part != nullptr && CombineRgn(result, result, part, RGN_OR) != ERROR;
			if (part != nullptr) DeleteObject(part);
			if (!combined) {
				DeleteObject(result);
				return nullptr;
			}
		}
		return result;
	}

	static bool isTransparent(HWND hwnd) {
		return (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TRANSPARENT) != 0;
	}

	static bool setTransparent(HWND hwnd, bool through) {
		auto style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
		auto next = through ? style | WS_EX_TRANSPARENT : style & ~WS_EX_TRANSPARENT;
		if (style == next) return true;
		SetLastError(0);
		return SetWindowLongPtrW(hwnd, GWL_EXSTYLE, next) != 0 || GetLastError() == 0;
	}

	HWND hwnd = nullptr;
	std::optional<QRegion> region;
	bool transparent = false;
};

} // namespace qs::windows
