#include "client.hpp"

#include <atomic>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

#include <qcoreapplication.h>
#include <qmetaobject.h>
#include <qpointer.h>

#include "client_session.hpp"
#include "pipe_io.hpp"

namespace qs::windows::elevated_helper {
namespace {

std::atomic<bool> authenticated = false;
constexpr DWORD RetryMs = 500;

struct Event {
	uint64_t generation;
	std::optional<Message> message;
};

} // namespace

bool relayConnected() { return authenticated.load(std::memory_order_acquire); }

struct Client::Worker {
	explicit Worker(Client& owner): owner(owner) {
		if (wake && stop) {
			try {
				thread = std::thread([this] { run(); });
			} catch (const std::system_error&) {
				// The helper is optional. Leave the Medium path in charge.
			}
		}
	}

	~Worker() {
		if (thread.joinable()) {
			SetEvent(stop.get());
			thread.join();
		}
	}

	void run() {
		const auto user = processIdentity(GetCurrentProcess());
		if (!allowedPeer(user, user, Peer::Shell)) return;
		while (WaitForSingleObject(stop.get(), 0) == WAIT_TIMEOUT) {
			auto pipe = openPipe(user);
			auto peer = pipe ? verifyPeer(pipe.get(), user, Peer::Helper) : Handle {};
			if (peer) {
				authenticated.store(true, std::memory_order_release);
				session(pipe.get(), peer.get());
				authenticated.store(false, std::memory_order_release);
				const std::lock_guard lock(mutex);
				gate.disconnect();
				placements.clear(); // Never replay a placement to a restarted helper.
				incoming.clear();
				post({0, {}});
			}
			if (WaitForSingleObject(stop.get(), RetryMs) != WAIT_TIMEOUT) return;
		}
	}

	void session(HANDLE pipe, HANDLE peer) {
		PipeOperation read(pipe), write(pipe);
		if (!read.event() || !write.event()) return;
		Frame initial;
		{
			const std::lock_guard lock(mutex);
			gate.begin(snapshotSerial);
			initial = snapshot;
			snapshotPending = false;
		}
		write.write(initial);
		read.read();
		auto deadline = GetTickCount64() + HandshakeMs;
		bool ready = false;
		bool writing = true;
		HANDLE handles[] {stop.get(), peer, read.event(), write.event(), wake.get()};
		for (;;) {
			if (!writing) {
				Frame next;
				{
					const std::lock_guard lock(mutex);
					if (ready && snapshotPending) {
						next = snapshot;
						snapshotPending = false;
					} else if (ready && !placements.empty()) {
						next = encode(placements.front());
						placements.pop_front();
					}
				}
				if (!next.empty()) {
					write.write(next);
					writing = true;
					deadline = GetTickCount64() + WriteTimeoutMs;
				}
			}
			switch (WaitForMultipleObjects(DWORD(std::size(handles)), handles, FALSE,
			                              !ready || writing ? remaining(deadline) : INFINITE))
			{
			case WAIT_OBJECT_0 + 2: {
				if (read.finish() != ERROR_SUCCESS) return;
				auto message = read.message();
				if (!message) return;
				{
					const std::lock_guard lock(mutex);
					if (!gate.receive(*message)) return;
					if (!ready) {
						ready = true;
						post({gate.generation(), {}});
					} else {
						if (incoming.size() >= MaxPending) return;
						post({gate.generation(), std::move(*message)});
					}
				}
				read.read();
				break;
			}
			case WAIT_OBJECT_0 + 3:
				if (write.finish() != ERROR_SUCCESS) return;
				writing = false;
				break;
			case WAIT_OBJECT_0 + 4: break;
			default: return;
			}
			if ((!ready || writing) && remaining(deadline) == 0) return;
		}
	}

	// Called with the mutex held. At most one GUI notification is queued.
	void post(Event event) {
		incoming.push_back(std::move(event));
		if (notificationPending) return;
		notificationPending = true;
		QMetaObject::invokeMethod(&owner, [client = &owner] { client->drain(); }, Qt::QueuedConnection);
	}

