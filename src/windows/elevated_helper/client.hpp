#pragma once

#include <functional>

#include <qobject.h>

#include "native.hpp"

namespace qs::windows::elevated_helper {

// This atomic query is the only client operation callable by the Medium hook.
[[nodiscard]] bool relayConnected();

class Client final: public QObject {
	Q_OBJECT;

public:
	static Client* instance();
	~Client() override;

	[[nodiscard]] bool connected() const { return generation != 0; }
	void publish(Snapshot snapshot);
	using PlacementDone = std::function<void(DWORD)>;
	[[nodiscard]] bool place(HWND hwnd, Rect rect, Geometry geometry, PlacementDone done = {});

	// Called by the shell's GUI thread, only while the helper is connected.
	[[nodiscard]] bool isHighWindow(HWND hwnd) const;

signals:
	void connectionChanged();
	void triggered(uint32_t serial, uint32_t id, Phase phase);
	void routingReset(uint32_t serial);

private:
	explicit Client(QObject* parent);
	void drain();
	void stop();

	struct Worker;
	std::unique_ptr<Worker> worker;
	uint64_t generation = 0;
	uint32_t nextId = 0;
};

} // namespace qs::windows::elevated_helper
