#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <qt_windows.h>

#include <qbytearray.h>
#include <qevent.h>
#include <qnamespace.h>
#include <qobject.h>
#include <qpointer.h>
#include <qproperty.h>
#include <qqmlintegration.h>
#include <qquickitem.h>
#include <qquickwindow.h>
#include <qrect.h>
#include <qregion.h>
#include <qscreen.h>
#include <qset.h>
#include <qstring.h>
#include <qtclasshelpermacros.h>
#include <qtimer.h>
#include <qtmetamacros.h>
#include <qtypes.h>
#include <qvariant.h>
#include <qvariantanimation.h>

#include "../core/doc.hpp"
#include "../core/util.hpp"
#include "../window/panelinterface.hpp"
#include "../window/proxywindow.hpp"
#include "appbar.hpp"
#include "capture_affinity.hpp"
#include "keyboard_hook.hpp"
#include "panel_animation.hpp"
#include "panel_effects.hpp"
#include "panel_focus_style.hpp"
#include "panel_input_region.hpp"
#include "panel_pin_state.hpp"
#include "screen_surface_guard.hpp"
#include "util.hpp"

namespace qs::wayland::layershell {
class WlrLayershell;
}

namespace qs::windows {

enum class PanelLayer : quint8 {
	Background = 0,
	Bottom = 1,
	Top = 2,
	Overlay = 3,
};

class WinPanelWindow;
class WinPanelStack;
class PanelBlur;

class WinProxiedWindow: public ProxiedWindow {
	Q_OBJECT;

public:
	using ProxiedWindow::ProxiedWindow;

	void setPanel(WinPanelWindow* panel);

signals:
	void surfaceCreated();

protected:
	bool event(QEvent* event) override;
	bool nativeEvent(const QByteArray& eventType, void* message, qintptr* result) override;

private:
	QPointer<WinPanelWindow> mPanel;
};

class WinPanelWindow: public ProxyWindowBase {
	QSDOC_BASECLASS(PanelWindowInterface);
	Q_OBJECT;
	// clang-format off
	QSDOC_HIDE Q_PROPERTY(Anchors anchors READ anchors WRITE setAnchors NOTIFY anchorsChanged);
	QSDOC_HIDE Q_PROPERTY(qint32 exclusiveZone READ exclusiveZone WRITE setExclusiveZone NOTIFY exclusiveZoneChanged);
	QSDOC_HIDE Q_PROPERTY(ExclusionMode::Enum exclusionMode READ exclusionMode WRITE setExclusionMode NOTIFY exclusionModeChanged);
	QSDOC_HIDE Q_PROPERTY(Margins margins READ margins WRITE setMargins NOTIFY marginsChanged);
	QSDOC_HIDE Q_PROPERTY(bool aboveWindows READ aboveWindows WRITE setAboveWindows NOTIFY layerChanged);
	QSDOC_HIDE Q_PROPERTY(bool focusable READ focusable WRITE setFocusable NOTIFY keyboardFocusChanged);
	QSDOC_HIDE Q_PROPERTY(bool excludeFromCapture READ excludeFromCapture WRITE setExcludeFromCapture NOTIFY excludeFromCaptureChanged);
	QSDOC_HIDE Q_PROPERTY(bool nativeInputMask READ nativeInputMask WRITE setNativeInputMask NOTIFY nativeInputMaskChanged);
	QSDOC_HIDE Q_PROPERTY(bool lockSurface READ lockSurface WRITE setLockSurface NOTIFY lockSurfaceChanged);
	// clang-format on
	QML_ELEMENT;

public:
	explicit WinPanelWindow(QObject* parent = nullptr);
	~WinPanelWindow() override;
	Q_DISABLE_COPY_MOVE(WinPanelWindow);

	void boundInputMask();
	void prepareInputMaskForShow();

	ProxiedWindow* retrieveWindow(QObject* oldInstance) override;
	ProxiedWindow* createQQuickWindow() override;
	void connectWindow() override;
	ProxiedWindow* disownWindow(bool keepItemOwnership = false) override;

	void trySetWidth(qint32 implicitWidth) override;
	void trySetHeight(qint32 implicitHeight) override;

	void onReload(QObject* oldInstance) override;

	void setScreen(QuickshellScreenInfo* screen) override;
	[[nodiscard]] bool isVisibleDirect() const override;
	void setVisibleDirect(bool visible) override;

	[[nodiscard]] Anchors anchors() const { return this->bAnchors; }
	void setAnchors(Anchors anchors) { this->bAnchors = anchors; }

