#include <atomic>

#include <QtTest>
#include <qscopeguard.h>

#include "elevated_helper/client.hpp"
#include "elevated_helper/pipe_io.hpp"

#include <dwmapi.h>
#include <sddl.h>

namespace qs::windows::elevated_helper {
namespace {
Handle openFixturePipe(const Identity&);
Handle verifyFixturePeer(HANDLE, const Identity&, Peer);
DWORD waitForFixturePipe(DWORD, const HANDLE*, BOOL, DWORD);
}
} // namespace qs::windows::elevated_helper

// Run the actual Worker over a private pipe. Replace discovery and peer
// authentication to avoid the live helper, and make a wait pausable for testing.
#define openPipe openFixturePipe
#define verifyPeer verifyFixturePeer
#define WaitForMultipleObjects waitForFixturePipe
#include "../elevated_helper/client.cpp"
#undef openPipe
#undef verifyPeer
#undef WaitForMultipleObjects

using namespace qs::windows::elevated_helper;

namespace qs::windows::elevated_helper {
namespace {

DWORD complete(PipeOperation& operation) {
	return WaitForSingleObject(operation.event(), HandshakeMs) == WAIT_OBJECT_0
	    ? operation.finish() : ERROR_TIMEOUT;
}

struct FixturePipe {
	Handle server;
	Handle client;
	Handle peer {CreateEventW(nullptr, TRUE, FALSE, nullptr)};
	Handle paused {CreateEventW(nullptr, TRUE, FALSE, nullptr)};
	Handle resume {CreateEventW(nullptr, TRUE, FALSE, nullptr)};
	std::atomic<bool> pauseNextWait = false;

	bool open() {
		static unsigned sequence = 0;
		const auto name = L"\\\\.\\pipe\\caelestia-worker-fixture-" + std::to_wstring(GetCurrentProcessId())
		    + L"-" + std::to_wstring(++sequence);
		server = fileHandle(CreateNamedPipeW(name.c_str(),
		    PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
		    PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
		    1, MaxFrame * 2, MaxFrame * 2, 0, nullptr));
		if (!server || !peer || !paused || !resume) return false;
		PipeOperation accept(server.get());
		if (!accept.event()) return false;
		accept.accept();
		client = fileHandle(CreateFileW(name.c_str(), PipeAccess, 0, nullptr, OPEN_EXISTING,
		    FILE_FLAG_OVERLAPPED, nullptr));
		DWORD mode = PIPE_READMODE_MESSAGE;
		return client && SetNamedPipeHandleState(client.get(), &mode, nullptr, nullptr)
		    && complete(accept) == ERROR_SUCCESS;
	}

	std::optional<Message> receive() const {
		PipeOperation read(server.get());
		if (!read.event()) return {};
		read.read();
		return complete(read) == ERROR_SUCCESS ? read.message() : std::nullopt;
	}

	DWORD send(const Message& message) const {
		PipeOperation write(server.get());
		if (!write.event()) return ERROR_NOT_ENOUGH_MEMORY;
		write.write(encode(message));
		return complete(write);
	}
};

std::atomic<FixturePipe*> offeredPipe = nullptr;
thread_local FixturePipe* workerPipe = nullptr;

Handle openFixturePipe(const Identity&) {
	workerPipe = offeredPipe.exchange(nullptr);
	return workerPipe ? std::move(workerPipe->client) : Handle {};
}

Handle verifyFixturePeer(HANDLE, const Identity&, Peer role) {
	HANDLE duplicate = nullptr;
	if (role != Peer::Helper || !workerPipe
	    || !DuplicateHandle(GetCurrentProcess(), workerPipe->peer.get(), GetCurrentProcess(),
	        &duplicate, SYNCHRONIZE, FALSE, 0))
		return {};
	return Handle(duplicate);
}

DWORD waitForFixturePipe(DWORD count, const HANDLE* handles, BOOL all, DWORD timeout) {
	if (workerPipe && workerPipe->pauseNextWait.exchange(false)) {
		SetEvent(workerPipe->paused.get());
		// Let the Worker's stop event release this wait if a test assertion fails.
		const HANDLE release[] {handles[0], workerPipe->resume.get()};
		const auto reason = WaitForMultipleObjects(DWORD(std::size(release)), release, FALSE, INFINITE);
		if (reason != WAIT_OBJECT_0 + 1) return reason;
	}
	return WaitForMultipleObjects(count, handles, all, timeout);
}

} // namespace
} // namespace qs::windows::elevated_helper

