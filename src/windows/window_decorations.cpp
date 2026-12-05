#include "window_decorations.hpp"
#include <array>
#include <atomic>
#include <cstddef>

#include <dwmapi.h>
#include <qcolor.h>
#include <qcoreapplication.h>
#include <qobject.h>
#include <qpointer.h>
#include <qstring.h>
#include <utility>

#ifdef QS_TILING_FAKE_DESKTOP
#include "test/tiling_fake_desktop.hpp"
#else
#include "util.hpp"
#include "window_tracker.hpp"
#endif

namespace qs::windows {

namespace {

constexpr DWORD WINDOWS_11_BUILD = 22000;
constexpr std::size_t CRASH_SLOTS = 512;
constexpr DWORD NO_CORNER_OVERRIDE = static_cast<DWORD>(-1);

struct CrashSlot {
	std::atomic<HWND> hwnd = nullptr;
	std::atomic<bool> border = false;
	std::atomic<DWORD> originalCorner = NO_CORNER_OVERRIDE;
};

std::array<CrashSlot, CRASH_SLOTS> gSlots {}; // NOLINT

// The event thread owns normal changes. The crash handler only reads these
// slots, without touching Qt objects or locking the thread that crashed.
bool reserveCrashSlot(HWND hwnd, int& index) {
	if (index >= 0) return true;
	for (std::size_t i = 0; i < gSlots.size(); ++i) {
		auto& slot = gSlots.at(i);
		if (slot.hwnd.load() != nullptr) continue;
		slot.hwnd.store(hwnd);
		index = static_cast<int>(i);
		return true;
	}

	// Don't write an override we couldn't restore after a crash.
	return false;
}

void releaseCrashSlot(int index) {
	if (index < 0) return;
	auto& slot = gSlots.at(index);
	slot.border.store(false);
	slot.originalCorner.store(NO_CORNER_OVERRIDE);
	slot.hwnd.store(nullptr);
}

COLORREF colorRef(const QColor& color) {
	auto rgb = color.toRgb();
	return RGB(rgb.red(), rgb.green(), rgb.blue());
}

bool setBorder(HWND hwnd, COLORREF color) {
	return SUCCEEDED(DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &color, sizeof(color)));
}

bool setCorner(HWND hwnd, DWORD preference) {
	auto value = static_cast<DWM_WINDOW_CORNER_PREFERENCE>(preference);
	return SUCCEEDED(
	    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &value, sizeof(value))
	);
}

std::optional<DWORD> readCorner(HWND hwnd) {
	DWM_WINDOW_CORNER_PREFERENCE value = DWMWCP_DEFAULT;
	if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &value, sizeof(value)))) {
		return std::nullopt;
	}
	return value;
}

bool reachable(HWND hwnd) { return IsWindow(hwnd) && !IsHungAppWindow(hwnd); }

} // namespace

DecorationManager* DecorationManager::instance() {
	static QPointer<DecorationManager> manager; // NOLINT

	if (manager.isNull()) {
		manager = new DecorationManager(QCoreApplication::instance());
	}

	return manager.data();
}

DecorationManager::DecorationManager(QObject* parent): QObject(parent) {
	if (!DecorationManager::supported()) return;

	this->tracker = WindowTracker::instance();
	QObject::connect(this->tracker, &WindowTracker::windowAdded, this, &DecorationManager::watch);
	QObject::connect(this->tracker, &WindowTracker::windowRemoved, this, &DecorationManager::forget);
	QObject::connect(
	    this->tracker, &WindowTracker::activeWindowChanged, this, &DecorationManager::onActiveWindowChanged
	);
	QObject::connect(
	    QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, &DecorationManager::restoreAll
	);

	auto* active = this->tracker->activeWindow();
	this->lastActive = active == nullptr ? nullptr : active->hwnd();
	for (auto* window: this->tracker->windows()) this->watch(window);
}

DecorationManager::~DecorationManager() { this->restoreAll(); }

bool DecorationManager::supported() { return windowsBuild() >= WINDOWS_11_BUILD; }