	[[nodiscard]] qint32 exclusiveZone() const { return this->bExclusiveZone; }
	void setExclusiveZone(qint32 exclusiveZone) {
		Qt::beginPropertyUpdateGroup();
		this->bExclusiveZone = exclusiveZone;
		this->bExclusionMode = ExclusionMode::Normal;
		Qt::endPropertyUpdateGroup();
	}

	[[nodiscard]] ExclusionMode::Enum exclusionMode() const { return this->bExclusionMode; }
	void setExclusionMode(ExclusionMode::Enum exclusionMode) { this->bExclusionMode = exclusionMode; }

	[[nodiscard]] Margins margins() const { return this->bMargins; }
	void setMargins(Margins margins) { this->bMargins = margins; }

	[[nodiscard]] bool aboveWindows() const;
	void setAboveWindows(bool aboveWindows);

	[[nodiscard]] bool focusable() const;
	void setFocusable(bool focusable);

	[[nodiscard]] bool excludeFromCapture() const { return this->bExcludeFromCapture; }
	void setExcludeFromCapture(bool exclude) { this->bExcludeFromCapture = exclude; }

	[[nodiscard]] bool nativeInputMask() const { return this->bNativeInputMask; }
	void setNativeInputMask(bool enabled) { this->bNativeInputMask = enabled; }

	[[nodiscard]] bool lockSurface() const { return this->bLockSurface; }
	void setLockSurface(bool enabled) { this->bLockSurface = enabled; }

	[[nodiscard]] PanelLayer layer() const { return this->bLayer; }
	void setLayer(PanelLayer layer) { this->bLayer = layer; }

	[[nodiscard]] QString ns() const { return this->bNamespace; }
	void setNamespace(const QString& ns) { this->bNamespace = ns; }

	[[nodiscard]] PanelKeyboardFocus keyboardFocus() const { return this->bKeyboardFocus; }
	void setKeyboardFocus(PanelKeyboardFocus focus) { this->bKeyboardFocus = focus; }

	[[nodiscard]] QObject* layershellAttached() const { return this->mLayershellAttached; }
	void setLayershellAttached(QObject* attached) { this->mLayershellAttached = attached; }

	bool handleNativeMessage(MSG* msg, qintptr* result);

