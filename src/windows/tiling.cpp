#include "tiling.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <functional>
#include <limits>
#include <memory>
#include <utility>

#include <dwmapi.h>
#include <qcoreapplication.h>
#include <qdir.h>
#include <chrono>
#include <qfileinfo.h>
#include <qguiapplication.h>
#include <qhash.h>
#include <qlist.h>
#include <qlogging.h>
#include <qloggingcategory.h>
#include <qobject.h>
#include <qpoint.h>
#include <qrect.h>
#include <qregularexpression.h>
#include <qscreen.h>
#include <qstring.h>
#include <qstringlist.h>
#include <qstandardpaths.h>
#include <qtimer.h>
#include <qtypes.h>
#include "transition_trace.hpp"
#include "redact.hpp"

#ifdef QS_TILING_FAKE_DESKTOP
#include "test/tiling_fake_desktop.hpp"
#else
#include "util.hpp"
#include "screen_identity.hpp"
#include "virtual_desktops.hpp"
#include "window_tracker.hpp"
#endif
#include "fullscreen_geometry.hpp"
#include "system_surface.hpp"
#include "window_decorations.hpp"

#ifdef QS_ELEVATED_HELPER_CLIENT
#include "elevated_helper/client.hpp"
#endif

namespace qs::windows {

namespace {
Q_LOGGING_CATEGORY(logTiling, "quickshell.windows.tiling", QtWarningMsg);

using tiling::Edge;
using tiling::PlacementDisposition;

constexpr int SYNC_DELAY_MS = 30;
constexpr int VERIFY_DELAY_MS = 150;
constexpr int FULLSCREEN_STYLE_RECHECK_MS = 120;
constexpr int FULLSCREEN_STYLE_GRACE_MS = 300;
// A new Windows Terminal window must stay visibly eligible this long before
// automatic tiling gives it a slot. Transient surfaces a command or hand-off
// raises and drops inside the dwell never move neighboring tiles.
constexpr int TERMINAL_ADMISSION_MS = 300;
constexpr int DEADLINE_MS = 2000;
constexpr int SNAPSHOT_MS = 2000;
// A self-resizing window must hold still this long before it is judged, and
// may keep resizing itself this long before corrections resume anyway. The
// poll is how often a waiting window is looked at again.
constexpr int SETTLE_QUIET_MS = 200;
constexpr int SETTLE_POLL_MS = 50;
constexpr int SETTLE_LIMIT_MS = 2000;
// A settled self-resized window eases back into its tile over this long,
// one step per frame. An easing is not a failed correction, so it does not
// spend the correction budget; at most this many run per burst, after which the
// ordinary corrections and give-up apply.
constexpr int SNAP_MS = tiling::motion::SELF_RESIZE_SNAP_MS;
constexpr int SNAP_STEP_MS = tiling::motion::MAX_STEP_INTERVAL_MS;
constexpr qint32 MAX_SNAPS = 2;
constexpr qint32 MAX_CORRECTIONS = 2;
constexpr qint64 CORRECTION_RESET_MS = 1500;
constexpr int EDGE_TOLERANCE = 2;
// Edge-band minimum and hysteresis, in target-monitor DIPs.
constexpr int DROP_BAND_MIN_DP = 4;
constexpr int DROP_HYSTERESIS_DP = 8;
// Frame bits a fullscreen window normally drops. Regaining either one after
// the suspension began confirms an exit even when the rectangle still covers
// the monitor (Windows restores the fullscreen-era normal placement).
constexpr LONG_PTR FULLSCREEN_FRAME_STYLE = WS_CAPTION | WS_THICKFRAME;

QString persistentMonitor(QScreen* screen) {
	if (screen == nullptr) return {};
#ifdef QS_TILING_FAKE_DESKTOP
	auto index = fakeDesktop.screens.indexOf(screen);
	return QStringLiteral("fixture-monitor-%1").arg(index);
#else
	auto identity = ScreenIdentityRegistry::instance()->identity(screen);
	return identity.persistent ? ScreenIdentityRegistry::reservationKey(identity.stableId) : QString();
#endif
}

tiling::WindowIdentity persistenceIdentity(TrackedWindow* window) {
	tiling::WindowIdentity result;
	result.hwnd = reinterpret_cast<quintptr>(window->hwnd());
#ifdef QS_TILING_FAKE_DESKTOP
	result.pid = fakeWindow(window->hwnd()).pid;
	result.started = fakeWindow(window->hwnd()).started;
#else
	DWORD pid = 0;
	GetWindowThreadProcessId(window->hwnd(), &pid);
	result.pid = pid;
	auto process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (process != nullptr) {
		FILETIME creation {}, exit {}, kernel {}, user {};
		if (GetProcessTimes(process, &creation, &exit, &kernel, &user)) {
			result.started = (quint64(creation.dwHighDateTime) << 32) | creation.dwLowDateTime;
		}
		CloseHandle(process);
	}
#endif
	result.app = tiling::persistenceHint(window->appId());
	result.title = tiling::persistenceHint(window->title());
	return result;
}

#ifndef QS_TILING_FAKE_DESKTOP
qint64 tilingNow() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(
	    std::chrono::steady_clock::now().time_since_epoch()).count();
}
#endif

TilingManager* gManager = nullptr; // NOLINT

void notifyTilingActiveChanged(bool wasActive) {
	if ((TilingManager::active() != nullptr) != wasActive) {
		if (auto* tracker = WindowTracker::instanceIfCreated()) emit tracker->tilingActiveChanged();
	}
}

int rightOf(const QRect& rect) { return rect.left() + rect.width(); }
int bottomOf(const QRect& rect) { return rect.top() + rect.height(); }

QString windowClass(HWND hwnd) {
	wchar_t buffer[128] {};
	auto length = GetClassNameW(hwnd, buffer, 128);
	return QString::fromWCharArray(buffer, length);
}

bool isDesktopSurfaceClass(const QString& cls) {
	return cls.compare(QStringLiteral("Progman"), Qt::CaseInsensitive) == 0
	    || cls.compare(QStringLiteral("WorkerW"), Qt::CaseInsensitive) == 0;
}

bool isCloakedWindow(HWND hwnd) {
	if (hwnd == nullptr) return false;
	DWORD cloaked = 0;
	return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))
	    && cloaked != 0;
}

struct ScrollingSnapshot {
	tiling::LayoutEngine::Id active = 0;
	int view = 0;
	QList<QList<tiling::LayoutEngine::Id>> columns;
	QList<double> widths;

	static ScrollingSnapshot capture(const tiling::ScrollingLayout& scroll) {
		ScrollingSnapshot snap;
		snap.active = scroll.active();
		snap.view = scroll.view();
		const auto count = scroll.columnCount();
		snap.columns.reserve(count);
		snap.widths.reserve(count);
		for (qsizetype i = 0; i < count; i++) {
			snap.columns.append(scroll.column(i));
			snap.widths.append(scroll.columnWidth(i));
		}
		return snap;
	}

	bool operator==(const ScrollingSnapshot& other) const {
		if (this->active != other.active || this->view != other.view
		    || this->columns != other.columns || this->widths.size() != other.widths.size())
		{
			return false;
		}
		for (qsizetype i = 0; i < this->widths.size(); i++) {
			if (qAbs(this->widths[i] - other.widths[i]) > 1e-9) return false;
		}
		return true;
	}
};

bool placementHidden(HWND hwnd) {
	if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return true;

	DWORD flags = 0;
	return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &flags, sizeof(flags)))
	    && system_surface::cloakFromFlags(flags) == system_surface::Cloak::App;
}

bool dpiVirtualized(HWND hwnd) {
	auto context = GetWindowDpiAwarenessContext(hwnd);
	if (context == nullptr) return false;

	auto awareness = GetAwarenessFromDpiAwarenessContext(context);
	if (awareness < 0) return false;

	return tiling::dpiVirtualized(static_cast<quint32>(awareness));
}

// GetWindowRect and SetWindowPos speak the target window's DPI awareness space.
// For a window that is not per-monitor aware that space is a scaled 96-DPI
// grid, while DWMWA_EXTENDED_FRAME_BOUNDS and the tiler's tiles stay physical.
// Reading and writing from a per-monitor thread puts every call in physical
// pixels; the previous context is restored for the rest of the caller.
class PhysicalDpiScope {
public:
	explicit PhysicalDpiScope(HWND hwnd) {
		if (!dpiVirtualized(hwnd)) return;
		this->previous = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	}

	~PhysicalDpiScope() {
		if (this->previous != nullptr) SetThreadDpiAwarenessContext(this->previous);
	}

	PhysicalDpiScope(const PhysicalDpiScope&) = delete;
	PhysicalDpiScope& operator=(const PhysicalDpiScope&) = delete;

private:
	DPI_AWARENESS_CONTEXT previous = nullptr;
};

bool readFrame(HWND hwnd, QRect& raw, QRect& frame, DWORD* nativeError = nullptr) {
	auto physical = PhysicalDpiScope(hwnd);

	RECT rawRect {};
	if (!GetWindowRect(hwnd, &rawRect)) {
		// Capture before restoring the thread's DPI context.
		if (nativeError != nullptr) *nativeError = GetLastError();
		return false;
	}

	RECT frameRect {};
	auto hr = DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frameRect, sizeof(frameRect));
	if (FAILED(hr)) frameRect = rawRect;

	raw = toQRect(rawRect);
	frame = toQRect(frameRect);
	return true;
}

QRect currentFrame(HWND hwnd) {
	QRect raw;
	QRect frame;
	readFrame(hwnd, raw, frame);
	return frame;
}

bool systemAnimationsEnabled() {
	BOOL enabled = TRUE;
	if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0) == 0) return true;
	return enabled != FALSE;
}

std::optional<DWORD> setFrameWithInsets(
    HWND hwnd,
    const QRect& target,
    const tiling::motion::FrameInsets& insets,
    [[maybe_unused]] std::function<void(DWORD)> done = {}
) {
#ifdef QS_ELEVATED_HELPER_CLIENT
	auto* helper = elevated_helper::Client::instance();
	auto relay = [&] {
		return helper->place(hwnd, {target.x(), target.y(), target.width(), target.height()},
		    elevated_helper::Geometry::Frame, std::move(done));
	};
	if (helper->connected() && isMoreElevated(hwnd) && relay()) return std::nullopt;
#endif
	auto physical = PhysicalDpiScope(hwnd);
	const auto raw = tiling::motion::rawRectForFrame(target, insets);

	if (!SetWindowPos(
	    hwnd,
	    nullptr,
	    raw.left(),
	    raw.top(),
	    raw.width(),
	    raw.height(),
	    SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS
	)) {
		const auto nativeError = GetLastError();
#ifdef QS_ELEVATED_HELPER_CLIENT
		if (nativeError == ERROR_ACCESS_DENIED && relay()) return std::nullopt;
#endif
		return nativeError;
	}
	return std::nullopt;
}

std::optional<DWORD> setFrame(
    HWND hwnd, const QRect& target, [[maybe_unused]] std::function<void(DWORD)> done = {}
) {
#ifdef QS_ELEVATED_HELPER_CLIENT
	auto* helper = elevated_helper::Client::instance();
	auto relay = [&] {
		return helper->place(hwnd, {target.x(), target.y(), target.width(), target.height()},
		    elevated_helper::Geometry::Frame, std::move(done));
	};
	if (helper->connected() && isMoreElevated(hwnd) && relay()) return std::nullopt;
#endif
	QRect raw;
	QRect frame;
	DWORD nativeError = 0;
	if (!readFrame(hwnd, raw, frame, &nativeError)) {
#ifdef QS_ELEVATED_HELPER_CLIENT
		if (nativeError == ERROR_ACCESS_DENIED && relay()) return std::nullopt;
#endif
		return nativeError;
	}

	return setFrameWithInsets(hwnd, target, tiling::motion::insetsFrom(raw, frame), std::move(done));
}

void setRawRect(HWND hwnd, const QRect& rect) {
#ifdef QS_ELEVATED_HELPER_CLIENT
	auto* helper = elevated_helper::Client::instance();
	auto relay = [&] {
		return helper->place(hwnd, {rect.x(), rect.y(), rect.width(), rect.height()},
		    elevated_helper::Geometry::Raw, [](DWORD error) {
			if (error) qCWarning(logTiling) << "Elevated geometry restore failed:" << error;
		});
	};
	if (helper->connected() && isMoreElevated(hwnd) && relay()) return;
#endif
	auto physical = PhysicalDpiScope(hwnd);

	if (!SetWindowPos(
	    hwnd,
	    nullptr,
	    rect.left(),
	    rect.top(),
	    rect.width(),
	    rect.height(),
	    SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS
	)) {
		const auto error = GetLastError();
#ifdef QS_ELEVATED_HELPER_CLIENT
		if (error == ERROR_ACCESS_DENIED && relay()) return;
#endif
		qCWarning(logTiling) << "Restoring window geometry failed:" << error;
	}
}

// A window that is not per-monitor aware cannot land on every physical pixel
// when Windows bitmap-scales it, so its tile is accepted within that scale's
// rounding instead of being corrected. GetWindowRect read in the window's own
// DPI context returns its scaled grid; the ratio to the physical rectangle is
// the scale. Per-monitor aware windows keep the exact comparison.
struct BitmapScale {
	quint32 awareness = DPI_AWARENESS_PER_MONITOR_AWARE;
	qreal scale = 1.0;
};

BitmapScale bitmapScale(HWND hwnd) {
	auto context = GetWindowDpiAwarenessContext(hwnd);
	if (context == nullptr) return {};
	auto awareness = GetAwarenessFromDpiAwarenessContext(context);
	if (awareness < 0 || awareness == DPI_AWARENESS_PER_MONITOR_AWARE) return {};

	RECT physical {};
	RECT scaled {};
	auto* previous = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	auto read = GetWindowRect(hwnd, &physical) != FALSE;
	SetThreadDpiAwarenessContext(context);
	read = GetWindowRect(hwnd, &scaled) != FALSE && read;
	SetThreadDpiAwarenessContext(previous);

	auto width = scaled.right - scaled.left;
	auto height = scaled.bottom - scaled.top;
	if (!read || width <= 0 || height <= 0) return {};
	auto scale = width >= height ? qreal(physical.right - physical.left) / width
	                             : qreal(physical.bottom - physical.top) / height;
	return {static_cast<quint32>(awareness), scale};
}

int landingTolerance(HWND hwnd) {
	auto bitmap = bitmapScale(hwnd);
	return tiling::landingTolerance(bitmap.awareness, bitmap.scale);
}

bool landed(HWND hwnd, const QRect& frame, const QRect& target) {
	if (frame == target) return true;
	auto tolerance = landingTolerance(hwnd);
	return tiling::placementLanded(frame, target, tolerance > 0, tolerance);
}

QPoint cursorPos() {
	POINT point {};
	GetCursorPos(&point);
	return {point.x, point.y};
}

QRect physicalMonitor(QScreen* screen) { return monitorRects(monitorForScreen(screen)).monitor; }

qint32 toPhysical(qint32 logical, qreal dpr) {
	return static_cast<qint32>(std::lround(logical * dpr));
}

constexpr std::size_t PARK_SLOTS = 256;

struct ParkSlot {
	std::atomic<HWND> hwnd {nullptr};
	std::atomic<quint64> rect {0};
};

std::array<ParkSlot, PARK_SLOTS> gParkSlots {}; // NOLINT
std::atomic<ATOM> gParkAtom {0};               // NOLINT

LPCWSTR atomName(ATOM atom) {
	auto value = static_cast<ULONG_PTR>(atom);
	return reinterpret_cast<LPCWSTR>(value); // NOLINT(performance-no-int-to-ptr)
}

ATOM parkAtom() {
	auto atom = gParkAtom.load();
	if (atom != 0) return atom;

	atom = GlobalAddAtomW(L"QuickshellTilingParked");
	gParkAtom.store(atom);
	return atom;
}

quint64 packRect(const QRect& rect) {
	auto x = static_cast<quint64>(static_cast<quint16>(qBound(-32768, rect.left(), 32767)));
	auto y = static_cast<quint64>(static_cast<quint16>(qBound(-32768, rect.top(), 32767)));
	auto width = static_cast<quint64>(qBound(1, rect.width(), 65535));
	auto height = static_cast<quint64>(qBound(1, rect.height(), 65535));
	return x | (y << 16) | (width << 32) | (height << 48);
}

QRect unpackRect(quint64 packed) {
	auto x = static_cast<qint16>(packed & 0xFFFF);
	auto y = static_cast<qint16>((packed >> 16) & 0xFFFF);
	auto width = static_cast<int>((packed >> 32) & 0xFFFF);
	auto height = static_cast<int>((packed >> 48) & 0xFFFF);
	return {x, y, width, height};
}

void rememberParked(HWND hwnd, const QRect& restore) {
	auto packed = packRect(restore);
	ParkSlot* target = nullptr;

	for (auto& slot: gParkSlots) {
		auto* value = slot.hwnd.load();
		if (value == hwnd) {
			target = &slot;
			break;
		}
		if (value == nullptr && target == nullptr) target = &slot;
	}

	if (target != nullptr) {
		target->rect.store(packed);
		target->hwnd.store(hwnd);
	}

	if (auto atom = parkAtom(); atom != 0) {
		auto handle = static_cast<quintptr>(packed);
		SetPropW(hwnd, atomName(atom), reinterpret_cast<HANDLE>(handle)); // NOLINT
	}
}

void forgetParked(HWND hwnd) {
	for (auto& slot: gParkSlots) {
		if (slot.hwnd.load() == hwnd) slot.hwnd.store(nullptr);
	}

	if (auto atom = gParkAtom.load(); atom != 0) RemovePropW(hwnd, atomName(atom));
}

using tiling::clampInto;

QRect onScreen(const QRect& rect) {
	auto native = toRECT(rect);
	if (MonitorFromRect(&native, MONITOR_DEFAULTTONULL) != nullptr) return rect;
	return clampInto(rect, monitorRects(MonitorFromRect(&native, MONITOR_DEFAULTTONEAREST)).work);
}

// Tiling rectangles are always in screen coordinates. WINDOWPLACEMENT uses
// workspace coordinates for ordinary top-level windows, but not tool windows.
QPoint placementOffset(HWND hwnd, HMONITOR monitor) {
	if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0) return {};
	auto rects = monitorRects(monitor);
	return rects.valid ? rects.work.topLeft() - rects.monitor.topLeft() : QPoint();
}

RECT screenToPlacement(HWND hwnd, const QRect& rect) {
	auto native = toRECT(rect);
	auto* monitor = MonitorFromRect(&native, MONITOR_DEFAULTTONEAREST);
	return toRECT(rect.translated(-placementOffset(hwnd, monitor)));
}

void restorePlacement(HWND hwnd, const QRect& rect) {
	WINDOWPLACEMENT placement {};
	placement.length = sizeof(placement);
	if (!GetWindowPlacement(hwnd, &placement)) return;
	placement.rcNormalPosition = screenToPlacement(hwnd, rect);
	placement.flags |= WPF_ASYNCWINDOWPLACEMENT;
	SetWindowPlacement(hwnd, &placement);
}

tiling::CenterMode centerModeOf(const QString& value) {
	if (value == QStringLiteral("always")) return tiling::CenterMode::Always;
	if (value == QStringLiteral("never")) return tiling::CenterMode::Never;
	return tiling::CenterMode::Overflow;
}

// Adapts the Win32 frame helpers to the restore seam in tiling_scope.
class Win32WindowOps: public tiling::WindowOps {
public:
	[[nodiscard]] bool readFrame(quintptr window, QRect& raw, QRect& frame) const override {
		return qs::windows::readFrame(reinterpret_cast<HWND>(window), raw, frame);
	}

	void setRawRect(quintptr window, const QRect& rect) override {
		qs::windows::setRawRect(reinterpret_cast<HWND>(window), rect);
	}

	[[nodiscard]] bool iconicOrZoomed(quintptr window) const override {
		auto* hwnd = reinterpret_cast<HWND>(window);
		return IsIconic(hwnd) || IsZoomed(hwnd);
	}

	void restorePlacement(quintptr window, const QRect& rect) override {
		qs::windows::restorePlacement(reinterpret_cast<HWND>(window), rect);
	}

	[[nodiscard]] QRect onScreen(const QRect& rect) const override {
		return qs::windows::onScreen(rect);
	}

	[[nodiscard]] quintptr monitorFor(const QRect& rect) const override {
		auto native = toRECT(rect);
		auto* monitor = MonitorFromRect(&native, MONITOR_DEFAULTTONEAREST);
		return reinterpret_cast<quintptr>(monitor); // NOLINT(performance-no-int-to-ptr)
	}

	[[nodiscard]] QRect workArea(quintptr monitor) const override {
		return monitorRects(reinterpret_cast<HMONITOR>(monitor)).work; // NOLINT
	}
};

} // namespace

TilingManager* TilingManager::instance() {
	static auto* instance = []() {
		// Fullscreen decorations also apply when tiling is disabled.
		DecorationManager::instance();
		return new TilingManager();
	}(); // NOLINT
	return instance;
}

TilingManager* TilingManager::active() {
	return gManager != nullptr && gManager->mEnabled ? gManager : nullptr;
}

bool TilingManager::effectiveScrollingActive() {
	auto* manager = TilingManager::active();
	if (manager == nullptr || manager->layoutKind() != tiling::Kind::Scrolling) return false;

	auto* window = manager->focusedWindow();
	if (window == nullptr) return true;

	const auto iter = manager->managed.find(window);
	if (iter == manager->managed.end() || iter->second.layout == nullptr
	    || iter->second.layout->tree == nullptr)
	{
		return true;
	}
	return iter->second.layout->tree->kind() == tiling::Kind::Scrolling;
}

TilingManager::TilingManager(QString mutexName): mutexName(std::move(mutexName)) {
	const auto wasActive = TilingManager::active() != nullptr;
	gManager = this;
	notifyTilingActiveChanged(wasActive);
	this->mTelemetry = new tiling::TilingTelemetry(this);

	this->syncTimer.setSingleShot(true);
	this->syncTimer.setInterval(SYNC_DELAY_MS);
	QObject::connect(&this->syncTimer, &QTimer::timeout, this, &TilingManager::sync);

	this->verifyTimer.setSingleShot(true);
	this->verifyTimer.setInterval(VERIFY_DELAY_MS);
	QObject::connect(&this->verifyTimer, &QTimer::timeout, this, &TilingManager::verify);

	this->deadlineTimer.setSingleShot(true);
	this->deadlineTimer.setInterval(DEADLINE_MS);
	QObject::connect(&this->deadlineTimer, &QTimer::timeout, this, &TilingManager::onDeadline);

	this->snapTimer.setInterval(SNAP_STEP_MS);
	QObject::connect(&this->snapTimer, &QTimer::timeout, this, &TilingManager::stepSnaps);

#ifdef QS_ELEVATED_HELPER_CLIENT
	auto* helper = elevated_helper::Client::instance();
	connect(helper, &elevated_helper::Client::connectionChanged, this, [this, helper] {
		for (auto& [window, m]: this->managed) {
			if (!m.elevated) continue;
			const auto eligible = helper->isHighWindow(window->hwnd());
			if (std::exchange(m.helperEligible, eligible) == eligible) continue;
			if (eligible) {
				m.autoFloat = false;
				m.retryPlacementOnShow = true;
			}
			this->markWindow(window);
		}
	});
#endif

#ifndef QS_TILING_FAKE_DESKTOP
	auto state = qEnvironmentVariable("CAELESTIA_STATE_DIR");
	if (state.isEmpty()) {
		state = QStandardPaths::writableLocation(QStandardPaths::GenericStateLocation)
		      + QStringLiteral("/caelestia");
	}
	this->snapshotPath = QDir(state).filePath(QStringLiteral("tiling-layout.json"));
#endif
	// Debounced, not periodic: an idle tiler must not wake up to re-hash an
	// unchanged layout. Every layout, geometry and state change ends in sync(),
	// which re-arms this single shot; stop() and aboutToQuit capture directly.
	this->snapshotTimer.setSingleShot(true);
	this->snapshotTimer.setInterval(SNAPSHOT_MS);
	QObject::connect(&this->snapshotTimer, &QTimer::timeout, this, &TilingManager::persistLayout);

	if (auto* app = QCoreApplication::instance()) {
		QObject::connect(app, &QCoreApplication::aboutToQuit, this, [this]() {
			if (this->mEnabled) this->persistLayout();
			this->restoreBorderColours();
			this->unparkAll();
		});
	}

	TilingManager::rescueParked();
}

TilingManager::~TilingManager() {
	if (this->mEnabled) this->stop();
	this->restoreBorderColours();
	const auto wasActive = TilingManager::active() != nullptr;
	if (gManager == this) gManager = nullptr;
	notifyTilingActiveChanged(wasActive);
}

void TilingManager::setEnabled(bool enabled) {
	if (enabled == this->mEnabled) return;
	const auto wasActive = TilingManager::active() != nullptr;
	this->mEnabled = enabled;

	if (enabled) {
		auto error = this->start();
		if (!error.isEmpty()) {
			this->mEnabled = false;
			qCWarning(logTiling) << "Enabling tiling was refused:" << error;
			this->mTelemetry->refuseEnable(error);
			notifyTilingActiveChanged(wasActive);
			return;
		}
		this->mTelemetry->enableSucceeded();
	} else {
		this->stop();
	}

	notifyTilingActiveChanged(wasActive);
	emit this->enabledChanged();
}

quint32 TilingManager::claimGeneration() {
	// Skip zero on wraparound: it means "never claimed".
	if (++this->mOwner == 0) ++this->mOwner;
	return this->mOwner;
}

bool TilingManager::setEnabled(bool enabled, quint32 generation) {
	if (generation == 0 || generation != this->mOwner) return false;
	this->setEnabled(enabled);
	return true;
}

quint32 TilingLease::claim() {
	this->mGeneration = TilingManager::instance()->claimGeneration();
	return this->mGeneration;
}

void TilingLease::release() {
	if (this->mGeneration == 0) return;
	// The generation check makes this a no-op once a newer holder has claimed.
	TilingManager::instance()->setEnabled(false, this->mGeneration);
	this->mGeneration = 0;
}

TilingLease::~TilingLease() { this->release(); }