void DecorationManager::restoreForCrash() {
	for (auto& slot: gSlots) {
		auto* hwnd = slot.hwnd.load();
		if (hwnd == nullptr || !reachable(hwnd) || isOwnProcessWindow(hwnd)) continue;
		if (slot.border.load()) setBorder(hwnd, DWMWA_COLOR_DEFAULT);
		auto corner = slot.originalCorner.load();
		if (corner != NO_CORNER_OVERRIDE) setCorner(hwnd, corner);
	}
}

bool DecorationManager::setTilingBorder(TrackedWindow* window, std::optional<COLORREF> color) {
	if (this->tracker == nullptr) return true;
	auto* hwnd = window->hwnd();
	if (!IsWindow(hwnd)) {
		this->forget(window);
		return true;
	}
	if (isOwnProcessWindow(hwnd)) return true;
	if (!color && !this->applied.contains(hwnd)) return true;

	auto& state = this->applied[hwnd];
	auto previous = state.tilingBorder;
	state.tilingBorder = color;
	auto success = !IsHungAppWindow(hwnd) && this->applyBorder(window, state);
	if (!success && color) state.tilingBorder = previous;
	this->prune(hwnd, state);
	return success;
}

void DecorationManager::setBorders(const QString& borders) {
	auto value = borders.trimmed().toLower();
	if (value != QStringLiteral("colors") && value != QStringLiteral("none")) {
		value = QStringLiteral("system");
	}

	if (value == this->mBorders) return;
	this->mBorders = value;
	this->applyAll();
	emit this->bordersChanged();
}

void DecorationManager::setActiveColor(const QColor& color) {
	if (color == this->mActiveColor) return;
	this->mActiveColor = color;
	if (this->borderMode() == BorderMode::Colors) this->applyAll();
	emit this->activeColorChanged();
}

void DecorationManager::setInactiveColor(const QColor& color) {
	if (color == this->mInactiveColor) return;
	this->mInactiveColor = color;
	if (this->borderMode() == BorderMode::Colors) this->applyAll();
	emit this->inactiveColorChanged();
}

void DecorationManager::setCorners(const QString& corners) {
	auto value = corners.trimmed();
	if (value != QStringLiteral("round") && value != QStringLiteral("roundSmall")
	    && value != QStringLiteral("square"))
	{
		value = QStringLiteral("default");
	}

	if (value == this->mCorners) return;
	this->mCorners = value;
	this->applyAll();
	emit this->cornersChanged();
}

DecorationManager::BorderMode DecorationManager::borderMode() const {
	if (this->mBorders == QStringLiteral("colors")) return BorderMode::Colors;
	if (this->mBorders == QStringLiteral("none")) return BorderMode::None;
	return BorderMode::System;
}

DWORD DecorationManager::cornerPreference() const {
	if (this->mCorners == QStringLiteral("round")) return DWMWCP_ROUND;
	if (this->mCorners == QStringLiteral("roundSmall")) return DWMWCP_ROUNDSMALL;
	if (this->mCorners == QStringLiteral("square")) return DWMWCP_DONOTROUND;
	return DWMWCP_DEFAULT;
}

void DecorationManager::watch(TrackedWindow* window) {
	QObject::connect(window, &TrackedWindow::fullscreenChanged, this, [this, window]() {
		this->apply(window, true);
	});
	this->apply(window);
}

void DecorationManager::applyAll() {
	if (this->tracker == nullptr) return;
	auto* active = this->tracker->activeWindow();
	this->lastActive = active == nullptr ? nullptr : active->hwnd();
	for (auto* window: this->tracker->windows()) this->apply(window);
}

void DecorationManager::apply(TrackedWindow* window, bool fullscreenChanged) {
	if (this->tracker == nullptr) return;
	auto* hwnd = window->hwnd();
	if (!window->fullscreen() && this->borderMode() == BorderMode::System
	    && this->cornerPreference() == DWMWCP_DEFAULT && !this->applied.contains(hwnd))
	{
		return;
	}
	if (!reachable(hwnd) || isOwnProcessWindow(hwnd)) return;

	auto& state = this->applied[hwnd];
	this->applyBorder(window, state, fullscreenChanged && window->fullscreen());
	this->applyCorner(window, state, fullscreenChanged);
	this->prune(hwnd, state);
}

