#pragma once

#include <qt_windows.h>

#include <qcontainerfwd.h>
#include <qfilesystemwatcher.h>
#include <qhash.h>
#include <qlist.h>
#include <qobject.h>
#include <qpointer.h>
#include <qqmlengine.h>
#include <qqmlintegration.h>
#include <qstring.h>
#include <qtclasshelpermacros.h>
#include <qtimer.h>
#include <qtmetamacros.h>
#include <qtypes.h>
#include <qvariant.h>

#include "input_settle.hpp"
#include "keyboard_hook.hpp"

namespace qs::windows::hotkeys {

[[nodiscard]] bool parseKeys(const QString& text, KeyCombo& combo, QString& error);
[[nodiscard]] uint8_t keyNameToVk(const QString& name);

struct Bind {
	enum class Action : quint8 {
		Global,
		Dispatch,
		Exec,
		Ipc,
		Key,
		Reload,
		Native,
	};

	enum class Mechanism : quint8 {
		None,
		Hotkey,
		Hook,
		Native,
		Unavailable,
	};

	QString keys;
	QString submap;
	KeyCombo combo;
	Action action = Action::Native;
	QString appid;
	QString name;
	QString argument;
	QString function;
	QStringList args;
	uint8_t sendVk = 0;
	bool onRelease = false;
	bool repeat = false;
	bool preferRegister = false;
	bool elevate = false;
	QString description;
	QString surface;
	// Empty for explicit user entries and runtime policy entries.
	QString defaultIdentity;
	bool policy = false;
	bool policyReady = false;
	Mechanism mechanism = Mechanism::None;
};

class HotkeyManager: public QObject {
	Q_OBJECT;

public:
	~HotkeyManager() override;
	Q_DISABLE_COPY_MOVE(HotkeyManager);

	static HotkeyManager* instance();

	void setShellDir(const QString& shellDir);
	void reload();
	Q_INVOKABLE bool setPolicyBinds(const QVariantList& binds, const QVariantList& release = {});
	Q_INVOKABLE void clearPolicyBinds();
	// Empty/reset selects the global map; unknown names leave routing unchanged.
	[[nodiscard]] bool setSubmap(const QString& name, QString* refusal = nullptr);
	[[nodiscard]] QString activeSubmap() const { return this->mActiveSubmap; }

	void registerShortcut(QObject* shortcut);
	void unregisterShortcut(QObject* shortcut);

	void triggerGlobal(const QString& name);

	// Arms a one-shot wait for the keys that triggered the current action to
	// come up. Returns false when no action is being dispatched (an external
	// IPC request) or nothing is held, so the caller runs immediately.
	bool beginChordReleaseWait();

	[[nodiscard]] QString configPath() const { return this->mConfigPath; }
	[[nodiscard]] QVariantList bindsInfo() const;
	[[nodiscard]] bool hookActive() const;
	[[nodiscard]] bool elevatedHelperConnected() const;

signals:
	void bindsChanged();
	void activeSubmapChanged();
	void chordReleaseSettled();
	void chordReleaseCancelled();
	void elevatedHelperConnectionChanged();

protected:
	Q_SLOT void refreshPolicyListeners();

private:
	friend class Hotkeys;
	explicit HotkeyManager(QObject* parent);

	struct PolicyRelease {
		QString keys;
		KeyCombo combo;
		QString identity;
		QString surface;
		bool operator==(const PolicyRelease&) const = default;
	};

	enum class Phase : quint8 {
		Press,
		Repeat,
		Release,
		Tap,
	};

	struct Trigger {
		HookTrigger::Kind kind = HookTrigger::Combo;
		KeyCombo combo;
		Bind::Mechanism mechanism = Bind::Mechanism::None;
		QList<qsizetype> binds;
		int hotkeyId = 0;
		bool repeat = false;
		bool preferRegister = false;
		bool down = false;
	};

	void loadFile();
	void parse(const QByteArray& data, const QString& path, const QStringList& defaultIds = {});
	void unregisterAll(bool resetSubmap = true, bool detachHook = true);
	void registerAll(bool drainHook = false);
	[[nodiscard]] int allocateHotkeyId();
	qsizetype addToTrigger(qsizetype index);
	void resetTrigger(qsizetype index);
	void registerTriggers(bool drainHook = false);
	void relayout();
	void mergeDefaults();
	void updateWatches();
	void scheduleReload();

	bool applyPolicyBinds(const QVariantList& binds, const QVariantList& release, QObject* owner);
	void resetPolicy();
	void rebuildPolicyRouting();
	[[nodiscard]] bool policyApplied() const;
	[[nodiscard]] QVariantList describeBinds(bool includePolicy) const;
	[[nodiscard]] bool policyAllows(const Bind& bind) const;
	[[nodiscard]] bool hasGlobalListener(const QString& appid, const QString& name) const;