	[[nodiscard]] bool isEmbedded() const { return this->mEmbedParent != nullptr; }

#ifdef QS_TEST
	// Number of times a visible embedded window was forced to present. The
	// handback regression asserts a parent change requests a frame, and that a
	// hidden panel is never shown just to do it.
	[[nodiscard]] int presentResetsForTesting() const { return this->presentResetCount; }
	[[nodiscard]] int dimensionUpdatesForTesting() const { return this->dimensionUpdateCount; }
	[[nodiscard]] int geometryPlacementsForTesting() const { return this->geometryPlacementCount; }
	[[nodiscard]] int closeStartsForTesting() const { return this->closeStartCount; }
	[[nodiscard]] bool dimensionsUpdateRunningForTesting() const {
		return this->dimensionsUpdateRunning;
	}
	void setGeometryChangeProbeForTesting(std::function<void()> probe) {
		this->geometryChangeProbeForTesting = std::move(probe);
	}
	bool recoverExplorerForTesting(HWND taskbar, DWORD pid, DWORD thread) {
		return this->recoverExplorer(taskbar, pid, thread);
	}
	[[nodiscard]] bool isPinnedHereForTesting() const { return this->pinnedHere(this->hwnd()); }
	[[nodiscard]] bool mayBePinnedHereForTesting() const {
		auto* current = this->hwnd();
		return current != nullptr && this->mayBePinnedHwnd == current;
	}
	void simulatePinCompletionForTesting(
	    quint64 requestId,
	    OwnWindowPin result,
	    bool mayBePinned,
	    quint32 explorerPid
	) {
		this->onOwnWindowPinCompleted(
		    requestId,
		    reinterpret_cast<quintptr>(this->hwnd()),
		    result,
		    mayBePinned,
		    explorerPid
		);
	}
	void simulatePinDrainForTesting(
	    quint64 requestId,
	    bool stillPinned,
	    bool mayBePinned,
	    bool confirmedUnpinned,
	    bool disconnected,
	    quint32 explorerPid
	) {
		this->onOwnWindowPinDrained(
		    requestId,
		    reinterpret_cast<quintptr>(this->hwnd()),
		    stillPinned,
		    mayBePinned,
		    confirmedUnpinned,
		    disconnected,
		    explorerPid
		);
	}
#endif

signals:
	void layerChanged();
	void namespaceChanged();
	void keyboardFocusChanged();
	void excludeFromCaptureChanged();
	void nativeInputMaskChanged();
	void lockSurfaceChanged();
	QSDOC_HIDE void anchorsChanged();
	QSDOC_HIDE void exclusiveZoneChanged();
	QSDOC_HIDE void exclusionModeChanged();
	QSDOC_HIDE void marginsChanged();

protected:
	void applyInputMask(const QRegion& region, bool hasMask) override;
	void onPolished() override;

private slots:
	void onSurfaceCreated();
	void onWindowVisibleChanged();
	void onDesktopAccessorReady();
	void onOwnWindowPinCompleted(
	    quint64 requestId,
	    quintptr hwnd,
	    qs::windows::OwnWindowPin result,
	    bool mayBePinned,
	    quint32 explorerPid
	);
	void onOwnWindowPinDrained(
	    quint64 requestId,
	    quintptr hwnd,
	    bool stillPinned,
	    bool mayBePinned,
	    bool confirmedUnpinned,
	    bool disconnected,
	    quint32 explorerPid
	);
	void updateScreen();
	void followFocusedScreen();
	void scheduleUpdateDimensions();
	void flushUpdateDimensions();
	void onScreenScaleChanged();
	void updateDimensions();
	void onWindowExposed();
	void onAnimationTick(const QVariant& value);
	void onAnimationFinished();

private:
	[[nodiscard]] HWND hwnd() const;
	void nativeInit();
	void releaseNativeState();
	void applyNativeStyles();
	void updateLayer();
	void updateLayerCb() { this->updateLayer(); }
	void updateFocus();
	void updateFocusCb() { this->updateFocus(); }
	void applyCaptureExclusion();
	void applyCaptureExclusionCb() { this->applyCaptureExclusion(); }
	void routeInputMaskCb() { this->routeInputMask(); }
	void updateLockSurfaceCb();
	void updateDimensions(const MonitorRects& nativeRects);
	void onDisplayChange();
	void scheduleUpdateDimensionsCb() { this->scheduleUpdateDimensions(); }
	void updateFocusFlag();
	void applyFocusFlag();
	void focusWhenExposed();
	void takeFocusOnExpose();
	void grabKeyboardFocus();
	void stickToAllDesktops();
	void attemptPin(quint64 expectedGeneration);
	void finishPinAttempt(HWND hwnd, quint64 expectedGeneration, bool pinned);
	void resetPinState(bool clearPinned);
	void schedulePinRetry(int delayMs);
	bool recoverExplorer(HWND taskbar, DWORD pid, DWORD thread);
	[[nodiscard]] bool reservesSpace() const;
	[[nodiscard]] bool wantsEmbedding() const;
	[[nodiscard]] bool wantsAboveIcons() const;
	[[nodiscard]] bool hasEmbeddingTarget() const;
	void updateEmbedding();
	void retryEmbedding();
	void embedInto(HWND parent, HWND insertAfter, bool aboveIcons);
	void unembed();
	void placeEmbedded();
	void reconcileEmbedding();
	void resetEmbeddedPresent();
	void keepAboveIcons();
	void applyBoundedMask(bool hasMask);
	void routeInputMask();
	void setButtonHeld(bool held);
	[[nodiscard]] QRect embeddedRect() const;
	void onWindowScreenChanged();
	void hideForScreenLoss();
	void restoreAfterScreenLoss();
	void recreateDestroyedWindow();
	[[nodiscard]] bool animationsAllowed() const;
	[[nodiscard]] std::optional<PanelAnimationChoice> animationChoice() const;
	[[nodiscard]] Qt::Edge slideEdge(const PanelAnimationStyle& style) const;
	[[nodiscard]] PanelAnimationTiming animationTiming() const;
	[[nodiscard]] std::optional<qreal> animationTravel() const;
	void prepareShowAnimation(const PanelAnimationChoice& choice);
	void prepareEffectLayer();
	void runAnimation(bool show);
	void startAnimationClock();
	void runAnimationClock();
	void beginCascade();
	void applyAnimationFrame();
	void applyCascadeFrame();
	void setAnimationTransformsBypassed(bool bypassed);
	void resetCascade();
	void resetAnimatedItem();
	void resetAnimation();
	void beginClose(const PanelAnimationChoice& choice);
	void deferClose(const PanelAnimationChoice& choice);
	void cancelDeferredClose();
	void queueDeferredClose(quint64 serial);
	void runDeferredClose(quint64 serial);
	void reopen();
	void waitForFrames(int frames, int timeoutMs, void (WinPanelWindow::*done)());
	void cancelFrameWait();
	void hideAfterLastFrames();
	void finishClose();
	void releaseForeground();

