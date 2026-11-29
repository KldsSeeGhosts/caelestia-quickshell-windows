#include "protocol.hpp"

#include <array>
#include <type_traits>
#include <unordered_set>

#include <windows.h>

namespace qs::windows::elevated_helper {
namespace {

enum class Type : uint8_t { Snapshot = 1, Ready, Trigger, Reset, Place, Placed };

template <typename T>
void append(Frame& frame, T value) {
	using U = std::make_unsigned_t<T>;
	auto bits = static_cast<U>(value);
	for (size_t i = 0; i < sizeof(value); ++i)
		frame.push_back(static_cast<uint8_t>(bits >> (i * 8)));
}

template <typename T>
T take(std::span<const uint8_t>& bytes) {
	uint64_t bits = 0;
	for (size_t i = 0; i < sizeof(T); ++i) bits |= uint64_t(bytes[i]) << (i * 8);
	bytes = bytes.subspan(sizeof(T));
	return std::bit_cast<T>(static_cast<std::make_unsigned_t<T>>(bits));
}

bool modifierKey(uint8_t key) {
	return key == VK_LWIN || key == VK_RWIN || key == VK_CONTROL || key == VK_MENU
	    || key == VK_SHIFT || (key >= VK_LSHIFT && key <= VK_RMENU);
}

} // namespace

bool valid(const Snapshot& snapshot) {
	if (snapshot.bindings.size() > MaxBindings) return false;
	std::unordered_set<uint32_t> ids;
	std::array<bool, 16 * 256> combos {};
	std::array<bool, 16> taps {}, holds {};
	for (const auto& binding: snapshot.bindings) {
		if (!ids.insert(binding.id).second || binding.mods > 15) return false;
		switch (binding.kind) {
		case Kind::Combo: {
			if (binding.key < VK_BACK || binding.key == 0xff || modifierKey(binding.key)
			    || (binding.key == VK_DELETE && (binding.mods & (Ctrl | Alt)) == (Ctrl | Alt)))
				return false;
			auto& slot = combos[binding.mods * 256 + binding.key];
			if (slot) return false;
			slot = true;
			break;
		}
		case Kind::Tap:
		case Kind::Hold: {
			if (!std::has_single_bit(binding.mods) || binding.key != 0
			    || (snapshot.nativeSuperTap && binding.mods == Super))
				return false;
			auto& slot = (binding.kind == Kind::Tap ? taps : holds)[binding.mods];
			if (slot) return false;
			slot = true;
			break;
		}
		default: return false;
		}
	}
	return true;
}

Frame encode(const Message& message) {
	Frame frame;
	frame.reserve(32);
	append(frame, Magic);
	append(frame, uint32_t(0));
	auto type = std::visit([&frame](const auto& value) {
		using T = std::decay_t<decltype(value)>;
		if constexpr (std::is_same_v<T, Snapshot>) {
			if (!valid(value)) return Type(0);
			append(frame, value.serial);
			append(frame, uint8_t(value.nativeSuperTap));
			append(frame, uint8_t(0));
			append(frame, uint16_t(value.bindings.size()));
			for (const auto& b: value.bindings) {
				append(frame, b.id);
				append(frame, uint8_t(b.kind));
				append(frame, b.mods);
				append(frame, b.key);
				append(frame, uint8_t(b.repeat));
			}
			return Type::Snapshot;
		} else if constexpr (std::is_same_v<T, Ready>) {
			append(frame, value.serial);
			return Type::Ready;
		} else if constexpr (std::is_same_v<T, Trigger>) {
			append(frame, value.serial);
			append(frame, value.id);
			append(frame, uint8_t(value.phase));
			return Type::Trigger;
		} else if constexpr (std::is_same_v<T, Reset>) {
			append(frame, value.serial);
			return Type::Reset;
		} else if constexpr (std::is_same_v<T, Place>) {
			append(frame, value.id);
			append(frame, value.pid);
			append(frame, value.hwnd);
			append(frame, value.rect.x);
			append(frame, value.rect.y);
			append(frame, value.rect.width);
			append(frame, value.rect.height);
			append(frame, uint8_t(value.geometry));
			append(frame, uint8_t(value.show));
			return Type::Place;
		} else {
			append(frame, value.id);
			append(frame, value.error);
			return Type::Placed;
		}
	}, message);
	if (type == Type(0)) return {};
	frame[4] = static_cast<uint8_t>(type);
	const auto size = frame.size() - 8;
	frame[6] = static_cast<uint8_t>(size);
	frame[7] = static_cast<uint8_t>(size >> 8);
	return frame;
}

std::optional<Message> decode(std::span<const uint8_t> bytes) {
	if (bytes.size() < 8 || bytes.size() > MaxFrame || take<uint32_t>(bytes) != Magic) return {};
	const auto type = take<uint8_t>(bytes);
	if (take<uint8_t>(bytes) != 0 || take<uint16_t>(bytes) != bytes.size()) return {};

	switch (static_cast<Type>(type)) {
	case Type::Snapshot: {
		if (bytes.size() < 8) return {};
		auto serial = take<uint32_t>(bytes);
		auto native = take<uint8_t>(bytes);
		if (native > 1 || take<uint8_t>(bytes) != 0) return {};
		auto count = take<uint16_t>(bytes);
		if (count > MaxBindings || bytes.size() != size_t(count) * 8) return {};
		Snapshot snapshot {.serial = serial, .nativeSuperTap = native != 0, .bindings = {}};
		snapshot.bindings.reserve(count);
		while (count-- > 0) {
			auto id = take<uint32_t>(bytes);
			auto kind = take<uint8_t>(bytes);
			auto mods = take<uint8_t>(bytes);
			auto key = take<uint8_t>(bytes);
			auto repeat = take<uint8_t>(bytes);
			if (repeat > 1) return {};
			snapshot.bindings.push_back({id, static_cast<Kind>(kind), mods, key, repeat != 0});
		}
		if (!valid(snapshot)) return {};
		return snapshot;
	}
	case Type::Ready:
		if (bytes.size() == 4) return Ready {take<uint32_t>(bytes)};
		break;
	case Type::Trigger: {
		if (bytes.size() != 9) return {};
		auto serial = take<uint32_t>(bytes);
		auto id = take<uint32_t>(bytes);
		auto phase = take<uint8_t>(bytes);
		if (phase > uint8_t(Phase::Tap)) return {};
		return Trigger {serial, id, static_cast<Phase>(phase)};
	}
	case Type::Reset:
		if (bytes.size() == 4) return Reset {take<uint32_t>(bytes)};
		break;
	case Type::Place: {
		if (bytes.size() != 34) return {};
		auto id = take<uint32_t>(bytes);
		auto pid = take<uint32_t>(bytes);
		auto hwnd = take<uint64_t>(bytes);
		Rect rect {take<int32_t>(bytes), take<int32_t>(bytes), take<int32_t>(bytes), take<int32_t>(bytes)};
		auto geometry = take<uint8_t>(bytes);
		auto show = take<uint8_t>(bytes);
		if (!id || !pid || !hwnd || rect.width <= 0 || rect.height <= 0
		    || geometry > uint8_t(Geometry::Raw) || show > uint8_t(Show::RestoreNoActivate))
			return {};
		return Place {id, pid, hwnd, rect, static_cast<Geometry>(geometry), static_cast<Show>(show)};
	}
	case Type::Placed: {
		if (bytes.size() != 8) return {};
		auto id = take<uint32_t>(bytes);
		auto error = take<uint32_t>(bytes);
		if (id != 0) return Placed {id, error};
		break;
	}
	default: break;
	}
	return {};
}

} // namespace qs::windows::elevated_helper