class ElevatedHelperPipeTest: public QObject {
	Q_OBJECT;
private slots:
	void localOverlappedTransport();
	void workerWaitsForMatchingReady_data();
	void workerWaitsForMatchingReady();
	void workerClearsPlacementsOnDisconnect();
	void refusesPlacementForMediumWindow();
};

void ElevatedHelperPipeTest::localOverlappedTransport() {
	const auto user = processIdentity(GetCurrentProcess());
	if (!allowedPeer(user, user, Peer::Shell)) QSKIP("This fixture needs a Medium-integrity shell token");
	const auto name = L"\\\\.\\pipe\\caelestia-fixture-" + std::to_wstring(GetCurrentProcessId())
	    + L"-" + std::to_wstring(GetTickCount64());
	// The fixture runs at Medium and must own its own pipe. The production
	// descriptor sets Administrators as owner on the High-IL server.
	const auto sddl = pipeSddl(user.sid).substr(4);
	PSECURITY_DESCRIPTOR raw = nullptr;
	QVERIFY(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &raw, nullptr));
	const auto free = [](void* value) { LocalFree(value); };
	std::unique_ptr<void, decltype(free)> descriptor(raw, free);
	SECURITY_ATTRIBUTES security {sizeof(security), descriptor.get(), FALSE};
	const auto serve = [&] {
		return fileHandle(CreateNamedPipeW(
		    name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
		    PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
		    1, MaxFrame * 2, MaxFrame * 2, 0, &security));
	};
	auto server = serve();
	QVERIFY(server);
	QVERIFY(!serve());
	PipeOperation receive(server.get());
	QVERIFY(receive.event());
	receive.accept();

	auto client = fileHandle(CreateFileW(
	    name.c_str(), PipeAccess, 0, nullptr, OPEN_EXISTING,
	    FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr));
	QVERIFY(client);
	DWORD mode = PIPE_READMODE_MESSAGE;
	QVERIFY(SetNamedPipeHandleState(client.get(), &mode, nullptr, nullptr));
	QCOMPARE(WaitForSingleObject(receive.event(), 3000), DWORD(WAIT_OBJECT_0));
	QCOMPARE(receive.finish(), DWORD(ERROR_SUCCESS));

	receive.read();
	PipeOperation send(client.get());
	QVERIFY(send.event());
	send.write(encode(Snapshot {23, true, {}}));
	QCOMPARE(WaitForSingleObject(send.event(), 3000), DWORD(WAIT_OBJECT_0));
	QCOMPARE(send.finish(), DWORD(ERROR_SUCCESS));
	QCOMPARE(WaitForSingleObject(receive.event(), 3000), DWORD(WAIT_OBJECT_0));
	QCOMPARE(receive.finish(), DWORD(ERROR_SUCCESS));
	QVERIFY(receive.message());
	QCOMPARE(std::get<Snapshot>(*receive.message()).serial, uint32_t(23));
	// The transport works, but a same-user fixture is not the sibling qs.exe.
	QVERIFY(!verifyPeer(server.get(), user, Peer::Shell));
	QVERIFY(!verifyPeer(client.get(), user, Peer::Helper));

	receive.read();
	client.reset();
	QCOMPARE(WaitForSingleObject(receive.event(), 3000), DWORD(WAIT_OBJECT_0));
	QCOMPARE(receive.finish(), DWORD(ERROR_BROKEN_PIPE));
}