	QPointer<QScreen> mTrackedScreen;
	qreal mTrackedScreenDpr = 1;
	ScreenSurfaceGuard screenGuard;
	WinAppBar appBar;
	capture_affinity::CaptureExclusion captureExclusion;
	PanelBlur* blur = nullptr;
	QObject* mLayershellAttached = nullptr;
	bool dimensionsUpdatePending = false;
	quint64 dimensionsUpdateSerial = 0;
	bool dimensionsUpdateRunning = false;
	bool appBarRetryPending = false;
	bool embedRetryPending = false;
	HWND embedWaitingForPinHwnd = nullptr;
	quint64 embedUnpinRequestId = 0;
	DWORD embedUnpinExplorerPid = 0;
	HWND embedUnpinFailedHwnd = nullptr;
	int embedUnpinDisconnectRetries = 0;
	// Tracks an HWND that Explorer may currently have pinned. Survives
	// accessor-only recovery and is cleared only on confirmed unpin, Explorer
	// process restart for the owning Explorer PID, or HWND replacement/teardown.
	HWND mayBePinnedHwnd = nullptr;
	DWORD mayBePinnedExplorerPid = 0;
	// Monotonic request watermark per HWND across pin/unpin completions and
	// drains so an older reply cannot overwrite a newer pin or confirmed unpin.
	HWND pinWatermarkHwnd = nullptr;
	quint64 pinWatermarkRequestId = 0;
	DWORD inFlightPinExplorerPid = 0;
	QSet<DWORD> retiredExplorerPids;
	[[nodiscard]] bool isStaleExplorerSession(quint32 explorerPid, quint32 liveExplorerPid) const {
		if (explorerPid == 0) return false;
		const auto pid = static_cast<DWORD>(explorerPid);
		if (this->retiredExplorerPids.contains(pid)) return true;
		// Reject a completion/drain from an intermediate Explorer session that
		// this panel never recorded (e.g. A -> hidden in B -> C): if Explorer
		// is currently running under a different live PID (or the panel already
		// observed a newer Explorer session while the taskbar is absent), this
		// reply belongs to a dead session and must not mark the HWND pinned.
		if (liveExplorerPid != 0 && pid != static_cast<DWORD>(liveExplorerPid)) {
			return true;
		}
		return false;
	}
	bool scaleRecreatePending = false;
	bool focusFlagPending = false;
	bool focusOnExpose = false;
	bool restoringAfterScreenLoss = false;
	hotkeys::ForegroundWinGuard foregroundWinGuard;
	ActivationSource focusSource = ActivationSource::Ipc;
	// The dispatch that created the panel, for a first show Reloadable defers.
	PendingActivation pendingOpen;
	quint32 focusRequest = 0;
	bool maskRouted = false;
	bool appBarDeferred = false;
	PanelPinState pinState;
	QTimer pinRetryTimer;
	[[nodiscard]] bool pinnedHere(HWND hwnd) const { return this->pinState.pinnedHere(hwnd); }
	HWND explorerTaskbar = nullptr;
	DWORD explorerTaskbarPid = 0;
	DWORD explorerTaskbarThread = 0;
	QTimer explorerRecoveryTimer;
	void clearPendingFollowMove() {
		this->pendingFollowMoveSeq = 0;
		this->pendingFollowMoveHwnd = nullptr;
		this->pendingFollowMoveDesktopId = {};
		this->pendingFollowMoveDesktop = -1;
	}
	void clearStuckFollowState() {
		this->stuckHwnd = nullptr;
		this->stuckDesktopId = {};
		this->stuckDesktop = -1;
		this->stuckConfirmSeq = 0;
	}
	HWND stuckHwnd = nullptr;
	GUID stuckDesktopId {};
	qsizetype stuckDesktop = -1;
	quint64 stuckConfirmSeq = 0;
	quint64 pendingFollowMoveSeq = 0;
	HWND pendingFollowMoveHwnd = nullptr;
	GUID pendingFollowMoveDesktopId {};
	qsizetype pendingFollowMoveDesktop = -1;
	HWND followAttemptHwnd = nullptr;
	int followFailureCount = 0;
	bool followWaitingBusy = false;

