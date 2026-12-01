#pragma once

#include <functional>
#include <utility>

#include <qguiapplication.h>
#include <qobject.h>
#include <qpointer.h>
#include <qscreen.h>
#include <qtimer.h>
#include <qwindow.h>

#include "screen_identity.hpp"

namespace qs::windows {

// A specifically targeted surface must not follow Qt's primary-screen
// fallback during removal. Untargeted surfaces retain their normal behavior.
class ScreenSurfaceGuard {
public:
	ScreenSurfaceGuard(QObject* context, std::function<void()> hide,
	                   std::function<bool(QScreen*)> canRestore, std::function<void()> restore,
	                   ScreenIdentityRegistry* registry = nullptr)
	    : context(context), hide(std::move(hide)), canRestore(std::move(canRestore)),
	      restore(std::move(restore)), registry(registry) {
		QObject::connect(qGuiApp, &QGuiApplication::screenRemoved, context, [this](QScreen* screen) {
			if (screen == this->target) this->invalidate();
		});
		if (registry != nullptr) {
			// This does not depend on the panel still being in the visible stack
			// or on Qt emitting a screen/position change for the hidden window.
			QObject::connect(registry, &ScreenIdentityRegistry::topologyRefreshed, context,
			    [this] { this->scheduleRestore(); });
		}
	}

	void setWindow(QWindow* window) {
		QObject::disconnect(this->screenConnection);
		this->window = window;
		if (window == nullptr) return;
		this->screenConnection = QObject::connect(window, &QWindow::screenChanged, this->context,
		    [this](QScreen* screen) {
			    if (this->target != nullptr && screen != this->target) this->invalidate();
			    else this->scheduleRestore();
		    });
	}

	void setTarget(QScreen* screen) {
		if (this->target != nullptr && !QGuiApplication::screens().contains(this->target))
			this->invalidate();
		if (screen != nullptr && screen != this->target) {
			this->blockedTargetId.clear();
			// An explicit target for a panel without a backer can use normal
			// creation. An existing backer must first reach the target hidden.
			if (this->window == nullptr && QGuiApplication::screens().contains(screen))
				this->blocked = false;
		}
		this->target = screen;
		this->scheduleRestore();
	}

	[[nodiscard]] bool isBlocked() const { return this->blocked; }
	[[nodiscard]] QScreen* targetScreen() const { return this->target; }

	// Called before Windows moves a visible tool window to another monitor.
	void movedOffTarget() {
		if (this->target != nullptr) this->invalidate();
	}

	// WM_DISPLAYCHANGE reports the monitor detached while Qt still holds its
	// QScreen. Hide before the removal migrates the surface to another screen.
	void screenDetached() {
		if (this->target != nullptr) this->invalidate();
	}

	void scheduleRestore() {
		if (!this->blocked || this->restorePending || this->window == nullptr) return;
		this->restorePending = true;
		// Qt's Windows backend can move a window before it emits screenRemoved.
		// Let that synchronous removal finish before considering a return.
		QTimer::singleShot(0, this->context, [this] {
			this->restorePending = false;
			auto* target = this->target.data();
			if (!this->blocked || target == nullptr || this->window == nullptr
			    || !QGuiApplication::screens().contains(target) || this->window->screen() != target)
				return;
			// Qt can keep a QScreen while its native source is reassigned to a
			// different physical target. Do not trust a stale identity while
			// a topology notification is still settling.
			if (this->registry != nullptr
			    && (this->registry->topologyRefreshPending()
			        || (!this->blockedTargetId.isEmpty()
			            && this->registry->identity(target).stableId != this->blockedTargetId)))
				return;
			if (!this->canRestore(target)) return;
			this->blocked = false;
			this->blockedTargetId.clear();
			this->restore();
		});
	}

private:
	void invalidate() {
		if (this->blocked) return;
		this->blocked = true;
		if (this->registry != nullptr && this->target != nullptr)
			this->blockedTargetId = this->registry->identity(this->target).stableId;
		this->hide();
	}

	QObject* context;
	std::function<void()> hide;
	std::function<bool(QScreen*)> canRestore;
	std::function<void()> restore;
	QPointer<ScreenIdentityRegistry> registry;
	QPointer<QWindow> window;
	QPointer<QScreen> target;
	QString blockedTargetId;
	QMetaObject::Connection screenConnection;
	bool blocked = false;
	bool restorePending = false;
};

} // namespace qs::windows