void TilingManager::setGapsIn(qint32 gaps) {
	gaps = qMax(0, gaps);
	if (gaps == this->mGapsIn) return;
	this->mGapsIn = gaps;
	this->markAll();
	emit this->gapsInChanged();
}

void TilingManager::setGapsOut(qint32 gaps) {
	gaps = qMax(0, gaps);
	if (gaps == this->mGapsOut) return;
	this->mGapsOut = gaps;
	this->markAll();
	emit this->gapsOutChanged();
}

void TilingManager::setSingleWindowGapsOut(qint32 gaps) {
	gaps = qMax(0, gaps);
	if (gaps == this->mSingleWindowGapsOut) return;
	this->mSingleWindowGapsOut = gaps;
	this->markAll();
	emit this->singleWindowGapsOutChanged();
}

void TilingManager::setBorderColours(bool enabled) {
	if (enabled == this->mBorderColours) return;
	this->mBorderColours = enabled;
	this->refreshBorderColours();
	emit this->borderColoursChanged();
}

void TilingManager::setActiveBorderColour(const QColor& colour) {
	if (colour == this->mActiveBorderColour) return;
	this->mActiveBorderColour = colour;
	this->refreshBorderColours();
	emit this->activeBorderColourChanged();
}

void TilingManager::setInactiveBorderColour(const QColor& colour) {
	if (colour == this->mInactiveBorderColour) return;
	this->mInactiveBorderColour = colour;
	this->refreshBorderColours();
	emit this->inactiveBorderColourChanged();
}

void TilingManager::restoreBorderColour(Managed& m) {
	if (!m.borderColour) return;
	if (!DecorationManager::instance()->setTilingBorder(m.window, std::nullopt)) {
		this->borderRetryNeeded = true;
		return;
	}
	m.borderColour.reset();
}

void TilingManager::restoreBorderColours() {
	for (auto& [window, m]: this->managed) this->restoreBorderColour(m);
}

void TilingManager::refreshBorderColours() {
	if (!DecorationManager::supported()) return;
	auto* active = this->tracker != nullptr ? this->tracker->activeWindow() : nullptr;
	this->lastBorderFocused = active;
	this->borderRetryNeeded = false;
	for (auto& [window, m]: this->managed) this->refreshBorderColour(m, active);
}

void TilingManager::refreshBorderColour(Managed& m, TrackedWindow* active) {
	auto* window = m.window;
	if (!this->mEnabled || !this->mBorderColours || m.layout == nullptr
	    || (!window->fullscreen() && this->fullscreenLike(m))
	    || this->stateOf(m) == State::Out)
	{
		this->restoreBorderColour(m);
		return;
	}
	const auto& colour = window == active ? this->mActiveBorderColour : this->mInactiveBorderColour;
	if (!colour.isValid()) {
		this->restoreBorderColour(m);
		return;
	}
	auto native = RGB(colour.red(), colour.green(), colour.blue());
	if (m.borderColour == native) return;
	if (DecorationManager::instance()->setTilingBorder(window, native)) {
		m.borderColour = native;
	} else {
		// A failed inactive write can leave the old foreground border painted.
		// Retry on the next normal update, even if focus moves to a third window.
		this->borderRetryNeeded = true;
	}
}

void TilingManager::setPreserveSplit(bool preserve) {
	this->configuredLayoutOptions.insert(QStringLiteral("preserveSplit"));
	if (preserve == this->mPreserveSplit) return;
	this->mPreserveSplit = preserve;
	this->markAll();
	emit this->preserveSplitChanged();
}

void TilingManager::setExcluded(const QStringList& excluded) {
	if (excluded == this->mExcluded) return;
	this->mExcluded = excluded;
	this->scopeRules.setExcluded(excluded);

	this->markAll();
	emit this->excludedChanged();
}

void TilingManager::setIncluded(const QStringList& included) {
	if (included == this->mIncluded) return;
	this->mIncluded = included;
	this->scopeRules.setIncluded(included);

	qCDebug(logTiling) << "Tiling allowlist changed to" << included.size()
	                   << "patterns; re-evaluating window membership.";
	this->markAll();
	emit this->includedChanged();
}

void TilingManager::setLayout(const QString& layout) {
	this->configuredLayoutOptions.insert(QStringLiteral("layout"));
	auto normalized = layout.trimmed().toLower();
	if (normalized != QStringLiteral("master") && normalized != QStringLiteral("scrolling")) {
		normalized = QStringLiteral("dwindle");
	}

	if (normalized == this->mLayout) return;
	this->mLayout = normalized;
	if (this->mEnabled) this->rebuildLayouts();
	emit this->layoutChanged();
}

void TilingManager::setSmartSplit(bool smart) {
	this->configuredLayoutOptions.insert(QStringLiteral("smartSplit"));
	if (smart == this->mSmartSplit) return;
	this->mSmartSplit = smart;
	this->markAll();
	emit this->smartSplitChanged();
}

void TilingManager::setForceSplit(qint32 force) {
	this->configuredLayoutOptions.insert(QStringLiteral("forceSplit"));
	force = qBound(0, force, 2);
	if (force == this->mForceSplit) return;
	this->mForceSplit = force;
	emit this->forceSplitChanged();
}

void TilingManager::setDefaultSplitRatio(double ratio) {
	this->configuredLayoutOptions.insert(QStringLiteral("defaultSplitRatio"));
	ratio = qBound(0.1, ratio, 1.9);
	if (qFuzzyCompare(ratio, this->mDefaultSplitRatio)) return;
	this->mDefaultSplitRatio = ratio;
	emit this->defaultSplitRatioChanged();
}

void TilingManager::setMasterNewStatus(const QString& status) {
	this->configuredLayoutOptions.insert(QStringLiteral("masterNewStatus"));
	auto value = status.trimmed().toLower();
	if (value != QStringLiteral("master") && value != QStringLiteral("inherit")) {
		value = QStringLiteral("slave");
	}

	if (value == this->mMasterNewStatus) return;
	this->mMasterNewStatus = value;
	this->markAll();
	emit this->masterNewStatusChanged();
}

void TilingManager::setMasterNewOnTop(bool onTop) {
	this->configuredLayoutOptions.insert(QStringLiteral("masterNewOnTop"));
	if (onTop == this->mMasterNewOnTop) return;
	this->mMasterNewOnTop = onTop;
	this->markAll();
	emit this->masterNewOnTopChanged();
}

void TilingManager::setMasterOrientation(const QString& orientation) {
	this->configuredLayoutOptions.insert(QStringLiteral("masterOrientation"));
	static const auto known = QStringList {
	    QStringLiteral("left"),
	    QStringLiteral("right"),
	    QStringLiteral("top"),
	    QStringLiteral("bottom"),
	    QStringLiteral("center"),
	};

	auto value = orientation.trimmed().toLower();
	if (!known.contains(value)) value = QStringLiteral("left");
	if (value == this->mMasterOrientation) return;
	this->mMasterOrientation = value;
	this->markAll();
	emit this->masterOrientationChanged();
}

void TilingManager::setMasterFactor(double factor) {
	this->configuredLayoutOptions.insert(QStringLiteral("masterFactor"));
	factor = qBound(0.05, factor, 0.95);
	if (qFuzzyCompare(factor, this->mMasterFactor)) return;
	this->mMasterFactor = factor;
	this->markAll();
	emit this->masterFactorChanged();
}

void TilingManager::setScrollingColumnWidth(double width) {
	this->configuredLayoutOptions.insert(QStringLiteral("scrollingColumnWidth"));
	width = qBound(tiling::ScrollingLayout::MIN_WIDTH, width, tiling::ScrollingLayout::MAX_WIDTH);
	if (qFuzzyCompare(width, this->mScrollingColumnWidth)) return;
	this->mScrollingColumnWidth = width;
	this->markAll();
	emit this->scrollingColumnWidthChanged();
}

void TilingManager::setScrollingCenter(const QString& center) {
	this->configuredLayoutOptions.insert(QStringLiteral("scrollingCenter"));
	auto value = center.trimmed().toLower();
	if (value != QStringLiteral("always") && value != QStringLiteral("never")) {
		value = QStringLiteral("overflow");
	}

	if (value == this->mScrollingCenter) return;
	this->mScrollingCenter = value;
	this->markAll();
	emit this->scrollingCenterChanged();
}

tiling::Kind TilingManager::layoutKind() const {
	if (this->mLayout == QStringLiteral("master")) return tiling::Kind::Master;
	if (this->mLayout == QStringLiteral("scrolling")) return tiling::Kind::Scrolling;
	return tiling::Kind::Dwindle;
}

tiling::Options TilingManager::options() const {
	auto options = tiling::Options();
	options.preserveSplit = this->mPreserveSplit;
	options.smartSplit = this->mSmartSplit;
	options.forceSplit = this->mForceSplit;
	options.defaultSplitRatio = this->mDefaultSplitRatio;
	options.newOnTop = this->mMasterNewOnTop;
	options.mfact = this->mMasterFactor;
	options.columnWidth = this->mScrollingColumnWidth;
	options.centerMode = centerModeOf(this->mScrollingCenter);

	if (this->fitToggled) {
		options.centerMode = options.centerMode == tiling::CenterMode::Always
		                       ? tiling::CenterMode::Overflow
		                       : tiling::CenterMode::Always;
	}

	if (this->mMasterNewStatus == QStringLiteral("master")) {
		options.newStatus = tiling::NewStatus::Master;
	} else if (this->mMasterNewStatus == QStringLiteral("inherit")) {
		options.newStatus = tiling::NewStatus::Inherit;
	}

	const auto& o = this->mMasterOrientation;
	if (o == QStringLiteral("right")) options.orientation = tiling::Orientation::Right;
	else if (o == QStringLiteral("top")) options.orientation = tiling::Orientation::Top;
	else if (o == QStringLiteral("bottom")) options.orientation = tiling::Orientation::Bottom;
	else if (o == QStringLiteral("center")) options.orientation = tiling::Orientation::Center;

	return options;
}

void TilingManager::rebuildLayouts() {
	auto kind = this->layoutKind();
	auto options = this->options();

	auto seed = options;
	seed.smartSplit = false;
	seed.forceSplit = 0;
	seed.newStatus = tiling::NewStatus::Slave;
	seed.newOnTop = false;

	for (auto& [key, layout]: this->layouts) {
		if (layout->tree->kind() == kind) continue;

		auto fresh = tiling::LayoutEngine::create(kind);
		fresh->configure(seed);
		auto area = layout->tree->area();
		if (area.isValid()) fresh->compute(area);

		auto previous = tiling::LayoutEngine::Id(0);
		for (auto id: layout->tree->ids()) {
			fresh->insert(id, previous, nullptr);
			previous = id;
		}

		fresh->configure(options);
		layout->tree = std::move(fresh);

		if (auto* scroll = TilingManager::scrollingOf(layout.get())) {
			this->prepareScrolling(layout.get());
			if (layout->lastFocused != nullptr) scroll->activate(idOf(layout->lastFocused));
		}
	}

	this->edgeDragState = EdgeDrag();
	this->relayout();
}

void TilingManager::relayout() {
	if (!this->mEnabled) return;

	for (auto& [window, m]: this->managed) {
		const auto committedScreen = m.committedScreen;
		const auto sameCommittedAssignment = m.layout != nullptr
		    && committedScreen != nullptr && committedScreen == m.layout->screen;
		this->supersedePlacement(m);
		if (sameCommittedAssignment) m.committedScreen = committedScreen;
		m.target = QRect();
		m.accepted = QRect();
		m.corrections = 0;
	}

	this->markAll();
}

void TilingManager::markAll() {
	if (!this->mEnabled) return;
	for (auto& [window, m]: this->managed) this->dirtyWindows.insert(window);
	for (auto& [key, layout]: this->layouts) this->dirtyLayouts.insert(layout.get());
	this->schedule();
}

bool TilingManager::isTiled(TrackedWindow* window) const {
	auto iter = this->managed.find(window);
	return iter != this->managed.end() && iter->second.layout != nullptr;
}

QString TilingManager::start() {
	auto name = this->mutexName.toStdWString();
	this->ownerMutex = CreateMutexW(nullptr, TRUE, name.c_str());
	if (this->ownerMutex == nullptr || GetLastError() == ERROR_ALREADY_EXISTS) {
		qCWarning(logTiling) << "Another Quickshell process already tiles windows;"
		                     << "tiling stays off in this one.";
		if (this->ownerMutex != nullptr) CloseHandle(this->ownerMutex);
		this->ownerMutex = nullptr;
		return QStringLiteral("tiler-mutex-held");
	}

	if (QGuiApplication::instance() == nullptr || QGuiApplication::screens().isEmpty()) {
		qCWarning(logTiling) << "No screen is available to tile; tiling stays off.";
		ReleaseMutex(this->ownerMutex);
		CloseHandle(this->ownerMutex);
		this->ownerMutex = nullptr;
		return QStringLiteral("no-screen");
	}

	this->tracker = WindowTracker::instance();
	this->desktops = this->tracker->desktops();
	// The tracker's first scan normally waits for the first shell frame.
	// An interactive session must adopt one complete current set, not treat
	// that later scan's enumeration as a stream of new arrivals.
	this->tracker->rescan();

	auto& c = this->connections;
	c.append(
	    QObject::connect(this->tracker, &WindowTracker::windowAdded, this, &TilingManager::manage)
	);
	c.append(
	    QObject::connect(this->tracker, &WindowTracker::windowRemoved, this, &TilingManager::unmanage)
	);
	c.append(QObject::connect(
	    this->tracker,
	    &WindowTracker::activeWindowChanged,
	    this,
	    &TilingManager::onActiveWindowChanged
	));
	c.append(QObject::connect(
	    this->tracker,
	    &WindowTracker::moveSizeStarted,
	    this,
	    &TilingManager::onMoveSizeStarted
	));
	c.append(QObject::connect(
	    this->tracker,
	    &WindowTracker::moveSizeEnded,
	    this,
	    &TilingManager::onMoveSizeEnded
	));
	c.append(QObject::connect(
	    this->tracker,
	    &WindowTracker::movingLocationChanged,
	    this,
	    &TilingManager::onDragMoved
	));
	c.append(QObject::connect(this->desktops, &VirtualDesktops::desktopsChanged, this, [this]() {
		this->markAll();
	}));

	if (auto* app = qobject_cast<QGuiApplication*>(QGuiApplication::instance())) {
		auto changed = &TilingManager::onScreensChanged;
		c.append(QObject::connect(app, &QGuiApplication::screenAdded, this, changed));
		c.append(QObject::connect(app, &QGuiApplication::screenRemoved, this, changed));
	}

	this->onScreensChanged();

	this->starting = true;
	for (auto* window: this->tracker->windows()) this->manage(window);
	this->starting = false;

	auto windows = this->tracker->windows();
	std::stable_sort(windows.begin(), windows.end(), [](TrackedWindow* a, TrackedWindow* b) {
		auto ca = a->rect().center();
		auto cb = b->rect().center();
		return ca.x() != cb.x() ? ca.x() < cb.x() : ca.y() < cb.y();
	});

	this->restoreLayout(windows);
	QHash<Layout*, TrackedWindow*> previous;
	for (auto* window: windows) {
		auto& m = this->managed.at(window);
		if (m.layout != nullptr) continue;
		if (this->stateOf(m) != State::Tiled) continue;

		auto* layout = this->layoutFor(window, true);
		if (layout == nullptr) continue;

		this->insertInto(m, layout, previous.value(layout), nullptr);
		previous.insert(layout, window);
	}

	this->onActiveWindowChanged();
	this->schedule();
	this->refreshManagedCount();
	this->snapshotTimer.start();
	return {};
}

void TilingManager::stop() {
	// Capture before unpark/restoreFloating and before discarding any tree.
	this->persistLayout();
	this->snapshotTimer.stop();
	this->restoreBorderColours();
	for (const auto& connection: this->connections) QObject::disconnect(connection);
	this->connections.clear();

	for (auto* screen: QGuiApplication::screens()) {
		QObject::disconnect(screen, nullptr, this, nullptr);
	}

	QList<TrackedWindow*> tiled;
	for (auto& [window, m]: this->managed) {
		this->supersedePlacement(m);
		QObject::disconnect(window, nullptr, this, nullptr);
		if (m.layout == nullptr) continue;

		tiled.append(window);
		this->restoreFloating(m);
	}

	this->managed.clear();
	this->pendingScrollFocus = {};
	this->layouts.clear();
	this->dirtyWindows.clear();
	this->dirtyLayouts.clear();
	this->motionLayouts.clear();
	this->unverified.clear();
	this->lastBorderFocused = nullptr;
	this->borderRetryNeeded = false;
	this->dragging = nullptr;
	this->clearDrag();
	this->edgeDragState = EdgeDrag();
	this->syncTimer.stop();
	this->syncDueAt = 0;
	this->verifyTimer.stop();
	this->deadlineTimer.stop();
	this->snapTimer.stop();

	if (this->ownerMutex != nullptr) {
		ReleaseMutex(this->ownerMutex);
		CloseHandle(this->ownerMutex);
		this->ownerMutex = nullptr;
	}

	for (auto* window: tiled) this->notifyTilingChanged(window);

	this->refreshManagedCount();
	this->mTelemetry->reset();
}

void TilingManager::persistLayout() {
	if (this->tracker == nullptr || this->desktops == nullptr) return;
	tiling::LayoutSnapshot next;
	next.options = {
	    {"layout", this->mLayout}, {"preserveSplit", this->mPreserveSplit},
	    {"smartSplit", this->mSmartSplit}, {"forceSplit", this->mForceSplit},
	    {"defaultSplitRatio", this->mDefaultSplitRatio}, {"masterNewStatus", this->mMasterNewStatus},
	    {"masterNewOnTop", this->mMasterNewOnTop}, {"masterOrientation", this->mMasterOrientation},
	    {"masterFactor", this->mMasterFactor}, {"scrollingColumnWidth", this->mScrollingColumnWidth},
	    {"scrollingCenter", this->mScrollingCenter}, {"fitToggled", this->fitToggled},
	};
	QHash<tiling::LayoutEngine::Id, tiling::LayoutEngine::Id> ids;
	for (const auto& [window, m]: this->managed) {
		ids.insert(idOf(window), m.identity.hwnd);
	}
	QSet<TrackedWindow*> saved;
	auto append = [&](const Managed& m) {
		auto* window = m.window;
		// A window still dwelling toward admission was never tiled; recording
		// it now would only leave a stale floating entry behind.
		if (saved.contains(window) || m.identity.started == 0 || m.identity.pid == 0
		    || m.pendingTerminalAdmission)
		{
			return;
		}
		auto monitor =
		    persistentMonitor(m.layout != nullptr ? m.layout->screen.data() : window->screen());
		if (monitor.isEmpty()) return;
		auto desktop = window->desktop();
		if (m.layout == nullptr && (desktop < 0 || desktop >= this->desktops->count())) return;
		// Refresh the title hint without re-querying the process lifetime.
		auto identity = m.identity;
		identity.app = tiling::persistenceHint(window->appId());
		identity.title = tiling::persistenceHint(window->title());
		next.windows.append({
		    identity,
		    monitor,
		    VirtualDesktops::guidToString(
		        m.layout != nullptr ? m.layout->desktop : this->desktops->desktops().at(desktop).id
		    ),
		    static_cast<int>(m.override), m.layout == nullptr, m.autoFloat,
		});
		saved.insert(window);
	};
	for (const auto& [key, layout]: this->layouts) {
		auto monitor = persistentMonitor(layout->screen);
		if (monitor.isEmpty()) continue; // Session-only monitor identities never reach disk.
		// A change can arrive just before the periodic timer or teardown,
		// ahead of its coalesced sync. Canonicalize geometry/viewport state
		// without placing any windows.
		this->computeTree(*layout->tree, layout->screen);
		next.layouts.append({
		    monitor, VirtualDesktops::guidToString(layout->desktop),
		    static_cast<int>(layout->tree->kind()), layout->tree->saveState(ids),
		});
		for (auto id: layout->tree->ids()) {
			if (auto* window = this->windowOf(id)) append(this->managed.at(window));
		}
	}
	// Keep explicit floats as well as tiled/hidden/suspended leaves.
	for (auto* window: this->tracker->windows()) {
		auto iter = this->managed.find(window);
		if (iter != this->managed.end()) append(iter->second);
	}
	this->snapshot = next;
	this->snapshotLoaded = true;
	auto object = tiling::encodeSnapshot(next);
	if (object == this->writtenSnapshot) return;
	if (tiling::writeSnapshot(this->snapshotPath, next)) this->writtenSnapshot = object;
	else qCWarning(logTiling) << "Could not atomically save the tiling layout.";
}

void TilingManager::restoreLayout(const QList<TrackedWindow*>& windows) {
	if (!this->snapshotLoaded) {
		this->snapshot = tiling::readSnapshot(this->snapshotPath);
		this->snapshotLoaded = true;
	}
	// Restore layout-only choices, never old allowlists, exclusions or opt-in.
	// The new generation's explicitly applied settings take precedence.
	auto option = [this](const QString& key, auto setter) {
		if (!this->configuredLayoutOptions.contains(key) && this->snapshot.options.contains(key))
			setter(this->snapshot.options.value(key));
	};
	option(QStringLiteral("layout"), [this](auto v) { this->setLayout(v.toString()); });
	option(QStringLiteral("preserveSplit"), [this](auto v) { this->setPreserveSplit(v.toBool()); });
	option(QStringLiteral("smartSplit"), [this](auto v) { this->setSmartSplit(v.toBool()); });
	option(QStringLiteral("forceSplit"), [this](auto v) { this->setForceSplit(v.toInt()); });
	option(QStringLiteral("defaultSplitRatio"), [this](auto v) { this->setDefaultSplitRatio(v.toDouble()); });
	option(QStringLiteral("masterNewStatus"), [this](auto v) { this->setMasterNewStatus(v.toString()); });
	option(QStringLiteral("masterNewOnTop"), [this](auto v) { this->setMasterNewOnTop(v.toBool()); });
	option(QStringLiteral("masterOrientation"), [this](auto v) { this->setMasterOrientation(v.toString()); });
	option(QStringLiteral("masterFactor"), [this](auto v) { this->setMasterFactor(v.toDouble()); });
	option(QStringLiteral("scrollingColumnWidth"), [this](auto v) { this->setScrollingColumnWidth(v.toDouble()); });
	// Keep fit's effective center mode too, unless config selected a new mode.
	if (!this->configuredLayoutOptions.contains(QStringLiteral("scrollingCenter")))
		this->fitToggled = this->snapshot.options.value("fitToggled").toBool();
	option(QStringLiteral("scrollingCenter"), [this](auto v) { this->setScrollingCenter(v.toString()); });
	QHash<QString, QScreen*> monitors;
	for (auto* screen: QGuiApplication::screens()) {
		auto key = persistentMonitor(screen);
		if (!key.isEmpty()) monitors.insert(key, screen);
	}
	QHash<QString, qsizetype> desktops;
	for (qsizetype i = 0; i < this->desktops->count(); ++i) {
		desktops.insert(VirtualDesktops::guidToString(this->desktops->desktops().at(i).id), i);
	}
	QList<tiling::WindowIdentity> identities;
	for (auto* window: windows) identities.append(this->managed.at(window).identity);
	auto plan = tiling::planRestore(
	    this->snapshot.windows, identities,
	    QSet<QString>(monitors.keyBegin(), monitors.keyEnd()),
	    QSet<QString>(desktops.keyBegin(), desktops.keyEnd())
	);
	QHash<tiling::LayoutEngine::Id, tiling::LayoutEngine::Id> restored;
	for (const auto& match: plan.matched) {
		const auto& saved = this->snapshot.windows.at(match.saved);
		auto* window = windows.at(match.current);
		auto& m = this->managed.at(window);
		m.override = static_cast<Override>(saved.override);
		m.autoFloat = saved.autoFloat;
		m.autoFloatScreen = monitors.value(saved.monitor);
		m.autoFloatDesktop = this->desktops->desktops().at(desktops.value(saved.desktop)).id;
		m.restoreScreen = monitors.value(saved.monitor);
		// Re-evaluate current allowlists and safety rules. Persistence must not
		// turn a newly excluded/elevated/owned window into a tile.
		if (this->stateOf(m) == State::Out || saved.floating) continue;
		auto desktop = desktops.value(saved.desktop);
		if (window->desktop() != desktop && !this->desktops->moveWindow(window->hwnd(), desktop))
			continue;
		restored.insert(saved.identity.hwnd, idOf(window));
	}
	for (const auto& saved: this->snapshot.layouts) {
		if (saved.kind != static_cast<int>(this->layoutKind())
		    || !monitors.contains(saved.monitor) || !desktops.contains(saved.desktop)) continue;
		QHash<tiling::LayoutEngine::Id, tiling::LayoutEngine::Id> ids;
		for (const auto& w: this->snapshot.windows) {
			if (w.monitor != saved.monitor || w.desktop != saved.desktop) continue;
			auto id = restored.value(w.identity.hwnd);
			auto* window = this->windowOf(id);
			if (window != nullptr && this->managed.at(window).layout == nullptr)
				ids.insert(w.identity.hwnd, id);
		}
		auto tree = tiling::LayoutEngine::restoreState(this->layoutKind(), saved.tree, ids);
		if (tree->isEmpty()) continue;
		auto* layout = this->layoutAt(
		    this->desktops->desktops().at(desktops.value(saved.desktop)).id,
		    monitors.value(saved.monitor), true
		);
		// Ignore duplicate/corrupt layout records rather than orphaning leaves.
		if (layout == nullptr || !layout->tree->isEmpty()) continue;
		layout->tree = std::move(tree);
		for (auto id: layout->tree->ids()) {
			auto* window = this->windowOf(id);
			auto& m = this->managed.at(window);
			QRect frame;
			readFrame(window->hwnd(), m.preTiling, frame);
			m.layout = layout;
			m.restoring = true;
			m.parked = this->stateOf(m) != State::Tiled;
			this->notifyTilingChanged(window);
		}
		// New unmatched insertions need the restored leaves' real aspect and
		// hidden state, just as ordinary insertions into an existing layout do.
		this->computeTree(*layout->tree, layout->screen);
		this->markLayout(layout);
	}
	for (auto& [window, m]: this->managed) {
		if (m.layout == nullptr) m.restoreScreen = nullptr;
	}
}

