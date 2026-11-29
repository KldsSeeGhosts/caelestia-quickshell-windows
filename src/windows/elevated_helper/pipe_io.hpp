#pragma once

#include <algorithm>
#include <array>

#include "native.hpp"

namespace qs::windows::elevated_helper {

// A single outstanding overlapped operation. The owner keeps the pipe alive
// until cancellation has reaped both operations and released their buffers.
class PipeOperation {
public:
	explicit PipeOperation(HANDLE pipe): pipe(pipe) {}
	~PipeOperation() {
		if (pending) {
			CancelIoEx(pipe, &operation);
			DWORD ignored = 0;
			GetOverlappedResult(pipe, &operation, &ignored, TRUE);
		}
	}
	PipeOperation(const PipeOperation&) = delete;
	PipeOperation& operator=(const PipeOperation&) = delete;

	[[nodiscard]] HANDLE event() const { return ready.get(); }
	[[nodiscard]] bool busy() const { return active; }

	void accept() {
		begin();
		const auto done = ConnectNamedPipe(pipe, &operation);
		completeStart(done);
		if (error == ERROR_PIPE_CONNECTED) error = ERROR_SUCCESS;
	}

	void read() {
		begin();
		const auto done = ReadFile(pipe, buffer.data(), DWORD(buffer.size()), &size, &operation);
		completeStart(done);
	}

	void write(std::span<const uint8_t> bytes) {
		begin();
		if (bytes.empty() || bytes.size() > buffer.size()) {
			error = ERROR_INVALID_PARAMETER;
			SetEvent(ready.get());
			return;
		}
		std::ranges::copy(bytes, buffer.begin());
		expected = DWORD(bytes.size());
		const auto done = WriteFile(pipe, buffer.data(), expected, &size, &operation);
		completeStart(done);
	}

	// Only after event() signaled.
	[[nodiscard]] DWORD finish() {
		if (pending && !GetOverlappedResult(pipe, &operation, &size, FALSE)) {
			const auto result = GetLastError();
			if (result == ERROR_IO_INCOMPLETE) return result;
			error = result;
		} else if (pending) {
			error = ERROR_SUCCESS;
		}
		pending = false;
		active = false;
		ResetEvent(ready.get());
		return error == ERROR_SUCCESS && expected != 0 && expected != size ? ERROR_WRITE_FAULT : error;
	}

	[[nodiscard]] std::optional<Message> message() const {
		if (size > buffer.size()) return {};
		return decode(std::span(buffer).first(size));
	}

private:
	void begin() {
		ResetEvent(ready.get());
		operation = {};
		operation.hEvent = ready.get();
		size = 0;
		expected = 0;
		active = true;
	}

	void completeStart(BOOL done) {
		error = done ? ERROR_SUCCESS : GetLastError();
		pending = error == ERROR_IO_PENDING;
		if (!pending) SetEvent(ready.get());
	}

	HANDLE pipe;
	Handle ready {CreateEventW(nullptr, TRUE, FALSE, nullptr)};
	OVERLAPPED operation {};
	std::array<uint8_t, MaxFrame> buffer {};
	DWORD size = 0;
	DWORD expected = 0;
	DWORD error = 0;
	bool pending = false;
	bool active = false;
};

constexpr DWORD HandshakeMs = 3000;
constexpr DWORD WriteTimeoutMs = 3000;

[[nodiscard]] inline DWORD remaining(ULONGLONG deadline) {
	const auto now = GetTickCount64();
	return now >= deadline ? 0 : static_cast<DWORD>(deadline - now);
}

} // namespace qs::windows::elevated_helper
