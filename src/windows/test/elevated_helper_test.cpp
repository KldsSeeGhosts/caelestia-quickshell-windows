#include <limits>

#include <QtTest>

#include "elevated_helper/client_session.hpp"
#include "elevated_helper/native.hpp"
#include "elevated_helper/relay.hpp"

#include <sddl.h>

using namespace qs::windows::elevated_helper;

namespace {

Snapshot sample(bool native = false) {
	Snapshot snapshot {.serial = 17, .nativeSuperTap = native,
	                   .bindings = {{7, Kind::Combo, Super, 'X', true}, {9, Kind::Combo, Ctrl, 'J', false}}};
	if (!native) snapshot.bindings.push_back({1, Kind::Tap, Super, 0, false});
	return snapshot;
}

struct Keyboard {
	Relay relay;
	Snapshot snapshot = sample();
	std::vector<Trigger> events;
	int masks = 0;
	int replays = 0;
	bool replaySucceeds = true;

	bool key(uint8_t key, uint8_t mods = 0, bool up = false, bool high = true, uint32_t time = 1) {
		return relay.handle(snapshot, {key, mods, up, false, high, time},
		    [&](Trigger event) { events.push_back(event); return true; },
		    [&] { ++replays; return replaySucceeds; }, [&] { ++masks; });
	}
};

} // namespace

class ElevatedHelperTest: public QObject {
	Q_OBJECT;
private slots:
	void frameRoundTrips();
	void rejectsMalformedAndOversize();
	void validatesBindingPolicy();
	void strictAclAndSessionIdentity();
	void relaysOnlyElevatedForeground();
	void nativeStartAndMaskedTap();
	void validatesPlacement();
	void disconnectAndReconnectDoNotReplayRequests();
};

void ElevatedHelperTest::frameRoundTrips() {
	auto snapshot = sample();
	auto result = decode(encode(snapshot));
	QVERIFY(result);
	const auto& copy = std::get<Snapshot>(*result);
	QCOMPARE(copy.serial, snapshot.serial);
	QCOMPARE(copy.bindings.size(), snapshot.bindings.size());
	QCOMPARE(copy.bindings[0].key, 'X');
	QCOMPARE(copy.bindings[0].repeat, true);
	QCOMPARE(copy.bindings[2].kind, Kind::Tap);

	Place request {4, 999, 0x76543210ab, {-1400, 0, 1000, 900}, Geometry::Frame, Show::RestoreNoActivate};
	result = decode(encode(request));
	QVERIFY(result);
	const auto& place = std::get<Place>(*result);
	QCOMPARE(place.id, request.id);
	QCOMPARE(place.pid, request.pid);
	QCOMPARE(place.hwnd, request.hwnd);
	QCOMPARE(place.rect.x, -1400);
	QCOMPARE(place.show, Show::RestoreNoActivate);
	result = decode(encode(Placed {4, ERROR_ACCESS_DENIED}));
	QVERIFY(result);
	QCOMPARE(std::get<Placed>(*result).error, DWORD(ERROR_ACCESS_DENIED));
}

void ElevatedHelperTest::rejectsMalformedAndOversize() {
	auto frame = encode(sample());
	for (size_t size = 0; size < frame.size(); ++size)
		QVERIFY(!decode(std::span(frame).first(size)));
	auto bad = frame;
	bad.resize(MaxFrame + 1);
	QVERIFY(!decode(bad));
	for (size_t offset: {0, 4, 5, 6, 12, 13, 14, 20, 21, 23}) {
		bad = frame;
		bad[offset] = 0xfe;
		QVERIFY2(!decode(bad), qPrintable(QString::number(offset)));
	}
	auto invalid = sample();
	invalid.bindings.push_back(invalid.bindings.front());
	QVERIFY(!valid(invalid));
	invalid = sample();
	invalid.bindings.push_back({8, Kind::Combo, Super, 'X', false});
	QVERIFY(!valid(invalid));
	invalid = sample();
	invalid.bindings[0] = {7, Kind::Combo, Ctrl | Alt, VK_DELETE, false};
	QVERIFY(!valid(invalid));
	invalid = sample();
	invalid.nativeSuperTap = true;
	QVERIFY(!valid(invalid));
	invalid.bindings.resize(MaxBindings + 1);
	QVERIFY(encode(invalid).empty());
	bad = encode(Trigger {17, 7, Phase::Press});
	bad.back() = 255;
	QVERIFY(!decode(bad));
	bad = encode(Place {1, 2, 3, {0, 0, 5, 5}, Geometry::Raw});
	bad.back() = SW_HIDE + 2;
	QVERIFY(!decode(bad));
	QVERIFY(!decode(encode(Place {1, 0, 3, {0, 0, 5, 5}, Geometry::Raw})));
	QVERIFY(!decode(encode(Place {1, 2, 3, {0, 0, -5, 5}, Geometry::Raw})));
}

