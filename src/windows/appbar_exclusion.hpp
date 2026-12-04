#pragma once

#include <functional>

#include <qt_windows.h>

#include <qnamespace.h>
#include <qobject.h>
#include <qpointer.h>
#include <qqmlintegration.h>
#include <qrect.h>
#include <qtimer.h>
#include <qtmetamacros.h>
#include <qtypes.h>

#include "../core/qmlscreen.hpp"
#include "appbar.hpp"

namespace qs::windows {

///! Win32 work-area exclusion without a rendering window.
/// Reserves a screen edge through the Windows AppBar API using only a hidden,
/// non-rendering message window. Unlike PanelWindow this creates no
/// QQuickWindow, scene-graph render thread, graphics device or swapchain.
class AppBarExclusion: public QObject {
	Q_OBJECT;
	QML_ELEMENT;
	// clang-format off
	/// Screen whose edge is reserved. Assign a Quickshell ShellScreen.
	Q_PROPERTY(QuickshellScreenInfo* screen READ screen WRITE setScreen NOTIFY screenChanged);
	/// Reserved edge: Qt.LeftEdge, Qt.RightEdge, Qt.TopEdge or Qt.BottomEdge.
	Q_PROPERTY(Qt::Edge edge READ edge WRITE setEdge NOTIFY edgeChanged);
	/// Reserved thickness in logical pixels. Values at or below zero remove the reservation.
	Q_PROPERTY(qint32 exclusiveZone READ exclusiveZone WRITE setExclusiveZone NOTIFY exclusiveZoneChanged);
	/// Whether the reservation is enabled. Defaults to true.
	Q_PROPERTY(bool enabled READ enabled WRITE setEnabled NOTIFY enabledChanged);
	// clang-format on

public:
	explicit AppBarExclusion(QObject* parent = nullptr);
	~AppBarExclusion() override;
	Q_DISABLE_COPY_MOVE(AppBarExclusion);

	[[nodiscard]] QuickshellScreenInfo* screen() const { return this->mScreenInfo; }
	void setScreen(QuickshellScreenInfo* screen);

	[[nodiscard]] Qt::Edge edge() const { return this->mEdge; }
	void setEdge(Qt::Edge edge);

	[[nodiscard]] qint32 exclusiveZone() const { return this->mExclusiveZone; }
	void setExclusiveZone(qint32 exclusiveZone);

	[[nodiscard]] bool enabled() const { return this->mEnabled; }
	void setEnabled(bool enabled);

	static LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);

#ifdef QS_TEST
	struct MonitorSnapshot {
		HMONITOR monitor = nullptr;
		QRect geometry;
		qreal devicePixelRatio = 1.0;
		bool valid = false;
	};
	using MonitorProvider = std::function<MonitorSnapshot(QScreen*)>;
	using ExplorerProvider = std::function<AppBarOwner()>;

	static void setMonitorProviderForTesting(MonitorProvider provider);
	static void setExplorerProviderForTesting(ExplorerProvider provider);
	[[nodiscard]] HWND hwndForTesting() const { return this->mHwnd; }
	[[nodiscard]] bool registeredForTesting() const { return this->mAppBar.registered(); }
	[[nodiscard]] QRect reservedRectForTesting() const { return this->mAppBar.reservedRect(); }
#endif

signals:
	void screenChanged();
	void edgeChanged();
	void exclusiveZoneChanged();
	void enabledChanged();

private slots:
	void onScreenChanged();
	void onScreenDpiChanged();
	void onScreenDestroyed();
	void onScreenObjectDestroyed();

private:
#ifdef QS_TEST
	[[nodiscard]] MonitorSnapshot monitorSnapshot() const;
#else
	struct MonitorSnapshot {
		HMONITOR monitor = nullptr;
		QRect geometry;
		qreal devicePixelRatio = 1.0;
		bool valid = false;
	};
	[[nodiscard]] MonitorSnapshot monitorSnapshot() const;
#endif

	LRESULT handleMessage(UINT message, WPARAM wparam, LPARAM lparam);

	void createWindow();
	void destroyWindow();
	void updateReservation();
	void queueReservationUpdate();
	void removeReservation();
	void placeHelper(const QRect& monitor, UINT appbarEdge);
	void setFullscreenActive(bool active);
	[[nodiscard]] bool wantsReservation() const;

	QPointer<QuickshellScreenInfo> mScreenInfo;
	QPointer<QScreen> mScreen;
	Qt::Edge mEdge = static_cast<Qt::Edge>(0);
	qint32 mExclusiveZone = 0;
	bool mEnabled = true;
	bool mFullscreenActive = false;
	bool mUpdateQueued = false;
	bool mPendingRefresh = false;
	AppBarOwner mExplorerOwner;
	HWND mHwnd = nullptr;
	WinAppBar mAppBar;
	QTimer mRetryTimer;
};

} // namespace qs::windows