	Client& owner;
	Handle wake {CreateEventW(nullptr, FALSE, FALSE, nullptr)};
	Handle stop {CreateEventW(nullptr, TRUE, FALSE, nullptr)};
	std::thread thread;
	std::mutex mutex;
	ClientSession gate;
	Frame snapshot = encode(Snapshot {});
	uint32_t snapshotSerial = 0;
	bool snapshotPending = false;
	std::deque<Place> placements;
	std::deque<Event> incoming;
	bool notificationPending = false;
	// Accessed exclusively on the GUI thread.
	std::unordered_map<uint32_t, PlacementDone> callbacks;
};

Client* Client::instance() {
	static QPointer<Client> client;
	if (client == nullptr) client = new Client(QCoreApplication::instance());
	return client.data();
}

Client::Client(QObject* parent): QObject(parent), worker(std::make_unique<Worker>(*this)) {
	connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, &Client::stop);
}

Client::~Client() { stop(); }

void Client::stop() {
	// Teardown only. The worker cancels outstanding overlapped operations
	// before joining. No request or pipe response is awaited by the GUI.
	worker.reset();
	generation = 0;
}

void Client::publish(Snapshot snapshot) {
	if (!worker) return;
	const auto serial = snapshot.serial;
	auto frame = encode(snapshot);
	if (frame.empty()) frame = encode(Snapshot {.serial = serial, .nativeSuperTap = false, .bindings = {}});
	{
		const std::lock_guard lock(worker->mutex);
		worker->snapshot = std::move(frame);
		worker->snapshotSerial = serial;
		worker->snapshotPending = true;
	}
	SetEvent(worker->wake.get());
}

bool Client::place(HWND hwnd, Rect rect, Geometry geometry, PlacementDone done) {
	if (!worker || !connected() || worker->callbacks.size() >= MaxPending
	    || rect.width <= 0 || rect.height <= 0) return false;
	DWORD pid = 0;
	if (GetWindowThreadProcessId(hwnd, &pid) == 0 || pid == 0) return false;
	{
		const std::lock_guard lock(worker->mutex);
		if (!worker->gate.canPlace(generation)) return false;
		do {
			++nextId;
		} while (nextId == 0 || worker->callbacks.contains(nextId));
		worker->placements.push_back(Place {nextId, pid, reinterpret_cast<uintptr_t>(hwnd), rect, geometry});
	}
	worker->callbacks.emplace(nextId, std::move(done));
	SetEvent(worker->wake.get());
	return true;
}

bool Client::isHighWindow(HWND hwnd) const {
	if (!connected()) return false;
	DWORD pid = 0;
	if (GetWindowThreadProcessId(hwnd, &pid) == 0 || pid == 0) return false;
	static const auto user = processIdentity(GetCurrentProcess());
	return elevatedWindow(hwnd, pid, user);
}

void Client::drain() {
	if (!worker) return;
	std::deque<Event> events;
	{
		const std::lock_guard lock(worker->mutex);
		events.swap(worker->incoming);
		worker->notificationPending = false;
	}
	for (const auto& event: events) {
		if (!worker) return;
		if (!event.message) {
			const auto previous = std::exchange(generation, event.generation);
			if (previous == generation) continue;
			if (!connected()) {
				auto callbacks = std::exchange(worker->callbacks, {});
				for (const auto& [id, done]: callbacks)
					if (done) done(ERROR_BROKEN_PIPE);
			}
			emit connectionChanged();
			continue;
		}
		if (event.generation != generation) continue;
		if (auto* trigger = std::get_if<Trigger>(&*event.message)) {
			emit triggered(trigger->serial, trigger->id, trigger->phase);
		} else if (auto* reset = std::get_if<Reset>(&*event.message)) {
			emit routingReset(reset->serial);
		} else if (auto* result = std::get_if<Placed>(&*event.message)) {
			auto node = worker->callbacks.extract(result->id);
			if (!node.empty() && node.mapped()) node.mapped()(result->error);
		}
	}
}

} // namespace qs::windows::elevated_helper