void ElevatedHelperTest::validatesBindingPolicy() {
	struct Chord { uint8_t mods; uint8_t vk; };
	const auto check = [](Chord chord, bool allowed) {
		Snapshot snapshot {.bindings = {{1, Kind::Combo, Ctrl, 'J', false}}};
		auto wire = encode(snapshot);
		// Change the binding on the wire so a denial must come from decode(),
		// even when the sender does not use our encoder.
		wire[wire.size() - 3] = chord.mods;
		wire[wire.size() - 2] = chord.vk;
		snapshot.bindings[0].mods = chord.mods;
		snapshot.bindings[0].key = chord.vk;
		const auto context = QString("mods %1, vk 0x%2").arg(chord.mods).arg(chord.vk, 0, 16);
		QVERIFY2(valid(snapshot) == allowed, qPrintable(context));
		QVERIFY2(bool(decode(wire)) == allowed, qPrintable(context));
	};
	for (uint8_t mods: {0, int(Shift)}) {
		for (uint8_t vk: {'A', 'Z', '1', char(VK_SPACE)}) check({mods, vk}, false);
		check({mods, VK_OEM_PLUS}, false);
		check({mods, VK_NUMPAD0}, false);
		check({mods, VK_F12}, false);
		for (uint8_t vk = VK_F13; vk <= VK_F24; ++vk) check({mods, vk}, true);
		for (uint8_t vk = VK_VOLUME_MUTE; vk <= VK_MEDIA_PLAY_PAUSE; ++vk) check({mods, vk}, true);
	}
	for (uint8_t mods: {Ctrl, Alt, Super}) check({mods, 'J'}, true);
	check({Ctrl | Alt, 'J'}, true);
	QVERIFY(valid(Snapshot {.bindings = {{1, Kind::Tap, Super, 0, false}}}));

	const Chord reserved[] {
	    {Ctrl | Alt, VK_DELETE}, {Ctrl, VK_SPACE}, {Ctrl | Shift, VK_ESCAPE},
	    {Alt, VK_TAB}, {Alt, VK_ESCAPE}, {Alt, VK_F4}, {Alt | Shift, VK_SNAPSHOT},
	    {Super, 'L'}, {Super, 'U'}, {Super, 'H'}, {Super, VK_SPACE}, {Super, VK_RETURN},
	    {Super, VK_ESCAPE}, {Super, VK_ADD}, {Super, VK_SUBTRACT},
	    {Super, VK_OEM_PLUS}, {Super, VK_OEM_MINUS},
	    {Super | Ctrl, 'C'}, {Super | Ctrl, 'O'}, {Super | Ctrl, 'N'}, {Super | Ctrl, 'S'},
	    {Super | Ctrl | Shift, 'B'},
	    {0, VK_CONTROL}, {0, VK_MENU}, {0, VK_SHIFT}, {0, VK_LWIN}, {0, VK_RWIN},
	    {0, VK_LSHIFT}, {0, VK_RSHIFT}, {0, VK_LCONTROL}, {0, VK_RCONTROL},
	    {0, VK_LMENU}, {0, VK_RMENU}, {0, VK_CAPITAL}, {0, VK_NUMLOCK}, {0, VK_SCROLL},
	    {0, VK_KANA}, {0, VK_IME_ON}, {0, VK_JUNJA}, {0, VK_FINAL}, {0, VK_HANJA}, {0, VK_IME_OFF},
	    {0, VK_CONVERT}, {0, VK_NONCONVERT}, {0, VK_ACCEPT}, {0, VK_MODECHANGE},
	    {0, VK_PROCESSKEY}, {0, VK_PACKET},
	};
	for (const auto [required, vk]: reserved)
		for (uint8_t mods = 0; mods <= (Ctrl | Alt | Shift | Super); ++mods)
			if ((mods & required) == required
			    && !(vk == 'L' && required == Super && mods == (Super | Shift))) {
				check({mods, vk}, false);
			}
	check({Super | Shift, 'L'}, true);
}

