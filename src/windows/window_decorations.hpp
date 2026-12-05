#pragma once

#include <qt_windows.h>

#include <optional>

#include <qcolor.h>
#include <qhash.h>
#include <qobject.h>
#include <qstring.h>
#include <qtclasshelpermacros.h>
#include <qtmetamacros.h>
#include <qtypes.h>

namespace qs::windows {

class TrackedWindow;
class WindowTracker;

class DecorationManager: public QObject {
	Q_OBJECT;

public:
	static DecorationManager* instance();
	~DecorationManager() override;
	Q_DISABLE_COPY_MOVE(DecorationManager);

	[[nodiscard]] static bool supported();
	static void restoreForCrash();

	// A null colour releases the tiler's claim without changing the other owners.
	bool setTilingBorder(TrackedWindow* window, std::optional<COLORREF> color);

	[[nodiscard]] QString borders() const { return this->mBorders; }
	void setBorders(const QString& borders);
	[[nodiscard]] QColor activeColor() const { return this->mActiveColor; }
	void setActiveColor(const QColor& color);
	[[nodiscard]] QColor inactiveColor() const { return this->mInactiveColor; }
	void setInactiveColor(const QColor& color);
	[[nodiscard]] QString corners() const { return this->mCorners; }
	void setCorners(const QString& corners);

signals:
	void bordersChanged();
	void activeColorChanged();
	void inactiveColorChanged();
	void cornersChanged();

private:
	explicit DecorationManager(QObject* parent);

	enum class BorderMode : quint8 { System, Colors, None };

	struct Applied {
		std::optional<COLORREF> tilingBorder;
		std::optional<COLORREF> border;
		std::optional<DWORD> corner;
		DWORD originalCorner = 0;
		int crashSlot = -1;
	};

	[[nodiscard]] BorderMode borderMode() const;
	[[nodiscard]] DWORD cornerPreference() const;

	void watch(TrackedWindow* window);
	void applyAll();
	void apply(TrackedWindow* window, bool fullscreenChanged = false);
	bool applyBorder(TrackedWindow* window, Applied& state, bool force = false);
	void applyCorner(TrackedWindow* window, Applied& state, bool fullscreenChanged);
	void prune(HWND hwnd, const Applied& state);
	void forget(TrackedWindow* window);
	void restore(HWND hwnd, const Applied& state);
	void restoreAll();
	void onActiveWindowChanged();

	WindowTracker* tracker = nullptr;
	QHash<HWND, Applied> applied;
	HWND lastActive = nullptr;

	QString mBorders = QStringLiteral("system");
	QColor mActiveColor;
	QColor mInactiveColor;
	QString mCorners = QStringLiteral("default");
};

} // namespace qs::windows