	void onHotkey(int id);
	void onHookEvent(HookEvent event, quint32 triggerId, quint32 serial);
	void pollReleases();
	void onPhysicalKey(quint8 vk, bool up);
	void onInputLifecycleLost();
	void finishInputSettle(bool settled);
	void fire(qsizetype trigger, Phase phase);
	void fireBind(const Bind& bind, Phase phase);
	void emitGlobal(const QString& appid, const QString& name, bool pressed, bool policy = false);
	void releaseAllGlobals();
	void resetElevatedRouting();

	[[nodiscard]] bool tilingBindStillActive(const Bind& bind) const;
	void runDispatch(const Bind& bind);
	void runExec(const Bind& bind) const;
	void runIpc(const Bind& bind);
	void runReload();

	[[nodiscard]] QString userFilePath() const;
	[[nodiscard]] QString defaultFilePath() const;
	void readDefaultFile();

	static LRESULT CALLBACK messageWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

	HWND messageWindow = nullptr;
	QString shellDir;
	QString userFile;
	QString configFile;
	QString mConfigPath;
	QByteArray loadedData;
	QStringList loadedDefaultIds;
	bool loaded = false;
	bool parsed = false;

	QList<Bind> binds;
	QList<PolicyRelease> policyReleases;
	QObject* policyOwner = nullptr;
	bool shuttingDown = false;
	QString mActiveSubmap;
	QList<Trigger> triggers;
	QHash<int, qsizetype> hotkeyTriggers;
	int nextHotkeyId = 1;
	quint32 serial = 0;
	quint32 elevatedSerial = 0;
	QHash<quint32, QList<Bind>> elevatedPressed;
	bool hookRequested = false;
	bool dispatching = false;
	bool gateActive = false;
	bool gateButtonEvents = false;
	InputSettle inputSettle;

	QList<QPointer<QObject>> shortcuts;
	QList<QPair<QString, QString>> pressedGlobals;

	QFileSystemWatcher watcher;
	QTimer reloadTimer;
	QTimer releaseTimer;
	QTimer routingDrainTimer;
	int routingDrainPolls = 0;
	HKL lastLayout = nullptr;
};

class Hotkeys: public QObject {
	Q_OBJECT;
	Q_PROPERTY(QString configPath READ configPath NOTIFY bindsChanged);
	Q_PROPERTY(QVariantList binds READ binds NOTIFY bindsChanged);
	Q_PROPERTY(bool hookActive READ hookActive NOTIFY bindsChanged);
	Q_PROPERTY(bool elevatedHelperSupported READ elevatedHelperSupported CONSTANT);
	Q_PROPERTY(bool supportsTilingShortcutPreset READ supportsTilingShortcutPreset CONSTANT);
	Q_PROPERTY(bool elevatedHelperConnected READ elevatedHelperConnected NOTIFY elevatedHelperConnectionChanged);
	Q_PROPERTY(QString activeSubmap READ activeSubmap NOTIFY activeSubmapChanged);
	QML_ELEMENT;
	QML_SINGLETON;

public:
	explicit Hotkeys(QObject* parent);

	static Hotkeys* create(QQmlEngine* engine, QJSEngine* jsEngine);

	[[nodiscard]] QString configPath() const;
	[[nodiscard]] QVariantList binds() const;
	[[nodiscard]] bool hookActive() const;
	[[nodiscard]] bool elevatedHelperSupported() const { return true; }
	[[nodiscard]] bool supportsTilingShortcutPreset() const { return true; }
	[[nodiscard]] bool elevatedHelperConnected() const;
	[[nodiscard]] QString activeSubmap() const;

	Q_INVOKABLE void registerShortcut(QObject* shortcut);
	Q_INVOKABLE void unregisterShortcut(QObject* shortcut);
	Q_INVOKABLE void reload();
	Q_INVOKABLE void trigger(const QString& name);
	// Replaces the in-memory overlay atomically. Binds are global shortcut
	// entries plus exact tiling dispatch presets ({keys, action: "dispatch",
	// dispatch, surface: "tiling", description?}); release accepts chord
	// strings or {keys, identity, surface} selectors for shipped defaults.
	// Invalid entries leave routing unchanged.
	Q_INVOKABLE bool setPolicyBinds(const QVariantList& binds, const QVariantList& release = {});
	Q_INVOKABLE void clearPolicyBinds();
	Q_INVOKABLE QVariantList loadedBinds() const;

	// True when the current keybind action must wait for its triggering keys to
	// be released; false means run the action now.
	Q_INVOKABLE bool beginChordReleaseWait();

signals:
	void bindsChanged();
	void activeSubmapChanged();
	void chordReleaseSettled();
	void chordReleaseCancelled();
	void elevatedHelperConnectionChanged();
};

} // namespace qs::windows::hotkeys
