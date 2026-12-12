#pragma once

#include <limits>
#include <optional>
#include <utility>

#include "../tiling.hpp"
#ifdef QS_TILING_FAKE_DESKTOP
#include "../test/tiling_fake_desktop.hpp"
#else
#include "../virtual_desktops.hpp"
#include "../window_tracker.hpp"
#endif

namespace qs::hyprland::ipc {

inline bool isActiveSelector(QStringView selector) {
	selector = selector.trimmed();
	return selector.isEmpty() || selector == u"activewindow";
}

inline void dispatchFullscreen(windows::TrackedWindow* window, QStringView selector, int mode) {
	if (window == nullptr) return;

	if (mode != 1) {
		window->setFullscreen(!window->fullscreen());
		return;
	}

	if (auto* tiling = windows::TilingManager::active()) {
		// An explicit selector can match the cached active window even after focus moved.
		if (isActiveSelector(selector)) window = tiling->focusedWindow();
		if (!tiling->canToggleMaximize(window)) return;
		if (!window->maximized() && tiling->toggleFullWidth(window)) return;
	}

	window->setMaximized(!window->maximized());
}

// Policy tiling presets execute only under an effective Scrolling layout.
// A gated preset drops here with no fallback action.
inline void dispatchFullscreenPreset(windows::TrackedWindow* window, QStringView selector, int mode) {
	if (!windows::TilingManager::effectiveScrollingActive()) return;
	dispatchFullscreen(window, selector, mode);
}

} // namespace qs::hyprland::ipc

namespace qs::hyprland::ipc::directional {

using qs::windows::TilingManager;
using qs::windows::TrackedWindow;
using qs::windows::WindowTracker;

inline std::optional<TilingManager::Edge> directionEdge(const QString& direction) {
	auto d = direction.trimmed();
	if (d.startsWith('l')) return TilingManager::Edge::Left;
	if (d.startsWith('r')) return TilingManager::Edge::Right;
	if (d.startsWith('u') || d.startsWith('t')) return TilingManager::Edge::Top;
	if (d.startsWith('d') || d.startsWith('b')) return TilingManager::Edge::Bottom;
	return std::nullopt;
}

inline WORD arrowKey(const QString& direction) {
	if (direction.startsWith('l')) return VK_LEFT;
	if (direction.startsWith('r')) return VK_RIGHT;
	if (direction.startsWith('u')) return VK_UP;
	if (direction.startsWith('d')) return VK_DOWN;
	return 0;
}

// A refusal is handled. Only an unsupported direction returns false.
inline bool moveFocus(WindowTracker* tracker, const QString& direction) {
	auto edge = directionEdge(direction);
	auto* tiling = TilingManager::active();
	auto* desktops = tracker->desktops();
	auto tilingTarget = TilingManager::InteractiveTarget::None;
	TrackedWindow* active = nullptr;

	if (tiling != nullptr) {
		if (tiling->hasUnmanagedForeground()) return true;
		active = tiling->focusedWindow();
		tilingTarget = tiling->classifyInteractive(active);
		if (tilingTarget == TilingManager::InteractiveTarget::Protected) return true;
		if (edge && tilingTarget != TilingManager::InteractiveTarget::EligibleFloating
		    && tiling->focusDirection(*edge))
		{
			return true;
		}
	} else {
		active = tracker->activeWindow();
	}

	auto current = desktops->currentIndex();
	const auto floatingOnly =
	    tiling != nullptr && tilingTarget == TilingManager::InteractiveTarget::Tiled;

	QList<TrackedWindow*> candidates;
	for (auto* window: tracker->windows()) {
		if (window == active || window->minimized()) continue;
		if (window->desktop() != -1 && window->desktop() != current) continue;
		if (tiling != nullptr && !tiling->canFocusCandidate(window, floatingOnly)) continue;
		candidates.append(window);
	}

	if (candidates.isEmpty()) return true;

	if (active == nullptr) {
		candidates.first()->activate();
		return true;
	}

	auto origin = active->rect().center();
	TrackedWindow* best = nullptr;
	auto bestScore = std::numeric_limits<qint64>::max();

	for (auto* window: candidates) {
		auto delta = window->rect().center() - origin;
		qint64 primary = 0;
		qint64 secondary = 0;

		if (direction.startsWith('l')) {
			if (delta.x() >= 0) continue;
			primary = -delta.x();
			secondary = qAbs(delta.y());
		} else if (direction.startsWith('r')) {
			if (delta.x() <= 0) continue;
			primary = delta.x();
			secondary = qAbs(delta.y());
		} else if (direction.startsWith('u')) {
			if (delta.y() >= 0) continue;
			primary = -delta.y();
			secondary = qAbs(delta.x());
		} else if (direction.startsWith('d')) {
			if (delta.y() <= 0) continue;
			primary = delta.y();
			secondary = qAbs(delta.x());
		} else {
			return false;
		}

		auto score = primary + secondary * 2;
		if (score < bestScore) {
			bestScore = score;
			best = window;
		}
	}

	if (best != nullptr) best->activate();
	return true;
}

inline void moveManaged(
    TilingManager* tiling, TrackedWindow* focused, TilingManager::Edge edge
) {
	switch (tiling->classifyInteractive(focused)) {
	case TilingManager::InteractiveTarget::Tiled: (void)tiling->moveDirection(edge); break;
	case TilingManager::InteractiveTarget::EligibleFloating:
		tiling->moveFloating(focused, edge);
		break;
	case TilingManager::InteractiveTarget::Protected:
	case TilingManager::InteractiveTarget::None: break;
	}
}

inline bool moveWindow(const QString& direction, auto sendWinShortcut) {
	if (direction.startsWith("mon:")) return false;
	if (auto* tiling = TilingManager::active()) {
		auto edge = directionEdge(direction);
		if (!edge) return false;
		if (tiling->hasUnmanagedForeground()) return true;
		moveManaged(tiling, tiling->focusedWindow(), *edge);
		return true;
	}

	auto key = arrowKey(direction.trimmed());
	if (key == 0) return false;
	sendWinShortcut(key);
	return true;
}

// Gated presets report true (handled) so callers emit no fallback.
inline bool moveFocusPreset(WindowTracker* tracker, const QString& direction) {
	if (!TilingManager::effectiveScrollingActive()) return true;
	return moveFocus(tracker, direction);
}

template<typename SendShortcut>
inline bool moveWindowPreset(const QString& direction, SendShortcut&& sendWinShortcut) {
	if (!TilingManager::effectiveScrollingActive()) return true;
	return moveWindow(direction, std::forward<SendShortcut>(sendWinShortcut));
}

} // namespace qs::hyprland::ipc::directional