void ElevatedHelperTest::strictAclAndSessionIdentity() {
	const Identity shell {L"S-1-5-21-1-2-3-1001", 2, SECURITY_MANDATORY_MEDIUM_RID, false};
	const Identity helper {shell.sid, shell.session, SECURITY_MANDATORY_HIGH_RID, true};
	auto remote = helper;
	QVERIFY(allowedPeer(shell, helper, Peer::Helper));
	QVERIFY(allowedPeer(helper, shell, Peer::Shell));
	QVERIFY(!allowedPeer(shell, shell, Peer::Helper));
	QVERIFY(!allowedPeer(helper, helper, Peer::Shell));
	remote.integrity = SECURITY_MANDATORY_MEDIUM_RID;
	QVERIFY(!allowedPeer(shell, remote, Peer::Helper));
	remote = helper;
	remote.integrity = SECURITY_MANDATORY_SYSTEM_RID;
	QVERIFY(!allowedPeer(shell, remote, Peer::Helper));
	remote = helper;
	remote.sid = L"S-1-5-21-1-2-3-1002";
	QVERIFY(!allowedPeer(shell, remote, Peer::Helper));
	QVERIFY(pipeName(remote) != pipeName(helper));
	remote = helper;
	remote.session = 3;
	QVERIFY(!allowedPeer(shell, remote, Peer::Helper));
	QVERIFY(pipeName(remote) != pipeName(helper));
	QVERIFY(pipeName(shell) == pipeName(helper));
	QVERIFY(pipeSddl(L"S-1-5-18)(A;;GA;;;WD").empty());
	QVERIFY(pipeSddl(L"BA").empty());

	PSECURITY_DESCRIPTOR raw = nullptr;
	QVERIFY(ConvertStringSecurityDescriptorToSecurityDescriptorW(
	    pipeSddl(shell.sid).c_str(), SDDL_REVISION_1, &raw, nullptr));
	const auto localFree = [](void* value) { LocalFree(value); };
	std::unique_ptr<void, decltype(localFree)> descriptor(raw, localFree);
	PACL dacl = nullptr;
	BOOL present = FALSE, defaulted = TRUE;
	QVERIFY(GetSecurityDescriptorDacl(raw, &present, &dacl, &defaulted));
	QVERIFY(present && dacl && !defaulted);
	QCOMPARE(dacl->AceCount, WORD(2));
	for (DWORD i = 0; i < dacl->AceCount; ++i) {
		void* value = nullptr;
		QVERIFY(GetAce(dacl, i, &value));
		const auto& ace = *static_cast<ACCESS_ALLOWED_ACE*>(value);
		QCOMPARE(ace.Header.AceType, ACCESS_ALLOWED_ACE_TYPE);
		QCOMPARE(ace.Mask, PipeAccess);
		LPWSTR sid = nullptr;
		QVERIFY(ConvertSidToStringSidW(const_cast<DWORD*>(&ace.SidStart), &sid));
		std::unique_ptr<void, decltype(localFree)> text(sid, localFree);
		QVERIFY(std::wstring_view(sid) == (i == 0 ? L"S-1-5-32-544" : shell.sid));
	}
	PACL sacl = nullptr;
	QVERIFY(GetSecurityDescriptorSacl(raw, &present, &sacl, &defaulted));
	QVERIFY(present && sacl && sacl->AceCount == 1);
	void* label = nullptr;
	QVERIFY(GetAce(sacl, 0, &label));
	QCOMPARE(static_cast<SYSTEM_MANDATORY_LABEL_ACE*>(label)->Mask, SYSTEM_MANDATORY_LABEL_NO_WRITE_UP);
}

void ElevatedHelperTest::relaysOnlyElevatedForeground() {
	Keyboard hook;
	QVERIFY(!hook.key('J', Ctrl, false, false));
	QVERIFY(!hook.key('J', Ctrl, true, false));
	QVERIFY(!hook.key(VK_LWIN, 0, false, false));
	QVERIFY(!hook.key(VK_LWIN, 0, true, false));
	QVERIFY(hook.events.empty());
	QCOMPARE(hook.replays, 0);

	QVERIFY(hook.key('J', Ctrl));
	QVERIFY(hook.key('J', Ctrl));
	QVERIFY(hook.key('J', Ctrl, true));
	QCOMPARE(hook.events.size(), size_t(2));
	QCOMPARE(hook.events[0].id, uint32_t(9));
	QCOMPARE(hook.events[0].phase, Phase::Press);
	QCOMPARE(hook.events[1].phase, Phase::Release);
	hook.events.clear();

	QVERIFY(!hook.key(VK_LWIN));
	QVERIFY(hook.key('X', Super));
	QVERIFY(hook.key('X', Super, false, true, 10));
	QCOMPARE(hook.events[1].phase, Phase::Repeat);
	// Leaving an elevated foreground cannot consume the Medium window's
	// next event, even if the High-IL foreground owned the original press.
	QVERIFY(hook.relay.reset());
	QVERIFY(!hook.key('X', Super, true, false));
	QVERIFY(!hook.key(VK_LWIN, 0, true, false));
	QCOMPARE(hook.replays, 0);
}