void ElevatedHelperPipeTest::workerWaitsForMatchingReady_data() {
	QTest::addColumn<bool>("matching");
	QTest::newRow("matching") << true;
	QTest::newRow("wrong-serial") << false;
}

void ElevatedHelperPipeTest::workerWaitsForMatchingReady() {
	QFETCH(bool, matching);
	const auto user = processIdentity(GetCurrentProcess());
	if (!allowedPeer(user, user, Peer::Shell)) QSKIP("This fixture needs a Medium-integrity shell token");
	FixturePipe fixture;
	QVERIFY(fixture.open());
	const std::unique_ptr<Client> client(Client::instance());
	const auto reset = qScopeGuard([] { offeredPipe.store(nullptr); });
	constexpr uint32_t serial = 17;
	client->publish(Snapshot {.serial = serial, .bindings = {}});
	offeredPipe.store(&fixture);

	PipeOperation receive(fixture.server.get()), send(fixture.server.get());
	QVERIFY(receive.event() && send.event());
	receive.read();
	QCOMPARE(complete(receive), DWORD(ERROR_SUCCESS));
	const auto initial = receive.message();
	QVERIFY(initial && std::holds_alternative<Snapshot>(*initial));
	QCOMPARE(std::get<Snapshot>(*initial).serial, serial);
	QVERIFY(!relayConnected());
	QVERIFY(!client->connected());

	send.write(encode(Ready {matching ? serial : serial + 1}));
	QCOMPARE(complete(send), DWORD(ERROR_SUCCESS));
	if (matching) {
		QTRY_VERIFY(client->connected());
		QVERIFY(relayConnected());
	} else {
		receive.read();
		QCOMPARE(complete(receive), DWORD(ERROR_BROKEN_PIPE));
		QVERIFY(!relayConnected());
		QVERIFY(!client->connected());
	}
}

