#pragma once

#include "protocol.hpp"

namespace qs::windows::elevated_helper {

// Inbound state for one verified server. The generation prevents a request
// queued by the GUI for one pipe from reaching its replacement.
class ClientSession {
public:
	void begin(uint32_t serial) {
		expected = serial;
		++epoch;
		connected = false;
	}

	[[nodiscard]] bool receive(const Message& message) {
		if (!connected) {
			auto* ready = std::get_if<Ready>(&message);
			if (!ready || ready->serial != expected) return false;
			connected = true;
			return true;
		}
		return std::holds_alternative<Trigger>(message) || std::holds_alternative<Reset>(message)
		    || std::holds_alternative<Placed>(message);
	}

	void disconnect() { connected = false; }
	[[nodiscard]] uint64_t generation() const { return epoch; }
	[[nodiscard]] bool canPlace(uint64_t lease) const { return connected && epoch == lease; }

private:
	uint64_t epoch = 0;
	uint32_t expected = 0;
	bool connected = false;
};

} // namespace qs::windows::elevated_helper