void ElevatedHelperTest::nativeStartAndMaskedTap() {
	Keyboard hook;
	hook.snapshot = sample(true);
	QVERIFY(!hook.key(VK_LWIN));
	QVERIFY(!hook.key(VK_LWIN, 0, true));
	QVERIFY(hook.events.empty());
	QCOMPARE(hook.replays, 0);

	// Native Start does not disable configured Windows-key chords.
	QVERIFY(!hook.key(VK_LWIN));
	QVERIFY(hook.key('X', Super));
	QVERIFY(hook.key('X', Super, true));
	QVERIFY(hook.key(VK_LWIN, 0, true));
	QCOMPARE(hook.replays, 1);
	QCOMPARE(hook.events.size(), size_t(2));
	hook.events.clear();

	hook.snapshot = sample();
	QVERIFY(!hook.key(VK_RWIN));
	QVERIFY(hook.key(VK_RWIN, 0, true));
	QCOMPARE(hook.replays, 2);
	QCOMPARE(hook.events[0].phase, Phase::Tap);
	hook.events.clear();

	QVERIFY(!hook.key(VK_RWIN));
	QVERIFY(hook.key(VK_RWIN, 0, true, true, TapTimeoutMs + 2));
	QVERIFY(hook.events.empty());
	hook.replaySucceeds = false;
	QVERIFY(!hook.key(VK_RWIN));
	QVERIFY(!hook.key(VK_RWIN, 0, true));
	QVERIFY(hook.events.empty());
}

void ElevatedHelperTest::validatesPlacement() {
	const Rect screen {-1920, -200, 3840, 1280};
	const Rect a {-1920, 0, 1920, 1080};
	const WindowFacts app {true, true, true, false, true, false};
	QVERIFY(allowedTarget(app, a, screen));
	// Invalid/child, hidden, foreign-desktop, shell/system, Medium and
	// cloaked targets each independently fail the policy.
	for (auto member: {&WindowFacts::topLevel, &WindowFacts::visible, &WindowFacts::onDesktop,
	                   &WindowFacts::excluded, &WindowFacts::elevatedUserWindow, &WindowFacts::cloaked})
	{
		auto invalid = app;
		invalid.*member = !(app.*member);
		QVERIFY(!allowedTarget(invalid, a, screen));
	}
	QVERIFY(!allowedTarget(app, {-1921, 0, 1920, 1080}, screen));
	QVERIFY(!allowedTarget(app, {0, 0, 1920, 1081}, screen));
	QVERIFY(!allowedTarget(app, {1, 0, std::numeric_limits<int32_t>::max(), 100}, screen));
	QVERIFY(!allowedTarget(app, {0, 0, 0, 100}, screen));
	QCOMPARE(placeWindow(Place {1, 1, 0, a, Geometry::Raw}, {}), DWORD(ERROR_INVALID_WINDOW_HANDLE));
}

void ElevatedHelperTest::disconnectAndReconnectDoNotReplayRequests() {
	ClientSession connection;
	QVERIFY(!connection.canPlace(0));
	connection.begin(17);
	const auto first = connection.generation();
	QVERIFY(!connection.receive(Trigger {17, 7, Phase::Press}));
	QVERIFY(!connection.receive(Ready {16}));
	QVERIFY(!connection.canPlace(first));
	QVERIFY(connection.receive(Ready {17}));
	QVERIFY(connection.canPlace(first));
	QVERIFY(connection.receive(Trigger {17, 7, Phase::Press}));
	QVERIFY(connection.receive(Reset {17}));
	QVERIFY(!connection.receive(sample()));
	QVERIFY(!connection.receive(Place {1, 2, 3, {}, Geometry::Frame}));
	connection.disconnect();
	QVERIFY(!connection.canPlace(first));

	Keyboard hook;
	QVERIFY(!hook.key('J', Ctrl, false, false)); // The Medium hook still owns this key.
	connection.begin(18);
	QVERIFY(!connection.receive(Ready {17}));
	QVERIFY(connection.receive(Ready {18}));
	QVERIFY(connection.canPlace(connection.generation()));
	QVERIFY(!connection.canPlace(first));
}

QTEST_APPLESS_MAIN(ElevatedHelperTest)
#include "elevated_helper_test.moc"
