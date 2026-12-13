#include <functional>

#include <qcoreapplication.h>
#include <qjsondocument.h>
#include <qqmlcomponent.h>
#include <qqmlcontext.h>
#include <qscopeguard.h>
#include <qsignalspy.h>
#include <qtemporarydir.h>
#include <qtest.h>

// The fixture opens HotkeyManager's private members before anything else
// includes hotkeys.hpp; hotkeys.cpp brings in hotkey_defaults.hpp.
#include "hotkeys_routing_fixture.hpp"
#include "../elevated_helper/binding_policy.hpp"
#include "../keyboard_hook.hpp"

using qs::windows::hotkeys::HookTrigger;
using qs::windows::hotkeys::ModAlt;
using qs::windows::hotkeys::ModCtrl;
using qs::windows::hotkeys::ModShift;
using qs::windows::hotkeys::ModSuper;
using qs::windows::hotkeys::planModifierRelease;
using qs::windows::hotkeys::resolveTriggerMechanism;
using qs::windows::hotkeys::shouldRegisterHotkey;
using qs::windows::hotkeys::supervisorOwnsChord;
using qs::windows::hotkeys::swallowModifierRelease;

namespace hotkey_fixture {
bool trackedKeyDown = false;
}

bool qs::windows::hotkeys::KeyboardHook::anyTrackedKeyDown() { return hotkey_fixture::trackedKeyDown; }

class RoutingShortcut: public QObject {
	Q_OBJECT;
	Q_PROPERTY(QString name MEMBER shortcutName NOTIFY nameChanged);

public:
	explicit RoutingShortcut(const QString& name) {
		this->setProperty("appid", "quickshell");
		this->setProperty("name", name);
	}
	int presses = 0;
	int releases = 0;
	std::optional<qs::windows::ActivationSource> source;
	QString shortcutName;

signals:
	void nameChanged();
	void receivedPress();

public slots:
	void pressed() {
		this->presses++;
		this->source = qs::windows::currentActivationSource();
		emit this->receivedPress();
	}
	void released() { this->releases++; }
};

static QVariantMap policyEntry(
    const QString& keys, const QString& name, bool onRelease = false
) {
	return {{"keys", keys}, {"action", "global"}, {"name", name}, {"onRelease", onRelease}};
}

static QVariantMap registeredPolicyEntry(const QString& keys, const QString& name) {
	auto entry = policyEntry(keys, name);
	entry.insert("register", true);
	return entry;
}

static QVariantMap tilingEntry(const QString& keys, const QString& dispatch) {
	return {{"keys", keys}, {"action", "dispatch"}, {"dispatch", dispatch}, {"surface", "tiling"}};
}

static QStringList* capturedLogSink = nullptr;

static void captureLogMessage(QtMsgType, const QMessageLogContext&, const QString& message) {
	if (capturedLogSink != nullptr) capturedLogSink->append(message);
}

static QList<QPair<QString, QString>> allTilingPresets() {
	return {
	    {"Super+BracketLeft", "movefocus l"},
	    {"Super+BracketRight", "movefocus r"},
	    {"Super+Shift+BracketLeft", "movewindow l"},
	    {"Super+Shift+BracketRight", "movewindow r"},
	    {"Ctrl+Super+BracketLeft", "layoutmsg movewindowto l"},
	    {"Ctrl+Super+BracketRight", "layoutmsg movewindowto r"},
	    {"Super+Backslash", "layoutmsg promote"},
	    {"Super+Apostrophe", "layoutmsg center"},
	    {"Super+Alt+BracketRight", "layoutmsg colresize +conf"},
	    {"Super+Alt+Backslash", "fullscreen 1"},
	};
}

