#include <atomic>

#include <QtTest>
#include <qscopeguard.h>

#include "elevated_helper/client.hpp"
#include "elevated_helper/pipe_io.hpp"

#include <sddl.h>

namespace qs::windows::elevated_helper {
namespace {
Handle openFixturePipe(const Identity&);
Handle verifyFixturePeer(HANDLE, const Identity&, Peer);
}
} // namespace qs::windows::elevated_helper

// Run the actual Worker over a private pipe. Only its discovery and peer
// authentication are replaced, so the fixture never connects to a live helper.
#define openPipe openFixturePipe
#define verifyPeer verifyFixturePeer
#include "../elevated_helper/client.cpp"
#undef openPipe
#undef verifyPeer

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

	bool open() {
		static unsigned sequence = 0;
		const auto name = L"\\\\.\\pipe\\caelestia-worker-fixture-" + std::to_wstring(GetCurrentProcessId())
		    + L"-" + std::to_wstring(++sequence);
		server = fileHandle(CreateNamedPipeW(name.c_str(),
		    PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
		    PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
		    1, MaxFrame * 2, MaxFrame * 2, 0, nullptr));
		if (!server || !peer) return false;
		PipeOperation accept(server.get());
		if (!accept.event()) return false;
		accept.accept();
		client = fileHandle(CreateFileW(name.c_str(), PipeAccess, 0, nullptr, OPEN_EXISTING,
		    FILE_FLAG_OVERLAPPED, nullptr));
		DWORD mode = PIPE_READMODE_MESSAGE;
		return client && SetNamedPipeHandleState(client.get(), &mode, nullptr, nullptr)
		    && complete(accept) == ERROR_SUCCESS;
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

} // namespace
} // namespace qs::windows::elevated_helper

class ElevatedHelperPipeTest: public QObject {
	Q_OBJECT;
private slots:
	void localOverlappedTransport();
	void workerWaitsForMatchingReady_data();
	void workerWaitsForMatchingReady();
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

QTEST_GUILESS_MAIN(ElevatedHelperPipeTest)
#include "elevated_helper_pipe_test.moc"