void TilingManager::manage(TrackedWindow* window) {
	if (this->managed.contains(window)) return;

	auto& m = this->managed[window];
	m.window = window;
	m.identity = persistenceIdentity(window);
	m.placement.window = reinterpret_cast<quintptr>(window->hwnd());
	m.placement.lifetime = ++this->lifetimeCounter;
	m.elevated = isMoreElevated(window->hwnd());
#ifdef QS_ELEVATED_HELPER_CLIENT
	m.helperEligible = m.elevated && elevated_helper::Client::instance()->isHighWindow(window->hwnd());
#endif
	if (!this->starting) {
		m.placeOn = cursorScreenForFocus();
		if (m.placeOn == nullptr) m.placeOn = focusedScreen();
		auto className = windowClass(window->hwnd());
		// A background command can briefly show a legacy console that looks
		// like a normal task window. Don't give it a slot until it takes focus.
		m.waitingForConsoleFocus = window->hwnd() != GetForegroundWindow()
		    && className == QStringLiteral("ConsoleWindowClass");
		// Windows Terminal raises a real top-level window for work that can
		// be gone in well under a second. Automatic admission waits out a
		// dwell of visible lifetime instead of tiling on arrival.
		m.pendingTerminalAdmission =
		    className == QStringLiteral("CASCADIA_HOSTING_WINDOW_CLASS");
	}

	if (m.elevationBlocked()) {
		qCDebug(logTiling) << "Window" << window->addressHex() << qs::windows::logId(window->appId())
		                   << "belongs to a more privileged process; it floats.";
	}

	auto mark = [this, window]() { this->markWindow(window); };
	auto visibilityChanged = [this, window]() {
		// Do not let a hide and show between layout passes count as one dwell.
		auto iter = this->managed.find(window);
		if (iter != this->managed.end() && window->hidden()) iter->second.terminalAdmissionAt = 0;
		this->markWindow(window);
	};
	QObject::connect(window, &TrackedWindow::minimizedChanged, this, visibilityChanged);
	QObject::connect(window, &TrackedWindow::appCloakedChanged, this, visibilityChanged);
	QObject::connect(window, &TrackedWindow::maximizedChanged, this, mark);
	QObject::connect(window, &TrackedWindow::fullscreenChanged, this, mark);
	QObject::connect(window, &TrackedWindow::styleChanged, this, mark);
	// A new monitor or desktop gives an automatic float one fresh attempt,
	// bounded by the tile's budget. Floating keeps a window on its monitor
	// (restoreTiledWindow), so a float cannot cause this retry itself.
	auto retry = [this, window]() {
		auto iter = this->managed.find(window);
		if (iter != this->managed.end()) iter->second.autoFloat = false;
		this->markWindow(window);
	};
	QObject::connect(window, &TrackedWindow::desktopChanged, this, retry);
	QObject::connect(window, &TrackedWindow::screenChanged, this, retry);
	QObject::connect(window, &TrackedWindow::titleChanged, this, [this, window]() {
		if (this->scopeRules.hasTitleRules()) this->markWindow(window);
	});
	QObject::connect(window, &TrackedWindow::rectChanged, this, [this, window]() {
		this->onRectChanged(window);
	});

	this->markWindow(window);
	if (!this->starting) {
		// A first show must not wait for the normal coalesced layout pass.
		this->dirtyWindows.remove(window);
		this->syncWindow(window);
		if (m.layout != nullptr) this->apply(m.layout);
	}
}

void TilingManager::unmanage(TrackedWindow* window) {
	auto iter = this->managed.find(window);
	if (iter == this->managed.end()) return;
	if (window == this->pendingScrollFocus.origin || window == this->pendingScrollFocus.target) {
		this->pendingScrollFocus = {};
	}

	auto* from = iter->second.layout;
	auto refocus = from != nullptr && from->lastFocused == window
	            && TilingManager::scrollingOf(from) != nullptr;

	QObject::disconnect(window, nullptr, this, nullptr);
	if (iter->second.verifying || iter->second.snapping || iter->second.settleSince != 0) {
		// The tracker also drops live windows when they hide or otherwise
		// stop being eligible. That cancels placement rather than failing it.
		if (IsWindow(window->hwnd())) this->supersedePlacement(iter->second);
		else this->reportPlacement(iter->second, PlacementDisposition::Vanished, {}, ERROR_INVALID_WINDOW_HANDLE);
	}
	this->takeOut(iter->second);
	if (iter->second.offscreen) forgetParked(window->hwnd());
	this->managed.erase(iter);
	if (this->lastBorderFocused == window) this->lastBorderFocused = nullptr;

	this->dirtyWindows.remove(window);
	this->unverified.remove(window);
	if (this->dragging == window) {
		this->dragging = nullptr;
		this->clearDrag();
	} else if (this->drag.active && this->drag.plan.target == window) {
		// The drag goes on, home until the cursor moves to a fresh target.
		this->drag.plan = DropPlan();
		this->drag.active = false;
		this->invalidateDragTarget();
		emit this->dragChanged();
	}

	for (auto& [key, layout]: this->layouts) {
		if (layout->lastFocused == window) layout->lastFocused = nullptr;
	}

	// The closed window freed capacity in its layout. Windows that floated
	// automatically out of that layout get one fresh attempt.
	if (from != nullptr) {
		for (auto& [other, m]: this->managed) {
			if (!m.autoFloat || m.autoFloatScreen != from->screen
			    || !IsEqualGUID(m.autoFloatDesktop, from->desktop))
			{
				continue;
			}
			m.autoFloat = false;
			this->markWindow(other);
		}
	}

	if (refocus) this->refocus(from);
}

TilingManager::State TilingManager::stateOf(const Managed& m) const {
	auto* window = m.window;

	if (window->desktop() < 0 || window->screen() == nullptr) return State::Out;
	if (!QGuiApplication::screens().contains(window->screen())) return State::Out;
	if (m.elevationBlocked()) return State::Out;
	if (isOwnProcessWindow(window->hwnd())) return State::Out;

	std::optional<tiling::WindowFacts> cachedFacts;
	auto facts = [&]() -> const tiling::WindowFacts& {
		if (!cachedFacts) cachedFacts = this->factsOf(m);
		return *cachedFacts;
	};

	if (this->scopeRules.hasIncluded() && this->outsideScope(m, facts())) return State::Out;
	if (m.override == Override::Float) return State::Out;
	if (m.waitingForConsoleFocus && m.override != Override::Tile) return State::Out;
	if (m.pendingTerminalAdmission && m.override != Override::Tile) return State::Out;
	// Exclusions are configuration, not a transient fullscreen style. They
	// apply before fullscreen suspension, keeping the legacy explicit-tile override.
	if (m.override != Override::Tile && this->scopeRules.matchesExcluded(facts())) {
		return State::Out;
	}

	// A minimized or app-cloaked window keeps its slot but must not reserve
	// space. App cloaking preserves the fullscreen episode, so test visibility
	// before the fullscreen suspension. A shell cloak is another virtual
	// desktop and keeps the normal tile.
	if (window->hidden()) return State::Hidden;

	// Give an application that just regained its frame a chance to restore
	// its own rectangle. Geometry-confirmed exits need no extra delay. The
	// bounded fallback still recovers a fullscreen-era normal placement.
	if (window->fullscreen() && this->exitedFullscreen(m)
	    && m.fullscreenExitNotBefore > tilingNow())
	{
		return State::Suspended;
	}

	// Browsers can drop WS_THICKFRAME or become topmost for video fullscreen.
	// Suspend before applying floating style rules: restoring the pre-tiling
	// rectangle here would resize the browser and cancel its fullscreen.
	if (window->fullscreen() && !this->exitedFullscreen(m)) {
		if (m.layout == nullptr || m.target.isNull() || currentFrame(window->hwnd()) != m.target) {
			return State::Suspended;
		}
	}

	// A maximized window keeps its slot. Suspend before the same floating
	// style rules: a browser can add WS_EX_NOACTIVATE or WS_EX_TOPMOST while
	// maximizing, and restoring the pre-tiling rectangle would cancel that.
	if (window->maximized()) return State::Suspended;

	// Some browsers briefly expose a floating style after their fullscreen
	// geometry has already ended. Keep their existing tile until the bounded
	// style recheck; explicit scope/float decisions above still take priority.
	if (m.layout != nullptr && !m.autoFloat && m.fullscreenRecoveryUntil > tilingNow()
	    && this->floatsByRule(facts()))
	{
		return State::Suspended;
	}

	// A borderless or topmost window that fills the work area is in a
	// fullscreen-style transition the tracker cannot classify yet: it may have
	// adopted a smaller display mode, or the monitor may already report the
	// new mode. Floating it would restore the pre-tiling rectangle over it.
	if (m.layout != nullptr && this->fullscreenLike(m, facts())) return State::Suspended;

	if (m.override != Override::Tile && (m.autoFloat || this->floatsByRule(facts()))) return State::Out;

	return State::Tiled;
}

bool TilingManager::fullscreenLike(const Managed& m) const {
	if (m.layout == nullptr || m.window->hidden() || m.window->maximized())
	{
		return false;
	}

	// Only windows that already look like a fullscreen application are
	// candidates; ordinary tiled windows keep their normal floating rules.
	return this->fullscreenLike(m, this->factsOf(m));
}

bool TilingManager::fullscreenLike(const Managed& m, const tiling::WindowFacts& facts) const {
	if (m.layout == nullptr || m.window->hidden() || m.window->maximized())
	{
		return false;
	}

	if (!facts.topmost && !facts.noActivate && !facts.toolWindow && facts.hasThickFrame) return false;

	auto rects = monitorRects(monitorForScreen(m.window->screen()));
	if (!rects.valid) return false;

	auto frame = currentFrame(m.window->hwnd());
	// An explicit tile already at its slot is tiled, not fullscreen.
	if (m.override == Override::Tile && !m.target.isNull() && frame == m.target) return false;
	// The work area is the fallback for a window that sized itself inside the
	// reserved frame or adopted a display mode smaller than the monitor.
	// Even an explicit tile must not resize a monitor-covering fullscreen
	// re-entry whose tracker notification is still queued. The broader work
	// area fallback remains an automatic-tiling policy.
	return fullscreen_geometry::covers(frame, rects.monitor)
	    || (m.override != Override::Tile && fullscreen_geometry::covers(frame, rects.work));
}

bool TilingManager::isBorderlessFullscreen(
    const Managed& m, const tiling::WindowFacts& facts
) const {
	if (m.window->hidden()) return false;

	auto* screen = m.window->screen();
	auto* monitor = screen != nullptr ? monitorForScreen(screen)
	                                  : MonitorFromWindow(m.window->hwnd(), MONITOR_DEFAULTTONEAREST);
	auto rects = monitorRects(monitor);
	if (!rects.valid) return false;

	auto frame = currentFrame(m.window->hwnd());
	// A normal maximized frame can fill the monitor when the taskbar is hidden.
	// Still check fullscreen-like styles below, even if Windows reports zoomed.
	if (!m.window->maximized() && fullscreen_geometry::coversOnly(frame, rects.monitor)) return true;

	if (!facts.hasThickFrame || facts.topmost || facts.noActivate || facts.toolWindow) {
		return fullscreen_geometry::covers(frame, rects.monitor)
		    || fullscreen_geometry::covers(frame, rects.work);
	}

	return false;
}

bool TilingManager::canTileOnScreen(const Managed& m, QScreen* screen) const {
	if (screen == nullptr || !QGuiApplication::screens().contains(screen)) return false;

	auto facts = this->factsOf(m);
	facts.screenName = screenName(screen);
	if (this->outsideScope(m, facts)) return false;
	if (m.override != Override::Tile && this->scopeRules.matchesExcluded(facts)) return false;
	return true;
}

bool TilingManager::exitedFullscreen(const Managed& m) const {
	if (!m.fullscreenStyleValid || m.window->hidden()) return false;
	if (!m.window->fullscreen()) return true;

	// Only bits the fullscreen window did not have count. An application that
	// keeps WS_CAPTION or WS_THICKFRAME while fullscreen falls back to the
	// geometry check, which is exactly what the recorded style then masks out.
	auto style = GetWindowLongPtrW(m.window->hwnd(), GWL_STYLE);
	return ((style & FULLSCREEN_FRAME_STYLE) & ~m.fullscreenStyle) != 0;
}

tiling::WindowFacts TilingManager::factsOf(const Managed& m) const {
	auto* hwnd = m.window->hwnd();

	auto* owner = GetWindow(hwnd, GW_OWNER);
	auto style = GetWindowLongPtrW(hwnd, GWL_STYLE);
	auto exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);

	tiling::WindowFacts facts;
	facts.appId = m.window->appId();
	facts.exePath = m.window->exePath();
	facts.title = m.window->title();
	facts.className = windowClass(hwnd);
	facts.screenName =
	    screenName(m.restoreScreen != nullptr ? m.restoreScreen.data() : m.window->screen());
	facts.ownProcess = isOwnProcessWindow(hwnd);
	facts.elevated = m.elevationBlocked();
	facts.owned = owner != nullptr && IsWindowVisible(owner);
	facts.toolWindow = (exStyle & WS_EX_TOOLWINDOW) != 0;
	facts.topmost = (exStyle & WS_EX_TOPMOST) != 0;
	facts.noActivate = (exStyle & WS_EX_NOACTIVATE) != 0;
	facts.dialogFrame = (exStyle & WS_EX_DLGMODALFRAME) != 0;
	facts.hasThickFrame = (style & WS_THICKFRAME) != 0;

	return facts;
}

bool TilingManager::outsideScope(const Managed& m) const {
	if (isOwnProcessWindow(m.window->hwnd())) return true;
	if (!this->scopeRules.hasIncluded()) return false;
	return this->outsideScope(m, this->factsOf(m));
}

bool TilingManager::outsideScope(const Managed& m, const tiling::WindowFacts& facts) const {
	if (isOwnProcessWindow(m.window->hwnd())) return true;
	if (!this->scopeRules.hasIncluded()) return false;
	// Explicit tiling retains legacy style/exclusion overrides when no staged
	// allowlist is active. In staged mode exclusions always win.
	return !this->scopeRules.matchesIncluded(facts) || this->scopeRules.matchesExcluded(facts);
}

bool TilingManager::floatsByRule(const Managed& m) const {
	return this->floatsByRule(this->factsOf(m));
}

bool TilingManager::floatsByRule(const tiling::WindowFacts& facts) const {
	return this->scopeRules.floatReason(facts) != tiling::FloatReason::None;
}

tiling::LayoutEngine::Id TilingManager::idOf(TrackedWindow* window) {
	return reinterpret_cast<tiling::LayoutEngine::Id>(window);
}

TrackedWindow* TilingManager::windowOf(tiling::LayoutEngine::Id id) const {
	auto* window = reinterpret_cast<TrackedWindow*>(id); // NOLINT(performance-no-int-to-ptr)
	return this->managed.contains(window) ? window : nullptr;
}

TilingManager::Layout* TilingManager::layoutFor(TrackedWindow* window, bool create) {
	auto index = window->desktop();
	if (index < 0 || index >= this->desktops->count()) return nullptr;
	return this->layoutAt(this->desktops->desktops().at(index).id, window->screen(), create);
}

TilingManager::Layout* TilingManager::layoutAt(const GUID& desktop, QScreen* screen, bool create) {
	if (screen == nullptr || !QGuiApplication::screens().contains(screen)) return nullptr;

	// Layout ownership follows the live QScreen. A friendly-name correction
	// must not strand an existing layout under an obsolete name.
	auto key = VirtualDesktops::guidToString(desktop) + '|'
	         + QString::number(reinterpret_cast<quintptr>(screen), 16);
	auto iter = this->layouts.find(key);
	if (iter != this->layouts.end()) return iter->second.get();
	if (!create) return nullptr;

	auto layout = std::make_unique<Layout>();
	layout->desktop = desktop;
	layout->screen = screen;
	layout->tree = tiling::LayoutEngine::create(this->layoutKind());
	layout->tree->configure(this->options());
	this->prepareScrolling(layout.get());
	auto rects = monitorRects(monitorForScreen(screen));
	if (rects.valid) layout->tree->compute(rects.work);

	auto* raw = layout.get();
	this->layouts.emplace(key, std::move(layout));
	return raw;
}

bool TilingManager::layoutAlive(const Layout* layout) const {
	if (layout->screen == nullptr) return false;
	if (!QGuiApplication::screens().contains(layout->screen.data())) return false;
	return this->desktops->indexOf(layout->desktop) != -1;
}

void TilingManager::markWindow(TrackedWindow* window) {
	if (!this->mEnabled) return;
	this->dirtyWindows.insert(window);
	this->schedule();
}

void TilingManager::markLayout(Layout* layout) {
	this->dropGeneration++;
	if (!this->mEnabled || layout == nullptr) return;
	this->dirtyLayouts.insert(layout);
	this->schedule();
}

void TilingManager::markLayoutInteractive(Layout* layout, bool animate) {
	this->dropGeneration++;
	if (!this->mEnabled || layout == nullptr) return;
	this->dirtyLayouts.insert(layout);
	if (animate) this->motionLayouts.insert(layout);
	else this->motionLayouts.remove(layout);
	this->scheduleInteractive(0);
}

void TilingManager::schedule() {
	if (!this->syncTimer.isActive()) {
		this->syncDueAt = tilingNow() + SYNC_DELAY_MS;
		this->syncTimer.start(SYNC_DELAY_MS);
	}
}

void TilingManager::scheduleInteractive(int delayMs) {
	if (!this->mEnabled) return;
	delayMs = qMax(0, delayMs);
	const auto now = tilingNow();
	const auto due = now + delayMs;
	if (!this->syncTimer.isActive() || this->syncDueAt == 0 || this->syncDueAt <= now
	    || due < this->syncDueAt)
	{
		this->syncDueAt = due;
		this->syncTimer.start(delayMs);
	}
}

void TilingManager::sync() {
	this->syncTimer.stop();
	this->syncDueAt = 0;
	if (!this->mEnabled) return;
	this->dropGeneration++;

	for (auto iter = this->layouts.begin(); iter != this->layouts.end();) {
		auto* layout = iter->second.get();
		if (this->layoutAlive(layout)) {
			++iter;
			continue;
		}

		for (auto id: layout->tree->ids()) {
			if (auto* window = this->windowOf(id)) {
				auto& m = this->managed.at(window);
				this->supersedePlacement(m);
				this->unpark(m);
				m.layout = nullptr;
				m.target = QRect();
				m.committedScreen = nullptr;
				this->dirtyWindows.insert(window);
			}
		}

		this->dirtyLayouts.remove(layout);
		this->motionLayouts.remove(layout);
		iter = this->layouts.erase(iter);
	}

	auto windows = std::move(this->dirtyWindows);
	this->dirtyWindows.clear();

	for (auto* window: this->tracker->windows()) {
		if (windows.contains(window)) this->syncWindow(window);
	}

	this->dropEmptyLayouts();

	auto layouts = std::move(this->dirtyLayouts);
	this->dirtyLayouts.clear();

	for (auto& [key, layout]: this->layouts) {
		if (layouts.contains(layout.get())) {
			if (this->edgeDragState.window != nullptr && this->edgeDragState.layout == layout.get()) {
				this->edgeDragState.lastSyncAt = tilingNow();
			}
			this->apply(layout.get());
		}
	}
	this->motionLayouts.clear();
	if (this->dirtyWindows.isEmpty() && this->dirtyLayouts.isEmpty()) {
		this->syncTimer.stop();
		this->syncDueAt = 0;
	}

	// Every layout, geometry and state change lands here, so the preview
	// follows it instead of showing a frame the release would not place.
	if (this->dragging != nullptr && this->drag.active) this->replanDrag();

	this->refreshManagedCount();
	this->refreshBorderColours();
	if (this->mEnabled) this->snapshotTimer.start();
}

void TilingManager::refreshManagedCount() {
	auto count = 0;
	for (const auto& [window, m]: this->managed) {
		if (m.layout != nullptr) count++;
	}

	this->mTelemetry->setManagedCount(count);
}

void TilingManager::syncWindow(TrackedWindow* window) {
	auto iter = this->managed.find(window);
	if (iter == this->managed.end()) return;
	auto& m = iter->second;

	if (window == this->dragging) return;

	// Remember the style a window had while it was fullscreen. A window that
	// regains WS_CAPTION or WS_THICKFRAME has left fullscreen even when Windows
	// still reports the monitor-sized rectangle it saved as the normal
	// placement (a fullscreen exit that minimized before restoring its rect).
	// Keep the original snapshot until placement is verified or the slot is lost.
	if (window->fullscreen() && m.layout != nullptr && !m.fullscreenStyleValid
	    && (m.target.isNull() || currentFrame(window->hwnd()) != m.target))
	{
		m.fullscreenStyle = GetWindowLongPtrW(window->hwnd(), GWL_STYLE);
		m.fullscreenExStyle = GetWindowLongPtrW(window->hwnd(), GWL_EXSTYLE);
		m.fullscreenStyleValid = true;
	}

	// A minimized window reports fullscreen=false because IsIconic excludes it
	// from the tracker's geometry check. That is not evidence that the
	// application left fullscreen: a borderless application restored from the
	// taskbar is still fullscreen, and arming the post-exit grace here would
	// make the tiler place (resize) it. Keep the suspension until a refresh
	// with a visible window confirms the exit, by geometry or by the frame
	// style the window regained.
	if (m.fullscreenSuspended && this->exitedFullscreen(m)) {
		auto styleExit = window->fullscreen();
		qCDebug(logTiling) << "Confirmed fullscreen exit for" << window->addressHex()
		                   << qs::windows::logId(window->appId()) << (styleExit ? "by frame style" : "by geometry")
		                   << "style" << m.fullscreenStyle
		                   << GetWindowLongPtrW(window->hwnd(), GWL_STYLE) << "exstyle"
		                   << m.fullscreenExStyle
		                   << GetWindowLongPtrW(window->hwnd(), GWL_EXSTYLE);

		m.fullscreenSuspended = false;
		m.fullscreenRecoveryUntil = tilingNow() + FULLSCREEN_STYLE_GRACE_MS;
		m.fullscreenExitNotBefore = styleExit ? tilingNow() + FULLSCREEN_STYLE_RECHECK_MS : 0;
		// A geometry exit ends this episode's style evidence, so a re-entry
		// before placement snapshots its own style. A style exit keeps it: the
		// window can still be monitor-sized until Windows restores its rect.
		if (!styleExit) m.fullscreenStyleValid = false;

		QPointer<TrackedWindow> guarded(window);
		auto recheck = [this, guarded]() {
			if (guarded != nullptr && this->managed.contains(guarded.data())) {
				this->markWindow(guarded.data());
			}
		};
		// Precise: a coarse timer may fire before notBefore and defer to the grace recheck.
		QTimer::singleShot(FULLSCREEN_STYLE_RECHECK_MS, Qt::PreciseTimer, this, recheck);
		QTimer::singleShot(FULLSCREEN_STYLE_GRACE_MS, this, recheck);
	}

	if (m.pendingTerminalAdmission) {
		auto* hwnd = window->hwnd();
		auto previous = m.terminalAdmissionAt;
		auto now = tilingNow();
		// Check native visibility in the same pass that can grant a slot.
		// The tracker may not have processed the last hide or destroy yet.
		if (!IsWindow(hwnd) || window->hidden() || placementHidden(hwnd)) {
			m.terminalAdmissionAt = 0;
		} else if (previous == 0) {
			m.terminalAdmissionAt = now + TERMINAL_ADMISSION_MS;
		} else if (now >= previous) {
			auto current = persistenceIdentity(window);
			// A recycled handle can be valid and visible. Reject a different
			// owner or class even if the tracker still has the old window.
			if (current.hwnd == m.identity.hwnd && current.pid == m.identity.pid
			    && (m.identity.started == 0 || current.started == m.identity.started)
			    && windowClass(hwnd) == QStringLiteral("CASCADIA_HOSTING_WINDOW_CLASS"))
			{
				m.pendingTerminalAdmission = false;
			}
			m.terminalAdmissionAt = 0;
		}
		if (m.terminalAdmissionAt != previous) this->armDeadline();
	}

	auto state = this->stateOf(m);
	// Decide the monitor once, when the window is first looked at, even if it
	// cannot be tiled yet. A window that is maximized or hidden at launch
	// keeps the monitor Windows gave it when it later becomes tiled.
	auto* placeOn = m.placeOn.data();
	// A deferred terminal keeps the screen that was focused when it arrived,
	// not whichever screen happens to be focused when its dwell expires.
	if (!m.pendingTerminalAdmission) m.placeOn = nullptr;
	if (transition_trace::enabled() && m.traceState != static_cast<int>(state)) {
		const char* names[] = {"Out", "Hidden", "Suspended", "Tiled"};
		const char* reason = "eligible";
		if (state == State::Suspended) {
			if (window->fullscreen()) reason = "fullscreen";
			else if (window->maximized()) reason = "maximized";
			else if (this->fullscreenLike(m)) reason = "fullscreen_style";
			else reason = "fullscreen_style_grace";
		} else if (state == State::Hidden) {
			reason = window->appCloaked() ? "cloaked" : "minimized";
		} else if (state == State::Out) {
			if (window->desktop() < 0 || window->screen() == nullptr
			    || !QGuiApplication::screens().contains(window->screen())) reason = "desktop_or_screen";
			else if (m.elevationBlocked()) reason = "elevated";
			else if (this->outsideScope(m)) reason = "outside_scope";
			else if (m.override == Override::Float) reason = "explicit_float";
			else if (m.waitingForConsoleFocus && m.override != Override::Tile) reason = "waiting_for_console_focus";
			else if (m.pendingTerminalAdmission && m.override != Override::Tile) reason = "pending_terminal_admission";
			else if (m.override != Override::Tile && this->scopeRules.matchesExcluded(this->factsOf(m))) reason = "excluded";
			else reason = m.autoFloat ? "auto_float" : "float_rule";
		}
		QS_TRANSITION_TRACE("tiler_state", {{"window", transition_trace::handle(reinterpret_cast<quintptr>(window->hwnd()))},
		    {"state", names[static_cast<int>(state)]}, {"reason", reason}});
		m.traceState = static_cast<int>(state);
	}
	if (state == State::Suspended && window->fullscreen() && m.layout != nullptr
	    && !this->exitedFullscreen(m))
	{
		m.fullscreenSuspended = true;
	}
	if (state != State::Tiled) this->supersedePlacement(m);

	if (state == State::Out) {
		if (m.layout == nullptr) return;

		auto floated = (!window->hidden() || this->outsideScope(m))
		            && window->desktop() >= 0 && !m.elevationBlocked();
		this->takeOut(m);
		// Restoring the pre-tiling rectangle would cancel the app's fullscreen.
		if (window->fullscreen()) {
			m.preTiling = QRect();
			this->unpark(m);
		} else if (floated) {
			this->restoreFloating(m);
		} else {
			this->unpark(m);
		}
		return;
	}

	auto index = window->desktop();
	if (index >= this->desktops->count()) return;
	auto desktop = this->desktops->desktops().at(index).id;

	Layout* want = nullptr;
	auto* current = m.layout;
	if (m.restoring && current != nullptr && this->layoutAlive(current)) {
		auto caughtUp = window->screen() == current->screen && IsEqualGUID(desktop, current->desktop);
		if (caughtUp || (m.restoreUntil != 0 && tilingNow() >= m.restoreUntil)) {
			m.restoring = false;
			m.restoreScreen = nullptr;
		} else {
			desktop = current->desktop;
			if (state == State::Tiled && m.restoreUntil == 0) {
				m.restoreUntil = tilingNow() + DEADLINE_MS;
				QPointer<TrackedWindow> guarded(window);
				QTimer::singleShot(DEADLINE_MS, Qt::PreciseTimer, this, [this, guarded]() {
					if (guarded) this->markWindow(guarded);
				});
			}
		}
	}
	if (current != nullptr && this->layoutAlive(current) && IsEqualGUID(current->desktop, desktop)) {
		want = current;

		const auto committed = m.committedScreen != nullptr && m.committedScreen == current->screen;
		if (state == State::Tiled && !m.restoring && !m.verifying && !m.offscreen && !committed
		    && window->screen() != current->screen)
		{
			this->moveToLayout(m, this->layoutFor(window, true), nullptr);
			return;
		}
	} else if (state == State::Tiled) {
		// A window that appeared while the tiler was running opens on the
		// monitor the Hyprland compatibility layer publishes as focused, the
		// same one the shell uses, not wherever Windows first put it.
		want = this->layoutAt(desktop, placeOn != nullptr ? placeOn : window->screen(), true);
	}

	if (want == m.layout) {
		if (m.parked && state == State::Tiled) m.target = QRect();
		m.parked = state != State::Tiled;
		this->markLayout(m.layout);
		return;
	}

	if (m.layout != nullptr) this->takeOut(m);

	if (want != nullptr) {
		auto cursor = cursorPos();
		this->insertInto(m, want, nullptr, &cursor);
	}
}

