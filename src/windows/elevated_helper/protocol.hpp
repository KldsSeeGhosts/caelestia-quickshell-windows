#pragma once

#include <bit>
#include <cstdint>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace qs::windows::elevated_helper {

constexpr uint32_t MaxBindings = 512;
constexpr uint32_t MaxPending = 64;
constexpr uint32_t TapTimeoutMs = 1000;
constexpr uint32_t MaxFrame = 8 + 8 + MaxBindings * 8;
constexpr uint32_t Magic = 0x31484543; // CEH1, little endian

enum Mod : uint8_t { Ctrl = 1, Alt = 2, Shift = 4, Super = 8 };
enum class Kind : uint8_t { Combo, Tap, Hold };
enum class Phase : uint8_t { Press, Repeat, Release, Tap };
enum class Geometry : uint8_t { Frame, Raw };
enum class Show : uint8_t { None, RestoreNoActivate };

struct Binding {
	uint32_t id;
	Kind kind;
	uint8_t mods;
	uint8_t key;
	bool repeat;
};

struct Snapshot {
	uint32_t serial = 0;
	bool nativeSuperTap = false;
	std::vector<Binding> bindings;
};

struct Ready {
	uint32_t serial;
};

struct Trigger {
	uint32_t serial;
	uint32_t id;
	Phase phase;
};

struct Reset {
	uint32_t serial;
};

struct Rect {
	int32_t x;
	int32_t y;
	int32_t width;
	int32_t height;
};

struct Place {
	uint32_t id;
	uint32_t pid;
	uint64_t hwnd;
	Rect rect;
	Geometry geometry;
	Show show = Show::None;
};

struct Placed {
	uint32_t id;
	uint32_t error; // Zero means Win32 accepted the asynchronous request.
};

using Message = std::variant<Snapshot, Ready, Trigger, Reset, Place, Placed>;
using Frame = std::vector<uint8_t>;

[[nodiscard]] Frame encode(const Message& message);
[[nodiscard]] std::optional<Message> decode(std::span<const uint8_t> frame);
[[nodiscard]] bool valid(const Snapshot& snapshot);

[[nodiscard]] constexpr bool inside(Rect rect, Rect bounds) {
	return rect.width > 0 && rect.height > 0 && bounds.width > 0 && bounds.height > 0
	    && rect.x >= bounds.x && rect.y >= bounds.y
	    && int64_t(rect.x) + rect.width <= int64_t(bounds.x) + bounds.width
	    && int64_t(rect.y) + rect.height <= int64_t(bounds.y) + bounds.height;
}

} // namespace qs::windows::elevated_helper