class HotkeysRoutingTest: public QObject {
	Q_OBJECT;

private slots:
	void taskbarSwitchControlsRegistrationAndEmptyMapOwnership() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		manager->unregisterAll();
		hotkey_fixture::registerChords = true;
		manager->parse(
		    R"({"binds":[
			{"keys":"Super+B","register":true,"action":"global","name":"taskbar"}
		]})",
		    "fixture"
		);
		manager->registerAll();
		QCOMPARE(manager->triggers.size(), 1);
		QCOMPARE(
		    manager->triggers.at(0).mechanism,
		    taskbarShortcutFilterEnabled() ? Bind::Mechanism::Hotkey : Bind::Mechanism::Hook
		);
		QVERIFY(hotkey_fixture::running);
		manager->unregisterAll();
		manager->binds.clear();
		manager->registerAll();
		QCOMPARE(hotkey_fixture::running, taskbarShortcutFilterEnabled());
	}

	void execBindParsesElevationAndIdentity() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		manager->parse(R"({"binds":[
			{"keys":"Super+Return","action":"exec","id":"terminal","command":"wt.exe","elevate":true}
		]})", "fixture");
		QCOMPARE(manager->binds.size(), 1);
		QCOMPARE(manager->binds.first().action, Bind::Action::Exec);
		QCOMPARE(manager->binds.first().name, "terminal");
		QVERIFY(manager->binds.first().elevate);
	}

	void indeterminateExecDoesNotTryNextAlternative() {
		using qs::windows::hotkeys::shouldTryNextAlternative;
		using qs::windows::process::LaunchStatus;
		QVERIFY(shouldTryNextAlternative(LaunchStatus::Failed));
		QVERIFY(!shouldTryNextAlternative(LaunchStatus::Indeterminate));
		QVERIFY(!shouldTryNextAlternative(LaunchStatus::Started));
		QVERIFY(!shouldTryNextAlternative(LaunchStatus::Cancelled));
	}

	void backendFilterAllowsRegisteredBindsToWin() {
		for (int mods = 0; mods < 16; mods++) {
			for (int vk = 0; vk < 256; vk++) {
				if (!supervisorOwnsChord(mods, vk)) continue;
				QVERIFY(!shouldRegisterHotkey(HookTrigger::Combo, mods, vk, true, false));
				QVERIFY(shouldRegisterHotkey(HookTrigger::Combo, mods, vk, true, true));
				QVERIFY(!shouldRegisterHotkey(HookTrigger::Combo, mods, vk, false, true));
			}
		}
	}

	void cleanup() {
		auto* manager = qs::windows::hotkeys::HotkeyManager::instance();
		manager->unregisterAll();
		manager->resetPolicy();
		manager->binds.clear();
		manager->shortcuts.clear();
		// Reset the fake hook between cases. With the taskbar policy enabled,
		// an empty map intentionally keeps the production hook running.
		manager->hookRequested = false;
		manager->gateActive = false;
		manager->inputSettle.cancel();
		qs::windows::hotkeys::KeyboardHook::stop();
		hotkey_fixture::registerChords = false;
		hotkey_fixture::canStart = true;
		hotkey_fixture::generation = 1;
		hotkey_fixture::trackedKeyDown = false;
	}

	void qmlPolicyRoutesOnlyAvailableShortcuts() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		Hotkeys hotkeys(nullptr);
		QQmlEngine engine;
		engine.rootContext()->setContextProperty("hotkeys", &hotkeys);
		QQmlComponent component(&engine);
		component.setData(R"(
			import QtQml
			QtObject {
				readonly property bool oneArgument: hotkeys.setPolicyBinds([
					{ keys: "Ctrl+Escape", action: "global", name: "start" },
					{ keys: "Super+S", action: "global", name: "search", description: "Search" },
					{ keys: "Super+Q", action: "global", name: "search" },
					{ keys: "Super+A", action: "global", name: "quickSettings", surface: "quickSettings" },
					{ keys: "Super+W", action: "global", name: "caelestia:surfaceOff", surface: "widgets" },
					{ keys: "Super+X", action: "global", name: "powerMenu", onRelease: true }
				])
				function applyBoth(): bool {
					return hotkeys.setPolicyBinds([], ["Super", {keys: "Super+N", surface: "notifications"}])
				}
			}
		)", QUrl());
		QVERIFY2(component.isReady(), qPrintable(component.errorString()));
		const auto instance = std::unique_ptr<QObject>(component.create());
		QVERIFY2(instance != nullptr, qPrintable(component.errorString()));
		QVERIFY(instance->property("oneArgument").toBool());
		QCOMPARE(hotkeys.loadedBinds().size(), 0);
		QCOMPARE(hotkeys.binds().size(), 6);
		QCOMPARE(hotkey_fixture::snapshot->triggers.size(), size_t(1));
		QVERIFY(hotkey_fixture::snapshot->nativeSuperTap);
		QCOMPARE(hotkey_fixture::snapshot->triggers.front().combo, (KeyCombo {.mods = ModSuper, .vk = 'W'}));
		// surfaceOff is neither a shortcut dispatch nor a missing target.
		RoutingShortcut off("surfaceOff");
		off.setProperty("appid", "caelestia");
		hotkeys.registerShortcut(&off);
		manager->onHookEvent(HookPressed, 0, manager->serial);
		manager->onHookEvent(HookReleased, 0, manager->serial);
		QCOMPARE(off.presses, 0);
		QCOMPARE(off.releases, 0);
		QVERIFY(manager->pressedGlobals.isEmpty());

		RoutingShortcut start("start"), search("search"), settings("quickSettings"), power("powerMenu");
		for (auto* shortcut: {&start, &search, &settings, &power}) hotkeys.registerShortcut(shortcut);
		QCOMPARE(hotkey_fixture::snapshot->triggers.size(), size_t(6));
		QCOMPARE(hotkey_fixture::snapshot->triggers.front().combo, (KeyCombo {.mods = ModCtrl, .vk = VK_ESCAPE}));
		const auto serial = manager->serial;
		manager->onHookEvent(HookPressed, 0, serial);
		QCOMPARE(start.presses, 1);
		manager->onHookEvent(HookReleased, 5, serial);
		QCOMPARE(power.presses, 1);
		QCOMPARE(power.releases, 1);

		bool applied = false;
		QVERIFY(QMetaObject::invokeMethod(instance.get(), "applyBoth", Q_RETURN_ARG(bool, applied)));
		QVERIFY(applied);
		QCOMPARE(manager->policyReleases.size(), 2);
		QVERIFY(manager->triggers.isEmpty());
		QCOMPARE(start.releases, 1);
		manager->onHookEvent(HookPressed, 0, serial);
		QCOMPARE(start.presses, 1); // A queued event from the removed policy.
	}

	void policyReleaseRestoresOnlyShippedChords() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		QTemporaryDir root;
		QVERIFY(root.isValid());
		const auto originalOverride = qgetenv("CAELESTIA_WINDOWS_KEYBINDS");
		const auto revert = qScopeGuard([&] {
			if (originalOverride.isNull()) qunsetenv("CAELESTIA_WINDOWS_KEYBINDS");
			else qputenv("CAELESTIA_WINDOWS_KEYBINDS", originalOverride);
			manager->watcher.removePaths(manager->watcher.files() + manager->watcher.directories());
			manager->reloadTimer.stop();
			manager->shellDir.clear();
			manager->loaded = manager->parsed = false;
		});
		QVERIFY(QDir(root.path()).mkpath("defaults/windows"));
		QFile defaults(root.filePath("defaults/windows/keybinds.json"));
		const auto shipped = QByteArray(R"({"binds":[
			{"keys":"Super","action":"global","name":"caelestia:launcher","surface":"start","onRelease":true},
			{"keys":"Super+N","action":"global","name":"caelestia:notifications","surface":"notifications"},
			{"keys":"Super+A","action":"global","name":"caelestia:dashboard"},
			{"keys":"Super+S","action":"global","name":"caelestia:search","since":"test"}
		]})");
		QVERIFY(defaults.open(QIODevice::WriteOnly));
		QCOMPARE(defaults.write(shipped), shipped.size());
		defaults.close();

		QFile user(root.filePath("keybinds.json"));
		auto custom = QByteArray(R"({"extends":"defaults","binds":[
			{"base":"global:caelestia:dashboard","keys":"Win+A"},
			{"keys":"Win+X","action":"global","name":"my-power"}
		]})");
		QVERIFY(user.open(QIODevice::WriteOnly));
		QCOMPARE(user.write(custom), custom.size());
		user.close();
		QVERIFY(qputenv("CAELESTIA_WINDOWS_KEYBINDS", user.fileName().toLocal8Bit()));
		manager->setShellDir(root.path());
		QCOMPARE(manager->triggers.size(), 5);

		const QVariantList releases {
		    "Super",
		    QVariantMap {{"keys", "Win+N"}, {"identity", "global:caelestia:notifications"}, {"surface", "notifications"}},
		    "Super+A",
		    "Super+X",
		};
		const QVariantList binds {
		    policyEntry("Super+A", "caelestia:surfaceOff"),
		    policyEntry("Super+X", "caelestia:surfaceOff"),
		};
		QVERIFY(manager->setPolicyBinds(binds, releases));
		QCOMPARE(manager->triggers.size(), 3);
		QVERIFY(hotkey_fixture::snapshot->nativeSuperTap);
		const auto hasChord = [&](KeyCombo combo) {
			return std::ranges::any_of(manager->triggers, [&](const auto& trigger) { return trigger.combo == combo; });
		};
		QVERIFY(!hasChord({.lone = ModSuper}));
		QVERIFY(!hasChord({.mods = ModSuper, .vk = 'N'}));
		QVERIFY(hasChord({.mods = ModSuper, .vk = 'A'}));
		QVERIFY(hasChord({.mods = ModSuper, .vk = 'X'}));
		for (const auto& trigger: manager->triggers) {
			QVERIFY(!manager->binds.at(trigger.binds.first()).policy);
		}

		QVERIFY(manager->setPolicyBinds(binds, {
		    QVariantMap {{"keys", "Super+N"}, {"identity", "global:caelestia:wrong"}},
		    QVariantMap {{"keys", "Super+N"}, {"surface", "wrong"}},
		}));
		QCOMPARE(manager->triggers.size(), 5);
		QVERIFY(!hotkey_fixture::snapshot->nativeSuperTap);
		QVERIFY(manager->setPolicyBinds(binds, releases));
		manager->clearPolicyBinds();
		QCOMPARE(manager->triggers.size(), 5);
		QVERIFY(manager->setPolicyBinds(binds, releases));
		manager->reload();
		QCOMPARE(manager->triggers.size(), 5);
		QCOMPARE(manager->binds.size(), 5);
		QVERIFY(user.open(QIODevice::ReadOnly));
		QCOMPARE(user.readAll(), custom);
		QVERIFY(defaults.open(QIODevice::ReadOnly));
		QCOMPARE(defaults.readAll(), shipped);

		// The normal profile format also gets new shipped defaults via
		// mergeDefaults. Releases must distinguish them from explicit binds.
		user.close();
		custom = R"({"binds":[{"keys":"Super+N","action":"global","name":"caelestia:notifications"}]})";
		QVERIFY(user.open(QIODevice::WriteOnly | QIODevice::Truncate));
		QCOMPARE(user.write(custom), custom.size());
		user.close();
		manager->reload();
		QCOMPARE(manager->triggers.size(), 2);
		QVERIFY(manager->setPolicyBinds({}, {"Super+N", "Super+S"}));
		QCOMPARE(manager->triggers.size(), 1);
		QVERIFY(hasChord({.mods = ModSuper, .vk = 'N'}));
	}

	void seededProductionDefaultsExposeIdentityAndAllowPolicyReleaseReclaim() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		Hotkeys hotkeys(nullptr);
		QTemporaryDir root;
		QVERIFY(root.isValid());
		const auto originalOverride = qgetenv("CAELESTIA_WINDOWS_KEYBINDS");
		const auto originalConfigDir = qgetenv("CAELESTIA_CONFIG_DIR");
		const auto revert = qScopeGuard([&] {
			if (originalOverride.isNull()) qunsetenv("CAELESTIA_WINDOWS_KEYBINDS");
			else qputenv("CAELESTIA_WINDOWS_KEYBINDS", originalOverride);
			if (originalConfigDir.isNull()) qunsetenv("CAELESTIA_CONFIG_DIR");
			else qputenv("CAELESTIA_CONFIG_DIR", originalConfigDir);
			manager->watcher.removePaths(manager->watcher.files() + manager->watcher.directories());
			manager->reloadTimer.stop();
			manager->shellDir.clear();
			manager->userFile.clear();
			manager->configFile.clear();
			manager->mConfigPath.clear();
			manager->loadedData.clear();
			manager->loadedDefaultIds.clear();
			manager->loaded = manager->parsed = false;
		});

		QVERIFY(QDir(root.path()).mkpath("defaults/windows"));
		QVERIFY(QDir(root.path()).mkpath("config"));
		const auto shipped = QByteArray(R"({
			"userFile": "caelestia/windows/keybinds.json",
			"configFile": "keybinds.json",
			"binds": [
				{"keys":"Super","action":"global","name":"caelestia:launcher","surface":"start","onRelease":true},
				{"keys":"Super+N","action":"global","name":"caelestia:notifications","surface":"notifications"},
				{"keys":"Super+A","action":"global","name":"caelestia:dashboard"},
				{"keys":"Super+S","action":"global","name":"caelestia:search","since":"1"},
				{"keys":"Super+Return","action":"exec","id":"terminal","command":"wt.exe","register":true},
				{"keys":"Super+H","action":"dispatch","dispatch":"movefocus l"},
				{"keys":"Super+Left","action":"dispatch","dispatch":"movefocus l"},
				{"keys":"H","submap":"resize","action":"dispatch","dispatch":"resizeactive -40 0"}
			]
		})");
		const auto defaultsPath = root.filePath("defaults/windows/keybinds.json");
		const auto seededPath = root.filePath("config/keybinds.json");
		{
			QFile defaults(defaultsPath);
			QVERIFY(defaults.open(QIODevice::WriteOnly));
			QCOMPARE(defaults.write(shipped), shipped.size());
		}

		qunsetenv("CAELESTIA_WINDOWS_KEYBINDS");
		QVERIFY(qputenv("CAELESTIA_CONFIG_DIR", root.filePath("config").toLocal8Bit()));

		// First load real defaults directly to capture reference identities.
		manager->setShellDir(root.path());
		QCOMPARE(QFileInfo(manager->configPath()).canonicalFilePath(), QFileInfo(defaultsPath).canonicalFilePath());
		const auto referenceLoaded = hotkeys.loadedBinds();
		QCOMPARE(referenceLoaded.size(), 8);
		QCOMPARE(referenceLoaded.at(0).toMap().value("identity").toString(), QString("global:caelestia:launcher"));
		QCOMPARE(referenceLoaded.at(1).toMap().value("identity").toString(), QString("global:caelestia:notifications"));

		// Now seed config/keybinds.json verbatim like Start-Caelestia.ps1 (no extends).
		{
			QFile seeded(seededPath);
			QVERIFY(seeded.open(QIODevice::WriteOnly));
			QCOMPARE(seeded.write(shipped), shipped.size());
		}
		manager->reload();
		QCOMPARE(QFileInfo(manager->configPath()).canonicalFilePath(), QFileInfo(seededPath).canonicalFilePath());
		const auto seededLoaded = hotkeys.loadedBinds();
		QCOMPARE(seededLoaded.size(), referenceLoaded.size());
		for (qsizetype i = 0; i < referenceLoaded.size(); ++i) {
			QCOMPARE(
			    seededLoaded.at(i).toMap().value("identity").toString(),
			    referenceLoaded.at(i).toMap().value("identity").toString()
			);
		}

		RoutingShortcut launcher("launcher"), notifications("notifications");
		RoutingShortcut nexusStart("nexusStart"), nexusNotifications("nexusNotifications");
		for (auto* shortcut: {&launcher, &notifications, &nexusStart, &nexusNotifications}) {
			shortcut->setProperty("appid", "caelestia");
			manager->registerShortcut(shortcut);
		}

		const auto findTrigger = [&](KeyCombo combo) -> qsizetype {
			for (qsizetype i = 0; i < manager->triggers.size(); ++i) {
				if (manager->triggers.at(i).combo == combo) return i;
			}
			return -1;
		};
		const KeyCombo superCombo {.lone = ModSuper};
		const KeyCombo superNCombo {.mods = ModSuper, .vk = 'N'};
		const KeyCombo superACombo {.mods = ModSuper, .vk = 'A'};

		// Release Super and Super+N to Windows native Start/notifications.
		const QVariantList releases {
		    QVariantMap {{"keys", "Super"}, {"identity", "global:caelestia:launcher"}, {"surface", "start"}},
		    QVariantMap {{"keys", "Super+N"}, {"identity", "global:caelestia:notifications"}, {"surface", "notifications"}},
		};
		QVERIFY(hotkeys.setPolicyBinds({}, releases));
		QCOMPARE(findTrigger(superCombo), qsizetype(-1));
		QCOMPARE(findTrigger(superNCombo), qsizetype(-1));
		QVERIFY(findTrigger(superACombo) >= 0);
		QVERIFY(hotkey_fixture::snapshot->nativeSuperTap);

		// Reclaim Super and Super+N with Nexus targets: single trigger, no duplicate firing.
		QVERIFY(hotkeys.setPolicyBinds({
		    policyEntry("Super", "caelestia:nexusStart", true),
		    policyEntry("Super+N", "caelestia:nexusNotifications"),
		}));
		QVERIFY(!hotkey_fixture::snapshot->nativeSuperTap);
		const auto superIdx = findTrigger(superCombo);
		const auto superNIdx = findTrigger(superNCombo);
		QVERIFY(superIdx >= 0);
		QVERIFY(superNIdx >= 0);
		QCOMPARE(manager->triggers.at(superIdx).binds.size(), 1);
		QCOMPARE(manager->triggers.at(superNIdx).binds.size(), 1);
		QVERIFY(manager->binds.at(manager->triggers.at(superIdx).binds.first()).policy);
		QVERIFY(manager->binds.at(manager->triggers.at(superNIdx).binds.first()).policy);

		manager->onHookEvent(HookTapped, static_cast<quint32>(superIdx), manager->serial);
		manager->onHookEvent(HookPressed, static_cast<quint32>(superNIdx), manager->serial);
		manager->onHookEvent(HookReleased, static_cast<quint32>(superNIdx), manager->serial);
		QCOMPARE(nexusStart.presses, 1);
		QCOMPARE(nexusStart.releases, 1);
		QCOMPARE(nexusNotifications.presses, 1);
		QCOMPARE(nexusNotifications.releases, 1);
		QCOMPARE(launcher.presses, 0);
		QCOMPARE(notifications.presses, 0);

		// Reclaim with the same global names as the defaults: still fires once, never twice.
		QVERIFY(hotkeys.setPolicyBinds({
		    policyEntry("Super", "caelestia:launcher", true),
		    policyEntry("Super+N", "caelestia:notifications"),
		}));
		const auto sameSuperIdx = findTrigger(superCombo);
		const auto sameSuperNIdx = findTrigger(superNCombo);
		QVERIFY(sameSuperIdx >= 0);
		QVERIFY(sameSuperNIdx >= 0);
		QCOMPARE(manager->triggers.at(sameSuperIdx).binds.size(), 1);
		QCOMPARE(manager->triggers.at(sameSuperNIdx).binds.size(), 1);
		manager->onHookEvent(HookTapped, static_cast<quint32>(sameSuperIdx), manager->serial);
		manager->onHookEvent(HookPressed, static_cast<quint32>(sameSuperNIdx), manager->serial);
		manager->onHookEvent(HookReleased, static_cast<quint32>(sameSuperNIdx), manager->serial);
		QCOMPARE(launcher.presses, 1);
		QCOMPARE(launcher.releases, 1);
		QCOMPARE(notifications.presses, 1);
		QCOMPARE(notifications.releases, 1);

		// Clearing policy restores shipped defaults cleanly.
		hotkeys.clearPolicyBinds();
		const auto restoredSuperIdx = findTrigger(superCombo);
		const auto restoredSuperNIdx = findTrigger(superNCombo);
		QVERIFY(restoredSuperIdx >= 0);
		QVERIFY(restoredSuperNIdx >= 0);
		QCOMPARE(manager->triggers.at(restoredSuperIdx).binds.size(), 1);
		QCOMPARE(manager->triggers.at(restoredSuperNIdx).binds.size(), 1);
		QVERIFY(!manager->binds.at(manager->triggers.at(restoredSuperIdx).binds.first()).policy);
		QVERIFY(!manager->binds.at(manager->triggers.at(restoredSuperNIdx).binds.first()).policy);
		manager->onHookEvent(HookTapped, static_cast<quint32>(restoredSuperIdx), manager->serial);
		manager->onHookEvent(HookPressed, static_cast<quint32>(restoredSuperNIdx), manager->serial);
		manager->onHookEvent(HookReleased, static_cast<quint32>(restoredSuperNIdx), manager->serial);
		QCOMPARE(launcher.presses, 2);
		QCOMPARE(notifications.presses, 2);

		// Formatting/CRLF/key-order differences remain semantically identical.
		const auto reformatted = QByteArray(
		    "{\r\n"
		    "  \"binds\": [\r\n"
		    "    {\"onRelease\": true, \"surface\": \"start\", \"name\": \"caelestia:launcher\", \"action\": \"global\", \"keys\": \"Super\"},\r\n"
		    "    {\"surface\": \"notifications\", \"name\": \"caelestia:notifications\", \"action\": \"global\", \"keys\": \"Super+N\"},\r\n"
		    "    {\"name\": \"caelestia:dashboard\", \"action\": \"global\", \"keys\": \"Super+A\"},\r\n"
		    "    {\"since\": \"1\", \"name\": \"caelestia:search\", \"action\": \"global\", \"keys\": \"Super+S\"},\r\n"
		    "    {\"register\": true, \"command\": \"wt.exe\", \"id\": \"terminal\", \"action\": \"exec\", \"keys\": \"Super+Return\"},\r\n"
		    "    {\"dispatch\": \"movefocus l\", \"action\": \"dispatch\", \"keys\": \"Super+H\"},\r\n"
		    "    {\"dispatch\": \"movefocus l\", \"action\": \"dispatch\", \"keys\": \"Super+Left\"},\r\n"
		    "    {\"dispatch\": \"resizeactive -40 0\", \"action\": \"dispatch\", \"submap\": \"resize\", \"keys\": \"H\"}\r\n"
		    "  ],\r\n"
		    "  \"configFile\": \"keybinds.json\",\r\n"
		    "  \"userFile\": \"caelestia/windows/keybinds.json\"\r\n"
		    "}\r\n"
		);
		{
			QFile seeded(seededPath);
			QVERIFY(seeded.open(QIODevice::WriteOnly | QIODevice::Truncate));
			QCOMPARE(seeded.write(reformatted), reformatted.size());
		}
		manager->reload();
		QCOMPARE(hotkeys.loadedBinds().at(0).toMap().value("identity").toString(), QString("global:caelestia:launcher"));
		QCOMPARE(hotkeys.loadedBinds().at(1).toMap().value("identity").toString(), QString("global:caelestia:notifications"));
		QVERIFY(hotkeys.setPolicyBinds({}, releases));
		QCOMPARE(findTrigger(superCombo), qsizetype(-1));
		QCOMPARE(findTrigger(superNCombo), qsizetype(-1));
		QVERIFY(hotkey_fixture::snapshot->nativeSuperTap);

		// Neither defaults nor user config was written by HotkeyManager.
		{
			QFile defaults(defaultsPath);
			QVERIFY(defaults.open(QIODevice::ReadOnly));
			QCOMPARE(defaults.readAll(), shipped);
			QFile seeded(seededPath);
			QVERIFY(seeded.open(QIODevice::ReadOnly));
			QCOMPARE(seeded.readAll(), reformatted);
		}
	}

	void editedOrCustomSeededProfilesPreserveUserPriority() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		Hotkeys hotkeys(nullptr);
		QTemporaryDir root;
		QVERIFY(root.isValid());
		const auto originalOverride = qgetenv("CAELESTIA_WINDOWS_KEYBINDS");
		const auto originalConfigDir = qgetenv("CAELESTIA_CONFIG_DIR");
		const auto revert = qScopeGuard([&] {
			if (originalOverride.isNull()) qunsetenv("CAELESTIA_WINDOWS_KEYBINDS");
			else qputenv("CAELESTIA_WINDOWS_KEYBINDS", originalOverride);
			if (originalConfigDir.isNull()) qunsetenv("CAELESTIA_CONFIG_DIR");
			else qputenv("CAELESTIA_CONFIG_DIR", originalConfigDir);
			manager->watcher.removePaths(manager->watcher.files() + manager->watcher.directories());
			manager->reloadTimer.stop();
			manager->shellDir.clear();
			manager->userFile.clear();
			manager->configFile.clear();
			manager->mConfigPath.clear();
			manager->loadedData.clear();
			manager->loadedDefaultIds.clear();
			manager->loaded = manager->parsed = false;
		});

		// Direct helper edge cases.
		const auto validDoc = QJsonDocument::fromJson(
		    R"({"binds":[{"keys":"Super","action":"global","name":"caelestia:launcher"}]})"
		);
		QVERIFY(isSeededDefaultsDocument(validDoc, validDoc));
		QVERIFY(!isSeededDefaultsDocument(QJsonDocument(), validDoc));
		QVERIFY(!isSeededDefaultsDocument(validDoc, QJsonDocument()));
		QVERIFY(!isSeededDefaultsDocument(QJsonDocument::fromJson("[]"), validDoc));
		QVERIFY(!isSeededDefaultsDocument(QJsonDocument::fromJson(R"({"binds":[]})"), QJsonDocument::fromJson(R"({"binds":[]})")));
		QVERIFY(!isSeededDefaultsDocument(
		    QJsonDocument::fromJson(R"({"binds":["bad"]})"),
		    QJsonDocument::fromJson(R"({"binds":["bad"]})")
		));
		QVERIFY(!isSeededDefaultsDocument(
		    QJsonDocument::fromJson(R"({"extends":"defaults","binds":[{"keys":"Super","action":"global","name":"caelestia:launcher"}]})"),
		    QJsonDocument::fromJson(R"({"extends":"defaults","binds":[{"keys":"Super","action":"global","name":"caelestia:launcher"}]})")
		));

		QVERIFY(QDir(root.path()).mkpath("defaults/windows"));
		QVERIFY(QDir(root.path()).mkpath("config"));
		const auto baseObject = QJsonDocument::fromJson(R"({
			"userFile": "caelestia/windows/keybinds.json",
			"configFile": "keybinds.json",
			"binds": [
				{"keys":"Super","action":"global","name":"caelestia:launcher","surface":"start","onRelease":true},
				{"keys":"Super+N","action":"global","name":"caelestia:notifications","surface":"notifications"},
				{"keys":"Super+A","action":"global","name":"caelestia:dashboard"},
				{"keys":"Super+S","action":"global","name":"caelestia:search","since":"1"},
				{"keys":"Super+Return","action":"exec","id":"terminal","command":"wt.exe","register":true},
				{"keys":"H","submap":"resize","action":"dispatch","dispatch":"resizeactive -40 0"}
			]
		})").object();
		const auto defaultsPath = root.filePath("defaults/windows/keybinds.json");
		const auto userPath = root.filePath("config/keybinds.json");
		const auto writeJson = [](const QString& path, const QByteArray& bytes) {
			QFile file(path);
			if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
			return file.write(bytes) == bytes.size();
		};
		QVERIFY(writeJson(defaultsPath, QJsonDocument(baseObject).toJson(QJsonDocument::Indented)));

		qunsetenv("CAELESTIA_WINDOWS_KEYBINDS");
		QVERIFY(qputenv("CAELESTIA_CONFIG_DIR", root.filePath("config").toLocal8Bit()));

		RoutingShortcut launcher("launcher"), notifications("notifications");
		RoutingShortcut nexusStart("nexusStart"), nexusNotifications("nexusNotifications");
		for (auto* shortcut: {&launcher, &notifications, &nexusStart, &nexusNotifications}) {
			shortcut->setProperty("appid", "caelestia");
			manager->registerShortcut(shortcut);
		}
		const auto findTrigger = [&](KeyCombo combo) -> qsizetype {
			for (qsizetype i = 0; i < manager->triggers.size(); ++i) {
				if (manager->triggers.at(i).combo == combo) return i;
			}
			return -1;
		};
		const KeyCombo superCombo {.lone = ModSuper};
		const KeyCombo superNCombo {.mods = ModSuper, .vk = 'N'};
		const KeyCombo superSCombo {.mods = ModSuper, .vk = 'S'};

		const auto mutateBind = [&](int index, const std::function<void(QJsonObject&)>& fn) {
			auto copy = baseObject;
			auto arr = copy.value("binds").toArray();
			auto entry = arr.at(index).toObject();
			fn(entry);
			arr[index] = entry;
			copy.insert("binds", arr);
			return QJsonDocument(copy).toJson(QJsonDocument::Compact);
		};

		// Every single negative edit below leaves Super and Super+N untouched
		// on the surface, yet must reject whole-document seeded recognition.
		QList<QPair<QString, QByteArray>> negativeCases;
		negativeCases.append({"edit-target", mutateBind(2, [](QJsonObject& o) { o.insert("name", "caelestia:custom"); })});
		negativeCases.append({"edit-flag-onRelease", mutateBind(0, [](QJsonObject& o) { o.insert("onRelease", false); })});
		negativeCases.append({"edit-flag-explicit-false", mutateBind(1, [](QJsonObject& o) { o.insert("onRelease", false); })});
		negativeCases.append({"edit-flag-repeat", mutateBind(1, [](QJsonObject& o) { o.insert("repeat", true); })});
		negativeCases.append({"edit-submap", mutateBind(5, [](QJsonObject& o) { o.insert("submap", "move"); })});
		negativeCases.append({"edit-submap-reset", mutateBind(1, [](QJsonObject& o) { o.insert("submap", "reset"); })});
		negativeCases.append({"edit-register-off", mutateBind(4, [](QJsonObject& o) { o.insert("register", false); })});
		negativeCases.append({"edit-register-on", mutateBind(1, [](QJsonObject& o) { o.insert("register", true); })});
		negativeCases.append({"edit-key-alias", mutateBind(1, [](QJsonObject& o) { o.insert("keys", "Win+N"); })});
		{
			auto copy = baseObject;
			auto arr = copy.value("binds").toArray();
			arr.append(arr.at(1)); // Duplicate ambiguity: extra Super+N bind.
			copy.insert("binds", arr);
			negativeCases.append({"duplicate-append", QJsonDocument(copy).toJson(QJsonDocument::Compact)});
		}
		{
			auto copy = baseObject;
			auto arr = copy.value("binds").toArray();
			arr[2] = arr.at(1); // Duplicate ambiguity: same count, duplicate Super+N.
			copy.insert("binds", arr);
			negativeCases.append({"duplicate-replace", QJsonDocument(copy).toJson(QJsonDocument::Compact)});
		}
		{
			auto copy = baseObject;
			auto arr = copy.value("binds").toArray();
			const auto first = arr.at(0);
			arr[0] = arr.at(1);
			arr[1] = first;
			copy.insert("binds", arr);
			negativeCases.append({"reordered-binds", QJsonDocument(copy).toJson(QJsonDocument::Compact)});
		}
		{
			auto copy = baseObject;
			copy.insert("note", "custom");
			negativeCases.append({"extra-top-level", QJsonDocument(copy).toJson(QJsonDocument::Compact)});
		}
		{
			auto copy = baseObject;
			copy.remove("userFile");
			copy.remove("configFile");
			negativeCases.append({"missing-top-level-metadata", QJsonDocument(copy).toJson(QJsonDocument::Compact)});
		}

		manager->setShellDir(root.path());
		for (const auto& [label, content]: negativeCases) {
			QVERIFY2(writeJson(userPath, content), qPrintable(label));
			manager->reload();
			for (const auto& item: hotkeys.loadedBinds()) {
				const auto map = item.toMap();
				QVERIFY2(!map.contains("identity"), qPrintable(label + ": unexpected identity on " + map.value("keys").toString()));
			}
			QVERIFY2(
			    hotkeys.setPolicyBinds(
			        {policyEntry("Super", "caelestia:nexusStart", true), policyEntry("Super+N", "caelestia:nexusNotifications")},
			        {"Super", "Super+N"}
			    ),
			    qPrintable(label)
			);
			const auto superIdx = findTrigger(superCombo);
			const auto superNIdx = findTrigger(superNCombo);
			QVERIFY2(superIdx >= 0, qPrintable(label));
			QVERIFY2(superNIdx >= 0, qPrintable(label));
			QVERIFY2(!hotkey_fixture::snapshot->nativeSuperTap, qPrintable(label));
			for (const auto idx: manager->triggers.at(superIdx).binds) {
				QVERIFY2(!manager->binds.at(idx).policy, qPrintable(label));
			}
			for (const auto idx: manager->triggers.at(superNIdx).binds) {
				QVERIFY2(!manager->binds.at(idx).policy, qPrintable(label));
			}
		}

		// Arbitrary explicit user map still receives newly introduced "since"
		// defaults via mergeDefaults, while explicit Super and Super+N keep priority.
		const auto customMap = QByteArray(R"({"binds":[
			{"keys":"Super","action":"global","name":"caelestia:launcher","surface":"start","onRelease":true},
			{"keys":"Super+N","action":"global","name":"caelestia:notifications","surface":"notifications"}
		]})");
		QVERIFY(writeJson(userPath, customMap));
		manager->reload();
		const auto customLoaded = hotkeys.loadedBinds();
		QCOMPARE(customLoaded.size(), 3);
		QVERIFY(!customLoaded.at(0).toMap().contains("identity"));
		QVERIFY(!customLoaded.at(1).toMap().contains("identity"));
		QCOMPARE(customLoaded.at(2).toMap().value("identity").toString(), QString("global:caelestia:search"));

		QVERIFY(hotkeys.setPolicyBinds(
		    {policyEntry("Super", "caelestia:nexusStart", true), policyEntry("Super+N", "caelestia:nexusNotifications")},
		    {"Super", "Super+N", "Super+S"}
		));
		QCOMPARE(findTrigger(superSCombo), qsizetype(-1));
		const auto customSuperIdx = findTrigger(superCombo);
		const auto customSuperNIdx = findTrigger(superNCombo);
		QVERIFY(customSuperIdx >= 0);
		QVERIFY(customSuperNIdx >= 0);
		QCOMPARE(manager->triggers.at(customSuperIdx).binds.size(), 1);
		QCOMPARE(manager->triggers.at(customSuperNIdx).binds.size(), 1);
		manager->onHookEvent(HookTapped, static_cast<quint32>(customSuperIdx), manager->serial);
		manager->onHookEvent(HookPressed, static_cast<quint32>(customSuperNIdx), manager->serial);
		manager->onHookEvent(HookReleased, static_cast<quint32>(customSuperNIdx), manager->serial);
		QCOMPARE(launcher.presses, 1);
		QCOMPARE(notifications.presses, 1);
		QCOMPARE(nexusStart.presses, 0);
		QCOMPARE(nexusNotifications.presses, 0);

		// extends:"defaults" overrides (same-chord remap and disabled) keep user priority,
		// while untouched inherited binds remain policy-managed.
		const auto extendedRemap = QByteArray(R"({"extends":"defaults","binds":[
			{"base":"global:caelestia:notifications","keys":"Super+N"}
		]})");
		QVERIFY(writeJson(userPath, extendedRemap));
		manager->reload();
		QVERIFY(hotkeys.setPolicyBinds(
		    {policyEntry("Super", "caelestia:nexusStart", true), policyEntry("Super+N", "caelestia:nexusNotifications")},
		    {"Super", "Super+N"}
		));
		const auto extSuperIdx = findTrigger(superCombo);
		const auto extSuperNIdx = findTrigger(superNCombo);
		QVERIFY(extSuperIdx >= 0);
		QVERIFY(extSuperNIdx >= 0);
		QVERIFY(manager->binds.at(manager->triggers.at(extSuperIdx).binds.first()).policy);
		QVERIFY(!manager->binds.at(manager->triggers.at(extSuperNIdx).binds.first()).policy);

		const auto extendedDisabled = QByteArray(R"({"extends":"defaults","binds":[
			{"base":"global:caelestia:notifications","disabled":true}
		]})");
		QVERIFY(writeJson(userPath, extendedDisabled));
		manager->reload();
		QVERIFY(hotkeys.setPolicyBinds(
		    {policyEntry("Super", "caelestia:nexusStart", true), policyEntry("Super+N", "caelestia:nexusNotifications")}
		));
		QVERIFY(findTrigger(superCombo) >= 0);
		QCOMPARE(findTrigger(superNCombo), qsizetype(-1)); // Disabled default blocks policy takeover.
	}

	void seededDefaultsReloadAndDefaultsUpdatePreserveSafety() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		Hotkeys hotkeys(nullptr);
		QTemporaryDir root;
		QVERIFY(root.isValid());
		const auto originalOverride = qgetenv("CAELESTIA_WINDOWS_KEYBINDS");
		const auto originalConfigDir = qgetenv("CAELESTIA_CONFIG_DIR");
		const auto revert = qScopeGuard([&] {
			if (originalOverride.isNull()) qunsetenv("CAELESTIA_WINDOWS_KEYBINDS");
			else qputenv("CAELESTIA_WINDOWS_KEYBINDS", originalOverride);
			if (originalConfigDir.isNull()) qunsetenv("CAELESTIA_CONFIG_DIR");
			else qputenv("CAELESTIA_CONFIG_DIR", originalConfigDir);
			manager->watcher.removePaths(manager->watcher.files() + manager->watcher.directories());
			manager->reloadTimer.stop();
			manager->shellDir.clear();
			manager->userFile.clear();
			manager->configFile.clear();
			manager->mConfigPath.clear();
			manager->loadedData.clear();
			manager->loadedDefaultIds.clear();
			manager->loaded = manager->parsed = false;
		});

		QVERIFY(QDir(root.path()).mkpath("defaults/windows"));
		QVERIFY(QDir(root.path()).mkpath("config"));
		const auto defaultsPath = root.filePath("defaults/windows/keybinds.json");
		const auto userPath = root.filePath("config/keybinds.json");
		const auto writeBytes = [](const QString& path, const QByteArray& bytes) {
			QFile file(path);
			if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
			return file.write(bytes) == bytes.size();
		};
		const auto shippedV1 = QByteArray(R"({
			"userFile": "caelestia/windows/keybinds.json",
			"configFile": "keybinds.json",
			"binds": [
				{"keys":"Super","action":"global","name":"caelestia:launcher","surface":"start","onRelease":true},
				{"keys":"Super+N","action":"global","name":"caelestia:notifications","surface":"notifications"},
				{"keys":"Super+A","action":"global","name":"caelestia:dashboard"}
			]
		})");
		QVERIFY(writeBytes(defaultsPath, shippedV1));
		QVERIFY(writeBytes(userPath, shippedV1));

		qunsetenv("CAELESTIA_WINDOWS_KEYBINDS");
		QVERIFY(qputenv("CAELESTIA_CONFIG_DIR", root.filePath("config").toLocal8Bit()));
		manager->setShellDir(root.path());

		RoutingShortcut nexusN("nexusNotifications");
		nexusN.setProperty("appid", "caelestia");
		manager->registerShortcut(&nexusN);
		const auto hasChord = [&](KeyCombo combo) {
			return std::ranges::any_of(manager->triggers, [&](const auto& trigger) { return trigger.combo == combo; });
		};
		const KeyCombo superCombo {.lone = ModSuper};
		const KeyCombo superNCombo {.mods = ModSuper, .vk = 'N'};
		const KeyCombo superDCombo {.mods = ModSuper, .vk = 'D'};

		// Apply policy, then confirm an unchanged watcher tick preserves it.
		QVERIFY(hotkeys.setPolicyBinds({policyEntry("Super+N", "caelestia:nexusNotifications")}, {"Super"}));
		QVERIFY(!hasChord(superCombo));
		QVERIFY(hotkey_fixture::snapshot->nativeSuperTap);
		const auto activeSerial = manager->serial;
		manager->loadFile();
		QCOMPARE(manager->serial, activeSerial);
		QVERIFY(!hasChord(superCombo));

		// Explicit reload clears policy and restores shipped defaults with identity.
		manager->reload();
		QVERIFY(hasChord(superCombo));
		QVERIFY(hasChord(superNCombo));
		QCOMPARE(hotkeys.loadedBinds().at(0).toMap().value("identity").toString(), QString("global:caelestia:launcher"));

		// User edits config/keybinds.json -> watcher loadFile drops shipped identity.
		auto editedV1 = shippedV1;
		editedV1.replace("caelestia:dashboard", "caelestia:customDashboard");
		QVERIFY(writeBytes(userPath, editedV1));
		manager->loadFile();
		QVERIFY(!hotkeys.loadedBinds().at(0).toMap().contains("identity"));
		QVERIFY(hotkeys.setPolicyBinds({}, {"Super", "Super+N"}));
		QVERIFY(hasChord(superCombo));
		QVERIFY(hasChord(superNCombo));

		// User reverts config/keybinds.json -> watcher loadFile restores shipped identity.
		QVERIFY(writeBytes(userPath, shippedV1));
		manager->loadFile();
		QCOMPARE(hotkeys.loadedBinds().at(0).toMap().value("identity").toString(), QString("global:caelestia:launcher"));
		QVERIFY(hotkeys.setPolicyBinds({}, {"Super", "Super+N"}));
		QVERIFY(!hasChord(superCombo));
		QVERIFY(!hasChord(superNCombo));

		// Shipped defaults update with a new "since" bind while config/keybinds.json
		// stays on the older verbatim seed -> watcher loadFile detects identity change,
		// keeps pre-existing binds conservative, and merges the newly introduced default.
		const auto shippedV2 = QByteArray(R"({
			"userFile": "caelestia/windows/keybinds.json",
			"configFile": "keybinds.json",
			"binds": [
				{"keys":"Super","action":"global","name":"caelestia:launcher","surface":"start","onRelease":true},
				{"keys":"Super+N","action":"global","name":"caelestia:notifications","surface":"notifications"},
				{"keys":"Super+A","action":"global","name":"caelestia:dashboard"},
				{"keys":"Super+D","action":"global","name":"caelestia:drawer","since":"2"}
			]
		})");
		QVERIFY(writeBytes(defaultsPath, shippedV2));
		manager->loadFile();
		const auto afterUpgrade = hotkeys.loadedBinds();
		QCOMPARE(afterUpgrade.size(), 4);
		QVERIFY(!afterUpgrade.at(0).toMap().contains("identity"));
		QVERIFY(!afterUpgrade.at(1).toMap().contains("identity"));
		QCOMPARE(afterUpgrade.at(3).toMap().value("identity").toString(), QString("global:caelestia:drawer"));
		QVERIFY(hotkeys.setPolicyBinds({}, {"Super", "Super+N", "Super+D"}));
		QVERIFY(hasChord(superCombo));
		QVERIFY(hasChord(superNCombo));
		QVERIFY(!hasChord(superDCombo));

		// Config file was never modified by HotkeyManager.
		QFile userRead(userPath);
		QVERIFY(userRead.open(QIODevice::ReadOnly));
		QCOMPARE(userRead.readAll(), shippedV1);
	}

	void registeredPolicyBindUsesRequestedMechanism() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		Hotkeys hotkeys(nullptr);
		RoutingShortcut lock("lock");
		lock.setProperty("appid", "caelestia");
		hotkeys.registerShortcut(&lock);
		hotkey_fixture::registerChords = true;

		QVERIFY(hotkeys.setPolicyBinds({registeredPolicyEntry("Super+Shift+L", "caelestia:lock")}));
		QCOMPARE(manager->triggers.size(), 1);
		QCOMPARE(manager->triggers.first().mechanism, Bind::Mechanism::Hotkey);
		QCOMPARE(manager->binds.first().preferRegister, true);
		auto row = hotkeys.binds().first().toMap();
		QCOMPARE(row.value("register").toBool(), true);
		QCOMPARE(row.value("mechanism").toString(), QString("hotkey"));

		QVERIFY(hotkeys.setPolicyBinds({policyEntry("Super+Shift+L", "caelestia:lock")}));
		QCOMPARE(manager->triggers.first().mechanism, Bind::Mechanism::Hook);
		row = hotkeys.binds().first().toMap();
		QCOMPARE(row.value("register").toBool(), false);
		QCOMPARE(row.value("mechanism").toString(), QString("hook"));

		auto malformed = policyEntry("Super+Shift+L", "caelestia:lock");
		malformed.insert("register", 1);
		QVERIFY(!hotkeys.setPolicyBinds({malformed}));
		QCOMPARE(manager->triggers.first().mechanism, Bind::Mechanism::Hook);
	}

	void invalidPolicyDoesNotChangeRouting() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		QVERIFY(manager->setPolicyBinds({policyEntry("Super+W", "caelestia:surfaceOff")}));
		const auto snapshot = hotkey_fixture::snapshot;
		for (const auto* reserved: {
		         "Ctrl+Alt+Delete", "Super+L", "Ctrl+Shift+Escape", "Super+Space", "Super+Shift+Space",
		         "Super+Ctrl+Return", "Super+U", "Alt+Shift+PrintScreen", "Win+0x20", "0x5B",
		     })
		{
			QVERIFY(!manager->setPolicyBinds({policyEntry(reserved, "caelestia:surfaceOff")}));
			QVERIFY(hotkey_fixture::snapshot == snapshot);
		}
		QVERIFY(!manager->setPolicyBinds({}, {QVariantMap {{"keys", "Super"}, {"identity", 10}}}));
		QVERIFY(hotkey_fixture::snapshot == snapshot);
	}

	void tilingPresetsRouteAllTenWithoutListener() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		Hotkeys hotkeys(nullptr);
		QVERIFY(hotkeys.supportsTilingShortcutPreset());
		const auto* meta = hotkeys.metaObject();
		const auto propertyIndex = meta->indexOfProperty("supportsTilingShortcutPreset");
		QVERIFY(propertyIndex >= 0);
		QVERIFY(meta->property(propertyIndex).isConstant());

		QVariantList binds;
		for (const auto& [keys, dispatch]: allTilingPresets()) binds.append(tilingEntry(keys, dispatch));
		QVERIFY(hotkeys.setPolicyBinds(binds));
		QCOMPARE(hotkeys.loadedBinds().size(), 0);
		QCOMPARE(hotkeys.binds().size(), 10);
		QCOMPARE(manager->triggers.size(), 10);
		QCOMPARE(hotkey_fixture::snapshot->triggers.size(), size_t(10));

		for (const auto& [keys, dispatch]: allTilingPresets()) {
			auto found = std::optional<QVariantMap>();
			for (const auto& item: hotkeys.binds()) {
				const auto map = item.toMap();
				if (map.value("keys").toString() == keys && map.value("action").toString() == "dispatch") {
					found = map;
					break;
				}
			}
			QVERIFY2(found.has_value(), qPrintable(keys));
			QCOMPARE(found->value("dispatch").toString(), dispatch);
			QCOMPARE(found->value("surface").toString(), QString("tiling"));
			QCOMPARE(found->value("policy").toBool(), true);
			QCOMPARE(found->value("mechanism").toString(), QString("hook"));

			auto combo = KeyCombo();
			auto error = QString();
			QVERIFY2(parseKeys(keys, combo, error), qPrintable(keys + ": " + error));
			QVERIFY2(
			    std::ranges::any_of(manager->triggers, [&](const auto& trigger) {
				    return trigger.combo == combo;
			    }),
			    qPrintable(keys)
			);
			QVERIFY2(qs::windows::elevated_helper::relayComboAllowed(combo.mods, combo.vk), qPrintable(keys));
			QVERIFY2(!qs::windows::elevated_helper::reservedCombo(combo.mods, combo.vk), qPrintable(keys));
		}

		// Identical reapply is a no-op; a description change rebuilds routing.
		const auto serial = manager->serial;
		QVERIFY(hotkeys.setPolicyBinds(binds));
		QCOMPARE(manager->serial, serial);
		auto changed = binds;
		auto changedFirst = changed.at(0).toMap();
		changedFirst.insert("description", "Focus left");
		changed[0] = changedFirst;
		QVERIFY(hotkeys.setPolicyBinds(changed));
		QVERIFY(manager->serial != serial);

		// Shortcut listener churn must not rebuild a tiling-only map.
		const auto listenedSerial = manager->serial;
		RoutingShortcut unrelated("unrelated");
		hotkeys.registerShortcut(&unrelated);
		QCOMPARE(manager->serial, listenedSerial);
		unrelated.setProperty("name", "other");
		QCOMPARE(manager->serial, listenedSerial);
		hotkeys.unregisterShortcut(&unrelated);
		QCOMPARE(manager->serial, listenedSerial);

		// A press reaches dispatch routing and leaves no global press behind.
		auto firstCombo = KeyCombo();
		auto error = QString();
		QVERIFY(parseKeys("Super+BracketLeft", firstCombo, error));
		qsizetype firstTrigger = -1;
		for (qsizetype i = 0; i < manager->triggers.size(); i++) {
			if (manager->triggers.at(i).combo == firstCombo) firstTrigger = i;
		}
		QVERIFY(firstTrigger >= 0);
		manager->onHookEvent(HookPressed, static_cast<quint32>(firstTrigger), manager->serial);
		manager->onHookEvent(HookReleased, static_cast<quint32>(firstTrigger), manager->serial);
		QVERIFY(manager->pressedGlobals.isEmpty());

		// With no working hook the routed preset reports unavailable.
		hotkeys.clearPolicyBinds();
		QCOMPARE(manager->triggers.size(), 0);
		hotkey_fixture::canStart = false;
		KeyboardHook::stop();
		manager->hookRequested = false;
		QVERIFY(hotkeys.setPolicyBinds({tilingEntry("Super+BracketLeft", "movefocus l")}));
		QCOMPARE(hotkeys.binds().size(), 1);
		QCOMPARE(hotkeys.binds().first().toMap().value("mechanism").toString(), QString("unavailable"));
	}

	void tilingPresetInvalidInputRefusesAtomically() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		Hotkeys hotkeys(nullptr);
		QVERIFY(hotkeys.setPolicyBinds({
		    policyEntry("Super+W", "caelestia:surfaceOff"),
		    tilingEntry("Super+BracketLeft", "movefocus l"),
		}));
		const auto snapshot = hotkey_fixture::snapshot;
		const auto before = hotkeys.binds();
		const auto serial = manager->serial;
		const auto refused = [&](const QVariantList& binds, const char* label) {
			QVERIFY2(!hotkeys.setPolicyBinds(binds), label);
			QVERIFY2(hotkey_fixture::snapshot == snapshot, label);
			QVERIFY2(hotkeys.binds() == before, label);
			QCOMPARE(manager->serial, serial);
		};
		const auto withExtra = [](QVariantMap entry, const QString& field, const QVariant& value) {
			auto copy = entry;
			copy.insert(field, value);
			return QVariantList {copy};
		};
		const auto valid = tilingEntry("Super+BracketRight", "movefocus r");

		refused({tilingEntry("Super+BracketLeft", "movefocus r")}, "wrong-pair-movefocus");
		refused({tilingEntry("Super+Backslash", "layoutmsg center")}, "wrong-pair-layout");
		refused({tilingEntry("Super+BracketLeft", "fullscreen 0")}, "arbitrary-fullscreen");
		refused({tilingEntry("Super+BracketLeft", "exec calc.exe")}, "arbitrary-exec-string");
		refused({tilingEntry("Super+Shift+BracketLeft", "movefocus l")}, "dispatch-of-other-chord");
		refused({tilingEntry("Super+BracketLeft", "Movefocus l")}, "dispatch-case");
		refused({tilingEntry("Super+BracketLeft", "movefocus  l")}, "dispatch-spacing");
		refused(withExtra(valid, "command", "calc.exe"), "extra-command");
		refused(withExtra(valid, "repeat", true), "extra-repeat");
		refused(withExtra(valid, "onRelease", true), "extra-onRelease-true");
		refused(withExtra(valid, "onRelease", false), "extra-onRelease-false");
		refused(withExtra(valid, "submap", "resize"), "extra-submap");
		refused(withExtra(valid, "submap", "reset"), "extra-submap-reset");
		refused(withExtra(valid, "register", true), "extra-register");
		refused(withExtra(valid, "elevate", true), "extra-elevate");
		refused(withExtra(valid, "name", "x"), "extra-name");
		refused(withExtra(valid, "appid", "x"), "extra-appid");
		refused(withExtra(valid, "args", QVariantList {"l"}), "extra-args");
		refused(withExtra(valid, "key", "L"), "extra-key");
		refused({QVariantMap {{"keys", "Super+BracketRight"}, {"action", "dispatch"}, {"dispatch", "movefocus r"}}},
		    "missing-surface");
		refused({QVariantMap {{"keys", "Super+BracketRight"}, {"action", "dispatch"}, {"dispatch", "movefocus r"}, {"surface", "start"}}},
		    "wrong-surface");
		refused({QVariantMap {{"keys", "Super+BracketRight"}, {"action", "dispatch"}, {"surface", "tiling"}}},
		    "missing-dispatch");
		refused({QVariantMap {{"keys", "Super+BracketRight"}, {"action", "dispatch"}, {"dispatch", 10}, {"surface", "tiling"}}},
		    "dispatch-not-string");
		refused({QVariantMap {{"keys", "Super+BracketRight"}, {"action", "dispatch"}, {"dispatch", "movefocus r"}, {"surface", "tiling"}, {"description", 10}}},
		    "description-not-string");
		refused({tilingEntry("Super+BracketRight+", "movefocus r")}, "malformed-trailing-plus");
		refused({tilingEntry("Super+NoSuchKey", "movefocus r")}, "malformed-unknown-key");
		refused({tilingEntry("", "movefocus r")}, "malformed-empty-keys");
		refused({tilingEntry("Super", "movefocus l")}, "lone-super");
		refused({tilingEntry("BracketLeft", "movefocus l")}, "no-modifier");
		refused({tilingEntry("Super+L", "movefocus l")}, "reserved-chord");
		refused({valid, valid}, "duplicate-same");
		refused({valid, tilingEntry("Win+BracketRight", "movefocus r")}, "duplicate-alias");
		refused({policyEntry("Super+BracketRight", "caelestia:surfaceOff"), valid}, "duplicate-global-tiling");
		refused({valid, policyEntry("Super+BracketRight", "caelestia:surfaceOff")}, "duplicate-tiling-global");
		refused(
		    {policyEntry("Super+X", "caelestia:surfaceOff"), tilingEntry("Super+BracketLeft", "movefocus r")},
		    "mixed-valid-global-invalid-tiling"
		);
		refused({QString("Super+BracketLeft")}, "entry-not-map");
		refused({QVariantMap {{"keys", "Super+BracketLeft"}, {"action", "exec"}, {"command", "calc.exe"}, {"surface", "tiling"}}},
		    "exec-action");
		refused({QVariantMap {{"keys", "Super+BracketLeft"}, {"action", "key"}, {"dispatch", "movefocus l"}, {"surface", "tiling"}}},
		    "key-action");
	}

	void tilingPresetsYieldToLoadedBinds() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		Hotkeys hotkeys(nullptr);
		manager->parse(
		    R"({"binds":[
			{"keys":"Super+BracketLeft","action":"global","name":"mine"},
			{"keys":"win+backslash","action":"dispatch","dispatch":"layoutmsg promote"},
			{"keys":"Super+Apostrophe","action":"native"},
			{"keys":"Super+Shift+BracketLeft","action":"global","name":"shippedMove"},
			{"keys":"Super+BracketRight","submap":"resize","action":"global","name":"resizeMove"},
			{"keys":"Super+N","action":"global","name":"notifications"}
		]})",
		    "fixture",
		    {"", "", "", "global:quickshell:shippedMove", "", "global:quickshell:notifications"}
		);
		RoutingShortcut mine("mine"), shippedMove("shippedMove"), notifications("notifications"),
		    resizeMove("resizeMove");
		for (auto* shortcut: {&mine, &shippedMove, &notifications, &resizeMove}) {
			manager->registerShortcut(shortcut);
		}
		manager->registerAll();
		QCOMPARE(hotkeys.loadedBinds().size(), 6);

		QVariantList binds;
		for (const auto& [keys, dispatch]: allTilingPresets()) binds.append(tilingEntry(keys, dispatch));
		binds.append(policyEntry("Super+W", "caelestia:surfaceOff"));
		QVERIFY(hotkeys.setPolicyBinds(binds, {"Super+N"}));
		QCOMPARE(hotkeys.loadedBinds().size(), 6);
		QCOMPARE(hotkeys.binds().size(), 17);

		const auto comboOf = [](const QString& keys) {
			auto combo = KeyCombo();
			auto error = QString();
			const auto ok = parseKeys(keys, combo, error);
			return ok ? combo : KeyCombo {.vk = 0xFF};
		};
		const auto triggerFor = [&](const QString& keys) -> qsizetype {
			const auto combo = comboOf(keys);
			for (qsizetype i = 0; i < manager->triggers.size(); i++) {
				if (manager->triggers.at(i).combo == combo) return i;
			}
			return -1;
		};
		const auto mechanismOf = [&](const QString& keys, const QString& dispatchArg) {
			for (const auto& item: hotkeys.binds()) {
				const auto map = item.toMap();
				if (map.value("action").toString() == "dispatch"
				    && map.value("surface").toString() == "tiling"
				    && map.value("dispatch").toString() == dispatchArg)
				{
					return map.value("mechanism").toString();
				}
			}
			return QString("missing:" + keys);
		};

		// Explicit, inherited, and native loaded binds all beat the preset.
		const auto bracketLeft = triggerFor("Super+BracketLeft");
		QVERIFY(bracketLeft >= 0);
		QCOMPARE(manager->triggers.at(bracketLeft).binds.size(), 1);
		QVERIFY(!manager->binds.at(manager->triggers.at(bracketLeft).binds.first()).policy);
		QCOMPARE(mechanismOf("Super+BracketLeft", "movefocus l"), QString("none"));

		const auto backslash = triggerFor("Super+Backslash");
		QVERIFY(backslash >= 0);
		QVERIFY(!manager->binds.at(manager->triggers.at(backslash).binds.first()).policy);
		QCOMPARE(mechanismOf("Super+Backslash", "layoutmsg promote"), QString("none"));

		QCOMPARE(triggerFor("Super+Apostrophe"), qsizetype(-1));
		QCOMPARE(mechanismOf("Super+Apostrophe", "layoutmsg center"), QString("none"));

		const auto shipped = triggerFor("Super+Shift+BracketLeft");
		QVERIFY(shipped >= 0);
		QVERIFY(!manager->binds.at(manager->triggers.at(shipped).binds.first()).policy);
		QCOMPARE(mechanismOf("Super+Shift+BracketLeft", "movewindow l"), QString("none"));

		// A submap bind does not block the global-map preset, and the
		// independent release and global still apply.
		const auto bracketRight = triggerFor("Super+BracketRight");
		QVERIFY(bracketRight >= 0);
		QVERIFY(manager->binds.at(manager->triggers.at(bracketRight).binds.first()).policy);
		QCOMPARE(mechanismOf("Super+BracketRight", "movefocus r"), QString("hook"));
		QCOMPARE(triggerFor("Super+N"), qsizetype(-1));
		QVERIFY(triggerFor("Super+W") >= 0);
		QVERIFY(triggerFor("Super+Alt+Backslash") >= 0);

		manager->onHookEvent(HookPressed, static_cast<quint32>(bracketLeft), manager->serial);
		manager->onHookEvent(HookReleased, static_cast<quint32>(bracketLeft), manager->serial);
		QCOMPARE(mine.presses, 1);
		manager->onHookEvent(HookPressed, static_cast<quint32>(shipped), manager->serial);
		manager->onHookEvent(HookReleased, static_cast<quint32>(shipped), manager->serial);
		QCOMPARE(shippedMove.presses, 1);
		QCOMPARE(notifications.presses, 0);

		QVERIFY(manager->setSubmap("resize"));
		const auto resizeTrigger = triggerFor("Super+BracketRight");
		QVERIFY(resizeTrigger >= 0);
		QVERIFY(!manager->binds.at(manager->triggers.at(resizeTrigger).binds.first()).policy);
		manager->onHookEvent(HookPressed, static_cast<quint32>(resizeTrigger), manager->serial);
		manager->onHookEvent(HookReleased, static_cast<quint32>(resizeTrigger), manager->serial);
		QCOMPARE(resizeMove.presses, 1);
		QVERIFY(manager->setSubmap("reset"));
		const auto restored = triggerFor("Super+BracketRight");
		QVERIFY(restored >= 0);
		QVERIFY(manager->binds.at(manager->triggers.at(restored).binds.first()).policy);
	}

	void tilingPresetLifecycleOwnerStaleAndReload() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		auto captured = QStringList();
		capturedLogSink = &captured;
		const auto previousHandler = qInstallMessageHandler(captureLogMessage);
		const auto restoreHandler = qScopeGuard([previousHandler] {
			capturedLogSink = nullptr;
			qInstallMessageHandler(previousHandler);
		});
		// The valid legs below pass the Scrolling gate and reach the shell
		// generation check.
		const auto restoreScrolling = qScopeGuard([] {
			hotkey_fixture::tilingScrollingActive = false;
		});
		hotkey_fixture::tilingScrollingActive = true;

		auto staleCopy = Bind();
		{
			Hotkeys scoped(nullptr);
			QVERIFY(scoped.setPolicyBinds({tilingEntry("Super+BracketLeft", "movefocus l")}));
			staleCopy = manager->binds.first();
			QCOMPARE(staleCopy.action, Bind::Action::Dispatch);

			captured.clear();
			manager->fireBind(staleCopy, HotkeyManager::Phase::Press);
			QVERIFY(std::ranges::any_of(captured, [](const QString& message) {
				return message.contains("No shell generation");
			}));
			QVERIFY(!std::ranges::any_of(captured, [](const QString& message) {
				return message.contains("stale tiling");
			}));
		}
		// Destroying the owning Hotkeys object clears its overlay.
		QVERIFY(std::ranges::none_of(manager->binds, [](const Bind& bind) { return bind.policy; }));

		captured.clear();
		manager->fireBind(staleCopy, HotkeyManager::Phase::Press);
		QVERIFY(std::ranges::any_of(captured, [](const QString& message) {
			return message.contains("stale tiling");
		}));
		QVERIFY(!std::ranges::any_of(captured, [](const QString& message) {
			return message.contains("No shell generation");
		}));

		// Clearing through the manager also makes a queued copy stale.
		QVERIFY(manager->setPolicyBinds({tilingEntry("Super+BracketRight", "movefocus r")}));
		const auto clearedCopy = manager->binds.first();
		const auto queuedSerial = manager->serial;
		manager->clearPolicyBinds();
		captured.clear();
		manager->fireBind(clearedCopy, HotkeyManager::Phase::Press);
		QVERIFY(std::ranges::any_of(captured, [](const QString& message) {
			return message.contains("stale tiling");
		}));
		manager->onHookEvent(HookPressed, 0, queuedSerial);
		QVERIFY(manager->triggers.isEmpty());

		// A file reload drops the overlay and restores shipped binds.
		{
			QTemporaryDir root;
			QVERIFY(root.isValid());
			const auto originalOverride = qgetenv("CAELESTIA_WINDOWS_KEYBINDS");
			const auto revert = qScopeGuard([&] {
				if (originalOverride.isNull()) qunsetenv("CAELESTIA_WINDOWS_KEYBINDS");
				else qputenv("CAELESTIA_WINDOWS_KEYBINDS", originalOverride);
				manager->watcher.removePaths(manager->watcher.files() + manager->watcher.directories());
				manager->reloadTimer.stop();
				manager->shellDir.clear();
				manager->loaded = manager->parsed = false;
			});
			QVERIFY(QDir(root.path()).mkpath("defaults/windows"));
			QFile defaults(root.filePath("defaults/windows/keybinds.json"));
			const auto shipped = QByteArray(R"({"binds":[
				{"keys":"Super+A","action":"global","name":"caelestia:dashboard"}
			]})");
			QVERIFY(defaults.open(QIODevice::WriteOnly));
			QCOMPARE(defaults.write(shipped), shipped.size());
			defaults.close();
			qunsetenv("CAELESTIA_WINDOWS_KEYBINDS");
			manager->setShellDir(root.path());
			QVERIFY(manager->setPolicyBinds({tilingEntry("Super+BracketLeft", "movefocus l")}));
			QVERIFY(std::ranges::any_of(manager->binds, [](const Bind& bind) { return bind.policy; }));
			manager->reload();
			QVERIFY(std::ranges::none_of(manager->binds, [](const Bind& bind) { return bind.policy; }));
			QCOMPARE(manager->binds.size(), 1);
			QCOMPARE(manager->binds.first().keys, QString("Super+A"));
		}
	}

	// A facade that no longer owns the policy must not clear the new
	// owner's preset, whether it clears explicitly (the QML destruction
	// path calls stop() -> clearPolicyBinds()) or is destroyed. Transfer by
	// identical reapply and by a changed combined policy both move
	// ownership. The manager-level clear stays authoritative.
	void nonOwnerFacadeClearDoesNotDropTransferredPolicy() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		auto captured = QStringList();
		capturedLogSink = &captured;
		const auto previousHandler = qInstallMessageHandler(captureLogMessage);
		const auto restoreHandler = qScopeGuard([previousHandler] {
			capturedLogSink = nullptr;
			qInstallMessageHandler(previousHandler);
		});
		const auto restoreScrolling = qScopeGuard([] {
			hotkey_fixture::tilingScrollingActive = false;
		});
		hotkey_fixture::tilingScrollingActive = true;

		RoutingShortcut alpha("alpha"), beta("beta");
		manager->registerShortcut(&alpha);
		manager->registerShortcut(&beta);

		const auto triggerFor = [manager](const KeyCombo& combo) -> qsizetype {
			for (qsizetype i = 0; i < manager->triggers.size(); ++i) {
				if (manager->triggers.at(i).combo == combo) return i;
			}
			return -1;
		};
		const auto comboFor = [](const QString& keys) {
			auto combo = KeyCombo();
			auto error = QString();
			return parseKeys(keys, combo, error) ? combo : KeyCombo {.vk = 0xFF};
		};
		const auto policyKeys = [manager] {
			auto keys = QStringList();
			for (const auto& bind: manager->binds) {
				if (bind.policy) keys.append(bind.keys);
			}
			keys.sort();
			return keys;
		};
		const auto logContains = [&captured](const QString& text) {
			return std::ranges::any_of(captured, [&text](const QString& message) {
				return message.contains(text);
			});
		};

		const QVariantList identical {
		    policyEntry("Super+X", "alpha"),
		    tilingEntry("Super+BracketLeft", "movefocus l"),
		};
		const QVariantList identicalReleases {"Super+N"};
		const QStringList identicalKeys {"Super+BracketLeft", "Super+X"};

		// Identical reapply transfers ownership without rebuilding routing.
		auto* facadeA = new Hotkeys(nullptr);
		auto* facadeB = new Hotkeys(nullptr);
		QVERIFY(facadeA->setPolicyBinds(identical, identicalReleases));
		QVERIFY(manager->policyOwner == static_cast<QObject*>(facadeA));
		const auto identicalSerial = manager->serial;
		QVERIFY(facadeB->setPolicyBinds(identical, identicalReleases));
		QVERIFY(manager->policyOwner == static_cast<QObject*>(facadeB));
		QCOMPARE(manager->serial, identicalSerial);

		facadeA->clearPolicyBinds();
		QVERIFY(manager->policyOwner == static_cast<QObject*>(facadeB));
		QVERIFY(policyKeys() == identicalKeys);
		QCOMPARE(manager->policyReleases.size(), 1);
		QCOMPARE(manager->policyReleases.first().keys, QString("Super+N"));
		QCOMPARE(manager->serial, identicalSerial);
		QVERIFY(manager->policyApplied());

		delete facadeA;
		QVERIFY(manager->policyOwner == static_cast<QObject*>(facadeB));
		QVERIFY(policyKeys() == identicalKeys);
		QCOMPARE(manager->policyReleases.size(), 1);

		const auto alphaTrigger = triggerFor(comboFor("Super+X"));
		QVERIFY(alphaTrigger >= 0);
		manager->onHookEvent(HookPressed, static_cast<quint32>(alphaTrigger), manager->serial);
		manager->onHookEvent(HookReleased, static_cast<quint32>(alphaTrigger), manager->serial);
		QCOMPARE(alpha.presses, 1);
		QCOMPARE(alpha.releases, 1);
		QVERIFY(manager->pressedGlobals.isEmpty());

		captured.clear();
		const auto leftTrigger = triggerFor(comboFor("Super+BracketLeft"));
		QVERIFY(leftTrigger >= 0);
		manager->onHookEvent(HookPressed, static_cast<quint32>(leftTrigger), manager->serial);
		QVERIFY(logContains("No shell generation"));
		QVERIFY(!logContains("stale tiling"));

		// The owner still clears and tears down cleanly.
		facadeB->clearPolicyBinds();
		QVERIFY(manager->policyOwner == nullptr);
		QVERIFY(policyKeys().isEmpty());
		QVERIFY(manager->policyReleases.isEmpty());
		QVERIFY(manager->triggers.isEmpty());
		delete facadeB;
		QVERIFY(manager->triggers.isEmpty());

		// A changed combined policy takes ownership the same way.
		const QVariantList changed {
		    policyEntry("Super+Y", "beta"),
		    tilingEntry("Super+BracketRight", "movefocus r"),
		};
		const QStringList changedKeys {"Super+BracketRight", "Super+Y"};
		auto* facadeA2 = new Hotkeys(nullptr);
		auto* facadeB2 = new Hotkeys(nullptr);
		QVERIFY(facadeA2->setPolicyBinds(identical, identicalReleases));
		QVERIFY(manager->policyOwner == static_cast<QObject*>(facadeA2));
		QVERIFY(facadeB2->setPolicyBinds(changed, {"Super+M"}));
		QVERIFY(manager->policyOwner == static_cast<QObject*>(facadeB2));
		QVERIFY(policyKeys() == changedKeys);
		QCOMPARE(manager->policyReleases.size(), 1);
		QCOMPARE(manager->policyReleases.first().keys, QString("Super+M"));

		facadeA2->clearPolicyBinds();
		delete facadeA2;
		QVERIFY(manager->policyOwner == static_cast<QObject*>(facadeB2));
		QVERIFY(policyKeys() == changedKeys);
		QCOMPARE(manager->policyReleases.size(), 1);
		QCOMPARE(manager->policyReleases.first().keys, QString("Super+M"));

		const auto betaTrigger = triggerFor(comboFor("Super+Y"));
		QVERIFY(betaTrigger >= 0);
		QVERIFY(triggerFor(comboFor("Super+X")) < 0);
		manager->onHookEvent(HookPressed, static_cast<quint32>(betaTrigger), manager->serial);
		manager->onHookEvent(HookReleased, static_cast<quint32>(betaTrigger), manager->serial);
		QCOMPARE(beta.presses, 1);
		QCOMPARE(beta.releases, 1);

		captured.clear();
		const auto rightTrigger = triggerFor(comboFor("Super+BracketRight"));
		QVERIFY(rightTrigger >= 0);
		QVERIFY(triggerFor(comboFor("Super+BracketLeft")) < 0);
		manager->onHookEvent(HookPressed, static_cast<quint32>(rightTrigger), manager->serial);
		QVERIFY(logContains("No shell generation"));
		QVERIFY(!logContains("stale tiling"));

		// A refused apply never takes ownership, so its clear is harmless.
		auto* facadeRefused = new Hotkeys(nullptr);
		const auto snapshotBefore = hotkey_fixture::snapshot;
		const auto serialBefore = manager->serial;
		QVERIFY(!facadeRefused->setPolicyBinds({policyEntry("Super+L", "beta")}));
		QVERIFY(!facadeRefused->setPolicyBinds({tilingEntry("Super+BracketLeft", "movefocus r")}));
		QVERIFY(manager->policyOwner == static_cast<QObject*>(facadeB2));
		facadeRefused->clearPolicyBinds();
		delete facadeRefused;
		QVERIFY(manager->policyOwner == static_cast<QObject*>(facadeB2));
		QVERIFY(policyKeys() == changedKeys);
		QCOMPARE(manager->serial, serialBefore);
		QVERIFY(hotkey_fixture::snapshot == snapshotBefore);
		manager->onHookEvent(HookPressed, static_cast<quint32>(betaTrigger), manager->serial);
		manager->onHookEvent(HookReleased, static_cast<quint32>(betaTrigger), manager->serial);
		QCOMPARE(beta.presses, 2);
		QCOMPARE(beta.releases, 2);

		facadeB2->clearPolicyBinds();
		QVERIFY(manager->policyOwner == nullptr);
		QVERIFY(policyKeys().isEmpty());
		delete facadeB2;
		QVERIFY(manager->triggers.isEmpty());

		// Manager-level clear remains authoritative over a facade owner,
		// and a facade clear does not remove a manager-applied policy.
		auto* facadeD = new Hotkeys(nullptr);
		QVERIFY(facadeD->setPolicyBinds(identical, identicalReleases));
		QVERIFY(manager->policyOwner == static_cast<QObject*>(facadeD));
		manager->clearPolicyBinds();
		QVERIFY(manager->policyOwner == nullptr);
		QVERIFY(policyKeys().isEmpty());
		delete facadeD;
		QVERIFY(manager->triggers.isEmpty());

		QVERIFY(manager->setPolicyBinds(changed, {"Super+M"}));
		QVERIFY(manager->policyOwner == nullptr);
		auto* facadeE = new Hotkeys(nullptr);
		facadeE->clearPolicyBinds();
		QVERIFY(policyKeys() == changedKeys);
		delete facadeE;
		QVERIFY(policyKeys() == changedKeys);
		manager->clearPolicyBinds();
		QVERIFY(policyKeys().isEmpty());
	}

	// Policy installed while Scrolling later disables or changes layout:
	// every preset drops at execution with no dispatch and no fallback,
	// while an ordinary user dispatch bind keeps its existing route.
	void tilingPresetsRequireEffectiveScrolling() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		auto captured = QStringList();
		capturedLogSink = &captured;
		const auto previousHandler = qInstallMessageHandler(captureLogMessage);
		const auto restoreHandler = qScopeGuard([previousHandler] {
			capturedLogSink = nullptr;
			qInstallMessageHandler(previousHandler);
		});
		const auto restoreScrolling = qScopeGuard([] {
			hotkey_fixture::tilingScrollingActive = false;
		});

		Hotkeys hotkeys(nullptr);
		QVariantList binds;
		for (const auto& [keys, dispatch]: allTilingPresets()) binds.append(tilingEntry(keys, dispatch));
		QVERIFY(hotkeys.setPolicyBinds(binds));

		auto installed = QList<Bind>();
		for (const auto& bind: manager->binds) {
			if (bind.policy && bind.action == Bind::Action::Dispatch && bind.surface == "tiling") {
				installed.append(bind);
			}
		}
		QCOMPARE(installed.size(), 10);
		const auto queuedCopy = installed.first();

		const auto logContains = [&captured](const QString& text) {
			return std::ranges::any_of(captured, [&text](const QString& message) {
				return message.contains(text);
			});
		};

		// Tiling disabled or another layout effective: the policy entries
		// are still installed, but execution fails closed for all ten.
		hotkey_fixture::tilingScrollingActive = false;
		hotkey_fixture::tilingPresetDispatches.clear();
		for (const auto& bind: installed) {
			captured.clear();
			manager->fireBind(bind, HotkeyManager::Phase::Press);
			QVERIFY2(logContains("Scrolling inactive"), qPrintable(bind.argument));
			QVERIFY2(!logContains("No shell generation"), qPrintable(bind.argument));
		}
		// A copy queued before the disable drops the same way.
		captured.clear();
		manager->fireBind(queuedCopy, HotkeyManager::Phase::Press);
		QVERIFY(logContains("Scrolling inactive"));
		QVERIFY(hotkey_fixture::tilingPresetDispatches.isEmpty());

		// An ordinary dispatch bind is not gated by the preset rule.
		auto ordinary = Bind();
		ordinary.keys = QStringLiteral("Super+L");
		ordinary.action = Bind::Action::Dispatch;
		ordinary.argument = QStringLiteral("movewindow l");
		captured.clear();
		manager->fireBind(ordinary, HotkeyManager::Phase::Press);
		QVERIFY(logContains("No shell generation"));
		QVERIFY(!logContains("Scrolling inactive"));

		// With effective Scrolling the same installed presets pass the
		// execution gate and reach the shell dispatch check.
		hotkey_fixture::tilingScrollingActive = true;
		for (const auto& bind: installed) {
			captured.clear();
			manager->fireBind(bind, HotkeyManager::Phase::Press);
			QVERIFY2(logContains("No shell generation"), qPrintable(bind.argument));
			QVERIFY2(!logContains("Scrolling inactive"), qPrintable(bind.argument));
		}
	}

	void policyListenerDisappearancePassesThroughAndKeepsOff() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		auto first = std::make_unique<RoutingShortcut>("launcher");
		manager->registerShortcut(first.get());
		QVERIFY(manager->setPolicyBinds({
		    policyEntry("Super", "launcher", true),
		    policyEntry("Super+W", "caelestia:surfaceOff"),
		}));
		const auto serial = manager->serial;
		QCOMPARE(manager->triggers.size(), 2);
		QVERIFY(!hotkey_fixture::snapshot->nativeSuperTap);
		QVERIFY(manager->setPolicyBinds({
		    policyEntry("Super", "launcher", true),
		    policyEntry("Super+W", "caelestia:surfaceOff"),
		}));
		QCOMPARE(manager->serial, serial);

		first.reset();
		QCOMPARE(manager->triggers.size(), 1);
		QVERIFY(hotkey_fixture::snapshot->nativeSuperTap);
		RoutingShortcut second("launcher");
		manager->registerShortcut(&second);
		QCOMPARE(manager->triggers.size(), 2);
		second.setProperty("name", "differentTarget");
		QCOMPARE(manager->triggers.size(), 1);
		second.setProperty("name", "launcher");
		QCOMPARE(manager->triggers.size(), 2);
		manager->unregisterShortcut(&second);
		QCOMPARE(manager->triggers.size(), 1);
		QCOMPARE(hotkey_fixture::snapshot->triggers.front().combo.vk, uint8_t('W'));
	}

	void clearingLastPolicyRouteBalancesPressAndDrainsPhysicalKeys() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		RoutingShortcut power("powerMenu");
		manager->registerShortcut(&power);
		QVERIFY(manager->setPolicyBinds({policyEntry("Super+X", "powerMenu", true)}));
		QObject::connect(&power, &RoutingShortcut::receivedPress, manager, &HotkeyManager::clearPolicyBinds);
		hotkey_fixture::trackedKeyDown = true;
		manager->onHookEvent(HookReleased, 0, manager->serial);
		QCOMPARE(power.presses, 1);
		QCOMPARE(power.releases, 1);
		QVERIFY(manager->triggers.isEmpty());
		QVERIFY(hotkey_fixture::snapshot->triggers.empty());
		QVERIFY(manager->hookActive());
		if (!taskbarShortcutFilterEnabled()) {
			QVERIFY(manager->routingDrainTimer.isActive());
			hotkey_fixture::trackedKeyDown = false;
			QTRY_VERIFY(!manager->hookActive());
		}
	}

	void submapMembershipRoutesOnlyTheGlobalMapInitially() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		manager->unregisterAll();
		manager->parse(R"({"binds":[
			{"keys":"Super+R","action":"global","name":"enter"},
			{"keys":"H","submap":"resize","action":"global","name":"resize"}
		]})", "fixture");
		manager->registerAll();
		QCOMPARE(manager->triggers.size(), 1);
		QCOMPARE(hotkey_fixture::snapshot->triggers.size(), size_t(1));
		manager->unregisterAll();
	}

	void submapWindowCallbacksDeliverOnlyTheSelectedBinds() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		manager->parse(R"({"binds":[
			{"keys":"Super+R","action":"global","name":"global"},
			{"keys":"H","submap":"resize","action":"global","name":"resize"},
			{"keys":"H","submap":"move","action":"global","name":"move"},
			{"keys":"Ctrl","submap":"resize","onRelease":true,"action":"global","name":"tap"}
		]})", "fixture");
		RoutingShortcut global("global"), resize("resize"), move("move"), tap("tap");
		Hotkeys qml(nullptr);
		QSignalSpy submapChanges(&qml, &Hotkeys::activeSubmapChanged);
		QVERIFY(!qml.metaObject()->property(qml.metaObject()->indexOfProperty("activeSubmap")).isWritable());
		for (auto* shortcut: {&global, &resize, &move, &tap}) manager->registerShortcut(shortcut);
		manager->registerAll();
		auto deliver = [&](HookEvent event, quint32 id, quint32 serial) {
			HotkeyManager::messageWindowProc(
			    manager->messageWindow,
			    WM_APP + 16 + event,
			    hookEventWParam(id, hotkey_fixture::generation),
			    hookEventLParam(serial, hotkey_fixture::generation)
			);
		};
		const auto oldSerial = manager->serial;
		deliver(HookPressed, 0, oldSerial);
		QCOMPARE(global.presses, 1);
		QVERIFY(manager->setSubmap("resize"));
		QCOMPARE(global.releases, 1); // No held GlobalShortcut leaks across modes.
		QCOMPARE(manager->activeSubmap(), QString("resize"));
		QCOMPARE(qml.activeSubmap(), QString("resize"));
		QCOMPARE(submapChanges.size(), 1);
		QCOMPARE(manager->triggers.size(), 2);
		QCOMPARE(hotkey_fixture::snapshot->triggers.size(), size_t(2));
		deliver(HookPressed, 0, oldSerial); // Queued event from the old map.
		QCOMPARE(resize.presses, 0);
		deliver(HookPressed, 0, manager->serial);
		deliver(HookReleased, 0, manager->serial);
		deliver(HookTapped, 1, manager->serial);
		QCOMPARE(resize.presses, 1);
		QCOMPARE(resize.releases, 1);
		QCOMPARE(tap.presses, 1);
		QCOMPARE(tap.releases, 1);
		QCOMPARE(tap.source, std::optional(qs::windows::ActivationSource::Hook));
		auto refusal = QString();
		QVERIFY(!manager->setSubmap("missing", &refusal));
		QCOMPARE(refusal, QString("invalid-target"));
		QCOMPARE(manager->activeSubmap(), QString("resize"));
		QVERIFY(manager->setSubmap("move"));
		deliver(HookPressed, 0, manager->serial);
		QCOMPARE(move.presses, 1);
		QCOMPARE(resize.presses, 1);
		QVERIFY(manager->setSubmap("reset"));
		QVERIFY(manager->activeSubmap().isEmpty());
		QCOMPARE(move.releases, 1);
		QCOMPARE(manager->triggers.size(), 1);
	}

	void staleHookGenerationEventsAreDroppedAfterReset() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		manager->parse(R"({"binds":[
			{"keys":"Super+R","action":"global","name":"global"}
		]})", "fixture");
		RoutingShortcut global("global");
		manager->registerShortcut(&global);
		manager->registerAll();
		auto deliver = [&](HookEvent event, quint32 id, uint64_t generation) {
			HotkeyManager::messageWindowProc(
			    manager->messageWindow,
			    WM_APP + 16 + event,
			    hookEventWParam(id, generation),
			    hookEventLParam(manager->serial, generation)
			);
		};

		const auto oldGeneration = hotkey_fixture::generation;
		deliver(HookPressed, 0, oldGeneration);
		QCOMPARE(global.presses, 1);
		// Teardown invalidates the active generation before publishing reset.
		hotkey_fixture::generation++;
		deliver(HookReset, 0, hotkey_fixture::generation);
		deliver(HookPressed, 0, oldGeneration);
		QCOMPARE(global.presses, 1);
		deliver(HookPressed, 0, hotkey_fixture::generation);
		QCOMPARE(global.presses, 2);
	}

	void staleGenerationInputObserverMessagesAreIgnored() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		QCOMPARE(manager->inputSettle.arm({'A'}), InputSettle::Result::Waiting);
		manager->gateActive = true;
		QSignalSpy settled(manager, &HotkeyManager::chordReleaseSettled);
		QSignalSpy cancelled(manager, &HotkeyManager::chordReleaseCancelled);
		const auto oldGeneration = hotkey_fixture::generation;
		hotkey_fixture::generation++;
		auto sendKey = [&](uint8_t vk, bool up, uint64_t generation) {
			HotkeyManager::messageWindowProc(
			    manager->messageWindow,
			    WM_APP + 32,
			    inputObserverWParam(vk, up, generation),
			    hookEventLParam(0, generation)
			);
		};
		auto sendReset = [&](uint64_t generation) {
			HotkeyManager::messageWindowProc(
			    manager->messageWindow,
			    WM_APP + 33,
			    inputObserverWParam(0, false, generation),
			    hookEventLParam(0, generation)
			);
		};

		sendKey('A', true, oldGeneration);
		sendReset(oldGeneration);
		QVERIFY(manager->gateActive);
		QVERIFY(manager->inputSettle.pending());
		QCOMPARE(settled.count(), 0);
		QCOMPARE(cancelled.count(), 0);

		sendKey('A', true, hotkey_fixture::generation);
		QVERIFY(!manager->gateActive);
		QCOMPARE(settled.count(), 1);
		QCOMPARE(cancelled.count(), 0);
	}

	void submapRegisteredHotkeysAndLifecycleUseTheSameWindowCallback() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		hotkey_fixture::registerChords = true;
		manager->parse(R"({"binds":[
			{"keys":"Ctrl+F10","action":"global","name":"global"},
			{"keys":"H","submap":"resize","action":"global","name":"resize"}
		]})", "fixture");
		RoutingShortcut resize("resize");
		manager->registerShortcut(&resize);
		manager->registerAll();
		QVERIFY(manager->setSubmap("resize"));
		QVERIFY(manager->hookActive()); // Desktop reset even with only WM_HOTKEY binds.
		QCOMPARE(manager->triggers.at(0).mechanism, Bind::Mechanism::Hotkey);
		const auto resizeHotkeyId = manager->triggers.at(0).hotkeyId;
		QVERIFY(resizeHotkeyId > 0);
		HotkeyManager::messageWindowProc(manager->messageWindow, WM_HOTKEY, static_cast<WPARAM>(resizeHotkeyId), 0);
		QCOMPARE(resize.presses, 1);
		QCOMPARE(resize.source, std::optional(qs::windows::ActivationSource::Hotkey));
		HotkeyManager::messageWindowProc(
		    manager->messageWindow,
		    WM_APP + 16 + HookReset,
		    hookEventWParam(0, hotkey_fixture::generation),
		    hookEventLParam(manager->serial, hotkey_fixture::generation)
		);
		QVERIFY(manager->activeSubmap().isEmpty());
		QCOMPARE(resize.releases, 1);
		QVERIFY(manager->setSubmap("resize"));
		manager->reload(); // No config: reload must still cancel the selected map.
		QVERIFY(manager->activeSubmap().isEmpty());
	}

	void retiredHotkeyIdDoesNotDispatchAfterSubmapReset() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		hotkey_fixture::registerChords = true;
		manager->parse(R"({"binds":[
			{"keys":"Ctrl+F10","action":"global","name":"global"},
			{"keys":"Escape","submap":"resize","action":"dispatch","dispatch":"submap reset"}
		]})", "fixture");
		RoutingShortcut global("global");
		manager->registerShortcut(&global);
		manager->registerAll();
		QCOMPARE(manager->triggers.size(), 1);
		QCOMPARE(manager->triggers.at(0).mechanism, Bind::Mechanism::Hotkey);
		const auto initialGlobalId = manager->triggers.at(0).hotkeyId;
		QVERIFY(initialGlobalId > 0);

		QVERIFY(manager->setSubmap("resize"));
		QCOMPARE(manager->triggers.size(), 1);
		QCOMPARE(manager->triggers.at(0).mechanism, Bind::Mechanism::Hotkey);
		const auto escapeId = manager->triggers.at(0).hotkeyId;
		QVERIFY(escapeId > 0);
		QVERIFY(escapeId != initialGlobalId);

		// Recovery resets back to the global map; slot 0 is now Ctrl+F10 again
		// under a fresh registration ID.
		HotkeyManager::messageWindowProc(
		    manager->messageWindow,
		    WM_APP + 16 + HookReset,
		    hookEventWParam(0, hotkey_fixture::generation),
		    hookEventLParam(manager->serial, hotkey_fixture::generation)
		);
		QVERIFY(manager->activeSubmap().isEmpty());
		QCOMPARE(manager->triggers.size(), 1);
		QCOMPARE(manager->triggers.at(0).mechanism, Bind::Mechanism::Hotkey);
		const auto recoveredGlobalId = manager->triggers.at(0).hotkeyId;
		QVERIFY(recoveredGlobalId > 0);
		QVERIFY(recoveredGlobalId != escapeId);
		QVERIFY(recoveredGlobalId != initialGlobalId);

		// Queued WM_HOTKEY deliveries for retired IDs must not hit the new slot 0 bind.
		HotkeyManager::messageWindowProc(manager->messageWindow, WM_HOTKEY, static_cast<WPARAM>(escapeId), 0);
		HotkeyManager::messageWindowProc(manager->messageWindow, WM_HOTKEY, static_cast<WPARAM>(initialGlobalId), 0);
		QCOMPARE(global.presses, 0);

		HotkeyManager::messageWindowProc(manager->messageWindow, WM_HOTKEY, static_cast<WPARAM>(recoveredGlobalId), 0);
		QCOMPARE(global.presses, 1);
	}

	void submapConflictsStayLocalAndEscapeIsNotImplicit() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		manager->parse(R"({"binds":[
			{"keys":"H","action":"global","name":"global"},
			{"keys":"H","submap":"resize","action":"global","name":"one"},
			{"keys":"H","submap":"resize","action":"global","name":"two"},
			{"keys":"Escape","submap":"move","action":"dispatch","dispatch":"submap reset"}
		]})", "fixture");
		manager->registerAll();
		QVERIFY(manager->setSubmap("resize"));
		QCOMPARE(manager->triggers.size(), 1);
		QCOMPARE(manager->triggers.at(0).binds.size(), 2); // Existing multi-action order.
		QCOMPARE(manager->triggers.at(0).combo.vk, uint8_t('H'));
		QVERIFY(manager->setSubmap("move"));
		QCOMPARE(manager->triggers.at(0).combo.vk, uint8_t(VK_ESCAPE));
		QVERIFY(manager->setSubmap(""));
		QVERIFY(manager->activeSubmap().isEmpty());
	}

	void submapEntryRefusesWithoutLifecycleNotifications() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		hotkey_fixture::registerChords = true;
		hotkey_fixture::canStart = false;
		manager->parse(R"({"binds":[
			{"keys":"Ctrl+F10","action":"global","name":"global"},
			{"keys":"H","submap":"resize","action":"global","name":"resize"}
		]})", "fixture");
		manager->registerAll();
		auto refusal = QString();
		QVERIFY(!manager->setSubmap("resize", &refusal));
		QCOMPARE(refusal, QString("operation-unsupported"));
		QVERIFY(manager->activeSubmap().isEmpty());
		QCOMPARE(manager->triggers.size(), 1);
		QCOMPARE(manager->triggers.at(0).combo.vk, uint8_t(VK_F10));
	}

	void hookBindsBecomeAvailableAfterRecoveryWithoutReloading() {
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		hotkey_fixture::canStart = false;
		manager->parse(R"({"binds":[{"keys":"Super+R","action":"global","name":"fixture"}]})", "fixture");
		manager->registerAll();
		QVERIFY(manager->hookRequested);
		QVERIFY(!manager->hookActive());
		QCOMPARE(manager->bindsInfo().front().toMap()["mechanism"].toString(), QString("unavailable"));
		auto snapshot = hotkey_fixture::snapshot;
		QSignalSpy changed(manager, &HotkeyManager::bindsChanged);
		hotkey_fixture::running = true;
		manager->onHookEvent(HookStatusChanged, 0, 0);
		QCOMPARE(changed.count(), 1);
		QVERIFY(manager->hookActive());
		QCOMPARE(manager->bindsInfo().front().toMap()["mechanism"].toString(), QString("hook"));
		QVERIFY(hotkey_fixture::snapshot == snapshot);
	}

	void hookTappedDeliversEveryModifierTapCallback() {
		// The hook's onModifier/postAll path delivers a lone modifier tap with
		// HookTapped. keyboard_hook_test proves the post; this proves the
		// callback it lands on, for every modifier, so a dropped or misrouted
		// tap message cannot pass while only the tap decision is tested.
		using namespace qs::windows::hotkeys;
		auto* manager = HotkeyManager::instance();
		manager->parse(R"({"binds":[
			{"keys":"Super","onRelease":true,"action":"global","name":"super"},
			{"keys":"Ctrl","onRelease":true,"action":"global","name":"ctrl"},
			{"keys":"Shift","onRelease":true,"action":"global","name":"shift"},
			{"keys":"Alt","onRelease":true,"action":"global","name":"alt"}
		]})", "fixture");
		RoutingShortcut super("super"), ctrl("ctrl"), shift("shift"), alt("alt");
		for (auto* shortcut: {&super, &ctrl, &shift, &alt}) manager->registerShortcut(shortcut);
		manager->registerAll();
		QCOMPARE(manager->triggers.size(), 4);
		auto deliver = [&](HookEvent event, quint32 id, quint32 serial) {
			HotkeyManager::messageWindowProc(
			    manager->messageWindow,
			    WM_APP + 16 + event,
			    hookEventWParam(id, hotkey_fixture::generation),
			    hookEventLParam(serial, hotkey_fixture::generation)
			);
		};

		// A stale serial (the map changed under the hook) and a trigger index
		// that no longer exists are both dropped.
		deliver(HookTapped, 0, manager->serial - 1);
		deliver(HookTapped, 99, manager->serial);
		QCOMPARE(super.presses, 0);
		QCOMPARE(ctrl.presses, 0);
		QCOMPARE(shift.presses, 0);
		QCOMPARE(alt.presses, 0);

		// The tap bind fires from HookTapped alone: a press from the same
		// trigger must not deliver it, so a dropped tap post is observable.
		for (quint32 id = 0; id < 4; ++id) deliver(HookPressed, id, manager->serial);
		QCOMPARE(super.presses, 0);
		QCOMPARE(ctrl.presses, 0);
		QCOMPARE(shift.presses, 0);
		QCOMPARE(alt.presses, 0);

		for (quint32 id = 0; id < 4; ++id) deliver(HookTapped, id, manager->serial);
		for (auto* shortcut: {&super, &ctrl, &shift, &alt}) {
			QCOMPARE(shortcut->presses, 1);
			QCOMPARE(shortcut->releases, 1);
			QCOMPARE(shortcut->source, std::optional(qs::windows::ActivationSource::Hook));
		}
		// A repeated tap message is a second tap, not a lost one.
		deliver(HookTapped, 1, manager->serial);
		QCOMPARE(ctrl.presses, 2);
		QCOMPARE(super.presses, 1);
	}

	void legacyDefaultsPreserveUserChordsAndShortcutIdentity() {
		using qs::windows::hotkeys::Bind;
		using qs::windows::hotkeys::mergeDefaults;
		auto global = [](uint8_t modifiers, uint8_t vk, const QString& name) {
			Bind bind;
			bind.action = Bind::Action::Global;
			bind.combo.mods = modifiers;
			bind.combo.vk = vk;
			bind.appid = "caelestia";
			bind.name = name;
			return bind;
		};
		const QList<Bind> defaults {
		    global(0, VK_SNAPSHOT, "screenshot"),
		    global(ModSuper | ModShift, 'S', "screenshotFreeze"),
		    global(ModSuper | ModShift, 'R', "record"),
		    global(ModSuper, 'K', "showall"),
		};
		// Raw file names must follow the same normalization as parsed binds.
		// Previously all three colon-prefixed since defaults were skipped.
		const auto introduced = qs::windows::hotkeys::introducedDefaults(
		    QJsonDocument::fromJson(R"({"binds":[
		        {"name":"caelestia:screenshot","since":"1"},
		        {"name":"caelestia:screenshotFreeze","since":"1"},
		        {"name":"caelestia:record","since":"1"},
		        {"name":"caelestia:showall"}
		    ]})").object().value("binds").toArray());
		const auto launcher = global(0, VK_SNAPSHOT, "launcher");
		QList<Bind> binds {launcher};
		mergeDefaults(binds, defaults, introduced);
		QCOMPARE(binds.size(), 3);
		QCOMPARE(binds.at(0).name, launcher.name);
		QCOMPARE(binds.at(0).combo, launcher.combo);
		QCOMPARE(binds.at(1).name, "screenshotFreeze");
		QCOMPARE(binds.at(2).name, "record");
		mergeDefaults(binds, defaults, introduced);
		QCOMPARE(binds.size(), 3); // No duplicate on another merge.

		binds.clear();
		mergeDefaults(binds, defaults, introduced);
		QCOMPARE(binds.size(), 3); // Only defaults carrying a since marker.
		for (qsizetype i = 0; i < binds.size(); i++) {
			QCOMPARE(binds.at(i).combo, defaults.at(i).combo);
		}

		for (auto action: {Bind::Action::Global, Bind::Action::Native}) {
			auto screenshot = global(ModCtrl | ModAlt, 'S', "screenshot");
			screenshot.action = action;
			binds = {screenshot};
			mergeDefaults(binds, defaults, introduced);
			QCOMPARE(binds.size(), 3);
			QCOMPARE(binds.at(0).combo, screenshot.combo);
			QCOMPARE(binds.at(0).action, action);
			QCOMPARE(binds.at(1).name, "screenshotFreeze");
			QCOMPARE(binds.at(2).name, "record");
		}
		// A different application or a non-shortcut action does not reserve
		// Caelestia's shortcut name on another chord.
		auto other = global(ModCtrl | ModAlt, 'S', "screenshot");
		other.appid = "other";
		binds = {other};
		mergeDefaults(binds, defaults, introduced);
		QCOMPARE(binds.size(), 4);
		other.appid = "caelestia";
		other.action = Bind::Action::Exec;
		binds = {other};
		mergeDefaults(binds, defaults, introduced);
		QCOMPARE(binds.size(), 4);

		// Explicit appid and colon-prefixed names identify the same shortcut;
		// another app's since marker must not introduce Caelestia's shortcut.
		const auto explicitApp = qs::windows::hotkeys::introducedDefaults(
		    QJsonArray {QJsonObject {{"appid", "caelestia"}, {"name", "screenshot"}, {"since", "1"}}});
		binds.clear();
		mergeDefaults(binds, defaults, explicitApp);
		QCOMPARE(binds.size(), 1);
		QCOMPARE(binds.first().name, "screenshot");
		const auto otherApp = qs::windows::hotkeys::introducedDefaults(
		    QJsonArray {QJsonObject {{"name", "other:screenshot"}, {"since", "1"}}});
		binds.clear();
		mergeDefaults(binds, defaults, otherApp);
		QVERIFY(binds.isEmpty());

		// A user bind on the same chord inside a submap does not reserve the
		// global default.
		auto inSubmap = global(0, VK_SNAPSHOT, "resizeGrow");
		inSubmap.submap = "resize";
		binds = {inSubmap};
		mergeDefaults(binds, defaults, introduced);
		QCOMPARE(binds.size(), 4);
		QCOMPARE(binds.at(1).name, "screenshot");

		auto exec = [](uint8_t modifiers, uint8_t vk, const QString& name, bool elevate = false) {
			Bind bind;
			bind.action = Bind::Action::Exec;
			bind.combo.mods = modifiers;
			bind.combo.vk = vk;
			bind.name = name;
			bind.argument = name + ".exe";
			bind.elevate = elevate;
			return bind;
		};
		const QList<Bind> execDefaults {exec(ModSuper, VK_RETURN, "terminal", true)};
		const auto introducedExec = qs::windows::hotkeys::introducedDefaults(
		    QJsonArray {QJsonObject {
		        {"action", "exec"},
		        {"id", "terminal"},
		        {"command", "terminal.exe"},
		        {"since", "1"},
		    }});
		binds.clear();
		mergeDefaults(binds, execDefaults, introducedExec);
		QCOMPARE(binds.size(), 1);
		QCOMPARE(binds.first().name, "terminal");
		QVERIFY(binds.first().elevate);

		// A user's chord and a user's exec/native identity both reserve the new
		// default; a global shortcut with the same display name does not.
		auto userChord = exec(ModSuper, VK_RETURN, "other");
		binds = {userChord};
		mergeDefaults(binds, execDefaults, introducedExec);
		QCOMPARE(binds.size(), 1);
		QCOMPARE(binds.first().name, "other");
		auto sameName = exec(ModCtrl | ModAlt, 'T', "terminal");
		binds = {sameName};
		mergeDefaults(binds, execDefaults, introducedExec);
		QCOMPARE(binds.size(), 1);
		QCOMPARE(binds.first().combo, sameName.combo);
		auto sameGlobalName = global(ModCtrl | ModAlt, 'T', "terminal");
		binds = {sameGlobalName};
		mergeDefaults(binds, execDefaults, introducedExec);
		QCOMPARE(binds.size(), 2);
	}

	void superChordStaysOnTheHookByDefault() {
		// A chord with the Windows key keeps its original routing: the hook
		// consumes it before the desktop supervisor, and refuses it over an
		// elevated foreground app.
		QVERIFY(!shouldRegisterHotkey(HookTrigger::Combo, ModCtrl | ModSuper, 'I', false));
		QVERIFY(!shouldRegisterHotkey(HookTrigger::Combo, ModSuper, '5', false));
		QVERIFY(!shouldRegisterHotkey(HookTrigger::Combo, ModSuper, 'B', false));

		auto mechanism = resolveTriggerMechanism(HookTrigger::Combo, ModCtrl | ModSuper, false);

		QVERIFY(!mechanism.hotkey);
		QVERIFY(mechanism.hook);
		QVERIFY(!mechanism.mask);
	}

	void registerOptInRegistersASuperChord() {
		// Regression: an opted-in Ctrl+Super+I chord arrived as a private hook message,
		// which carries no foreground permission, so the window it opened stayed
		// behind the focused application. An opted-in chord goes to
		// RegisterHotKey so Windows delivers WM_HOTKEY.
		QVERIFY(shouldRegisterHotkey(HookTrigger::Combo, ModCtrl | ModSuper, 'I', true));

		auto mechanism = resolveTriggerMechanism(HookTrigger::Combo, ModCtrl | ModSuper, true);

		QVERIFY(mechanism.hotkey);
		QVERIFY(!mechanism.hook);
		// RegisterHotKey consumes the chord, so the hook only adds the masking
		// tap that keeps the Start menu closed on the Windows key release.
		QVERIFY(mechanism.mask);
	}

	void refusedOptInFallsBackToTheHook() {
		// Windows reserves some Win+<Key> combinations; RegisterHotKey refuses
		// them and the hook must keep overriding them.
		auto mechanism = resolveTriggerMechanism(HookTrigger::Combo, ModSuper, false);

		QVERIFY(!mechanism.hotkey);
		QVERIFY(mechanism.hook);
		QVERIFY(!mechanism.mask);
	}

	void optInNeverRegistersWhatTheSupervisorConsumes() {
		// With hideTaskbar on, the supervisor's keyboard filter swallows these
		// before Windows could deliver WM_HOTKEY, so they must stay on the hook
		// even when a bind asks for registration.
		QVERIFY(supervisorOwnsChord(ModSuper, '1'));
		QVERIFY(supervisorOwnsChord(ModSuper, '9'));
		QVERIFY(supervisorOwnsChord(ModSuper | ModShift, '3'));
		QVERIFY(supervisorOwnsChord(ModSuper | ModCtrl, '3'));
		QVERIFY(supervisorOwnsChord(ModSuper | ModAlt, '3'));
		QVERIFY(supervisorOwnsChord(ModSuper, 'B'));
		QVERIFY(supervisorOwnsChord(ModSuper, 'T'));
		QVERIFY(supervisorOwnsChord(ModSuper | ModShift, 'T'));
		QVERIFY(supervisorOwnsChord(ModSuper | ModAlt, VK_RETURN));

		QVERIFY(!shouldRegisterHotkey(HookTrigger::Combo, ModSuper, '1', true));
		QVERIFY(!shouldRegisterHotkey(HookTrigger::Combo, ModSuper, 'B', true));
		QVERIFY(!shouldRegisterHotkey(HookTrigger::Combo, ModSuper | ModAlt, '2', true));
	}

	void supervisorSetMatchesItsExactModifierRules() {
		// Mirrors TaskbarShortcutPolicy.Matches: an extra modifier leaves the
		// chord alone.
		QVERIFY(!supervisorOwnsChord(ModSuper | ModCtrl | ModShift, '1'));
		QVERIFY(!supervisorOwnsChord(ModSuper | ModAlt | ModShift, '1'));
		QVERIFY(!supervisorOwnsChord(ModSuper | ModCtrl, 'B'));
		QVERIFY(!supervisorOwnsChord(ModSuper | ModCtrl, 'T'));
		QVERIFY(!supervisorOwnsChord(ModSuper, VK_RETURN));
		QVERIFY(!supervisorOwnsChord(ModCtrl | ModSuper, 'I'));
		QVERIFY(!supervisorOwnsChord(ModSuper | ModShift, 'N'));
		// Not a Windows chord at all.
		QVERIFY(!supervisorOwnsChord(ModCtrl, '1'));
		QVERIFY(!supervisorOwnsChord(0, 'T'));
	}

	void plainChordRegistersWithoutOptIn() {
		// Chords without the Windows key were always registered first.
		QVERIFY(shouldRegisterHotkey(HookTrigger::Combo, ModCtrl | ModShift, 'K', false));

		auto mechanism = resolveTriggerMechanism(HookTrigger::Combo, ModCtrl | ModShift, true);

		QVERIFY(mechanism.hotkey);
		QVERIFY(!mechanism.hook);
		QVERIFY(!mechanism.mask);
	}

	void loneModifierTapAndHoldAlwaysUseTheHook() {
		QVERIFY(!shouldRegisterHotkey(HookTrigger::Tap, ModSuper, 0, true));
		QVERIFY(!shouldRegisterHotkey(HookTrigger::Hold, ModSuper, 0, true));

		for (auto kind: {HookTrigger::Tap, HookTrigger::Hold}) {
			auto mechanism = resolveTriggerMechanism(kind, ModSuper, true);

			QVERIFY(!mechanism.hotkey);
			QVERIFY(mechanism.hook);
			QVERIFY(!mechanism.mask);
		}
	}

	void swallowedSuperChordMasksItsWinRelease() {
		// Regression: Win+V opened Explorer's clipboard flyout next to the
		// shell's picker even though the hook had already swallowed V. The
		// physical Win-up completes the key sequence for the system, so a
		// swallowed Super chord must end like a lone Super tap: mask the
		// release, replay it and keep the physical one.
		auto plan = planModifierRelease(ModSuper, true, false, false, false, false);

		QVERIFY(plan.maskAndReplay);
		QVERIFY(!plan.postTap);

		// A swallowed chord wins over a stale tap candidate: the launcher must
		// not fire after a chord.
		plan = planModifierRelease(ModSuper, true, false, true, false, false);
		QVERIFY(plan.maskAndReplay);
		QVERIFY(!plan.postTap);

		// A Super+drag already masked the sequence when it began, but the
		// swallowed chord still owns the release.
		plan = planModifierRelease(ModSuper, true, false, false, false, true);
		QVERIFY(plan.maskAndReplay);
		QVERIFY(!plan.postTap);

		// The other Windows key still being held leaves the release to it.
		plan = planModifierRelease(ModSuper, true, true, false, false, false);
		QVERIFY(!plan.maskAndReplay);

		// UIPI blocks the replay over an elevated foreground, so the physical
		// release is passed instead of being swallowed without a replay.
		plan = planModifierRelease(ModSuper, true, false, false, true, false);
		QVERIFY(!plan.maskAndReplay);
	}

	void modifierReleasePlanLeavesTheOtherReleasesAlone() {
		// Only the Win key has a release path that still runs the shell's own
		// Win+<key> handling; an Alt chord's menu bar is already masked when
		// the chord is swallowed.
		QVERIFY(!planModifierRelease(ModAlt, true, false, false, false, false).maskAndReplay);

		// A Win press without a swallowed chord keeps passing through.
		QVERIFY(!planModifierRelease(ModSuper, false, false, false, false, false).maskAndReplay);

		// An elevated foreground also passes a lone tap's release through.
		QVERIFY(!planModifierRelease(ModAlt, false, false, true, true, false).maskAndReplay);
	}

	void everyModifierTapStillFires() {
		// Regression: the release plan rejected Ctrl and Shift before the tap
		// was posted, so {"keys":"Ctrl","onRelease":true} stopped firing. A
		// Ctrl or Shift tap posts without masking; Win and Alt keep their mask
		// and replayed release.
		auto ctrl = planModifierRelease(ModCtrl, false, false, true, false, false);
		QVERIFY(!ctrl.maskAndReplay);
		QVERIFY(ctrl.postTap);

		auto shift = planModifierRelease(ModShift, false, false, true, false, false);
		QVERIFY(!shift.maskAndReplay);
		QVERIFY(shift.postTap);

		auto alt = planModifierRelease(ModAlt, false, false, true, false, false);
		QVERIFY(alt.maskAndReplay);
		QVERIFY(alt.postTap);

		auto win = planModifierRelease(ModSuper, false, false, true, false, false);
		QVERIFY(win.maskAndReplay);
		QVERIFY(win.postTap);

		// A held other side or an elevated foreground still suppresses taps.
		QVERIFY(!planModifierRelease(ModCtrl, false, true, true, false, false).postTap);
		QVERIFY(!planModifierRelease(ModShift, false, false, true, true, false).postTap);
	}

	void altTapSurvivesASuperDrag() {
		// Regression: a Super+drag set the Super-chord flag and it stayed set
		// until the next Win press. The plan applied it to Alt too, so the next
		// Alt tap silently did nothing.
		auto alt = planModifierRelease(ModAlt, false, false, true, false, true);
		QVERIFY(alt.maskAndReplay);
		QVERIFY(alt.postTap);

		// Ctrl and Shift are not part of the Windows key sequence either.
		QVERIFY(planModifierRelease(ModCtrl, false, false, true, false, true).postTap);
		QVERIFY(planModifierRelease(ModShift, false, false, true, false, true).postTap);

		// The flag still suppresses the Win tap it was set for.
		QVERIFY(!planModifierRelease(ModSuper, false, false, true, false, true).postTap);
	}

	void loneTapFallsBackWhenTheReplayFails() {
		// The lone-Super tap used to swallow the physical release whenever it
		// posted a tap, even when SendInput refused the replay, which could
		// leave the Windows key logically down. Pass the physical release when
		// the injection was incomplete, exactly as the swallowed-chord path
		// does.
		auto tap = planModifierRelease(ModSuper, false, false, true, false, false);
		QVERIFY(tap.maskAndReplay);
		QVERIFY(tap.postTap);
		QVERIFY(swallowModifierRelease(tap, true));
		QVERIFY(!swallowModifierRelease(tap, false));

		// A Ctrl tap never injects, so its release always passes through.
		auto ctrl = planModifierRelease(ModCtrl, false, false, true, false, false);
		QVERIFY(!swallowModifierRelease(ctrl, false));
	}
};

int main(int argc, char** argv) {
	QCoreApplication app(argc, argv);
	HotkeysRoutingTest test;
	return QTest::qExec(&test, argc, argv);
}

#include "hotkeys_routing_test.moc"