void TilingManager::insertInto(
    Managed& m,
    Layout* layout,
    TrackedWindow* target,
    const QPoint* cursor
) {
	auto* window = m.window;

	if (m.preTiling.isNull()) {
		QRect raw;
		QRect frame;
		if (readFrame(window->hwnd(), raw, frame)) m.preTiling = raw;
	}

	if (target == nullptr || !layout->tree->contains(idOf(target))) target = layout->lastFocused;
	if (target != nullptr && layout->tree->isHidden(idOf(target))) target = nullptr;
	auto targetId = target == nullptr ? tiling::LayoutEngine::Id(0) : idOf(target);

	layout->tree->configure(this->options());
	layout->tree->insert(idOf(window), targetId, cursor);

	if (auto* scroll = TilingManager::scrollingOf(layout)) {
		this->prepareScrolling(layout);
		auto focused = this->tracker->activeWindow() == window
		            || GetForegroundWindow() == window->hwnd();
		if (focused) scroll->activate(idOf(window));
	}

	m.layout = layout;
	m.parked = false;
	m.target = QRect();
	m.accepted = QRect();
	m.corrections = 0;

	qCDebug(logTiling) << "Tiling" << window->addressHex() << qs::windows::logId(window->appId()) << "on"
	                   << VirtualDesktops::guidToString(layout->desktop)
	                   << qs::windows::logId(screenName(layout->screen));

	this->markLayout(layout);
	this->refreshManagedCount();
	this->notifyTilingChanged(window);
}

void TilingManager::takeOut(Managed& m) {
	this->supersedePlacement(m);
	this->restoreBorderColour(m);
	auto* layout = m.layout;
	if (layout == nullptr) return;

	layout->tree->remove(idOf(m.window));
	if (layout->lastFocused == m.window) layout->lastFocused = nullptr;

	m.layout = nullptr;
	m.restoring = false;
	m.restoreScreen = nullptr;
	m.restoreUntil = 0;
	m.committedScreen = nullptr;
	m.target = QRect();
	m.accepted = QRect();
	m.verifying = false;
	m.fullscreenStyleValid = false;
	m.fullscreenExitNotBefore = 0;
	this->clearAsyncState(m);
	this->unverified.remove(m.window);

	this->markLayout(layout);
	this->refreshManagedCount();
	this->notifyTilingChanged(m.window);
}

void TilingManager::notifyTilingChanged(TrackedWindow* window) {
	QPointer<TrackedWindow> guarded(window);
	QMetaObject::invokeMethod(this, [this, guarded]() {
		if (guarded) emit this->windowTilingChanged(guarded);
	}, Qt::QueuedConnection);
}

void TilingManager::dropEmptyLayouts() {
	for (auto iter = this->layouts.begin(); iter != this->layouts.end();) {
		if (iter->second->tree->isEmpty()) {
			this->dirtyLayouts.remove(iter->second.get());
			this->motionLayouts.remove(iter->second.get());
			iter = this->layouts.erase(iter);
		} else {
			++iter;
		}
	}
}

bool TilingManager::MinimumContext::matches(const MinimumContext& other) const {
	return monitor == other.monitor && dpi == other.dpi && style == other.style
	    && exStyle == other.exStyle && awareness == other.awareness
	    && qAbs(scale - other.scale) < 0.02 && screenScale == other.screenScale;
}

TilingManager::MinimumContext TilingManager::minimumContext(HWND hwnd, QScreen* screen) {
	const auto bitmap = bitmapScale(hwnd);
	return {monitorForScreen(screen), GetDpiForWindow(hwnd),
	        GetWindowLongPtrW(hwnd, GWL_STYLE) & (WS_CAPTION | WS_THICKFRAME | WS_POPUP | WS_CHILD),
	        GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & (WS_EX_TOOLWINDOW | WS_EX_CLIENTEDGE | WS_EX_WINDOWEDGE),
	        bitmap.awareness, bitmap.scale, screen->devicePixelRatio()};
}

QRect TilingManager::computeTree(
    tiling::LayoutEngine& tree,
    QScreen* screen,
    const QHash<TrackedWindow*, State>* cachedStates
) const {
	auto rects = monitorRects(monitorForScreen(screen));
	if (!rects.valid) return {};

	tree.configure(this->options());
	this->prepareScrolling(tree, screen, cachedStates);

	const auto gaps = this->tileGaps(tree, screen, cachedStates);
	QHash<tiling::LayoutEngine::Id, QSize> minima;
	QHash<tiling::LayoutEngine::Id, QSize> padding;
	for (auto id: tree.ids()) {
		auto* window = this->windowOf(id);
		auto hidden = false;
		if (window != nullptr) {
			const auto state = cachedStates != nullptr && cachedStates->contains(window)
			                     ? cachedStates->value(window)
			                     : this->stateOf(this->managed.at(window));
			hidden = state == State::Hidden;
			const auto& m = this->managed.at(window);
			if (state == State::Tiled && !m.minimumFrame.isNull()
			    && m.minimumSource.matches(minimumContext(window->hwnd(), screen))) {
				// A bitmap window rounds both origin and extent. Reserve only
				// the slack not already covered by physical gaps, once per side.
				const auto& source = m.minimumSource;
				const auto slack = tiling::landingTolerance(source.awareness, source.scale) > 0
				                     ? qCeil(source.scale + 1.0) : 0;
				const auto gap = tree.kind() == tiling::Kind::Scrolling
				                   ? gaps.inner : qMin(gaps.inner, gaps.outer);
				const auto extra = qMax(0, slack - gap);
				const QSize pad(m.minimumFrame.width() ? extra : 0, m.minimumFrame.height() ? extra : 0);
				if (!pad.isNull()) padding.insert(id, pad);
				minima.insert(id, m.minimumFrame + pad + pad);
			}
		}
		tree.setHidden(id, hidden);
	}

	tree.setMinimums(minima, gaps.inner, gaps.outer, padding);
	tree.compute(rects.work);
	return rects.work;
}

void TilingManager::apply(Layout* layout) {
	const auto wantMotion = this->motionLayouts.remove(layout);
	if (!this->layoutAlive(layout)) return;

	const auto ids = layout->tree->ids();
	QHash<TrackedWindow*, State> states;
	states.reserve(ids.size());
	for (auto id: ids) {
		if (auto* window = this->windowOf(id)) {
			auto& m = this->managed.at(window);
			if (!m.minimumFrame.isNull()
			    && !m.minimumSource.matches(minimumContext(window->hwnd(), layout->screen))) {
				m.minimumFrame = QSize(0, 0);
			}
			states.insert(window, this->stateOf(m));
		}
	}

	auto work = this->computeTree(*layout->tree, layout->screen, &states);
	if (work.isNull()) return;

	auto* scroll = TilingManager::scrollingOf(layout);
	const auto gaps = this->tileGaps(*layout->tree, layout->screen, &states);
	auto in = gaps.inner;

	const auto animate = wantMotion && systemAnimationsEnabled();
	auto movingTiles = 0;
	if (animate) {
		for (auto id: ids) {
			auto* window = this->windowOf(id);
			if (window == nullptr || window == this->dragging) continue;
			if (states.value(window, State::Out) != State::Tiled) continue;
			const auto& m = this->managed.at(window);
			const auto tile = tileRect(*layout->tree, id, gaps);
			if (tile != m.target || m.retryPlacementOnShow) movingTiles++;
		}
	}

	for (auto id: ids) {
		auto* window = this->windowOf(id);
		if (window == nullptr || window == this->dragging) continue;

		if (states.value(window, State::Out) != State::Tiled) continue;

		auto& m = this->managed.at(window);
		auto parked = scroll != nullptr && scroll->isParked(id);
		if ((parked || m.offscreen) && this->stateOf(m) != State::Tiled) {
			this->supersedePlacement(m);
			continue;
		}
		auto restore = QRect();
		if (parked) restore = clampInto(scroll->visibleBox(id).adjusted(in, in, -in, -in), work);
		this->markOffscreen(m, parked, restore);

		this->place(m, tileRect(*layout->tree, id, gaps), animate, movingTiles);
	}
}

qint32 TilingManager::outerGap(const Layout* layout) const { return this->outerGap(*layout->tree); }

qint32 TilingManager::outerGap(
    const tiling::LayoutEngine& tree, const QHash<TrackedWindow*, State>* cachedStates
) const {
	auto count = 0;
	for (auto id: tree.ids()) {
		auto* window = this->windowOf(id);
		if (window == nullptr) continue;

		const auto state = cachedStates != nullptr && cachedStates->contains(window)
		                     ? cachedStates->value(window)
		                     : this->stateOf(this->managed.at(window));
		// A suspended window (fullscreen, maximized, or deferring a transient
		// style) still owns its slot. Counting it keeps the other windows from
		// reflowing to the single-window gaps and back again on exit.
		if (state == State::Tiled || state == State::Suspended) count++;
		if (count > 1) break;
	}
	return count == 1 ? this->mSingleWindowGapsOut : this->mGapsOut;
}

QRect TilingManager::tileRect(const Layout* layout, TrackedWindow* window) const {
	return tileRect(*layout->tree, idOf(window), this->tileGaps(*layout->tree, layout->screen));
}

TilingManager::TileGaps TilingManager::tileGaps(
    const tiling::LayoutEngine& tree,
    QScreen* screen,
    const QHash<TrackedWindow*, State>* cachedStates
) const {
	const auto dpr = screen->devicePixelRatio();
	// Scrolling already includes the outer gap in its computed boxes.
	return {toPhysical(this->mGapsIn, dpr),
	        tree.kind() == tiling::Kind::Scrolling ? 0 : toPhysical(this->outerGap(tree, cachedStates), dpr)};
}

QRect TilingManager::tileRect(
    const tiling::LayoutEngine& tree,
    tiling::LayoutEngine::Id id,
    TileGaps gaps
) {
	auto box = tree.box(id);
	auto in = gaps.inner;
	auto area = tree.area();
	auto out = tree.kind() == tiling::Kind::Scrolling ? in : gaps.outer;
	const auto pad = tree.padding(id);
	auto left = (box.left() == area.left() ? out : in) + pad.width();
	auto top = (box.top() == area.top() ? out : in) + pad.height();
	auto right = (rightOf(box) == rightOf(area) ? out : in) + pad.width();
	auto bottom = (bottomOf(box) == bottomOf(area) ? out : in) + pad.height();

	return QRect(
	    box.left() + left,
	    box.top() + top,
	    qMax(1, box.width() - left - right),
	    qMax(1, box.height() - top - bottom)
	);
}

void TilingManager::place(
    Managed& m,
    const QRect& tile,
    bool animateInteractive,
    int movingTiles
) {
	auto* hwnd = m.window->hwnd();
	if (!this->placementAvailable(m)) return;
	// Re-evaluate live state just before placement: a fullscreen re-entry or
	// style-exit revocation can happen after apply() computed layout states or
	// while an earlier window in the same pass was placed.
	if (this->stateOf(m) != State::Tiled) {
		this->supersedePlacement(m);
		return;
	}

	// Our own easing moves the frame; leave it alone unless the tile changed.
	if (m.snapping && tile == m.target) return;

	QRect raw;
	QRect frame;
	DWORD readError = 0;
	if (!readFrame(hwnd, raw, frame, &readError)) {
		this->reportPlacementError(m, QRect(), readError);
		return;
	}
	const auto insets = tiling::motion::insetsFrom(raw, frame);
	auto now = tilingNow();
	const auto consumedPendingIntermediate = this->refreshAsyncState(m, frame, now);
	auto previous = std::exchange(m.observed, frame);
	if (previous.isValid() && frame != previous) m.changedAt = now;

	if (tile != m.target || m.retryPlacementOnShow) {
		const auto liveEdgeDrag = this->edgeDragState.window != nullptr
		    && this->edgeDragState.layout == m.layout;
		if (liveEdgeDrag && !m.retryPlacementOnShow && m.asyncInFlight) {
			// A slow window has not applied the previous live resize yet.
			// Defer instead of stacking stale resizes; re-check at the display cadence.
			m.edgeDragDeferred = true;
			if (m.layout != nullptr) {
				this->dirtyLayouts.insert(m.layout);
				this->motionLayouts.remove(m.layout);
				const auto rate =
				    m.layout->screen != nullptr ? m.layout->screen->refreshRate() : 60.0;
				this->scheduleInteractive(tiling::motion::stepIntervalMs(rate));
			}
			return;
		}
		m.edgeDragDeferred = false;
		m.retryPlacementOnShow = false;
		const auto committedScreen = m.committedScreen;
		const auto sameCommittedAssignment = m.layout != nullptr
		    && committedScreen != nullptr && committedScreen == m.layout->screen;
		const auto hadActivePlacement = m.verifying || m.snapping || m.settleSince != 0;
		this->supersedePlacement(m);
		if (hadActivePlacement) {
			if (!this->placementAvailable(m)) return;
			if (this->stateOf(m) != State::Tiled) return;
		}
		if (sameCommittedAssignment) m.committedScreen = committedScreen;
		m.placement.layoutGeneration = ++this->layoutGeneration;
		m.disposition = PlacementDisposition::Idle;
		m.target = tile;
		m.accepted = QRect();
		m.corrections = 0;
		m.overflowClamped = false;
		m.snaps = 0;
		m.changedAt = 0;
		m.settleSince = 0;
		m.settleSpent = false;
		m.selfResized = false;

		const auto inFlight = m.asyncInFlight;
		if (!inFlight && !this->hasUnappliedIntermediate(m, frame) && landed(hwnd, frame, tile)) {
			this->completePlacement(m, frame);
			return;
		}
		if (animateInteractive) {
			const auto effectiveFrom =
			    inFlight && m.asyncSentFrame.isValid() ? m.asyncSentFrame : frame;
			const auto fromNative = toRECT(effectiveFrom);
			const auto toNative = toRECT(tile);
			const auto* fromMonitor = MonitorFromRect(&fromNative, MONITOR_DEFAULTTONULL);
			const auto* toMonitor = MonitorFromRect(&toNative, MONITOR_DEFAULTTONULL);
			const tiling::motion::InteractiveMotionEligibility check {
			    .animationsEnabled = true,
			    .elevated = m.elevated,
			    .offscreen = m.offscreen,
			    .dpiVirtualized = dpiVirtualized(hwnd),
			    .hung = IsHungAppWindow(hwnd) != FALSE,
			    .sameMonitor = fromMonitor != nullptr && fromMonitor == toMonitor,
			    .committedCrossMonitor = m.committedScreen != nullptr,
			    .movingTiles = movingTiles,
			    .from = effectiveFrom,
			    .target = tile,
			};
			if (check.eligible()) {
				this->startInteractiveMotion(m, frame, insets, inFlight);
				return;
			}
		}
		this->send(m, frame, insets, true, true);
		return;
	}

	m.edgeDragDeferred = false;

	// Outside a user move/size session, tiled windows follow their layout.
	// A terminal outcome spends this tile's budget. Only a new tile or an
	// explicit relayout may buy another one, not a location notification.
	switch (m.disposition) {
	case PlacementDisposition::Idle:
	case PlacementDisposition::Accepted:
	case PlacementDisposition::Landed: break;
	case PlacementDisposition::SizeConstraint:
	case PlacementDisposition::CorrectionLimit:
	case PlacementDisposition::OffTarget:
	case PlacementDisposition::Deadline:
		// The window kept its slot. A late landing completes the placement
		// (a busy app ran the queued move); a later move away from where it
		// was left is judged again, with the budget it already spent.
		if (!this->hasUnappliedIntermediate(m, frame) && landed(hwnd, frame, tile)) {
			m.accepted = QRect();
			this->completePlacement(m, frame);
		} else if (frame != m.before && (m.accepted.isNull() || !landed(hwnd, frame, m.accepted))) {
			this->giveUp(m, frame);
		}
		return;
	default: return; // Refused, vanished and superseded requests stay final (ERM-609).
	}

	if (!this->hasUnappliedIntermediate(m, frame) && landed(hwnd, frame, tile)) {
		this->completePlacement(m, frame);
		return;
	}

	// An earlier async intermediate step landed after the final target was sent.
	// Ignore it while verifying the final move instead of treating it as a self-resize.
	if (consumedPendingIntermediate && m.verifying) {
		m.before = frame;
		m.observed = frame;
		m.changedAt = 0;
		return;
	}

	if (!m.accepted.isNull() && frame == m.accepted) return;
	if (m.verifying && frame == m.before) return;
	if (m.disposition == PlacementDisposition::Landed) {
		if (now - m.lastCorrection > CORRECTION_RESET_MS) {
			m.corrections = 0;
			m.snaps = 0;
		}
		m.placement.layoutGeneration = ++this->layoutGeneration;
		m.disposition = PlacementDisposition::Idle;
	}

	// A window that moves itself (a remote desktop client growing into
	// fullscreen) outruns the correction budget, and judging it mid-transition
	// floats it as min-size. While its frame is still changing, wait until it has
	// held still for a quiet interval: stateOf then sees where it ended up, and a
	// fixed size still gives up below. The wait is spent at most once per episode,
	// so a window that never stops changing falls back to corrections and give-up.
	auto changing = m.changedAt != 0 && now - m.changedAt < SETTLE_QUIET_MS;
	if (changing && !m.settleSpent) {
		if (m.settleSince == 0) m.settleSince = now;
		if (now - m.settleSince < SETTLE_LIMIT_MS) {
			qCDebug(logTiling) << "Waiting for" << m.window->addressHex() << qs::windows::logId(m.window->appId())
			                   << "to settle at" << frame << "(was" << previous << ")";
			m.selfResized = true;
			QPointer<TrackedWindow> guarded(m.window);
			auto identity = m.placement;
			QTimer::singleShot(SETTLE_POLL_MS, this, [this, guarded, identity]() {
				if (!guarded) return;
				auto iter = this->managed.find(guarded.data());
				if (iter != this->managed.end() && iter->second.placement == identity) {
					this->markWindow(guarded.data());
				}
			});
			return;
		}
		m.settleSpent = true;
	}
	m.settleSince = 0;

	if (m.selfResized && m.snaps < MAX_SNAPS) {
		m.snaps++;
		m.lastCorrection = now;
		qCDebug(logTiling) << "Easing" << m.window->addressHex() << qs::windows::logId(m.window->appId()) << "towards"
		                   << m.target << "from" << frame;
		this->startSnap(m, frame, insets);
		return;
	}

	if (m.corrections >= MAX_CORRECTIONS) {
		this->giveUp(m, frame);
		return;
	}

	m.corrections++;
	m.lastCorrection = now;
	qCDebug(logTiling) << "Correcting" << m.window->addressHex() << qs::windows::logId(m.window->appId()) << "towards"
	                   << m.target << "from" << frame << "correction" << m.corrections << "of"
	                   << MAX_CORRECTIONS;
	this->send(m, frame, insets, true, true);
}

// Ease a window that resized itself back into its tile, instead of snapping it
// there in one frame. The last step goes through send(), so landing is still
// verified and corrected like any other placement.
void TilingManager::startSnap(
    Managed& m, const QRect& frame, const tiling::motion::FrameInsets& insets
) {
	if (!systemAnimationsEnabled()) {
		this->send(m, frame, insets, true, true);
		return;
	}
	const auto now = tilingNow();
	const auto rate = m.layout != nullptr && m.layout->screen != nullptr
	                    ? m.layout->screen->refreshRate()
	                    : 60.0;
	const auto stepMs = tiling::motion::stepIntervalMs(rate);

	m.before = frame;
	m.observed = frame;
	m.verifying = false;
	m.snapping = true;
	m.snapInteractive = false;
	m.snapFrom = frame;
	m.snapLastSent = frame;
	m.snapInsets = insets;
	m.snapStart = now;
	m.snapDurationMs = SNAP_MS;
	m.snapLeadMs = 0;
	m.snapStepMs = stepMs;
	m.snapNextStepAt = now + stepMs;
	m.lastAsyncLatencyMs = 0;
	this->refreshSnapTimer();
}

void TilingManager::startInteractiveMotion(
    Managed& m,
    const QRect& frame,
    const tiling::motion::FrameInsets& insets,
    bool deferInitialSend
) {
	const auto now = tilingNow();
	const auto rate = m.layout != nullptr && m.layout->screen != nullptr
	                    ? m.layout->screen->refreshRate()
	                    : 60.0;
	const auto stepMs = tiling::motion::stepIntervalMs(rate);
	const auto durationMs = tiling::motion::INTERACTIVE_MOTION_MS;
	const auto leadMs = tiling::motion::initialLeadMs(stepMs, durationMs);
	const auto anchor =
	    deferInitialSend && m.asyncSentFrame.isValid() ? m.asyncSentFrame : frame;

	m.before = frame;
	m.observed = frame;
	m.verifying = false;
	m.snapping = true;
	m.snapInteractive = true;
	m.snapFrom = anchor;
	m.snapLastSent = anchor;
	m.snapInsets = insets;
	m.snapStart = now;
	m.snapDurationMs = durationMs;
	m.snapLeadMs = leadMs;
	m.snapStepMs = stepMs;
	m.snapNextStepAt = now + stepMs;
	m.lastAsyncLatencyMs = 0;

	if (!deferInitialSend) {
		const auto firstProgress = static_cast<double>(leadMs) / durationMs;
		const auto firstRect = tiling::motion::interpolateRect(frame, m.target, firstProgress);
		if (firstRect == m.target) {
			m.snapping = false;
			m.snapInteractive = false;
			this->send(m, frame, insets, true, true);
			return;
		}
		if (firstRect != frame) {
			if (auto error = setFrameWithInsets(m.window->hwnd(), firstRect, insets)) {
				this->reportPlacementError(m, frame, *error);
				return;
			}
			m.snapLastSent = firstRect;
			m.asyncInFlight = true;
			m.asyncBeforeFrame = frame;
			m.asyncSentFrame = firstRect;
			m.asyncSentAt = now;
		}
	}

	this->refreshSnapTimer();
}

void TilingManager::refreshSnapTimer() {
	int stepMs = 0;
	for (const auto& [window, m]: this->managed) {
		if (!m.snapping) continue;
		const auto interval = qBound(
		    tiling::motion::MIN_STEP_INTERVAL_MS,
		    m.snapStepMs,
		    tiling::motion::MAX_STEP_INTERVAL_MS
		);
		stepMs = stepMs == 0 ? interval : qMin(stepMs, interval);
	}
	if (stepMs == 0) {
		this->snapTimer.stop();
		return;
	}
	if (!this->snapTimer.isActive() || this->snapTimer.interval() != stepMs) {
		this->snapTimer.start(stepMs);
	}
}