bool DecorationManager::applyBorder(TrackedWindow* window, Applied& state, bool force) {
	// Fullscreen wins regardless of which manager's callback runs first.
	auto desired = state.tilingBorder;
	if (window->fullscreen()) {
		desired = DWMWA_COLOR_NONE;
	} else if (!desired) {
		auto mode = this->borderMode();
		if (mode == BorderMode::None) {
			desired = DWMWA_COLOR_NONE;
		} else if (mode == BorderMode::Colors) {
			auto color = window == this->tracker->activeWindow() ? this->mActiveColor : this->mInactiveColor;
			if (color.isValid()) desired = colorRef(color);
		}
	}

	if (!force && desired == state.border) return true;
	auto* hwnd = window->hwnd();
	if (!reserveCrashSlot(hwnd, state.crashSlot)) return false;
	auto& slot = gSlots.at(state.crashSlot);
	if (desired) slot.border.store(true);
	if (!setBorder(hwnd, desired.value_or(DWMWA_COLOR_DEFAULT))) {
		slot.border.store(state.border.has_value());
		return false;
	}
	state.border = desired;
	if (!desired) slot.border.store(false);
	return true;
}

void DecorationManager::applyCorner(TrackedWindow* window, Applied& state, bool fullscreenChanged) {
	auto preference = window->fullscreen() ? DWORD(DWMWCP_DONOTROUND) : this->cornerPreference();
	auto* hwnd = window->hwnd();
	if (preference == DWMWCP_DEFAULT) {
		if (!state.corner || !setCorner(hwnd, state.originalCorner)) return;
		state.corner.reset();
		gSlots.at(state.crashSlot).originalCorner.store(NO_CORNER_OVERRIDE);
		return;
	}

	if (state.corner == preference && !fullscreenChanged) return;
	if (!reserveCrashSlot(hwnd, state.crashSlot)) return;
	auto& slot = gSlots.at(state.crashSlot);
	if (!state.corner) {
		state.originalCorner = readCorner(hwnd).value_or(DWMWCP_DEFAULT);
	} else if (fullscreenChanged && window->fullscreen()) {
		// An app can change the preference just before entering fullscreen.
		auto current = readCorner(hwnd);
		if (current && current != state.corner) state.originalCorner = *current;
	}
	slot.originalCorner.store(state.originalCorner);
	if (setCorner(hwnd, preference)) {
		state.corner = preference;
	} else {
		if (!state.corner) slot.originalCorner.store(NO_CORNER_OVERRIDE);
	}
}

void DecorationManager::prune(HWND hwnd, const Applied& state) {
	if (state.border || state.corner || state.tilingBorder) return;
	releaseCrashSlot(state.crashSlot);
	this->applied.remove(hwnd);
}

void DecorationManager::forget(TrackedWindow* window) {
	QObject::disconnect(window, nullptr, this, nullptr);

	auto* hwnd = window->hwnd();
	if (hwnd == this->lastActive) this->lastActive = nullptr;

	auto iter = this->applied.find(hwnd);
	if (iter == this->applied.end()) return;

	this->restore(hwnd, iter.value());
	this->applied.erase(iter);
}

void DecorationManager::restore(HWND hwnd, const Applied& state) {
	if (reachable(hwnd) && !isOwnProcessWindow(hwnd)) {
		if (state.border) setBorder(hwnd, DWMWA_COLOR_DEFAULT);
		if (state.corner) setCorner(hwnd, state.originalCorner);
	}
	releaseCrashSlot(state.crashSlot);
}

void DecorationManager::restoreAll() {
	if (this->tracker != nullptr) QObject::disconnect(this->tracker, nullptr, this, nullptr);
	this->tracker = nullptr;
	for (auto iter = this->applied.cbegin(); iter != this->applied.cend(); ++iter) {
		this->restore(iter.key(), iter.value());
	}
	this->applied.clear();
}

void DecorationManager::onActiveWindowChanged() {
	if (this->borderMode() != BorderMode::Colors) return;
	auto* active = this->tracker->activeWindow();
	auto* hwnd = active == nullptr ? nullptr : active->hwnd();
	if (hwnd == this->lastActive) return;

	auto* previous = this->tracker->windowFor(std::exchange(this->lastActive, hwnd));
	if (previous != nullptr) this->apply(previous);
	if (active != nullptr) this->apply(active);
}

} // namespace qs::windows