	HWND mEmbedParent = nullptr;
	HWND mEmbedInsertAfter = nullptr;
	HWND embedRefusedBy = nullptr;
	bool mEmbedAboveIcons = false;
	QRegion mInputMask;
	bool mHasInputMask = false;
	QRegion mRequestedMask;
	PanelInputRegion inputRegion;
	bool maskTracked = false;
	bool mButtonHeld = false;
	int restackCount = 0;
	DWORD restackWindowStart = 0;
	QRect mEmbedRect;
	bool placingEmbedded = false;
	bool screenRestorePending = false;
	HWND destroyedHwnd = nullptr;
	bool visibleWhenDestroyed = false;
#ifdef QS_TEST
	int presentResetCount = 0;
	int dimensionUpdateCount = 0;
	int geometryPlacementCount = 0;
	int closeStartCount = 0;
	std::function<void()> geometryChangeProbeForTesting;
#endif

	QVariantAnimation* mAnimation = nullptr;
	std::unique_ptr<PanelContentTransform> mContentTransform;
	QPointer<QQuickItem> mAnimatedItem;
	PanelAnimation mAnimationState;
	PanelAnimationStyle mAnimationStyle;
	PanelEffect mAnimationEffect = PanelEffect::Standard;
	Qt::Edge mAnimationEdge = Qt::TopEdge;
	std::unique_ptr<PanelEffectLayer> mEffectLayer;

	struct CascadeSection {
		QPointer<QQuickItem> item;
		std::unique_ptr<PanelContentTransform> transform;
		qreal appliedOpacity = -1;
	};

	std::vector<CascadeSection> mCascade;
	SpringCurve mCascadeSpring;
	qreal mCascadeDistance = 0;
	bool mCascadePending = false;
	QMetaObject::Connection mFrameWait;
	quint32 mFrameWaitRequest = 0;
	int mFramesLeft = 0;
	bool mClosing = false;
	std::optional<PanelAnimationChoice> mDeferredCloseChoice;
	quint64 mCloseRequestSerial = 0;
	bool mInstantVisibility = false;

	// clang-format off
	Q_OBJECT_BINDABLE_PROPERTY_WITH_ARGS(WinPanelWindow, PanelLayer, bLayer, PanelLayer::Top, &WinPanelWindow::layerChanged);
	Q_OBJECT_BINDABLE_PROPERTY_WITH_ARGS(WinPanelWindow, QString, bNamespace, "quickshell", &WinPanelWindow::namespaceChanged);
	Q_OBJECT_BINDABLE_PROPERTY(WinPanelWindow, PanelKeyboardFocus, bKeyboardFocus, &WinPanelWindow::keyboardFocusChanged);
	Q_OBJECT_BINDABLE_PROPERTY(WinPanelWindow, bool, bExcludeFromCapture, &WinPanelWindow::excludeFromCaptureChanged);
	Q_OBJECT_BINDABLE_PROPERTY(WinPanelWindow, bool, bNativeInputMask, &WinPanelWindow::nativeInputMaskChanged);
	Q_OBJECT_BINDABLE_PROPERTY(WinPanelWindow, bool, bLockSurface, &WinPanelWindow::lockSurfaceChanged);
	Q_OBJECT_BINDABLE_PROPERTY(WinPanelWindow, Anchors, bAnchors, &WinPanelWindow::anchorsChanged);
	Q_OBJECT_BINDABLE_PROPERTY(WinPanelWindow, Margins, bMargins, &WinPanelWindow::marginsChanged);
	Q_OBJECT_BINDABLE_PROPERTY(WinPanelWindow, qint32, bExclusiveZone, &WinPanelWindow::exclusiveZoneChanged);
	Q_OBJECT_BINDABLE_PROPERTY_WITH_ARGS(WinPanelWindow, ExclusionMode::Enum, bExclusionMode, ExclusionMode::Auto, &WinPanelWindow::exclusionModeChanged);
	Q_OBJECT_BINDABLE_PROPERTY(WinPanelWindow, qint32, bcExclusiveZone);
	Q_OBJECT_BINDABLE_PROPERTY(WinPanelWindow, Qt::Edge, bcExclusionEdge);