void TilingManager::stepSnaps() {
	if (!this->dirtyLayouts.isEmpty() || !this->dirtyWindows.isEmpty()) this->sync();
	auto now = tilingNow();

	for (auto& [window, m]: this->managed) {
		if (!m.snapping) continue;
		if (!this->placementAvailable(m)) continue;

		if (m.layout == nullptr || m.target.isNull() || window == this->dragging
		    || this->stateOf(m) != State::Tiled)
		{
			this->supersedePlacement(m);
			continue;
		}

		const auto duration = qMax(1, m.snapDurationMs);
		const auto progress = qBound(
		    0.0, static_cast<double>(now - m.snapStart + m.snapLeadMs) / duration, 1.0
		);
		if (progress < 1.0 && now < m.snapNextStepAt) continue;

		auto* hwnd = window->hwnd();
		QRect raw;
		QRect frame;
		DWORD readError = 0;
		if (!readFrame(hwnd, raw, frame, &readError)) {
			this->reportPlacementError(m, QRect(), readError);
			continue;
		}
		m.snapInsets = tiling::motion::insetsFrom(raw, frame);
		m.observed = frame;

		const auto wasInFlight = m.asyncInFlight;
		const auto sentAtBeforeRefresh = m.asyncSentAt;
		this->refreshAsyncState(m, frame, now);
		if (wasInFlight && !m.asyncInFlight && sentAtBeforeRefresh != 0) {
			m.lastAsyncLatencyMs = now - sentAtBeforeRefresh;
		}
		if (wasInFlight && !m.asyncInFlight && m.snapFrom == m.snapLastSent && frame != m.snapFrom) {
			// A deferred rapid swap waited for a prior async move to land;
			// re-anchor on the actual frame the window reported.
			m.snapFrom = frame;
		}

		const auto next = tiling::motion::interpolateRect(m.snapFrom, m.target, progress);
		auto action = tiling::motion::decideMotionStep(
		    now,
		    m.snapNextStepAt,
		    progress,
		    m.asyncInFlight,
		    next == m.target,
		    next != m.snapLastSent
		);
		if (m.snapInteractive
		    && action == tiling::motion::MotionStepAction::SendIntermediate
		    && tiling::motion::finalizeInsteadOfIntermediate(
		           now, m.lastAsyncLatencyMs, m.snapStart - m.snapLeadMs + duration
		       ))
		{
			// Slow interactive client: this intermediate would land no
			// earlier than the finalize send, queueing the exact target
			// behind stale work. Send the final now instead. Self-resize
			// snaps keep their full easing sequence.
			action = tiling::motion::MotionStepAction::Finalize;
		}

		switch (action) {
		case tiling::motion::MotionStepAction::Finalize:
			m.snapping = false;
			m.snapInteractive = false;
			m.changedAt = 0;
			if (!m.asyncInFlight && !this->hasUnappliedIntermediate(m, frame)
			    && landed(hwnd, frame, m.target))
			{
				this->completePlacement(m, frame);
			} else {
				this->send(m, frame, m.snapInsets, true, true);
			}
			continue;
		case tiling::motion::MotionStepAction::SendIntermediate: {
			auto error = setFrameWithInsets(hwnd, next, m.snapInsets);
			if (error) {
				this->reportPlacementError(m, frame, *error);
				continue;
			}
			m.snapLastSent = next;
			m.asyncInFlight = true;
			m.asyncBeforeFrame = frame;
			m.asyncSentFrame = next;
			m.asyncSentAt = now;
			m.snapNextStepAt = now + m.snapStepMs;
			break;
		}
		case tiling::motion::MotionStepAction::WaitForCadence:
			if (now >= m.snapNextStepAt) m.snapNextStepAt = now + m.snapStepMs;
			break;
		case tiling::motion::MotionStepAction::WaitForInFlight:
			break;
		}
	}

	this->refreshSnapTimer();
}

bool TilingManager::refreshAsyncState(Managed& m, const QRect& frame, qint64 now) {
	auto* hwnd = m.window->hwnd();
	bool consumedPendingIntermediate = false;
	if (m.pendingIntermediateFrame.isValid()) {
		if (landed(hwnd, frame, m.pendingIntermediateFrame)) {
			m.pendingIntermediateFrame = QRect();
			consumedPendingIntermediate = true;
		} else if (m.target.isValid() && landed(hwnd, frame, m.target)) {
			m.pendingIntermediateFrame = QRect();
		}
	}
	if (!m.asyncInFlight) return consumedPendingIntermediate;

	if (consumedPendingIntermediate) {
		// The window just applied an earlier intermediate move; the newer
		// request (m.asyncSentFrame) is still queued behind it unless already landed.
		if (m.asyncSentFrame.isValid() && landed(hwnd, frame, m.asyncSentFrame)) {
			m.asyncInFlight = false;
			m.asyncBeforeFrame = QRect();
			m.asyncSentFrame = QRect();
			m.asyncSentAt = 0;
		} else {
			m.asyncBeforeFrame = frame;
		}
		return true;
	}

	const bool movedFromBefore = !m.asyncBeforeFrame.isValid() || frame != m.asyncBeforeFrame;
	const bool reachedSent = m.asyncSentFrame.isValid() && landed(hwnd, frame, m.asyncSentFrame);
	const bool timedOut = m.asyncSentAt != 0 && now - m.asyncSentAt >= DEADLINE_MS;
	if (movedFromBefore || reachedSent || timedOut) {
		m.asyncInFlight = false;
		m.asyncBeforeFrame = QRect();
		m.asyncSentFrame = QRect();
		m.asyncSentAt = 0;
	}
	return false;
}

void TilingManager::clearAsyncState(Managed& m) {
	m.asyncInFlight = false;
	m.asyncBeforeFrame = QRect();
	m.asyncSentFrame = QRect();
	m.asyncSentAt = 0;
	m.lastAsyncLatencyMs = 0;
	m.pendingIntermediateFrame = QRect();
	m.edgeDragDeferred = false;
}

bool TilingManager::hasUnappliedIntermediate(const Managed& m, const QRect& frame) const {
	if (!m.pendingIntermediateFrame.isValid()) return false;
	auto* hwnd = m.window->hwnd();
	return !landed(hwnd, frame, m.pendingIntermediateFrame)
	    && !(m.target.isValid() && landed(hwnd, frame, m.target));
}

void TilingManager::send(
    Managed& m,
    const QRect& frame,
    std::optional<tiling::motion::FrameInsets> insets,
    bool availabilityChecked,
    bool stateChecked
) {
	if (!availabilityChecked && !this->placementAvailable(m)) return;
	if (!stateChecked && this->stateOf(m) != State::Tiled) {
		this->supersedePlacement(m);
		return;
	}
	auto* hwnd = m.window->hwnd();
	if (m.disposition == PlacementDisposition::Idle && m.layout && m.layout->screen) {
		m.requestStart = frame;
		m.requestContext = minimumContext(hwnd, m.layout->screen);
	}
	if (m.asyncInFlight && m.asyncSentFrame.isValid() && !landed(hwnd, m.asyncSentFrame, m.target)) {
		m.pendingIntermediateFrame = m.asyncSentFrame;
	}
	m.before = frame;
	QS_TRANSITION_TRACE("placement_request", {{"window", transition_trace::handle(reinterpret_cast<quintptr>(hwnd))},
	    {"before", transition_trace::rect(frame)}, {"target", transition_trace::rect(m.target)}});
	QPointer<TrackedWindow> window(m.window);
	auto identity = m.placement;
	auto onDone = [manager = QPointer<TilingManager>(this), window, identity](DWORD result) {
		if (!result || !manager || !window) return;
		auto it = manager->managed.find(window.data());
		if (it == manager->managed.end() || it->second.placement != identity || !it->second.verifying) return;
		// Connection loss takes High-IL windows out of their slots without
		// spending a placement attempt or running a stale restore.
		if (result == ERROR_BROKEN_PIPE && it->second.elevated) return;
		manager->reportPlacementError(it->second, currentFrame(window->hwnd()), result);
	};
	auto error = insets ? setFrameWithInsets(hwnd, m.target, *insets, std::move(onDone))
	                    : setFrame(hwnd, m.target, std::move(onDone));
	if (error) {
		this->reportPlacementError(m, frame, *error);
		return;
	}
	const auto now = tilingNow();
	m.asyncInFlight = true;
	m.asyncBeforeFrame = frame;
	m.asyncSentFrame = m.target;
	m.asyncSentAt = now;
	m.verifying = true;
	m.deadline = now + DEADLINE_MS;
	this->reportPlacement(m, PlacementDisposition::Accepted, frame);
	this->armDeadline();
}

void TilingManager::completePlacement(Managed& m, const QRect& frame) {
	if (!landed(m.window->hwnd(), frame, m.target)) return;
	this->clearAsyncState(m);
	m.verifying = false;
	m.changedAt = 0;
	m.settleSince = 0;
	m.settleSpent = false;
	m.selfResized = false;
	m.observed = frame;
	m.fullscreenStyleValid = false;
	m.fullscreenSuspended = false;
	m.fullscreenExitNotBefore = 0;
	if (m.disposition == PlacementDisposition::Landed) return;
	this->reportPlacement(m, PlacementDisposition::Landed, frame);
	QS_TRANSITION_TRACE("placement_verified", {{"window", transition_trace::handle(reinterpret_cast<quintptr>(m.window->hwnd()))},
	    {"frame", transition_trace::rect(frame)}, {"target", transition_trace::rect(m.target)},
	    {"landed", landed(m.window->hwnd(), frame, m.target)}});
	qCDebug(logTiling) << "Completed placement" << m.window->addressHex() << "final frame" << frame
	                   << "after" << m.corrections << "corrections";
}

void TilingManager::reportPlacement(
    Managed& m, PlacementDisposition disposition, const QRect& frame, quint32 nativeError
) {
	if (m.disposition == disposition && disposition != PlacementDisposition::Accepted) return;
	m.disposition = disposition;
	switch (disposition) {
	case PlacementDisposition::Landed:
	case PlacementDisposition::Denied:
	case PlacementDisposition::Failed:
	case PlacementDisposition::SizeConstraint:
	case PlacementDisposition::OffTarget:
	case PlacementDisposition::CorrectionLimit:
	case PlacementDisposition::Vanished:
	case PlacementDisposition::Deadline:
	case PlacementDisposition::Superseded:
		m.committedScreen = nullptr;
		break;
	case PlacementDisposition::Idle:
	case PlacementDisposition::Accepted: break;
	}
	if (disposition == PlacementDisposition::Vanished || disposition == PlacementDisposition::Denied
	    || disposition == PlacementDisposition::Failed)
	{
		this->clearAsyncState(m);
	}
	if (disposition != PlacementDisposition::Accepted) {
		m.verifying = false;
		const auto wasSnapping = std::exchange(m.snapping, false);
		m.snapInteractive = false;
		m.settleSince = 0;
		this->unverified.remove(m.window);
		if (wasSnapping) this->refreshSnapTimer();
	}

	auto outcome = tiling::PlacementOutcome {m.placement, disposition, m.target, frame, nativeError};
	this->mTelemetry->notePlacement(outcome);
	QS_TRANSITION_TRACE("placement_outcome", {
	    {"window", transition_trace::handle(m.placement.window)},
	    {"lifetime", QString::number(m.placement.lifetime)},
	    {"generation", QString::number(m.placement.layoutGeneration)},
	    {"disposition", tiling::placementDispositionName(disposition)},
	    {"target", transition_trace::rect(m.target)}, {"frame", transition_trace::rect(frame)},
	    {"native_error", qint64(nativeError)}});

	const char* reason = nullptr;
	switch (disposition) {
	case PlacementDisposition::Denied: reason = "placement-denied"; break;
	case PlacementDisposition::Failed: reason = "placement-failed"; break;
	case PlacementDisposition::SizeConstraint: reason = "min-size"; break;
	case PlacementDisposition::OffTarget: reason = "off-target"; break;
	case PlacementDisposition::CorrectionLimit: reason = "correction-limit"; break;
	case PlacementDisposition::Vanished: reason = "target-vanished"; break;
	case PlacementDisposition::Deadline: reason = "unresponsive"; break;
	case PlacementDisposition::Idle:
	case PlacementDisposition::Accepted:
	case PlacementDisposition::Landed:
	case PlacementDisposition::Superseded: break;
	}
	if (reason == nullptr) return;
	qCInfo(logTiling) << "Placement of" << m.window->addressHex()
	                  << "ended with" << reason << "native error" << nativeError;
	this->mTelemetry->noteFailure(m.window->addressHex(), QString::fromLatin1(reason));
	if ((disposition == PlacementDisposition::Denied || disposition == PlacementDisposition::Failed)
	    && !m.offscreen)
	{
		// The user's explicit tile keeps its slot even when Windows refuses it.
		if (m.override == Override::Tile) {
			m.accepted = frame;
			return;
		}
		this->autoFloatWindow(m);
		this->markWindow(m.window);
	}
}

void TilingManager::supersedePlacement(Managed& m) {
	if (m.verifying || m.snapping || m.settleSince != 0) {
		this->reportPlacement(m, PlacementDisposition::Superseded);
	}
	m.committedScreen = nullptr;
	m.verifying = false;
	const auto wasSnapping = std::exchange(m.snapping, false);
	m.snapInteractive = false;
	m.settleSince = 0;
	this->unverified.remove(m.window);
	if (wasSnapping) this->refreshSnapTimer();
}

bool TilingManager::placementAlive(Managed& m, quint32 nativeError) {
	if (m.disposition == PlacementDisposition::Vanished) return false;
	if (nativeError != ERROR_INVALID_WINDOW_HANDLE && IsWindow(m.window->hwnd())) return true;
	if (nativeError != 0 || m.verifying || m.snapping || m.settleSince != 0
	    || (m.disposition == PlacementDisposition::Idle && m.target.isValid())) {
		this->reportPlacement(m, PlacementDisposition::Vanished, {},
		                      nativeError != 0 ? nativeError : ERROR_INVALID_WINDOW_HANDLE);
	}
	return false;
}

bool TilingManager::placementAvailable(Managed& m, quint32 nativeError) {
	if (!this->placementAlive(m, nativeError)) return false;
	// WinEvents can still be in the tracker queue. Keep the slot, but do not
	// move or diagnose a window Windows already hid, minimized or app-cloaked.
	// A shell-cloaked window on another virtual desktop still owns its tile.
	if (!placementHidden(m.window->hwnd())) return true;
	// A close between the native checks can also look like a hide.
	if (this->placementAlive(m, nativeError)) {
		this->supersedePlacement(m);
		m.retryPlacementOnShow = true;
	}
	return false;
}

void TilingManager::reportPlacementError(Managed& m, const QRect& frame, quint32 nativeError) {
	if (!this->placementAvailable(m, nativeError)) return;
	auto disposition = nativeError == ERROR_ACCESS_DENIED ? PlacementDisposition::Denied
	                                                      : PlacementDisposition::Failed;
	this->reportPlacement(m, disposition, frame, nativeError);
}

void TilingManager::armDeadline() {
	auto next = std::numeric_limits<qint64>::max();
	for (auto& [window, m]: this->managed) {
		if (m.pendingTerminalAdmission && m.terminalAdmissionAt != 0) {
			next = qMin(next, m.terminalAdmissionAt);
		}
		if (!m.verifying) continue;
		if (!this->placementAlive(m)) continue;
		if (m.layout == nullptr || m.target.isNull() || window == this->dragging
		    || this->stateOf(m) != State::Tiled)
		{
			this->supersedePlacement(m);
			continue;
		}
		next = qMin(next, m.deadline);
	}

	if (next == std::numeric_limits<qint64>::max()) {
		this->deadlineTimer.stop();
		return;
	}

	auto remaining = next - tilingNow();
	remaining = qBound(qint64(0), remaining, qint64(DEADLINE_MS));
	this->deadlineTimer.start(static_cast<int>(remaining));
}

void TilingManager::restoreFloating(Managed& m) {
	auto* hwnd = m.window->hwnd();
	auto previous = m.preTiling;
	m.preTiling = QRect();

	auto parkedRaw = m.offscreen ? m.restore : QRect();
	if (m.offscreen) {
		forgetParked(hwnd);
		m.offscreen = false;
		m.restore = QRect();
	}

	Win32WindowOps ops;
	tiling::restoreTiledWindow(
	    ops,
	    reinterpret_cast<quintptr>(hwnd), // NOLINT(performance-no-int-to-ptr)
	    previous,
	    parkedRaw
	);
}

tiling::ScrollingLayout* TilingManager::scrollingOf(const Layout* layout) {
	if (layout == nullptr || layout->tree == nullptr) return nullptr;
	if (layout->tree->kind() != tiling::Kind::Scrolling) return nullptr;
	return static_cast<tiling::ScrollingLayout*>(layout->tree.get());
}

void TilingManager::prepareScrolling(Layout* layout) const {
	if (layout == nullptr || layout->tree == nullptr) return;
	this->prepareScrolling(*layout->tree, layout->screen);
}

void TilingManager::prepareScrolling(
    tiling::LayoutEngine& tree,
    QScreen* screen,
    const QHash<TrackedWindow*, State>* cachedStates
) const {
	if (tree.kind() != tiling::Kind::Scrolling || screen == nullptr) return;
	auto& scroll = static_cast<tiling::ScrollingLayout&>(tree);

	auto dpr = screen->devicePixelRatio();
	scroll.setGaps(toPhysical(this->mGapsIn, dpr), toPhysical(this->outerGap(tree, cachedStates), dpr));

	QList<QRect> others;
	for (auto* other: QGuiApplication::screens()) {
		if (other == screen) continue;
		auto rect = physicalMonitor(other);
		if (rect.isValid()) others.append(rect);
	}

	scroll.setMonitors(physicalMonitor(screen), others);
}

tiling::ScrollingLayout* TilingManager::scrollingFor(TrackedWindow* window, Layout** layout) {
	auto* m = this->tiledWindow(window);
	if (m == nullptr) return nullptr;
	auto* scroll = TilingManager::scrollingOf(m->layout);
	if (scroll == nullptr) return nullptr;

	*layout = m->layout;
	this->prepareScrolling(*layout);
	return scroll;
}

void TilingManager::settle(Layout* layout, TrackedWindow* origin, bool animate) {
	auto* scroll = TilingManager::scrollingOf(layout);
	if (scroll == nullptr) return;

	this->prepareScrolling(layout);
	auto rects = monitorRects(monitorForScreen(layout->screen));
	if (rects.valid) scroll->compute(rects.work);
	if (origin != nullptr) this->markLayoutInteractive(layout, animate);
	else this->markLayout(layout);

	auto* window = this->windowOf(scroll->active());
	if (window == nullptr) return;

	if (this->hasUnmanagedForeground()) return;

	// An idle refresh may focus an empty desktop, never replace an app.
	// An interactive command may change focus only from its original window.
	auto* current = this->focusedWindow();
	if (current != origin) return;
	if (current && this->classifyInteractive(current) != InteractiveTarget::Tiled) return;
	if (current == this->pendingScrollFocus.origin && window == this->pendingScrollFocus.target) return;
	this->pendingScrollFocus = {};
	if (window == current) return;
	if (this->classifyInteractive(window) != InteractiveTarget::Tiled) return;

	this->pendingScrollFocus = {current, window};
	if (!window->activate()) this->pendingScrollFocus = {};
}

bool TilingManager::focusIdleStrip() {
	if (this->tracker == nullptr || this->desktops == nullptr) return false;
	if (this->hasUnmanagedForeground()) return false;
	if (this->focusedWindow() != nullptr) return false;

	auto current = this->desktops->currentIndex();
	if (current < 0 || current >= this->desktops->count()) return false;

	auto point = POINT {};
	GetCursorPos(&point);
	auto* screen = this->tracker->screenFor(MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST));
	if (screen == nullptr) screen = focusedScreen();

	auto* layout = this->layoutAt(this->desktops->desktops().at(current).id, screen, false);
	auto* scroll = TilingManager::scrollingOf(layout);
	if (scroll == nullptr) return false;

	auto* window = this->windowOf(scroll->active());
	if (window == nullptr || this->classifyInteractive(window) != InteractiveTarget::Tiled) return false;

	qCDebug(logTiling) << "No window has the focus; focusing the strip's column" << window->addressHex();
	this->settle(layout);
	return true;
}

void TilingManager::refocus(Layout* layout) {
	if (!this->layoutAlive(layout)) return;

	auto current = this->desktops->currentIndex();
	if (current < 0 || current >= this->desktops->count()) return;
	if (!IsEqualGUID(this->desktops->desktops().at(current).id, layout->desktop)) return;

	if (this->hasUnmanagedForeground()) return;

	if (auto* active = this->focusedWindow()) {
		auto iter = this->managed.find(active);
		if (iter == this->managed.end() || iter->second.layout != layout
		    || this->stateOf(iter->second) != State::Tiled)
		{
			return;
		}
	}

	this->settle(layout);
}

void TilingManager::markOffscreen(Managed& m, bool offscreen, const QRect& restore) {
	auto* hwnd = m.window->hwnd();

	if (!offscreen) {
		if (!m.offscreen) return;
		m.offscreen = false;
		m.restore = QRect();
		forgetParked(hwnd);
		return;
	}

	auto raw = restore;
	QRect current;
	QRect frame;
	if (readFrame(hwnd, current, frame)) {
		raw = restore.adjusted(
		    current.left() - frame.left(),
		    current.top() - frame.top(),
		    rightOf(current) - rightOf(frame),
		    bottomOf(current) - bottomOf(frame)
		);
	}

	if (m.offscreen && raw == m.restore) return;
	m.offscreen = true;
	m.restore = raw;
	rememberParked(hwnd, raw);
}

void TilingManager::unpark(Managed& m) {
	if (!m.offscreen) return;

	auto* hwnd = m.window->hwnd();
	auto restore = m.restore;
	m.offscreen = false;
	m.restore = QRect();
	m.target = QRect();
	forgetParked(hwnd);

	if (restore.isNull() || !IsWindow(hwnd)) return;

	if (IsIconic(hwnd) || IsZoomed(hwnd)) restorePlacement(hwnd, onScreen(restore));
	else setRawRect(hwnd, onScreen(restore));
}

void TilingManager::unparkAll() {
	for (auto& [window, m]: this->managed) this->unpark(m);
}

void TilingManager::restoreForCrash() {
	auto atom = gParkAtom.load();

	for (auto& slot: gParkSlots) {
		auto* hwnd = slot.hwnd.exchange(nullptr);
		if (hwnd == nullptr || !IsWindow(hwnd) || IsIconic(hwnd)) continue;

		auto rect = unpackRect(slot.rect.load());
		setRawRect(hwnd, rect);

		if (atom != 0) RemovePropW(hwnd, atomName(atom));
	}
}

void TilingManager::rescueParked() {
	auto* owner = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\QuickshellTiling");
	if (owner != nullptr) {
		CloseHandle(owner);
		return;
	}

	auto atom = GlobalFindAtomW(L"QuickshellTilingParked");
	if (atom == 0) return;
	gParkAtom.store(atom);

	QList<HWND> windows;
	EnumWindows(
	    [](HWND hwnd, LPARAM param) -> BOOL {
		    reinterpret_cast<QList<HWND>*>(param)->append(hwnd); // NOLINT(performance-no-int-to-ptr)
		    return TRUE;
	    },
	    reinterpret_cast<LPARAM>(&windows)
	);

	auto rescued = 0;
	for (auto* hwnd: windows) {
		auto* value = GetPropW(hwnd, atomName(atom));
		if (value == nullptr) continue;

		RemovePropW(hwnd, atomName(atom));
		auto rect = onScreen(unpackRect(static_cast<quint64>(reinterpret_cast<quintptr>(value))));

		if (IsIconic(hwnd) || IsZoomed(hwnd)) {
			WINDOWPLACEMENT placement {};
			placement.length = sizeof(placement);
			if (!GetWindowPlacement(hwnd, &placement)) continue;
			auto normal = toQRect(placement.rcNormalPosition);
			normal.translate(placementOffset(hwnd, MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)));
			auto native = toRECT(normal);
			if (MonitorFromRect(&native, MONITOR_DEFAULTTONULL) != nullptr) continue;
			placement.rcNormalPosition = screenToPlacement(hwnd, rect);
			placement.flags |= WPF_ASYNCWINDOWPLACEMENT;
			SetWindowPlacement(hwnd, &placement);
			rescued++;
			continue;
		}

		if (MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL) != nullptr) continue;
		setRawRect(hwnd, rect);
		rescued++;
	}

	if (rescued > 0) {
		qCInfo(logTiling) << "Brought back" << rescued
		                  << "windows that a previous run left off screen.";
	}
}

void TilingManager::onScreensChanged() {
#ifndef QS_TILING_FAKE_DESKTOP
	QObject::connect(ScreenIdentityRegistry::instance(), &ScreenIdentityRegistry::screenChanged,
	                 this, &TilingManager::markAll, Qt::UniqueConnection);
#endif
	for (auto* screen: QGuiApplication::screens()) {
		QObject::disconnect(screen, nullptr, this, nullptr);
		auto relayoutAll = [this]() {
			for (auto& [key, layout]: this->layouts) this->markLayout(layout.get());
		};
		QObject::connect(screen, &QScreen::availableGeometryChanged, this, relayoutAll);
		QObject::connect(screen, &QScreen::geometryChanged, this, [this]() { this->markAll(); });
		QObject::connect(screen, &QScreen::logicalDotsPerInchChanged, this, [this]() { this->markAll(); });
	}

	this->markAll();
}

void TilingManager::onActiveWindowChanged() {
	this->pendingScrollFocus = {};
	auto* window = this->tracker->activeWindow();
	// Focus alone only changes which window is painted active. Repaint the
	// window that was focused and the one that is now; every other border is
	// already the inactive colour.
	if (this->borderRetryNeeded) {
		this->refreshBorderColours();
	} else if (DecorationManager::supported()) {
		const auto refresh = [this, window](TrackedWindow* target) {
			auto iter = this->managed.find(target);
			if (iter != this->managed.end()) this->refreshBorderColour(iter->second, window);
		};
		if (this->lastBorderFocused && this->lastBorderFocused != window) refresh(this->lastBorderFocused);
		if (window != nullptr) refresh(window);
		this->lastBorderFocused = window;
	}

	auto iter = this->managed.find(window);
	if (iter == this->managed.end()) return;

	auto& m = iter->second;
	m.focusStamp = ++this->focusCounter;
	if (m.waitingForConsoleFocus) {
		m.waitingForConsoleFocus = false;
		m.placeOn = cursorScreenForFocus();
		if (m.placeOn == nullptr) m.placeOn = focusedScreen();
		this->markWindow(window);
	}
	if (m.layout == nullptr) return;

	m.layout->lastFocused = window;

	if (auto* scroll = TilingManager::scrollingOf(m.layout)) {
		this->prepareScrolling(m.layout);
		if (scroll->activate(idOf(window))) this->markLayout(m.layout);
	}
}

