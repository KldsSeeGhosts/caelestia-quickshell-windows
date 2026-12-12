#pragma once

#include <algorithm>
#include <qjsonarray.h>
#include <qjsondocument.h>
#include <qjsonobject.h>
#include <qjsonvalue.h>

#include "hotkeys.hpp"

namespace qs::windows::hotkeys {

// True only when a user keybinds document is a semantically identical complete
// copy of the shipped defaults document (ignoring JSON formatting/key order),
// with no "extends" directive. Any edit to top-level keys, bind count/order, or
// any bind field returns false so user profiles keep explicit ownership.
inline bool isSeededDefaultsDocument(const QJsonDocument& userDoc, const QJsonDocument& defaultDoc) {
	if (userDoc.isNull() || !userDoc.isObject() || defaultDoc.isNull() || !defaultDoc.isObject()) {
		return false;
	}

	const auto user = userDoc.object();
	const auto defaults = defaultDoc.object();
	if (user.contains("extends")) return false;

	const auto defaultBinds = defaults.value("binds");
	if (!defaultBinds.isArray()) return false;
	const auto bindsArray = defaultBinds.toArray();
	if (bindsArray.isEmpty()
	    || !std::ranges::all_of(bindsArray, [](const QJsonValue& entry) { return entry.isObject(); }))
	{
		return false;
	}

	return user == defaults;
}

inline void parseGlobalName(const QJsonObject& object, Bind& bind) {
	bind.name = object.value("name").toString();
	bind.appid = object.value("appid").toString("quickshell");

	if (auto colon = bind.name.indexOf(':'); colon != -1) {
		bind.appid = bind.name.left(colon);
		bind.name = bind.name.mid(colon + 1);
	}
}

inline void parseExecName(const QJsonObject& object, Bind& bind) {
	bind.name = object.value("name").toString(object.value("id").toString());
}

inline QList<Bind> introducedDefaults(const QJsonArray& entries) {
	QList<Bind> introduced;
	for (const auto& entry: entries) {
		auto object = entry.toObject();
		if (!object.contains("since")) continue;

		Bind bind;
		if (object.value("action").toString() == "exec") {
			bind.action = Bind::Action::Exec;
			bind.argument = object.value("command").toString();
			parseExecName(object, bind);
			if (bind.name.isEmpty()) continue;
		} else {
			parseGlobalName(object, bind);
		}
		introduced.append(bind);
	}
	return introduced;
}

// Shared by the file loader and the offscreen hotkeys fixture. This is the
// shipped merge rule, not a test-side implementation of it.
inline void mergeDefaults(
    QList<Bind>& binds,
    const QList<Bind>& defaults,
    const QList<Bind>& introduced
) {
	const auto userBinds = binds;
	for (const auto& bind: defaults) {
		const auto isIntroduced = std::ranges::any_of(introduced, [&](const Bind& entry) {
			if (bind.action == Bind::Action::Exec || entry.action == Bind::Action::Exec) {
				return entry.action == bind.action && !entry.name.isEmpty()
				    && entry.name == bind.name;
			}
			return entry.appid == bind.appid && entry.name == bind.name;
		});
		const auto mergeable = bind.action == Bind::Action::Global
		    || (bind.action == Bind::Action::Exec && !bind.name.isEmpty());
		if (!mergeable || !isIntroduced) continue;

		auto taken = std::ranges::any_of(userBinds, [&](const Bind& existing) {
			// A bind in another submap takes neither the chord nor the name.
			if (existing.submap != bind.submap) return false;
			if (existing.combo == bind.combo) return true;

			if (bind.action == Bind::Action::Exec) {
				return (existing.action == Bind::Action::Exec || existing.action == Bind::Action::Native)
				    && existing.name == bind.name;
			}

			return (existing.action == Bind::Action::Global || existing.action == Bind::Action::Native)
			    && existing.name == bind.name && existing.appid == bind.appid;
		});

		if (!taken) binds.append(bind);
	}
}

} // namespace qs::windows::hotkeys