	QS_BINDING_SUBSCRIBE_METHOD(WinPanelWindow, bLayer, updateLayerCb, onValueChanged);
	QS_BINDING_SUBSCRIBE_METHOD(WinPanelWindow, bNamespace, updateLayerCb, onValueChanged);
	QS_BINDING_SUBSCRIBE_METHOD(WinPanelWindow, bKeyboardFocus, updateFocusCb, onValueChanged);
	QS_BINDING_SUBSCRIBE_METHOD(WinPanelWindow, bExcludeFromCapture, applyCaptureExclusionCb, onValueChanged);
	QS_BINDING_SUBSCRIBE_METHOD(WinPanelWindow, bNativeInputMask, routeInputMaskCb, onValueChanged);
	QS_BINDING_SUBSCRIBE_METHOD(WinPanelWindow, bLockSurface, updateLockSurfaceCb, onValueChanged);
	QS_BINDING_SUBSCRIBE_METHOD(WinPanelWindow, bAnchors, scheduleUpdateDimensionsCb, onValueChanged);
	QS_BINDING_SUBSCRIBE_METHOD(WinPanelWindow, bMargins, scheduleUpdateDimensionsCb, onValueChanged);
	QS_BINDING_SUBSCRIBE_METHOD(WinPanelWindow, bExclusionMode, scheduleUpdateDimensionsCb, onValueChanged);
	QS_BINDING_SUBSCRIBE_METHOD(WinPanelWindow, bcExclusiveZone, scheduleUpdateDimensionsCb, onValueChanged);
	// clang-format on

	friend class WinPanelStack;
	bool topmostExpected = false;
	friend class PanelBlur;
};

class WinPanelInterface: public PanelWindowInterface {
	Q_OBJECT;
	/// Keep the window out of screen capture, screenshots and screen recording.
	/// Defaults to false.
	///
	/// When true and the window exists, `SetWindowDisplayAffinity` is called with
	/// `WDA_EXCLUDEFROMCAPTURE`, which hides the window from capture while it
	/// stays visible on the monitor. When false the window is captured normally.
	/// The setting is applied again whenever the native window is recreated.
	///
	/// Needs Windows 10 2004 or later. On an older build, or for a window type
	/// the call rejects (for example a panel embedded in the desktop window),
	/// the window is captured normally and one debug message is logged.
	Q_PROPERTY(bool excludeFromCapture READ excludeFromCapture WRITE setExcludeFromCapture NOTIFY excludeFromCaptureChanged);
	/// Apply a nonempty `mask` as a native window region. Defaults to false.
	/// Windows can hit-test the region while the window thread is blocked,
	/// but it also clips drawing. Only enable this if the panel draws entirely
	/// inside its mask. An empty mask still passes all input without clipping.
	Q_PROPERTY(bool nativeInputMask READ nativeInputMask WRITE setNativeInputMask NOTIFY nativeInputMaskChanged);

	/// Treat this panel as the opt-in in-session lock surface while true.
	/// Overlay ordering is reasserted continuously and the focusable lock
	/// surface takes the foreground back on the default input desktop. Secure
	/// Windows screens are not fought. Defaults to false.
	Q_PROPERTY(bool lockSurface READ lockSurface WRITE setLockSurface NOTIFY lockSurfaceChanged);

public:
	explicit WinPanelInterface(QObject* parent = nullptr);

	void onReload(QObject* oldInstance) override;

	[[nodiscard]] ProxyWindowBase* proxyWindow() const override;

	// NOLINTBEGIN
	[[nodiscard]] Anchors anchors() const override;
	void setAnchors(Anchors anchors) override;

	[[nodiscard]] Margins margins() const override;
	void setMargins(Margins margins) override;

	[[nodiscard]] qint32 exclusiveZone() const override;
	void setExclusiveZone(qint32 exclusiveZone) override;

	[[nodiscard]] ExclusionMode::Enum exclusionMode() const override;
	void setExclusionMode(ExclusionMode::Enum exclusionMode) override;

	[[nodiscard]] bool aboveWindows() const override;
	void setAboveWindows(bool aboveWindows) override;

	[[nodiscard]] bool focusable() const override;
	void setFocusable(bool focusable) override;

	[[nodiscard]] bool excludeFromCapture() const;
	void setExcludeFromCapture(bool exclude);
	[[nodiscard]] bool nativeInputMask() const;
	void setNativeInputMask(bool enabled);
	[[nodiscard]] bool lockSurface() const;
	void setLockSurface(bool enabled);
	// NOLINTEND

signals:
	void excludeFromCaptureChanged();
	void nativeInputMaskChanged();
	void lockSurfaceChanged();

private:
	WinPanelWindow* panel;

	friend class qs::wayland::layershell::WlrLayershell;
};

} // namespace qs::windows
