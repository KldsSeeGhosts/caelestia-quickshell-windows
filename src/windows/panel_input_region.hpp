#pragma once

#include <optional>

#include <qregion.h>
#include <qt_windows.h>

namespace qs::windows {

// Windows can hit-test this region without the window thread. It also clips
// drawing, so only use it where the window explicitly allows that.
class PanelInputRegion {
public:
	[[nodiscard]] bool hasRegion(HWND hwnd) const {
		return this->hwnd == hwnd && this->region.has_value();
	}

	[[nodiscard]] bool needsUpdate(HWND hwnd, const std::optional<QRegion>& region) const {
		return this->hwnd == hwnd ? this->region != region : region.has_value();
	}

	[[nodiscard]] bool apply(HWND hwnd, const std::optional<QRegion>& region) {
		if (this->hwnd != hwnd) {
			this->hwnd = hwnd;
			this->region.reset();
		}

		if (this->region == region) return true;
		auto* native = region ? makeRegion(*region) : nullptr;
		if (region && native == nullptr) return false;
		if (SetWindowRgn(hwnd, native, TRUE) == 0) {
			if (native != nullptr) DeleteObject(native);
			return false;
		}
		this->region = region; // Windows owns native now.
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

	HWND hwnd = nullptr;
	std::optional<QRegion> region;
};

} // namespace qs::windows