void TilingManager::onRectChanged(TrackedWindow* window) {
	if (window == this->dragging) return;

	auto iter = this->managed.find(window);
	if (iter == this->managed.end()) return;

	const auto& m = iter->second;
	if (m.layout == nullptr || m.target.isNull()) return;

	if (m.edgeDragDeferred && this->edgeDragState.window != nullptr
	    && this->edgeDragState.layout == m.layout)
	{
		this->dirtyLayouts.insert(m.layout);
		this->motionLayouts.remove(m.layout);
		const auto rate = m.layout->screen != nullptr ? m.layout->screen->refreshRate() : 60.0;
		const auto delay = tiling::motion::edgeDragScheduleDelayMs(
		    tilingNow(), this->edgeDragState.lastSyncAt, tiling::motion::stepIntervalMs(rate)
		);
		this->scheduleInteractive(delay);
	}

	this->unverified.insert(window, m.placement);
	if (!this->verifyTimer.isActive()) this->verifyTimer.start();
}

void TilingManager::verify() {
	auto pending = std::move(this->unverified);
	this->unverified.clear();
	// Apply a queued layout change before interpreting its old observations.
	if (!this->dirtyLayouts.isEmpty() || !this->dirtyWindows.isEmpty()) this->sync();

	for (auto iterPending = pending.cbegin(); iterPending != pending.cend(); ++iterPending) {
		auto* window = iterPending.key();
		auto iter = this->managed.find(window);
		if (iter == this->managed.end() || window == this->dragging) continue;

		auto& m = iter->second;
		if (m.placement != iterPending.value()) continue;
		if (m.layout == nullptr || m.target.isNull()) continue;

		this->place(m, m.target);
	}
}

void TilingManager::giveUp(Managed& m, const QRect& frame) {
	if (!this->placementAvailable(m)) return;
	m.verifying = false;

	// A larger frame is judged by its origin, within the landing tolerance,
	// against where it was accepted after its overflow was moved, or its slot.
	auto anchor = m.accepted.isNull() ? m.target.topLeft() : m.accepted.topLeft();
	auto tolerance = qMax(EDGE_TOLERANCE, landingTolerance(m.window->hwnd()));
	auto outcome = tiling::classifyGiveUp({m.target, frame, m.offscreen, tolerance, anchor});
	auto disposition = PlacementDisposition::CorrectionLimit;
	switch (outcome.reason) {
	case tiling::FailureReason::MinSize: disposition = PlacementDisposition::SizeConstraint; break;
	case tiling::FailureReason::OffTarget: disposition = PlacementDisposition::OffTarget; break;
	case tiling::FailureReason::None:
		if (landed(m.window->hwnd(), frame, m.target)) {
			this->completePlacement(m, frame);
			return;
		}
		break;
	case tiling::FailureReason::CorrectionLimit:
	case tiling::FailureReason::Unresponsive: break;
	}
	const bool currentRequest = m.disposition == PlacementDisposition::Accepted
	    && m.requestStart.isValid() && frame != m.requestStart && !m.snapping
	    && !m.pendingIntermediateFrame.isValid() && !m.asyncInFlight;
	this->reportPlacement(m, disposition, frame);

	// The user's explicit tile wins over an automatic float.
	if (outcome.autoFloat && m.override != Override::Tile) {
		qCInfo(logTiling) << "Window" << m.window->addressHex() << "floats.";
		this->autoFloatWindow(m);
		this->markWindow(m.window);
		return;
	}

	m.accepted = frame;
	if (disposition != PlacementDisposition::SizeConstraint || m.overflowClamped
	    || m.layout == nullptr || m.layout->screen == nullptr)
	{
		return;
	}

	// Only a response to this placement can teach a minimum. A later resize
	// of accepted overflow is not another request. Each axis can schedule at
	// most one reflow per context, even if the application keeps growing.
	auto* hwnd = m.window->hwnd();
	if (currentRequest && !m.parked && !m.offscreen && m.window != this->dragging
	    && this->edgeDragState.layout != m.layout && !IsHungAppWindow(hwnd)
	    && this->stateOf(m) == State::Tiled && this->layoutAlive(m.layout)
	    && m.target == this->tileRect(m.layout, m.window)
	    && m.requestContext.matches(minimumContext(hwnd, m.layout->screen))
	    && (m.changedAt == 0 || tilingNow() - m.changedAt >= SETTLE_QUIET_MS)) {
		const auto before = m.minimumFrame;
		if (!before.width() && frame.width() > m.target.width() + tolerance)
			m.minimumFrame.setWidth(frame.width());
		if (!before.height() && frame.height() > m.target.height() + tolerance)
			m.minimumFrame.setHeight(frame.height());
		if (m.minimumFrame != before) {
			m.minimumSource = m.requestContext;
			this->markLayout(m.layout);
		}
	}

	// A window that keeps a larger frame stays anchored at its slot, as in
	// Hyprland, but is moved back inside the work area once per tile. One
	// larger than the work area starts at its leading edge and overflows past
	// the far one: an accepted platform limit (see tiling::fitOverflow).
	m.overflowClamped = true;
	auto rects = monitorRects(monitorForScreen(m.layout->screen));
	if (!rects.valid) return;
	auto fit = tiling::fitOverflow(frame, rects.work, bitmapScale(m.window->hwnd()).scale);
	if (fit == frame || setFrame(m.window->hwnd(), fit)) return;
	m.before = frame;
	m.accepted = fit;
}

void TilingManager::onDeadline() {
	auto now = tilingNow();
	for (const auto& [window, m]: this->managed) {
		if (m.pendingTerminalAdmission && m.terminalAdmissionAt != 0
		    && now >= m.terminalAdmissionAt)
		{
			this->dirtyWindows.insert(window);
		}
	}
	if (!this->dirtyLayouts.isEmpty() || !this->dirtyWindows.isEmpty()) this->sync();
	now = tilingNow();

	for (auto& [window, m]: this->managed) {
		if (!m.verifying || now < m.deadline) continue;
		if (!this->placementAvailable(m)) continue;
		if (m.layout == nullptr || m.target.isNull() || window == this->dragging
		    || this->stateOf(m) != State::Tiled)
		{
			this->supersedePlacement(m);
			continue;
		}
		auto* hwnd = window->hwnd();
		auto frame = currentFrame(hwnd);
		this->refreshAsyncState(m, frame, now);

		if (!this->hasUnappliedIntermediate(m, frame) && landed(hwnd, frame, m.target)) {
			this->completePlacement(m, frame);
			continue;
		}

		auto hung = IsHungAppWindow(hwnd);
		if (!hung && frame != m.before) {
			m.verifying = false;
			this->unverified.insert(window, m.placement);
			if (!this->verifyTimer.isActive()) this->verifyTimer.start();
			continue;
		}

		// Unchanged since the request but larger and already at the slot: it
		// cannot shrink. Unchanged anywhere else: it has not answered yet, and
		// must not be judged off target for the frame it had before tiling.
		auto bigger = frame.width() > m.target.width() + EDGE_TOLERANCE
		           || frame.height() > m.target.height() + EDGE_TOLERANCE;
		auto tolerance = qMax(EDGE_TOLERANCE, landingTolerance(hwnd));
		auto atSlot = qAbs(frame.left() - m.target.left()) <= tolerance
		           && qAbs(frame.top() - m.target.top()) <= tolerance;
		if (!hung && bigger && atSlot) {
			this->giveUp(m, frame);
			continue;
		}

		// Telemetry only: a busy or hung app keeps its slot, and place()
		// completes the placement if the queued move lands later.
		if (this->placementAvailable(m)) this->reportPlacement(m, PlacementDisposition::Deadline, frame);
	}

	this->armDeadline();
}

// The user's explicit float or tile is not touched: an explicit tile wins over
// an automatic float, which every caller checks first.
void TilingManager::autoFloatWindow(Managed& m) {
	m.autoFloat = true;
	m.autoFloatDesktop = m.layout != nullptr ? m.layout->desktop : GUID {};
	m.autoFloatScreen = m.layout != nullptr ? m.layout->screen : nullptr;
}

namespace {

// The physical rectangle `rect` as logical pixels local to `screen`.
QRectF screenLocal(const QRect& rect, QScreen* screen) {
	if (rect.isNull() || screen == nullptr) return {};
	auto origin = physicalMonitor(screen).topLeft();
	auto dpr = screen->devicePixelRatio();
	return {
	    (rect.x() - origin.x()) / dpr,
	    (rect.y() - origin.y()) / dpr,
	    rect.width() / dpr,
	    rect.height() / dpr
	};
}

qreal frameDpi(WindowTracker* tracker, const QRect& frame, QScreen* fallback) {
	auto native = toRECT(frame);
	auto* monitor = MonitorFromRect(&native, MONITOR_DEFAULTTONEAREST);
	auto* screen = tracker != nullptr ? tracker->screenFor(monitor) : nullptr;
	if (screen == nullptr) screen = fallback;
	if (screen == nullptr) screen = QGuiApplication::primaryScreen();
	return screen != nullptr ? screen->devicePixelRatio() : 1.0;
}

int resizeHitMargin(qreal dpi) { return qMax(6, qRound(8 * dpi)); }

bool nearLine(int value, int line, int margin) { return qAbs(value - line) <= margin; }

struct ResizeHit {
	bool left = false;
	bool right = false;
	bool top = false;
	bool bottom = false;

	[[nodiscard]] bool any() const { return this->left || this->right || this->top || this->bottom; }
};

// The visible DWM frame excludes the invisible resize border, so the hit area
// extends a little inside and outside the frame's edges.
ResizeHit resizeHitEdges(const QRect& frame, const QPoint& cursor, int margin) {
	auto insideX = cursor.x() >= frame.left() - margin && cursor.x() <= rightOf(frame) + margin;
	auto insideY = cursor.y() >= frame.top() - margin && cursor.y() <= bottomOf(frame) + margin;

	ResizeHit hit;
	hit.left = insideY && nearLine(cursor.x(), frame.left(), margin);
	hit.right = insideY && nearLine(cursor.x(), rightOf(frame), margin);
	hit.top = insideX && nearLine(cursor.y(), frame.top(), margin);
	hit.bottom = insideX && nearLine(cursor.y(), bottomOf(frame), margin);
	return hit;
}

struct AxisResize {
	bool any = false;
	bool minEdge = false;
	bool maxEdge = false;
};

// A border resize keeps exactly one edge of this axis in place. The moving
// edge either follows the cursor displacement or remains under the cursor.
AxisResize axisResizeEvidence(
    int startMin,
    int startMax,
    int currentMin,
    int currentMax,
    int cursorStart,
    int cursor,
    int margin
) {
	auto minMoved = qAbs(currentMin - startMin) > EDGE_TOLERANCE;
	auto maxMoved = qAbs(currentMax - startMax) > EDGE_TOLERANCE;
	if (minMoved == maxMoved) return {};

	auto movingDelta = minMoved ? currentMin - startMin : currentMax - startMax;
	auto movingEdge = minMoved ? currentMin : currentMax;
	auto tracks = qAbs(movingDelta - (cursor - cursorStart)) <= margin;
	auto atEdge = nearLine(cursor, movingEdge, margin);
	if (!tracks && !atEdge) return {};
	return {.any = true, .minEdge = minMoved, .maxEdge = maxMoved};
}

// Opposite edges moving the same way translate the window even when rounding
// changes its size by a pixel or two.
bool axisTranslationEvidence(int startMin, int startMax, int currentMin, int currentMax) {
	auto minDelta = currentMin - startMin;
	auto maxDelta = currentMax - startMax;
	if (qAbs(minDelta) <= EDGE_TOLERANCE || qAbs(maxDelta) <= EDGE_TOLERANCE) return false;
	return (minDelta > 0) == (maxDelta > 0);
}

} // namespace

QString TilingManager::dragMode() const {
	if (!this->drag.active) return {};
	switch (this->drag.plan.mode) {
	case DropMode::Home: return QStringLiteral("home");
	case DropMode::Swap: return QStringLiteral("swap");
	case DropMode::Insert: return QStringLiteral("insert");
	case DropMode::Move: return QStringLiteral("move");
	}
	return {};
}

QString TilingManager::dragScreen() const {
	return this->drag.active ? screenName(this->drag.plan.screen) : QString();
}

QRectF TilingManager::dragLanding() const {
	return this->drag.active ? screenLocal(this->drag.plan.landing, this->drag.plan.screen) : QRectF();
}

QRectF TilingManager::dragDisplaced() const {
	return this->drag.active ? screenLocal(this->drag.plan.displaced, this->drag.plan.screen) : QRectF();
}

// A title-bar drag and a Super drag drop by the same cursor rule. Super-drag
// already knows its operation; only the native loop needs geometry inference.
void TilingManager::onMoveSizeStarted(TrackedWindow* window, MoveSizeOperation operation) {
	auto iter = this->managed.find(window);
	if (iter == this->managed.end() || iter->second.layout == nullptr) return;

	auto state = this->stateOf(iter->second);
	if (state != State::Tiled && !(state == State::Suspended && window->maximized())) return;

	this->dragging = window;
	this->clearDrag();
	this->drag.kind = operation == MoveSizeOperation::Move   ? DragKind::Move
	               : operation == MoveSizeOperation::Resize ? DragKind::Resize
	                                                       : DragKind::Unknown;
	this->drag.zoomed = IsZoomed(window->hwnd()) != FALSE;
	this->drag.frame = currentFrame(window->hwnd());
	this->drag.cursor = cursorPos();
	this->drag.startDpi = frameDpi(this->tracker, this->drag.frame, window->screen());
	this->drag.threshold = QSize(GetSystemMetrics(SM_CXDRAG), GetSystemMetrics(SM_CYDRAG));
	// Native and Super drags own geometry until their end notification. The
	// end policy moves split edges for a resize or commits the drop plan for
	// a move. Do not correct towards the pre-drag tile while the user drags.
	this->supersedePlacement(iter->second);
	this->clearAsyncState(iter->second);
}

// Native move-size events do not say whether the user grabbed the caption or
// a border. Size changes are therefore only evidence, not a verdict: a DPI
// boundary can rescale every edge of a move, and Aero Snap can reshape one.
// Positive resize evidence is the grabbed edge moving while its opposite edge
// stays anchored. Starting inside the border hit area identifies that edge but
// is not itself a verdict. Caption movement, cursor-following translation and
// DPI-invariant logical size are the corresponding move evidence.
TilingManager::DragKind TilingManager::classifyNativeDrag(
    const Drag& drag, const QRect& frame, const QPoint& cursor, qreal currentDpi
) {
	if (frame == drag.frame) return DragKind::Unknown;
	if (drag.zoomed) return DragKind::Move;

	auto widthChanged = qAbs(frame.width() - drag.frame.width()) > EDGE_TOLERANCE;
	auto heightChanged = qAbs(frame.height() - drag.frame.height()) > EDGE_TOLERANCE;
	if (!widthChanged && !heightChanged) {
		auto horizontalTranslation = axisTranslationEvidence(
		    drag.frame.left(), rightOf(drag.frame), frame.left(), rightOf(frame)
		);
		auto verticalTranslation = axisTranslationEvidence(
		    drag.frame.top(), bottomOf(drag.frame), frame.top(), bottomOf(frame)
		);
		return horizontalTranslation || verticalTranslation ? DragKind::Move : DragKind::Unknown;
	}

	auto startDpi = drag.startDpi > 0.0 ? drag.startDpi : 1.0;
	currentDpi = currentDpi > 0.0 ? currentDpi : 1.0;
	auto startMargin = resizeHitMargin(startDpi);
	auto margin = resizeHitMargin(qMax(startDpi, currentDpi));
	auto hit = resizeHitEdges(drag.frame, drag.cursor, startMargin);
	auto captionStart = drag.frame.contains(drag.cursor) && !hit.any()
	                 && drag.cursor.y() < drag.frame.top() + qRound(32 * startDpi);

	AxisResize horizontalResize;
	if (widthChanged) {
		horizontalResize = axisResizeEvidence(
		    drag.frame.left(),
		    rightOf(drag.frame),
		    frame.left(),
		    rightOf(frame),
		    drag.cursor.x(),
		    cursor.x(),
		    margin
		);
	}
	AxisResize verticalResize;
	if (heightChanged) {
		verticalResize = axisResizeEvidence(
		    drag.frame.top(),
		    bottomOf(drag.frame),
		    frame.top(),
		    bottomOf(frame),
		    drag.cursor.y(),
		    cursor.y(),
		    margin
		);
	}
	auto anyResize = horizontalResize.any || verticalResize.any;
	auto grabbedResize = (hit.left && horizontalResize.minEdge)
	                  || (hit.right && horizontalResize.maxEdge)
	                  || (hit.top && verticalResize.minEdge)
	                  || (hit.bottom && verticalResize.maxEdge);
	auto resizeEvidence = hit.any() ? grabbedResize : anyResize;

	auto dpiChanged = qAbs(currentDpi - startDpi) > 0.01;
	auto logicalWidthDelta = qAbs(frame.width() / currentDpi - drag.frame.width() / startDpi);
	auto logicalHeightDelta = qAbs(frame.height() / currentDpi - drag.frame.height() / startDpi);
	auto dpiInvariantMove = dpiChanged && logicalWidthDelta <= 2.0 && logicalHeightDelta <= 2.0;

	auto cursorDelta = cursor - drag.cursor;
	auto cursorMoved = qAbs(cursorDelta.x()) >= drag.threshold.width()
	                || qAbs(cursorDelta.y()) >= drag.threshold.height();
	auto translated = qAbs(frame.left() - drag.frame.left()) > EDGE_TOLERANCE
	               || qAbs(frame.top() - drag.frame.top()) > EDGE_TOLERANCE;

	auto grabX = (drag.cursor.x() - drag.frame.left()) / startDpi;
	auto grabY = (drag.cursor.y() - drag.frame.top()) / startDpi;
	auto expectedLeft = cursor.x() - grabX * currentDpi;
	auto expectedTop = cursor.y() - grabY * currentDpi;
	auto followsCursor = qAbs(frame.left() - expectedLeft) <= margin
	                  && qAbs(frame.top() - expectedTop) <= margin;
	auto leftMoved = qAbs(frame.left() - drag.frame.left()) > EDGE_TOLERANCE;
	auto topMoved = qAbs(frame.top() - drag.frame.top()) > EDGE_TOLERANCE;
	auto rightMoved = qAbs(rightOf(frame) - rightOf(drag.frame)) > EDGE_TOLERANCE;
	auto bottomMoved = qAbs(bottomOf(frame) - bottomOf(drag.frame)) > EDGE_TOLERANCE;
	auto allEdgesMoved = leftMoved && topMoved && rightMoved && bottomMoved;
	auto cursorFollowingTranslation = followsCursor && allEdgesMoved;

	if (dpiInvariantMove || cursorFollowingTranslation) return DragKind::Move;
	if (resizeEvidence && !captionStart) return DragKind::Resize;
	if (captionStart && cursorMoved && translated) return DragKind::Move;
	if (resizeEvidence && !followsCursor) return DragKind::Resize;
	if (followsCursor || allEdgesMoved) return DragKind::Move;
	return DragKind::Unknown;
}

// Runs for every location change of the dragged window. Nothing here may
// allocate while the cursor stays inside the plan's zone.
void TilingManager::onDragMoved(TrackedWindow* window) {
	if (window != this->dragging || this->drag.kind == DragKind::Resize || this->drag.cancelled) return;

	auto cursor = cursorPos();
	if (this->drag.kind == DragKind::Unknown) {
		auto frame = currentFrame(window->hwnd());
		if (frame == this->drag.frame) return;
		auto dpi = frameDpi(this->tracker, frame, window->screen());
		this->drag.kind = classifyNativeDrag(this->drag, frame, cursor, dpi);
		if (this->drag.kind != DragKind::Move) return;
	}
	if (!this->drag.active) {
		auto moved = cursor - this->drag.cursor;
		if (qAbs(moved.x()) < this->drag.threshold.width()
		    && qAbs(moved.y()) < this->drag.threshold.height())
		{
			return;
		}
	} else if (this->drag.plan.zone.contains(cursor)) {
		return;
	}

	// A location event can arrive after the plan was invalidated without the
	// cursor having moved: it reports the dragged window, not motion. Only
	// real motion past the drag threshold lifts the invalidation, or the
	// replacement tile under the still cursor would become the drop target.
	if (this->drag.invalidated) {
		auto moved = cursor - this->drag.invalidatedAt;
		if (qAbs(moved.x()) < this->drag.threshold.width()
		    && qAbs(moved.y()) < this->drag.threshold.height())
		{
			return;
		}
		this->drag.invalidated = false;
	}

	auto iter = this->managed.find(window);
	if (iter == this->managed.end()) return;

	auto previous = this->drag.active ? &this->drag.plan : nullptr;
	this->showDrag(this->planDrop(iter->second, cursor, previous));
}

void TilingManager::invalidateDragTarget() {
	this->drag.invalidated = true;
	this->drag.invalidatedAt = cursorPos();
}

// Publishes a plan, emitting only when what it shows changed.
void TilingManager::showDrag(const DropPlan& plan) {
	const auto& old = this->drag.plan;
	auto same = this->drag.active && plan.sameDrop(old) && plan.landing == old.landing
	         && plan.displaced == old.displaced;
	this->drag.plan = plan;
	this->drag.shown = true;
	if (same) return;
	this->drag.active = true;
	emit this->dragChanged();
}

// Re-plans after a layout change at the cursor sample the shown plan came
// from. The drop may change only by the user's own movement: a plan whose
// target was invalidated, or that would now be another drop (another target,
// a swap turned insert or the other way round), is home.
void TilingManager::replanDrag() {
	auto iter = this->managed.find(this->dragging);
	if (iter == this->managed.end()) return;
	auto& m = iter->second;

	auto plan = this->homePlan(m);
	auto keep = !this->drag.invalidated && this->dropTargetValid(this->drag.plan);
	if (keep) {
		auto fresh = this->planDrop(m, this->drag.plan.cursor, &this->drag.plan);
		keep = fresh.sameDrop(this->drag.plan);
		if (keep) plan = fresh;
	}
	if (!keep) this->invalidateDragTarget();

	this->showDrag(plan);
}

// The planned target is still the same tiled window in the planned layout.
bool TilingManager::dropTargetValid(const DropPlan& plan) const {
	if (plan.target == nullptr) return true;
	auto iter = this->managed.find(plan.target);
	return iter != this->managed.end() && plan.layout != nullptr && iter->second.layout == plan.layout
	    && this->layoutAlive(plan.layout) && this->stateOf(iter->second) == State::Tiled;
}

TilingManager::DropPlan TilingManager::homePlan(const Managed& m) const {
	DropPlan plan;
	auto* from = m.layout;
	if (from == nullptr || from->screen == nullptr) return plan;
	plan.layout = from;
	plan.screen = from->screen;
	plan.zone = from->tree->box(idOf(m.window)).intersected(physicalMonitor(from->screen));
	return plan;
}

void TilingManager::cancelDrag(TrackedWindow* window) {
	if (window == nullptr || window != this->dragging) return;
	auto wasActive = this->drag.active;
	this->drag.cancelled = true;
	this->drag.active = false;
	this->drag.plan = DropPlan();
	if (wasActive) emit this->dragChanged();
}

void TilingManager::clearDrag() {
	auto wasActive = this->drag.active;
	this->drag = Drag();
	if (wasActive) emit this->dragChanged();
}

void TilingManager::onMoveSizeEnded(TrackedWindow* window) {
	if (window != this->dragging) return;
	this->dragging = nullptr;
	auto drag = this->drag;
	this->clearDrag();

	auto iter = this->managed.find(window);
	if (iter == this->managed.end()) return;
	auto& m = iter->second;

	auto* hwnd = window->hwnd();
	if (m.layout == nullptr || m.target.isNull() || IsIconic(hwnd) || IsZoomed(hwnd)) {
		this->markWindow(window);
		return;
	}

	auto frame = currentFrame(hwnd);
	const auto target = m.accepted.isNull() ? m.target : m.accepted;

	auto movedLeft = qAbs(frame.left() - target.left()) > EDGE_TOLERANCE;
	auto movedTop = qAbs(frame.top() - target.top()) > EDGE_TOLERANCE;
	auto movedRight = qAbs(rightOf(frame) - rightOf(target)) > EDGE_TOLERANCE;
	auto movedBottom = qAbs(bottomOf(frame) - bottomOf(target)) > EDGE_TOLERANCE;
	auto moved = int(movedLeft) + int(movedTop) + int(movedRight) + int(movedBottom);
	auto resized = qAbs(frame.width() - target.width()) > EDGE_TOLERANCE
	            || qAbs(frame.height() - target.height()) > EDGE_TOLERANCE;

	m.target = QRect();

	if (moved == 0 || drag.cancelled) {
		this->markLayoutInteractive(m.layout, false);
		return;
	}

	// A move follows its plan whatever Aero Snap did to the frame meanwhile.
	// Without location events (window contents not shown while dragging) the
	// kind can still be unknown; infer it once from the final frame and cursor,
	// then fall back to the geometry rule. A shown preview always wins over
	// late geometry so the release is the drop the user saw.
	auto releaseCursor = cursorPos();
	auto kind = drag.kind;
	if (kind == DragKind::Unknown) {
		auto dpi = frameDpi(this->tracker, frame, window->screen());
		kind = classifyNativeDrag(drag, frame, releaseCursor, dpi);
	}
	auto move = drag.active || kind == DragKind::Move
	         || (kind == DragKind::Unknown && (!resized || moved == 4));
	if (move) {
		// The release commits the drop the preview shows, re-planned from the
		// current tree at the cursor sample it was planned from: the end event
		// arrives late, and the cursor may have moved on with no new plan shown.
		// If that is no longer the same drop, or its target was invalidated, the
		// drop is home; it is never replaced here. A drag that never showed a
		// plan (no location events) plans once, at the release cursor.
		auto plan = this->homePlan(m);
		this->dropGeneration++;
		if (drag.active && !drag.invalidated && this->dropTargetValid(drag.plan)) {
			auto fresh = this->planDrop(m, drag.plan.cursor, &drag.plan);
			if (fresh.sameDrop(drag.plan)) plan = fresh;
		} else if (!drag.shown && !drag.invalidated) {
			plan = this->planDrop(m, releaseCursor, nullptr);
		}
		this->commitDrop(m, plan);
		return;
	}

	auto* layout = m.layout;
	auto in = toPhysical(this->mGapsIn, layout->screen->devicePixelRatio());
	auto id = idOf(window);

	if (movedLeft) layout->tree->moveEdge(id, Edge::Left, frame.left() - in);
	if (movedRight) layout->tree->moveEdge(id, Edge::Right, rightOf(frame) + in);
	if (movedTop) layout->tree->moveEdge(id, Edge::Top, frame.top() - in);
	if (movedBottom) layout->tree->moveEdge(id, Edge::Bottom, bottomOf(frame) + in);

	this->markLayoutInteractive(layout, false);
}