void ElevatedHelperPipeTest::workerClearsPlacementsOnDisconnect() {
	const auto user = processIdentity(GetCurrentProcess());
	if (!allowedPeer(user, user, Peer::Shell)) QSKIP("This fixture needs a Medium-integrity shell token");
	FixturePipe first, replacement;
	QVERIFY(first.open() && replacement.open());
	auto* hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 1, 1,
	    HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
	QVERIFY(hwnd);
	const auto destroy = qScopeGuard([hwnd] { DestroyWindow(hwnd); });
	std::array<std::vector<DWORD>, 3> results;
	const std::unique_ptr<Client> client(Client::instance());
	const auto reset = qScopeGuard([] { offeredPipe.store(nullptr); });
	client->publish(Snapshot {.serial = 17, .bindings = {}});
	offeredPipe.store(&first);

	const auto initial = first.receive();
	QVERIFY(initial && std::holds_alternative<Snapshot>(*initial));
	QCOMPARE(std::get<Snapshot>(*initial).serial, uint32_t(17));
	QCOMPARE(first.send(Ready {17}), DWORD(ERROR_SUCCESS));
	QTRY_VERIFY(client->connected());
	const auto place = [&](int index) {
		return client->place(hwnd, {index, 0, 10, 10}, Geometry::Raw,
		    [&, index](DWORD error) { results[index].push_back(error); });
	};
	QVERIFY(place(0));
	const auto inFlight = first.receive();
	QVERIFY(inFlight && std::holds_alternative<Place>(*inFlight));
	QCOMPARE(std::get<Place>(*inFlight).rect.x, 0);
	QVERIFY(results[0].empty());

	// Pause the Worker immediately before its wait so the second placement
	// is still queued when the peer process exits.
	first.pauseNextWait.store(true);
	client->publish(Snapshot {.serial = 18, .bindings = {}});
	QCOMPARE(WaitForSingleObject(first.paused.get(), HandshakeMs), DWORD(WAIT_OBJECT_0));
	QVERIFY(place(1));
	QVERIFY(SetEvent(first.peer.get()));
	QVERIFY(SetEvent(first.resume.get()));
	QTRY_VERIFY(!client->connected());
	QVERIFY(!relayConnected());
	QCOMPARE(results[0], std::vector<DWORD> {ERROR_BROKEN_PIPE});
	QCOMPARE(results[1], std::vector<DWORD> {ERROR_BROKEN_PIPE});
	QVERIFY(!place(2));

	offeredPipe.store(&replacement);
	const auto next = replacement.receive();
	QVERIFY(next && std::holds_alternative<Snapshot>(*next));
	QCOMPARE(std::get<Snapshot>(*next).serial, uint32_t(18));
	QCOMPARE(replacement.send(Ready {18}), DWORD(ERROR_SUCCESS));
	QTRY_VERIFY(client->connected());
	QVERIFY(place(2));
	const auto fresh = replacement.receive();
	QVERIFY(fresh && std::holds_alternative<Place>(*fresh));
	QCOMPARE(std::get<Place>(*fresh).rect.x, 2);
	// The old callback must be gone, not just called with a disconnect error.
	QCOMPARE(replacement.send(Placed {std::get<Place>(*inFlight).id, ERROR_SUCCESS}), DWORD(ERROR_SUCCESS));
	QCOMPARE(replacement.send(Placed {std::get<Place>(*fresh).id, ERROR_SUCCESS}), DWORD(ERROR_SUCCESS));
	QTRY_COMPARE(results[2], std::vector<DWORD> {ERROR_SUCCESS});
	QCOMPARE(results[0], std::vector<DWORD> {ERROR_BROKEN_PIPE});
	QCOMPARE(results[1], std::vector<DWORD> {ERROR_BROKEN_PIPE});
}

void ElevatedHelperPipeTest::refusesPlacementForMediumWindow() {
	const auto user = processIdentity(GetCurrentProcess());
	if (!allowedPeer(user, user, Peer::Shell)) QSKIP("This fixture needs a Medium-integrity shell token");
	QVERIFY(onInputDesktop());

	const auto previousDpi = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	QVERIFY(previousDpi);
	const auto restoreDpi = qScopeGuard([previousDpi] { SetThreadDpiAwarenessContext(previousDpi); });
	const Rect target {GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN), 8, 8};
	// Win32 must see a visible top-level window, but keep it off-screen and
	// prevent it from activating or appearing on the taskbar.
	auto* hwnd = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"STATIC", L"",
	    WS_POPUP | WS_VISIBLE, target.x - 32, target.y - 32, 8, 8,
	    nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
	QVERIFY(hwnd);
	const auto destroy = qScopeGuard([hwnd] { DestroyWindow(hwnd); });
	QCOMPARE(GetAncestor(hwnd, GA_ROOT), hwnd);
	QVERIFY(IsWindowVisible(hwnd));
	DWORD cloaked = 0;
	QVERIFY(SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))));
	QCOMPARE(cloaked, DWORD(0));
	DWORD pid = 0;
	QVERIFY(GetWindowThreadProcessId(hwnd, &pid));
	QCOMPARE(pid, GetCurrentProcessId());
	RECT before {}, after {};
	QVERIFY(GetWindowRect(hwnd, &before));
	QVERIFY(before.left != target.x);
	QCOMPARE(placeWindow({1, pid, reinterpret_cast<uintptr_t>(hwnd), target, Geometry::Raw}, user),
	    DWORD(ERROR_ACCESS_DENIED));
	QVERIFY(GetWindowRect(hwnd, &after));
	QVERIFY(EqualRect(&before, &after));
}

QTEST_GUILESS_MAIN(ElevatedHelperPipeTest)
#include "elevated_helper_pipe_test.moc"