// The cursor decides, for a title-bar and a Super drag alike. Over another
// tile, its centre swaps the two and an edge band inserts on that side.
// Another monitor's empty area moves the window there; anywhere else on its
// own monitor (its own slot, a gap, the bar) is home.
TilingManager::DropPlan
TilingManager::planDrop(const Managed& m, const QPoint& cursor, const DropPlan* previous) const {
	auto plan = this->homePlan(m);
	auto* from = m.layout;
	plan.cursor = cursor;
	if (plan.screen == nullptr) return plan;

	auto self = idOf(m.window);
	auto point = POINT {cursor.x(), cursor.y()};
	auto* screen = this->tracker->screenFor(MonitorFromPoint(point, MONITOR_DEFAULTTONULL));
	auto inflate = [](const QRect& rect, int by) { return rect.adjusted(-by, -by, by, by); };
	auto hysteresisOn = [](QScreen* on) {
		return toPhysical(DROP_HYSTERESIS_DP, on->devicePixelRatio());
	};

	// Tiles are hit where they are drawn, the frame tileRect() gives them; the
	// gaps between them are home. Keep the previous target while the cursor
	// stays within its frame plus the hysteresis, so a tile boundary does not
	// flicker.
	Layout* layout = nullptr;
	TrackedWindow* target = nullptr;
	QRect box;
	if (previous != nullptr && previous->target != nullptr) {
		auto iter = this->managed.find(previous->target);
		if (iter != this->managed.end() && iter->second.layout != nullptr
		    && iter->second.layout->screen == screen && this->stateOf(iter->second) == State::Tiled
		    && this->layoutAlive(iter->second.layout))
		{
			auto frame = this->tileRect(iter->second.layout, previous->target);
			if (inflate(frame, hysteresisOn(screen)).contains(cursor)) {
				layout = iter->second.layout;
				target = previous->target;
				box = frame;
			}
		}
	}

	QList<QRect> nonTargetFrames;
	if (target == nullptr && screen != nullptr) {
		for (const auto& [key, candidate]: this->layouts) {
			if (candidate->screen != screen || !IsEqualGUID(candidate->desktop, from->desktop)
			    || !this->layoutAlive(candidate.get()))
			{
				continue;
			}

			const auto ids = candidate->tree->ids();
			QHash<TrackedWindow*, State> candidateStates;
			candidateStates.reserve(ids.size());
			for (auto id: ids) {
				if (auto* other = this->windowOf(id)) {
					candidateStates.insert(other, this->stateOf(this->managed.at(other)));
				}
			}
			const auto gaps = this->tileGaps(*candidate->tree, screen, &candidateStates);
			for (auto id: ids) {
				if (id == self) continue;
				auto* other = this->windowOf(id);
				if (other == nullptr || candidateStates.value(other, State::Out) != State::Tiled) continue;

				auto frame = tileRect(*candidate->tree, id, gaps);
				if (!frame.contains(cursor)) {
					nonTargetFrames.append(frame);
					continue;
				}
				layout = candidate.get();
				target = other;
				box = frame;
				break;
			}
			if (target != nullptr) break;
		}
	}

	if (target != nullptr) {
		auto dpr = screen->devicePixelRatio();
		auto h = toPhysical(DROP_HYSTERESIS_DP, dpr);
		plan.layout = layout;
		plan.target = target;
		plan.screen = screen;
		plan.zone = inflate(box, h).intersected(physicalMonitor(screen));

		const auto bands = tiling::insertBands(box, toPhysical(DROP_BAND_MIN_DP, dpr));
		const auto* kept = previous != nullptr && previous->target == target ? &previous->side : nullptr;
		plan.side = tiling::insertSide(box, cursor, bands, h, kept);

		// The cursor can go anywhere in the zone insertSide keeps: the band, or
		// the centre, widened by the hysteresis, short of the other bands. The
		// margins shrink on narrow tiles just as they do in the hit test.
		auto hx = tiling::bandInset(bands.across, h);
		auto hy = tiling::bandInset(bands.down, h);
		auto left = box.left();
		auto top = box.top();
		auto right = left + box.width() - 1;
		auto bottom = top + box.height() - 1;
		auto x0 = left + bands.across - hx;
		auto x1 = right - bands.across + hx;
		auto y0 = top + bands.down - hy;
		auto y1 = bottom - bands.down + hy;
		QRect zone(QPoint(x0, y0), QPoint(x1, y1));
		if (plan.side == Edge::Left) zone = QRect(QPoint(left - h, y0), QPoint(left + bands.across + hx - 1, y1));
		if (plan.side == Edge::Right) zone = QRect(QPoint(right - bands.across - hx + 1, y0), QPoint(right + h, y1));
		if (plan.side == Edge::Top) zone = QRect(QPoint(x0, top - h), QPoint(x1, top + bands.down + hy - 1));
		if (plan.side == Edge::Bottom) zone = QRect(QPoint(x0, bottom - bands.down - hy + 1), QPoint(x1, bottom + h));
		plan.zone &= zone;

		plan.mode = plan.side ? DropMode::Insert : DropMode::Swap;
	} else if (screen != nullptr && screen != from->screen) {
		plan.mode = DropMode::Move;
		plan.screen = screen;
		plan.layout = nullptr;
		for (const auto& [key, candidate]: this->layouts) {
			if (candidate->screen == screen && IsEqualGUID(candidate->desktop, from->desktop)) {
				plan.layout = candidate.get();
			}
		}
		// With no tile there, the whole monitor moves the window; otherwise cache
		// the obstacle-free region around the cursor on that monitor.
		if (plan.layout == nullptr || plan.layout->tree->isEmpty()) plan.zone = physicalMonitor(screen);
		else plan.zone = tiling::motion::safeGapZone(physicalMonitor(screen), cursor, nonTargetFrames);
	} else if (screen != nullptr) {
		const auto safe = tiling::motion::safeGapZone(physicalMonitor(screen), cursor, nonTargetFrames);
		if (!safe.isNull()) plan.zone = safe;
	}

	// A previous plan's frames are reused only for the same drop on the same
	// trees; any layout change since bumped the generation.
	plan.generation = this->dropGeneration;
	auto unchanged = previous != nullptr && previous->generation == plan.generation
	              && previous->sameDrop(plan) && previous->layout == plan.layout;
	if (unchanged) {
		plan.landing = previous->landing;
		plan.displaced = previous->displaced;
	} else {
		this->simulateDrop(m, plan);
	}

	return plan;
}

// Runs commitDrop()'s tree operations on copies and computes them as sync()
// does, so the preview is the frame the release places.
void TilingManager::simulateDrop(const Managed& m, DropPlan& plan) const {
	if (plan.mode == DropMode::Home || plan.screen == nullptr) return;

	using Id = tiling::LayoutEngine::Id;
	auto* from = m.layout;
	auto self = idOf(m.window);
	auto targetId = plan.target != nullptr ? idOf(plan.target) : Id(0);
	auto same = plan.layout == from;

	auto source = from->tree->clone();
	std::unique_ptr<tiling::LayoutEngine> destination;
	if (!same) {
		destination = plan.layout != nullptr ? plan.layout->tree->clone()
		                                     : tiling::LayoutEngine::create(this->layoutKind());
	}

	// Only dwindle publishes a displaced ghost, so only its trees need the
	// before/after frame comparison. Master and scrolling reflow; the landing
	// frame below is all the preview draws for them.
	auto& into = same ? *source : *destination;
	const auto dwindle = into.kind() == tiling::Kind::Dwindle;

	QHash<TrackedWindow*, State> states;
	auto cacheStates = [this, &states](const tiling::LayoutEngine& tree) {
		for (auto id: tree.ids()) {
			if (auto* window = this->windowOf(id); window != nullptr && !states.contains(window)) {
				states.insert(window, this->stateOf(this->managed.at(window)));
			}
		}
	};
	cacheStates(*source);
	if (destination != nullptr) cacheStates(*destination);

	// Each other tiled window's frame now, to tell which ones the drop moves.
	QHash<Id, QRect> before;
	auto record = [this, self, &before, &states](tiling::LayoutEngine& tree, QScreen* screen) {
		this->computeTree(tree, screen, &states);
		const auto gaps = this->tileGaps(tree, screen, &states);
		for (auto id: tree.ids()) {
			if (id != self) before.insert(id, tileRect(tree, id, gaps));
		}
	};
	if (dwindle) {
		record(*source, from->screen);
		if (destination != nullptr && plan.layout != nullptr) record(*destination, plan.screen);
	}
	// The first insertion on an empty monitor still needs its configured tree and work area.
	if (destination != nullptr && plan.layout == nullptr) {
		this->computeTree(*destination, plan.screen, &states);
	}

	if (plan.mode == DropMode::Swap) {
		if (same) {
			source->swap(self, targetId);
		} else {
			source->replace(self, targetId);
			destination->replace(targetId, self);
		}
	} else {
		// moveToLayout(): a move goes beside the layout's last focused window.
		source->remove(self);
		auto anchor = targetId;
		if (plan.mode == DropMode::Move) {
			auto* last = plan.layout != nullptr ? plan.layout->lastFocused : nullptr;
			anchor = last != nullptr && !into.isHidden(idOf(last)) ? idOf(last) : Id(0);
		}
		into.configure(this->options());
		into.insert(self, anchor, nullptr, plan.side);
		if (into.kind() == tiling::Kind::Scrolling) {
			this->prepareScrolling(into, plan.screen, &states);
			static_cast<tiling::ScrollingLayout&>(into).activate(self);
		}
	}

	this->computeTree(*source, from->screen, &states);
	if (destination != nullptr) this->computeTree(*destination, plan.screen, &states);
	const auto landingGaps = this->tileGaps(into, plan.screen, &states);
	plan.landing = tileRect(into, self, landingGaps);
	if (!dwindle) return;

	// The ghost: drawn only for dwindle swaps and inserts, when exactly one
	// other tile moves and it stays on this screen, since a partial picture of
	// a reflow would mislead. Master and scrolling reflow, so never there.
	auto moves = 0;
	QRect moved;
	QScreen* movedOn = nullptr;
	auto compare = [&](const tiling::LayoutEngine& tree, QScreen* screen) {
		const auto gaps = &tree == &into ? landingGaps : this->tileGaps(tree, screen, &states);
		for (auto id: tree.ids()) {
			auto* window = this->windowOf(id);
			if (id == self || window == nullptr) continue;
			if (states.value(window, State::Out) != State::Tiled) continue;
			auto rect = tileRect(tree, id, gaps);
			if (before.value(id) == rect) continue;
			moves++;
			moved = rect;
			movedOn = screen;
		}
	};
	compare(*source, from->screen);
	if (destination != nullptr) compare(*destination, plan.screen);
	if (moves == 1 && movedOn == plan.screen) plan.displaced = moved;
}

void TilingManager::commitDrop(Managed& m, const DropPlan& plan) {
	switch (plan.mode) {
	case DropMode::Swap:
		if (auto iter = this->managed.find(plan.target); iter != this->managed.end()) {
			this->swapWindows(m, iter->second, true);
			return;
		}
		break;
	case DropMode::Insert:
		if (plan.layout != nullptr && plan.target != nullptr) {
			this->moveToLayout(m, plan.layout, plan.target, plan.side, true);
			return;
		}
		break;
	case DropMode::Move:
		if (m.layout != nullptr) {
			this->moveToLayout(
			    m, this->layoutAt(m.layout->desktop, plan.screen, true), nullptr, std::nullopt, true
			);
			return;
		}
		break;
	case DropMode::Home: break;
	}

	this->markLayoutInteractive(m.layout, true);
}

TilingManager::ForegroundResolution TilingManager::resolveForeground(
    HWND hwnd,
    TrackedWindow* foreground,
    TrackedWindow* active,
    bool cloaked,
    bool desktopSurface,
    bool foregroundManaged,
    bool activeManaged
) {
	if (hwnd != nullptr && !cloaked) {
		if (foreground == nullptr) {
			return {
			    .focused = nullptr,
			    .unmanagedForeground = !desktopSurface,
			    .refreshNeeded = active != nullptr,
			};
		}
		return {
		    .focused = foreground,
		    .unmanagedForeground = !foregroundManaged,
		    .refreshNeeded = foreground != active,
		};
	}

	return {
	    .focused = active,
	    .unmanagedForeground = active != nullptr && !activeManaged,
	    .refreshNeeded = false,
	};
}

TilingManager::ForegroundResolution TilingManager::currentForeground() const {
	if (this->tracker == nullptr) return {};

	auto* active = this->tracker->activeWindow();
	auto* hwnd = GetForegroundWindow();
	auto* foreground = hwnd != nullptr ? this->tracker->windowFor(hwnd) : nullptr;
	const auto cloaked = hwnd != nullptr && foreground != active && isCloakedWindow(hwnd);
	const auto desktopSurface =
	    hwnd != nullptr && !cloaked && foreground == nullptr && isDesktopSurfaceClass(windowClass(hwnd));

	return TilingManager::resolveForeground(
	    hwnd,
	    foreground,
	    active,
	    cloaked,
	    desktopSurface,
	    foreground != nullptr && this->managed.contains(foreground),
	    active != nullptr && this->managed.contains(active)
	);
}

bool TilingManager::hasUnmanagedForeground() const {
	return this->currentForeground().unmanagedForeground;
}

TrackedWindow* TilingManager::focusedWindow() const {
	if (this->tracker == nullptr) return nullptr;

	auto* active = this->tracker->activeWindow();
	const auto resolved = this->currentForeground();
	if (resolved.refreshNeeded) {
		if (resolved.focused != nullptr) {
			qCInfo(logTiling) << "The foreground window" << resolved.focused->addressHex()
			                  << qs::windows::logId(resolved.focused->appId())
			                  << "is not the tracked active window"
			                  << (active == nullptr ? QStringLiteral("(none)") : active->addressHex())
			                  << "; tiling commands use the foreground one.";
		}
		this->tracker->refreshForeground();
	}
	return resolved.focused;
}

TilingManager::InteractiveTarget TilingManager::classifyInteractive(TrackedWindow* window) const {
	if (window == nullptr) {
		return this->hasUnmanagedForeground() ? InteractiveTarget::Protected : InteractiveTarget::None;
	}

	auto iter = this->managed.find(window);
	if (iter == this->managed.end()) return InteractiveTarget::Protected;

	const auto& m = iter->second;
	// A fullscreen transition can still have the old tile's exact frame.
	// Keep its layout slot, but don't use it for interactive commands.
	if (window->fullscreen()) return InteractiveTarget::Protected;
	auto state = this->stateOf(m);

	if (state == State::Tiled) {
		if (m.layout != nullptr) return InteractiveTarget::Tiled;
		auto* hwnd = window->hwnd();
		if (IsIconic(hwnd) || IsZoomed(hwnd)) {
			return InteractiveTarget::Protected;
		}
		return InteractiveTarget::EligibleFloating;
	}

	if (state == State::Suspended || state == State::Hidden) {
		return InteractiveTarget::Protected;
	}

	auto* hwnd = window->hwnd();
	if (window->desktop() < 0 || window->screen() == nullptr
	    || !QGuiApplication::screens().contains(window->screen()))
	{
		return InteractiveTarget::Protected;
	}
	if (m.elevationBlocked() || isOwnProcessWindow(hwnd)) return InteractiveTarget::Protected;

	auto facts = this->factsOf(m);
	if (this->outsideScope(m, facts) || this->scopeRules.matchesExcluded(facts)) {
		return InteractiveTarget::Protected;
	}

	if (window->hidden() || window->maximized()
	    || IsIconic(hwnd) || IsZoomed(hwnd)
	    || m.fullscreenSuspended || m.fullscreenRecoveryUntil > tilingNow()
	    || this->isBorderlessFullscreen(m, facts))
	{
		return InteractiveTarget::Protected;
	}

	return InteractiveTarget::EligibleFloating;
}

bool TilingManager::canToggleMaximize(TrackedWindow* window) const {
	auto iter = this->managed.find(window);
	if (iter == this->managed.end() || !window->isTrackedAndOwned()) return false;

	const auto& m = iter->second;
	auto* hwnd = window->hwnd();
	if (m.elevated || window->hidden() || window->fullscreen() || !IsWindowVisible(hwnd)
	    || IsIconic(hwnd) || isCloakedWindow(hwnd) || window->maximized() != (IsZoomed(hwnd) != FALSE)
	    || m.fullscreenSuspended || m.fullscreenRecoveryUntil > tilingNow())
	{
		return false;
	}

	auto* screen = window->screen();
	if (window->desktop() < 0 || !QGuiApplication::screens().contains(screen)) return false;
	auto facts = this->factsOf(m);
	// A saved layout's destination is not necessarily the monitor receiving
	// the native command. Check the window's current screen.
	if (m.restoreScreen) facts.screenName = screenName(screen);
	if (this->outsideScope(m, facts) || this->scopeRules.matchesExcluded(facts)) return false;
	if (!window->maximized()) return this->classifyInteractive(window) != InteractiveTarget::Protected;

	// Only this command may restore a suspended maximized window. It may have
	// no layout slot (floating or already maximized when tracking started).
	return !this->isBorderlessFullscreen(m, facts);
}

bool TilingManager::canFocusCandidate(TrackedWindow* window, bool floatingOnly) const {
	const auto target = this->classifyInteractive(window);
	if (target == InteractiveTarget::EligibleFloating) return true;
	if (floatingOnly || target != InteractiveTarget::Tiled) return false;

	auto iter = this->managed.find(window);
	if (iter == this->managed.end() || iter->second.layout == nullptr) return false;
	return !iter->second.layout->tree->isParked(idOf(window));
}

TilingManager::Managed* TilingManager::tiledWindow(TrackedWindow* window) {
	auto iter = this->managed.find(window);
	if (iter == this->managed.end()) return nullptr;

	auto& m = iter->second;
	if (m.layout == nullptr || this->classifyInteractive(window) != InteractiveTarget::Tiled) return nullptr;
	return &m;
}

TilingManager::Managed* TilingManager::tiledActive() {
	if (this->tracker == nullptr) return nullptr;
	return this->tiledWindow(this->focusedWindow());
}

TilingManager::Managed* TilingManager::neighbour(const Managed& from, Edge direction) {
	if (from.layout == nullptr) return nullptr;

	auto source = from.layout->tree->box(idOf(from.window));
	Managed* best = nullptr;
	auto bestDistance = std::numeric_limits<int>::max();

	for (auto& [key, layout]: this->layouts) {
		if (!IsEqualGUID(layout->desktop, from.layout->desktop) || !this->layoutAlive(layout.get())) {
			continue;
		}

		for (auto id: layout->tree->ids()) {
			auto* window = this->windowOf(id);
			if (window == nullptr || window == from.window) continue;

			auto& m = this->managed.at(window);
			if (layout->tree->isParked(id) || this->classifyInteractive(window) != InteractiveTarget::Tiled) continue;

			auto box = layout->tree->box(id);
			auto distance = 0;
			auto overlap = 0;

			switch (direction) {
			case Edge::Left:
				distance = source.left() - rightOf(box);
				overlap = qMin(bottomOf(source), bottomOf(box)) - qMax(source.top(), box.top());
				break;
			case Edge::Right:
				distance = box.left() - rightOf(source);
				overlap = qMin(bottomOf(source), bottomOf(box)) - qMax(source.top(), box.top());
				break;
			case Edge::Top:
				distance = source.top() - bottomOf(box);
				overlap = qMin(rightOf(source), rightOf(box)) - qMax(source.left(), box.left());
				break;
			case Edge::Bottom:
				distance = box.top() - bottomOf(source);
				overlap = qMin(rightOf(source), rightOf(box)) - qMax(source.left(), box.left());
				break;
			}

			if (distance < -EDGE_TOLERANCE || overlap <= 0) continue;

			if (best == nullptr || distance < bestDistance
			    || (distance == bestDistance && m.focusStamp > best->focusStamp))
			{
				best = &m;
				bestDistance = distance;
			}
		}
	}

	return best;
}

QScreen* TilingManager::screenInDirection(QScreen* from, Edge direction, QScreen* preferred) const {
	auto source = physicalMonitor(from);
	QScreen* best = nullptr;
	auto bestDistance = std::numeric_limits<int>::max();

	for (auto* screen: QGuiApplication::screens()) {
		if (screen == from) continue;
		auto rect = physicalMonitor(screen);
		auto distance = 0;
		auto overlap = 0;

		switch (direction) {
		case Edge::Left:
			distance = source.left() - rightOf(rect);
			overlap = qMin(bottomOf(source), bottomOf(rect)) - qMax(source.top(), rect.top());
			break;
		case Edge::Right:
			distance = rect.left() - rightOf(source);
			overlap = qMin(bottomOf(source), bottomOf(rect)) - qMax(source.top(), rect.top());
			break;
		case Edge::Top:
			distance = source.top() - bottomOf(rect);
			overlap = qMin(rightOf(source), rightOf(rect)) - qMax(source.left(), rect.left());
			break;
		case Edge::Bottom:
			distance = rect.top() - bottomOf(source);
			overlap = qMin(rightOf(source), rightOf(rect)) - qMax(source.left(), rect.left());
			break;
		}

		if (distance < 0 || overlap <= 0) continue;
		if (distance < bestDistance || (distance == bestDistance && screen == preferred)) {
			best = screen;
			bestDistance = distance;
		}
	}

	return best;
}

void TilingManager::updateCommittedScreen(Managed& m, Layout* layout, const Layout* from) {
	if (layout == nullptr) {
		m.committedScreen = nullptr;
		return;
	}

	if (from != nullptr && from->screen != layout->screen) {
		m.committedScreen = layout->screen;
	} else if (m.committedScreen != layout->screen) {
		m.committedScreen = nullptr;
	}
}

void TilingManager::swapWindows(Managed& a, Managed& b, bool interactive) {
	auto* layoutA = a.layout;
	auto* layoutB = b.layout;
	if (layoutA == nullptr || layoutB == nullptr) return;

	if (layoutA == layoutB) {
		layoutA->tree->swap(idOf(a.window), idOf(b.window));
	} else {
		layoutA->tree->replace(idOf(a.window), idOf(b.window));
		layoutB->tree->replace(idOf(b.window), idOf(a.window));
		a.layout = layoutB;
		b.layout = layoutA;
		this->updateCommittedScreen(a, layoutB, layoutA);
		this->updateCommittedScreen(b, layoutA, layoutB);
		if (layoutA->lastFocused == a.window) layoutA->lastFocused = b.window;
		if (layoutB->lastFocused == b.window) layoutB->lastFocused = a.window;
	}

	if (interactive) {
		this->markLayoutInteractive(layoutA, true);
		this->markLayoutInteractive(layoutB, true);
	} else {
		this->markLayout(layoutA);
		this->markLayout(layoutB);
	}
}

void TilingManager::moveToLayout(
    Managed& m, Layout* layout, TrackedWindow* target, std::optional<Edge> side, bool interactive
) {
	auto* from = m.layout;
	if (from == nullptr || layout == nullptr || (from == layout && !side)) return;

	from->tree->remove(idOf(m.window));
	if (from->lastFocused == m.window) from->lastFocused = nullptr;
	if (interactive) this->markLayoutInteractive(from, true);
	else this->markLayout(from);

	if (target == nullptr || !layout->tree->contains(idOf(target))) target = layout->lastFocused;
	if (target != nullptr && layout->tree->isHidden(idOf(target))) target = nullptr;
	layout->tree->configure(this->options());
	layout->tree->insert(idOf(m.window), target == nullptr ? 0 : idOf(target), nullptr, side);
	layout->lastFocused = m.window;
	m.layout = layout;
	this->updateCommittedScreen(m, layout, from);
	m.target = QRect();

	if (auto* scroll = TilingManager::scrollingOf(layout)) {
		this->prepareScrolling(layout);
		scroll->activate(idOf(m.window));
	}

	if (interactive) this->markLayoutInteractive(layout, true);
	else this->markLayout(layout);
}

bool TilingManager::focusDirection(Edge direction) {
	auto* m = this->tiledActive();
	if (m == nullptr) return this->focusIdleStrip();

	if (auto* scroll = TilingManager::scrollingOf(m->layout)) {
		this->prepareScrolling(m->layout);
		auto id = scroll->neighbor(idOf(m->window), direction, false);
		auto* nextWindow = this->windowOf(id);
		if (nextWindow != nullptr && nextWindow != m->window
		    && this->classifyInteractive(nextWindow) == InteractiveTarget::Tiled)
		{
			scroll->activate(id);
			this->settle(m->layout, m->window, true);
			return true;
		}
	}

	auto* next = this->neighbour(*m, direction);
	if (next == nullptr) return false;

	next->window->activate();
	return true;
}

bool TilingManager::moveDirection(Edge direction) {
	auto* m = this->tiledActive();
	if (m == nullptr) return false;

	if (auto* scroll = TilingManager::scrollingOf(m->layout)) {
		this->prepareScrolling(m->layout);
		if (scroll->moveWindow(idOf(m->window), direction)) {
			this->settle(m->layout, m->window, true);
		} else if (auto* screen = this->screenInDirection(m->layout->screen, direction);
		           screen != nullptr && this->canTileOnScreen(*m, screen))
		{
			this->moveToLayout(
			    *m, this->layoutAt(m->layout->desktop, screen, true), nullptr, std::nullopt, true
			);
		}
		return true;
	}

	auto* next = this->neighbour(*m, direction);

	if (next != nullptr && next->layout == m->layout) {
		this->swapWindows(*m, *next, true);
		return true;
	}

	// A distant tile must not bypass an empty or excluded monitor. Use its
	// alignment only to break ties between equally close screens.
	auto* preferred = next != nullptr ? next->layout->screen.data() : nullptr;
	auto* screen = this->screenInDirection(m->layout->screen, direction, preferred);
	if (!this->canTileOnScreen(*m, screen)) return true;

	auto* target = next != nullptr && screen == preferred ? next->window : nullptr;
	this->moveToLayout(
	    *m, this->layoutAt(m->layout->desktop, screen, true), target, std::nullopt, true
	);
	return true;
}

bool TilingManager::swapDirection(Edge direction) {
	auto* m = this->tiledActive();
	if (m == nullptr) return false;

	if (auto* scroll = TilingManager::scrollingOf(m->layout)) {
		this->prepareScrolling(m->layout);
		auto* other = this->windowOf(scroll->neighbor(idOf(m->window), direction, false));
		if (other != nullptr && other != m->window
		    && this->classifyInteractive(other) == InteractiveTarget::Tiled)
		{
			this->swapWindows(*m, this->managed.at(other), true);
			this->settle(m->layout, m->window, true);
			return true;
		}
	}

	if (auto* next = this->neighbour(*m, direction)) this->swapWindows(*m, *next, true);
	return true;
}

template <typename Fn>
bool TilingManager::runScrollingCommand(TrackedWindow* window, bool animate, Fn&& fn) {
	Layout* layout = nullptr;
	auto* scroll = this->scrollingFor(window, &layout);
	if (scroll == nullptr) return false;

	const auto before = ScrollingSnapshot::capture(*scroll);
	const auto& request = this->pendingScrollFocus;
	const bool pending = request.origin == window && request.target
	                    && scroll->active() == idOf(request.target);
	if (!pending && scroll->active() != idOf(window)) scroll->activate(idOf(window));

	fn(*scroll, *layout);

	const auto after = ScrollingSnapshot::capture(*scroll);
	if (after != before) this->settle(layout, window, animate);
	return true;
}

bool TilingManager::scrollColumns(TrackedWindow* window, qint32 delta) {
	return this->runScrollingCommand(window, true, [delta](tiling::ScrollingLayout& scroll, Layout&) {
		(void)scroll.scrollColumns(delta);
	});
}

bool TilingManager::scrollView(TrackedWindow* window, qint32 pixels) {
	// Do not rebase the strip for a stale command after another app took focus.
	if (!window || this->currentForeground().focused != window) return false;
	if (pixels == 0) {
		Layout* layout = nullptr;
		return this->scrollingFor(window, &layout) != nullptr;
	}
	return this->runScrollingCommand(
	    window,
	    false,
	    [pixels](tiling::ScrollingLayout& scroll, Layout& layout) {
		    if (layout.screen == nullptr) return;
		    (void)scroll.scrollBy(toPhysical(pixels, layout.screen->devicePixelRatio()));
	    }
	);
}

bool TilingManager::columnWidth(TrackedWindow* window, double value, bool relative) {
	return this->runScrollingCommand(
	    window,
	    false,
	    [window, value, relative](tiling::ScrollingLayout& scroll, Layout&) {
		    (void)scroll.setColumnWidth(idOf(window), value, relative);
	    }
	);
}

bool TilingManager::cycleColumnWidth(TrackedWindow* window, qint32 direction) {
	return this->runScrollingCommand(
	    window,
	    true,
	    [window, direction](tiling::ScrollingLayout& scroll, Layout&) {
		    (void)scroll.cycleWidth(idOf(window), direction);
	    }
	);
}

bool TilingManager::allColumnsWidth(TrackedWindow* window, double value) {
	return this->runScrollingCommand(window, false, [value](tiling::ScrollingLayout& scroll, Layout&) {
		(void)scroll.setAllWidths(value);
	});
}

bool TilingManager::fitColumns(TrackedWindow* window, tiling::FitMode mode) {
	return this->runScrollingCommand(
	    window,
	    true,
	    [window, mode](tiling::ScrollingLayout& scroll, Layout&) {
		    (void)scroll.fit(idOf(window), mode);
	    }
	);
}

bool TilingManager::focusColumn(TrackedWindow* window, Edge direction) {
	return this->runScrollingCommand(
	    window,
	    true,
	    [this, window, direction](tiling::ScrollingLayout& scroll, Layout&) {
		    auto id = scroll.neighbor(idOf(window), direction, true);
		    auto* target = this->windowOf(id);
		    if (target != nullptr && this->classifyInteractive(target) == InteractiveTarget::Tiled) {
			    (void)scroll.activate(id);
		    }
	    }
	);
}

bool TilingManager::moveIntoColumn(TrackedWindow* window, Edge direction) {
	return this->runScrollingCommand(
	    window,
	    true,
	    [window, direction](tiling::ScrollingLayout& scroll, Layout&) {
		    (void)scroll.moveInto(idOf(window), direction);
	    }
	);
}

bool TilingManager::swapColumn(TrackedWindow* window, Edge direction) {
	return this->runScrollingCommand(
	    window,
	    true,
	    [window, direction](tiling::ScrollingLayout& scroll, Layout&) {
		    (void)scroll.swapColumn(idOf(window), direction);
	    }
	);
}

bool TilingManager::promote(TrackedWindow* window) {
	return this->runScrollingCommand(window, true, [window](tiling::ScrollingLayout& scroll, Layout&) {
		(void)scroll.promote(idOf(window));
	});
}

bool TilingManager::centerColumn(TrackedWindow* window) {
	return this->runScrollingCommand(window, true, [window](tiling::ScrollingLayout& scroll, Layout&) {
		(void)scroll.center(idOf(window));
	});
}

bool TilingManager::toggleFit(TrackedWindow* window) {
	Layout* layout = nullptr;
	if (this->scrollingFor(window, &layout) == nullptr) return false;

	this->fitToggled = !this->fitToggled;
	this->markAll();
	this->scheduleInteractive(0);
	return true;
}

bool TilingManager::toggleFullWidth(TrackedWindow* window) {
	return this->runScrollingCommand(window, true, [window](tiling::ScrollingLayout& scroll, Layout&) {
		(void)scroll.toggleFullWidth(idOf(window));
	});
}

bool TilingManager::toggleSplit(TrackedWindow* window) {
	auto* m = this->tiledWindow(window);
	if (m == nullptr) return false;

	auto* layout = m->layout;
	if (layout->tree->toggleSplit(idOf(window))) this->markLayoutInteractive(layout, true);
	return true;
}

bool TilingManager::swapSplit(TrackedWindow* window) {
	auto* m = this->tiledWindow(window);
	if (m == nullptr) return false;

	auto* layout = m->layout;
	if (layout->tree->swapSplit(idOf(window))) this->markLayoutInteractive(layout, true);
	return true;
}

bool TilingManager::splitRatio(TrackedWindow* window, double value, bool exact) {
	auto* m = this->tiledWindow(window);
	if (m == nullptr) return false;

	auto* layout = m->layout;
	if (layout->tree->splitRatio(idOf(window), value, exact)) {
		this->markLayoutInteractive(layout, false);
	}
	return true;
}

bool TilingManager::masterRatio(TrackedWindow* window, double value, bool exact) {
	auto* m = this->tiledWindow(window);
	if (m == nullptr) return false;

	auto* layout = m->layout;
	if (layout->tree->kind() != tiling::Kind::Master) return false;
	if (layout->tree->splitRatio(idOf(window), value * 2.0, exact)) {
		this->markLayoutInteractive(layout, false);
	}
	return true;
}

bool TilingManager::swapWithMaster(TrackedWindow* window) {
	auto* m = this->tiledWindow(window);
	if (m == nullptr || m->layout->tree->kind() != tiling::Kind::Master) return false;

	const auto& engine = static_cast<const tiling::MasterLayout&>(*m->layout->tree);
	auto master = engine.master();
	auto* other = this->windowOf(master == idOf(window) ? engine.firstInStack() : master);
	if (other != nullptr && other != window && this->tiledWindow(other) != nullptr) {
		this->swapWindows(*m, this->managed.at(other), true);
	}
	return true;
}

bool TilingManager::focusMaster(TrackedWindow* window) {
	auto* m = this->tiledWindow(window);
	if (m == nullptr || m->layout->tree->kind() != tiling::Kind::Master) return false;

	const auto& engine = static_cast<const tiling::MasterLayout&>(*m->layout->tree);
	auto master = engine.master();
	auto* target = this->windowOf(master == idOf(window) ? engine.firstInStack() : master);
	if (target != nullptr && target != window && this->tiledWindow(target) != nullptr) {
		target->activate();
	}
	return true;
}

bool TilingManager::resizeTiled(TrackedWindow* window, qint32 dx, qint32 dy) {
	auto* m = this->tiledWindow(window);
	if (m == nullptr) return false;

	auto* layout = m->layout;
	auto dpr = layout->screen->devicePixelRatio();
	if (layout->tree->resize(idOf(window), toPhysical(dx, dpr), toPhysical(dy, dpr))) {
		this->markLayoutInteractive(layout, false);
	}

	return true;
}

bool TilingManager::setFloating(TrackedWindow* window, bool floating, bool toggle) {
	const auto result = this->setFloatingDetailed(window, floating, toggle);
	return result == FloatingChangeResult::Changed || result == FloatingChangeResult::Noop
	    || result == FloatingChangeResult::Deferred;
}

FloatingChangeResult
TilingManager::setFloatingDetailed(TrackedWindow* window, bool floating, bool toggle) {
	auto iter = this->managed.find(window);
	if (iter == this->managed.end()) return FloatingChangeResult::Failed;

	auto& m = iter->second;
	if (toggle) floating = m.layout != nullptr;

	if (!floating && m.elevationBlocked()) {
		qCInfo(logTiling) << "Window" << window->addressHex()
		                  << "belongs to a more privileged process and can't be tiled.";
		return FloatingChangeResult::Elevated;
	}

	if (!floating && this->outsideScope(m)) {
		qCInfo(logTiling) << "Window" << window->addressHex()
		                  << "is outside the configured tiling scope and can't be tiled.";
		return FloatingChangeResult::ScopeExcluded;
	}

	if (!floating && m.layout == nullptr
	    && (window->desktop() < 0 || this->desktops == nullptr
	        || window->desktop() >= this->desktops->count() || window->screen() == nullptr
	        || !QGuiApplication::screens().contains(window->screen())))
	{
		return FloatingChangeResult::Failed;
	}

	if (!toggle) {
		const auto overrideMatches = floating ? m.override == Override::Float
		                                      : m.override == Override::Tile;
		const auto stateMatches = floating ? m.layout == nullptr : m.layout != nullptr;
		if (overrideMatches && stateMatches) return FloatingChangeResult::Noop;
	}

	const auto wasTiled = m.layout != nullptr;
	m.override = floating ? Override::Float : Override::Tile;
	if (!floating) m.autoFloat = false;
	// A manual float or tile ends any automatic admission wait.
	m.pendingTerminalAdmission = false;
	m.terminalAdmissionAt = 0;

	this->markWindow(window);
	if (!floating && !wasTiled) {
		const auto state = this->stateOf(m);
		if (state == State::Out) return FloatingChangeResult::Failed;
		if (state == State::Hidden || state == State::Suspended) {
			return FloatingChangeResult::Deferred;
		}
	}
	this->scheduleInteractive(0);
	return FloatingChangeResult::Changed;
}

bool TilingManager::beginEdgeDrag(TrackedWindow* window, bool left, bool top) {
	this->edgeDragState = EdgeDrag();

	auto iter = this->managed.find(window);
	if (iter == this->managed.end() || iter->second.layout == nullptr) return false;

	auto& m = iter->second;
	if (this->stateOf(m) != State::Tiled) return false;

	auto* layout = m.layout;
	auto id = idOf(window);
	auto pick = [&](Edge preferred, Edge other) -> std::optional<Edge> {
		if (layout->tree->hasEdge(id, preferred)) return preferred;
		if (layout->tree->hasEdge(id, other)) return other;
		return std::nullopt;
	};

	auto& drag = this->edgeDragState;
	drag.window = window;
	drag.layout = layout;
	drag.box = layout->tree->box(id);
	drag.horizontal = left ? pick(Edge::Left, Edge::Right) : pick(Edge::Right, Edge::Left);
	drag.vertical = top ? pick(Edge::Top, Edge::Bottom) : pick(Edge::Bottom, Edge::Top);
	return true;
}

void TilingManager::edgeDrag(const QPoint& delta) {
	auto& drag = this->edgeDragState;
	if (drag.window == nullptr) return;

	auto iter = this->managed.find(drag.window);
	if (iter == this->managed.end() || iter->second.layout != drag.layout
	    || !this->layoutAlive(drag.layout))
	{
		drag = EdgeDrag();
		return;
	}

	auto edgeOf = [&drag](Edge edge) {
		switch (edge) {
		case Edge::Left: return drag.box.left();
		case Edge::Right: return rightOf(drag.box);
		case Edge::Top: return drag.box.top();
		case Edge::Bottom: return bottomOf(drag.box);
		}
		return 0;
	};

	auto& tree = *drag.layout->tree;
	auto id = idOf(drag.window);
	auto changed = false;

	if (drag.horizontal) {
		changed |= tree.moveEdge(id, *drag.horizontal, edgeOf(*drag.horizontal) + delta.x());
	}

	if (drag.vertical) {
		changed |= tree.moveEdge(id, *drag.vertical, edgeOf(*drag.vertical) + delta.y());
	}

	if (changed) {
		this->dropGeneration++;
		if (this->mEnabled && drag.layout != nullptr) {
			this->dirtyLayouts.insert(drag.layout);
			this->motionLayouts.remove(drag.layout);
			const auto rate = drag.layout->screen != nullptr ? drag.layout->screen->refreshRate() : 60.0;
			const auto interval = tiling::motion::stepIntervalMs(rate);
			const auto delay =
			    tiling::motion::edgeDragScheduleDelayMs(tilingNow(), drag.lastSyncAt, interval);
			this->scheduleInteractive(delay);
		}
	}
}

void TilingManager::endEdgeDrag() {
	auto* layout = this->edgeDragState.layout;
	this->edgeDragState = EdgeDrag();
	bool hadDeferred = false;
	if (layout != nullptr) {
		for (auto& [window, m]: this->managed) {
			if (m.layout == layout && m.edgeDragDeferred) {
				m.edgeDragDeferred = false;
				hadDeferred = true;
			}
		}
		if (hadDeferred && this->layoutAlive(layout)) {
			this->dirtyLayouts.insert(layout);
			this->motionLayouts.remove(layout);
		}
	}
	if (layout != nullptr
	    && (hadDeferred || !this->dirtyLayouts.isEmpty() || !this->dirtyWindows.isEmpty()))
	{
		this->scheduleInteractive(0);
	}
}

void TilingManager::resizeFloating(TrackedWindow* window, qint32 dx, qint32 dy, bool exact) {
	if (window == nullptr || window->screen() == nullptr) return;
	if (auto* tiling = TilingManager::active()) {
		if (tiling->classifyInteractive(window) != InteractiveTarget::EligibleFloating) return;
	}

	auto* hwnd = window->hwnd();
	if (window->hidden() || window->maximized() || window->fullscreen()
	    || IsIconic(hwnd) || IsZoomed(hwnd))
	{
		return;
	}

	auto rects = monitorRects(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST));
	auto frame = currentFrame(hwnd);
	if (rects.valid && fullscreen_geometry::coversOnly(frame, rects.monitor)) return;

	auto dpr = window->screen()->devicePixelRatio();
	auto width = toPhysical(dx, dpr);
	auto height = toPhysical(dy, dpr);
	if (!exact) {
		width += frame.width();
		height += frame.height();
	}

	setFrame(hwnd, QRect(frame.topLeft(), QSize(qMax(1, width), qMax(1, height))));
}

void TilingManager::center(TrackedWindow* window) {
	if (window == nullptr) return;
	if (auto* tiling = TilingManager::active()) {
		if (tiling->classifyInteractive(window) != InteractiveTarget::EligibleFloating) return;
	}

	auto* hwnd = window->hwnd();
	if (window->hidden() || window->maximized() || window->fullscreen()
	    || IsIconic(hwnd) || IsZoomed(hwnd))
	{
		return;
	}

	auto rects = monitorRects(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST));
	if (!rects.work.isValid()) return;

	auto frame = currentFrame(hwnd);
	if (rects.valid && fullscreen_geometry::coversOnly(frame, rects.monitor)) return;

	frame.moveTo(
	    rects.work.left() + (rects.work.width() - frame.width()) / 2,
	    rects.work.top() + (rects.work.height() - frame.height()) / 2
	);
	setFrame(hwnd, frame);
}

void TilingManager::moveFloating(TrackedWindow* window, Edge direction) const {
	if (this->classifyInteractive(window) != InteractiveTarget::EligibleFloating) return;
	if (window == nullptr || window->screen() == nullptr) return;

	auto* hwnd = window->hwnd();
	if (window->hidden() || window->maximized() || window->fullscreen()
	    || IsIconic(hwnd) || IsZoomed(hwnd))
	{
		return;
	}

	auto rects = monitorRects(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST));
	auto work = rects.work;
	if (!work.isValid()) return;

	auto frame = currentFrame(hwnd);
	if (rects.valid && fullscreen_geometry::coversOnly(frame, rects.monitor)) return;

	auto gap = toPhysical(this->mGapsOut, window->screen()->devicePixelRatio());
	work.adjust(gap, gap, -gap, -gap);

	switch (direction) {
	case Edge::Left: frame.moveLeft(work.left()); break;
	case Edge::Right: frame.moveRight(work.right()); break;
	case Edge::Top: frame.moveTop(work.top()); break;
	case Edge::Bottom: frame.moveBottom(work.bottom()); break;
	}

	setFrame(hwnd, frame);
}

Tiling::Tiling(QObject* parent): QObject(parent) {
	auto* manager = TilingManager::instance();
	QObject::connect(manager, &TilingManager::enabledChanged, this, &Tiling::enabledChanged);
	QObject::connect(manager, &TilingManager::gapsInChanged, this, &Tiling::gapsInChanged);
	QObject::connect(manager, &TilingManager::gapsOutChanged, this, &Tiling::gapsOutChanged);
	QObject::connect(
	    manager,
	    &TilingManager::singleWindowGapsOutChanged,
	    this,
	    &Tiling::singleWindowGapsOutChanged
	);
	QObject::connect(
	    manager,
	    &TilingManager::borderColoursChanged,
	    this,
	    &Tiling::borderColoursChanged
	);
	QObject::connect(
	    manager,
	    &TilingManager::activeBorderColourChanged,
	    this,
	    &Tiling::activeBorderColourChanged
	);
	QObject::connect(
	    manager,
	    &TilingManager::inactiveBorderColourChanged,
	    this,
	    &Tiling::inactiveBorderColourChanged
	);
	// clang-format off
	QObject::connect(manager, &TilingManager::preserveSplitChanged, this, &Tiling::preserveSplitChanged);
	// clang-format on
	QObject::connect(manager, &TilingManager::excludedChanged, this, &Tiling::excludedChanged);
	QObject::connect(manager, &TilingManager::includedChanged, this, &Tiling::includedChanged);
	QObject::connect(manager, &TilingManager::layoutChanged, this, &Tiling::layoutChanged);
	QObject::connect(manager, &TilingManager::smartSplitChanged, this, &Tiling::smartSplitChanged);
	QObject::connect(manager, &TilingManager::forceSplitChanged, this, &Tiling::forceSplitChanged);
	// clang-format off
	QObject::connect(manager, &TilingManager::defaultSplitRatioChanged, this, &Tiling::defaultSplitRatioChanged);
	QObject::connect(manager, &TilingManager::masterNewStatusChanged, this, &Tiling::masterNewStatusChanged);
	QObject::connect(manager, &TilingManager::masterNewOnTopChanged, this, &Tiling::masterNewOnTopChanged);
	QObject::connect(manager, &TilingManager::masterOrientationChanged, this, &Tiling::masterOrientationChanged);
	// clang-format on
	QObject::connect(manager, &TilingManager::masterFactorChanged, this, &Tiling::masterFactorChanged);
	// clang-format off
	QObject::connect(manager, &TilingManager::scrollingColumnWidthChanged, this, &Tiling::scrollingColumnWidthChanged);
	QObject::connect(manager, &TilingManager::scrollingCenterChanged, this, &Tiling::scrollingCenterChanged);
	// clang-format on
	QObject::connect(manager, &TilingManager::dragChanged, this, &Tiling::dragChanged);

	auto* telemetry = manager->telemetry();
	// clang-format off
	QObject::connect(telemetry, &tiling::TilingTelemetry::lastErrorChanged, this, &Tiling::lastErrorChanged);
	QObject::connect(telemetry, &tiling::TilingTelemetry::enableRefused, this, &Tiling::enableRefused);
	QObject::connect(telemetry, &tiling::TilingTelemetry::windowTilingFailed, this, &Tiling::windowTilingFailed);
	QObject::connect(telemetry, &tiling::TilingTelemetry::managedCountChanged, this, &Tiling::managedCountChanged);
	QObject::connect(telemetry, &tiling::TilingTelemetry::failedCountChanged, this, &Tiling::failedCountChanged);
	// clang-format on
}

void Tiling::relayout() { TilingManager::instance()->relayout(); }

bool Tiling::enabled() const { return TilingManager::instance()->enabled(); }
void Tiling::setEnabled(bool enabled) {
	// The first write claims this generation. A wrapper that never wrote does
	// not supersede the holder, so a reload into a mode that does not enable
	// still lets the outgoing generation's lease stop the session.
	if (this->mLease.generation() == 0) this->mLease.claim();
	TilingManager::instance()->setEnabled(enabled, this->mLease.generation());
}
Tiling::~Tiling() { this->mLease.release(); }
qint32 Tiling::gapsIn() const { return TilingManager::instance()->gapsIn(); }
void Tiling::setGapsIn(qint32 gaps) { TilingManager::instance()->setGapsIn(gaps); }
qint32 Tiling::gapsOut() const { return TilingManager::instance()->gapsOut(); }
void Tiling::setGapsOut(qint32 gaps) { TilingManager::instance()->setGapsOut(gaps); }
qint32 Tiling::singleWindowGapsOut() const {
	return TilingManager::instance()->singleWindowGapsOut();
}
void Tiling::setSingleWindowGapsOut(qint32 gaps) {
	TilingManager::instance()->setSingleWindowGapsOut(gaps);
}
bool Tiling::borderColours() const { return TilingManager::instance()->borderColours(); }
void Tiling::setBorderColours(bool enabled) {
	TilingManager::instance()->setBorderColours(enabled);
}
QColor Tiling::activeBorderColour() const {
	return TilingManager::instance()->activeBorderColour();
}
void Tiling::setActiveBorderColour(const QColor& colour) {
	TilingManager::instance()->setActiveBorderColour(colour);
}
QColor Tiling::inactiveBorderColour() const {
	return TilingManager::instance()->inactiveBorderColour();
}
void Tiling::setInactiveBorderColour(const QColor& colour) {
	TilingManager::instance()->setInactiveBorderColour(colour);
}
bool Tiling::preserveSplit() const { return TilingManager::instance()->preserveSplit(); }
void Tiling::setPreserveSplit(bool preserve) {
	TilingManager::instance()->setPreserveSplit(preserve);
}
QStringList Tiling::excluded() const { return TilingManager::instance()->excluded(); }
void Tiling::setExcluded(const QStringList& excluded) {
	TilingManager::instance()->setExcluded(excluded);
}
QStringList Tiling::included() const { return TilingManager::instance()->included(); }
void Tiling::setIncluded(const QStringList& included) {
	TilingManager::instance()->setIncluded(included);
}
qint32 Tiling::includedRuleCount() const {
	return TilingManager::instance()->includedRuleCount();
}
QString Tiling::lastError() const { return TilingManager::instance()->telemetry()->lastError(); }
qint32 Tiling::managedCount() const {
	return TilingManager::instance()->telemetry()->managedCount();
}
qint32 Tiling::failedCount() const {
	return TilingManager::instance()->telemetry()->failedCount();
}

QString Tiling::layout() const { return TilingManager::instance()->layout(); }
void Tiling::setLayout(const QString& layout) { TilingManager::instance()->setLayout(layout); }
bool Tiling::smartSplit() const { return TilingManager::instance()->smartSplit(); }
void Tiling::setSmartSplit(bool smart) { TilingManager::instance()->setSmartSplit(smart); }
qint32 Tiling::forceSplit() const { return TilingManager::instance()->forceSplit(); }
void Tiling::setForceSplit(qint32 force) { TilingManager::instance()->setForceSplit(force); }
double Tiling::defaultSplitRatio() const { return TilingManager::instance()->defaultSplitRatio(); }
void Tiling::setDefaultSplitRatio(double ratio) {
	TilingManager::instance()->setDefaultSplitRatio(ratio);
}
QString Tiling::masterNewStatus() const { return TilingManager::instance()->masterNewStatus(); }
void Tiling::setMasterNewStatus(const QString& status) {
	TilingManager::instance()->setMasterNewStatus(status);
}
bool Tiling::masterNewOnTop() const { return TilingManager::instance()->masterNewOnTop(); }
void Tiling::setMasterNewOnTop(bool onTop) { TilingManager::instance()->setMasterNewOnTop(onTop); }
QString Tiling::masterOrientation() const { return TilingManager::instance()->masterOrientation(); }
void Tiling::setMasterOrientation(const QString& orientation) {
	TilingManager::instance()->setMasterOrientation(orientation);
}
double Tiling::masterFactor() const { return TilingManager::instance()->masterFactor(); }
void Tiling::setMasterFactor(double factor) { TilingManager::instance()->setMasterFactor(factor); }
double Tiling::scrollingColumnWidth() const {
	return TilingManager::instance()->scrollingColumnWidth();
}
void Tiling::setScrollingColumnWidth(double width) {
	TilingManager::instance()->setScrollingColumnWidth(width);
}
QString Tiling::scrollingCenter() const { return TilingManager::instance()->scrollingCenter(); }
void Tiling::setScrollingCenter(const QString& center) {
	TilingManager::instance()->setScrollingCenter(center);
}
bool Tiling::dragActive() const { return TilingManager::instance()->dragActive(); }
QString Tiling::dragMode() const { return TilingManager::instance()->dragMode(); }
QString Tiling::dragScreen() const { return TilingManager::instance()->dragScreen(); }
QRectF Tiling::dragLanding() const { return TilingManager::instance()->dragLanding(); }
QRectF Tiling::dragDisplaced() const { return TilingManager::instance()->dragDisplaced(); }

} // namespace qs::windows
