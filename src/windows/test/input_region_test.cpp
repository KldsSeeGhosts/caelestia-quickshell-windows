#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <thread>

#include <qguiapplication.h>
#include <qimage.h>
#include <qt_windows.h>
#include <qtest.h>

#include "input_mask.hpp"
#include "panel_window.hpp"
#include "qmlscreen.hpp"
#include "region.hpp"

namespace {

using namespace qs::windows;
constexpr auto WINDOW_CLASS = L"QuickshellInputRegionTest";
constexpr auto PROBE_PROPERTY = L"QuickshellInputRegionShowProbe";
// Match the translucent frameless surfaces used by the shell. Win32 does
// not treat WS_EX_TRANSPARENT alone as click-through on an opaque HWND.
const QColor FILL_COLOR(0, 128, 255, 128);

bool transparent(HWND hwnd) {
	return (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TRANSPARENT) != 0;
}

int regionKind(HWND hwnd) {
	auto* region = CreateRectRgn(0, 0, 0, 0);
	auto result = GetWindowRgn(hwnd, region);
	DeleteObject(region);
	return result;
}

struct ShowProbe {
	WNDPROC original = nullptr;
	POINT outside {};
	HWND hit = nullptr;
	bool sawShow = false;
	bool through = false;
};

LRESULT CALLBACK probeShow(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
	auto& probe = *static_cast<ShowProbe*>(GetPropW(hwnd, PROBE_PROPERTY));
	if (message == WM_WINDOWPOSCHANGED && !probe.sawShow
	    && (reinterpret_cast<const WINDOWPOS*>(lparam)->flags & SWP_SHOWWINDOW))
	{
		// Win32 has made the window visible, but Qt has not received the
		// show notification that triggers the first mask evaluation.
		probe.sawShow = IsWindowVisible(hwnd);
		probe.through = transparent(hwnd);
		probe.hit = WindowFromPoint(probe.outside);
	}
	return CallWindowProcW(probe.original, hwnd, message, wparam, lparam);
}

class InputRegionTest: public QObject {
	Q_OBJECT;

private slots:
	void initTestCase() {
		QCOMPARE(QGuiApplication::platformName(), QStringLiteral("windows"));
		WNDCLASSW cls {};
		cls.lpfnWndProc = DefWindowProcW;
		cls.hInstance = GetModuleHandleW(nullptr);
		cls.lpszClassName = WINDOW_CLASS;
		QVERIFY(RegisterClassW(&cls) != 0);
	}

	void init() {
		auto* screen = QGuiApplication::primaryScreen();
		QVERIFY(screen != nullptr);
		this->screen = std::make_unique<QuickshellScreenInfo>(nullptr, screen);
		this->mask = std::make_unique<PendingRegion>();
		this->mask->setProperty("x", 7);
		this->mask->setProperty("y", 8);
		this->mask->setProperty("width", 32);
		this->mask->setProperty("height", 32);
		auto* hole = new PendingRegion(this->mask.get());
		hole->setProperty("x", 14);
		hole->setProperty("y", 14);
		hole->setProperty("width", 4);
		hole->setProperty("height", 4);
		hole->mIntersection = Intersection::Subtract;
		auto regions = this->mask->regions();
		regions.append(&regions, hole);

		this->interface = std::make_unique<WinPanelInterface>();
		this->panel = static_cast<WinPanelWindow*>(this->interface->proxyWindow());
		this->panel->setExclusionMode(ExclusionMode::Ignore);
		this->panel->setLayer(PanelLayer::Overlay);
		this->panel->setScreen(this->screen.get());
		this->interface->setColor(FILL_COLOR);
		this->interface->setImplicitWidth(120);
		this->interface->setImplicitHeight(120);
		this->interface->setMask(this->mask.get());

		InputMaskTracker::instance()->setCursorForTesting({-99999, -99999});
		this->panel->createWindow();
		this->window = this->panel->backingWindow();
		QVERIFY(this->window != nullptr);
		this->overlay = reinterpret_cast<HWND>(this->window->winId());
		QVERIFY(this->overlay != nullptr && !IsWindowVisible(this->overlay));
		QVERIFY(GetWindowRect(this->overlay, &this->bounds));

		this->underlay = CreateWindowExW(
		    WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
		    WINDOW_CLASS,
		    L"",
		    WS_POPUP,
		    this->bounds.left,
		    this->bounds.top,
		    this->bounds.right - this->bounds.left,
		    this->bounds.bottom - this->bounds.top,
		    nullptr,
		    nullptr,
		    GetModuleHandleW(nullptr),
		    nullptr
		);
		QVERIFY(this->underlay != nullptr);
		ShowWindow(this->underlay, SW_SHOWNOACTIVATE);
	}

	void cleanup() {
		this->interface.reset();
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
		this->mask.reset();
		this->screen.reset();
		if (this->underlay != nullptr) DestroyWindow(this->underlay);
		this->underlay = nullptr;
	}

	void defaultMaskPassesThroughWithoutClippingDrawing() {
		QCOMPARE(this->interface->property("nativeInputMask").toBool(), false);
		QCOMPARE(regionKind(this->overlay), ERROR);

		const auto inside = this->pointAt(10, 10);
		const auto outside = this->pointAt(80, 80);
		// Once the first evaluation runs, this would make the panel receive
		// input. The pre-evaluation observation must still hit the underlay.
		InputMaskTracker::instance()->setCursorForTesting(inside);
		ShowProbe probe {.outside = outside};
		QVERIFY(SetPropW(this->overlay, PROBE_PROPERTY, &probe));
		probe.original = reinterpret_cast<WNDPROC>(
		    SetWindowLongPtrW(this->overlay, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&probeShow))
		);
		this->panel->setVisibleDirect(true);
		SetWindowLongPtrW(this->overlay, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(probe.original));
		RemovePropW(this->overlay, PROBE_PROPERTY);
		QVERIFY(probe.sawShow);
		QVERIFY(probe.through);
		QCOMPARE(probe.hit, this->underlay);
		QVERIFY(!transparent(this->overlay));
		// Qt's software renderer must present alpha pixels before a
		// layered window can receive input even with its input style clear.
		QTRY_COMPARE(WindowFromPoint(inside), this->overlay);
		// With the tracker set to an inside point, the nonzero-alpha pixel
		// outside the input mask is present on the HWND as well.
		QCOMPARE(WindowFromPoint(outside), this->overlay);

		InputMaskTracker::instance()->setCursorForTesting(outside);
		QVERIFY(transparent(this->overlay));
		QCOMPARE(WindowFromPoint(outside), this->underlay);
		QCOMPARE(regionKind(this->overlay), ERROR);

		const auto frame = this->window->grabWindow();
		QVERIFY(!frame.isNull());
		const auto pixel = frame.pixelColor(frame.width() * 2 / 3, frame.height() * 2 / 3);
		QCOMPARE(pixel.alpha(), FILL_COLOR.alpha());
		QCOMPARE(pixel, frame.pixelColor(frame.width() / 12, frame.height() / 12));
	}

	void nativeRegionRoutesWhileWindowThreadIsBlocked() {
		QVERIFY(this->interface->setProperty("nativeInputMask", true));
		this->panel->setVisibleDirect(true);
		QCOMPARE(regionKind(this->overlay), COMPLEXREGION);
		QVERIFY(!transparent(this->overlay));

		const auto inside = this->pointAt(10, 10);
		const auto hole = this->pointAt(15, 15);
		const auto outside = this->pointAt(80, 80);
		const POINT beforeEdge {this->pointAt(7, 10).x - 1, inside.y};
		QTRY_COMPARE(WindowFromPoint(inside), this->overlay);
		auto* desktop = GetThreadDesktop(GetCurrentThreadId());
		std::array<HWND, 5> hits {};
		bool attached = false;
		std::thread probe([&] {
			attached = SetThreadDesktop(desktop);
			if (!attached) return;
			// These are Win32 hit tests, not clicks. The owning thread
			// is blocked in join() and cannot process window messages.
			hits = {
			    WindowFromPoint(inside),
			    WindowFromPoint(hole),
			    WindowFromPoint(outside),
			    WindowFromPoint(beforeEdge),
			    WindowFromPoint(inside)
			};
		});
		probe.join();

		QVERIFY(attached);
		QCOMPARE(hits[0], this->overlay);
		QCOMPARE(hits[1], this->underlay);
		QCOMPARE(hits[2], this->underlay);
		QCOMPARE(hits[3], this->underlay);
		QCOMPARE(hits[4], this->overlay);
	}

	void nativeOptInCanBeRemovedAndEmptyMasksDoNotClip() {
		const auto outside = this->pointAt(80, 80);
		InputMaskTracker::instance()->setCursorForTesting(outside);
		QVERIFY(this->interface->setProperty("nativeInputMask", true));
		this->panel->setVisibleDirect(true);
		QCOMPARE(regionKind(this->overlay), COMPLEXREGION);

		PendingRegion empty;
		this->interface->setMask(&empty);
		QTRY_COMPARE(regionKind(this->overlay), ERROR);
		QVERIFY(transparent(this->overlay));
		QCOMPARE(WindowFromPoint(outside), this->underlay);

		this->interface->setMask(this->mask.get());
		QTRY_COMPARE(regionKind(this->overlay), COMPLEXREGION);
		QVERIFY(!transparent(this->overlay));

		QVERIFY(this->interface->setProperty("nativeInputMask", false));
		QCOMPARE(regionKind(this->overlay), ERROR);
		QVERIFY(transparent(this->overlay));
		QCOMPARE(WindowFromPoint(outside), this->underlay);
	}

private:
	POINT pointAt(int x, int y) const {
		auto scale = this->window->devicePixelRatio();
		return {
		    this->bounds.left + static_cast<LONG>(std::ceil(x * scale)),
		    this->bounds.top + static_cast<LONG>(std::ceil(y * scale))
		};
	}

	std::unique_ptr<QuickshellScreenInfo> screen;
	std::unique_ptr<PendingRegion> mask;
	std::unique_ptr<WinPanelInterface> interface;
	WinPanelWindow* panel = nullptr;
	QQuickWindow* window = nullptr;
	HWND underlay = nullptr;
	HWND overlay = nullptr;
	RECT bounds {};
};

} // namespace

int main(int argc, char** argv) {
	auto name = QStringLiteral("qs-input-region-%1").arg(GetCurrentProcessId()).toStdWString();
	auto* original = GetThreadDesktop(GetCurrentThreadId());
	auto* desktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
	if (desktop == nullptr || !SetThreadDesktop(desktop)) {
		std::fprintf(stderr, "Could not attach to private desktop: %lu\n", GetLastError());
		if (desktop != nullptr) CloseDesktop(desktop);
		return 2;
	}

	int result = 0;
	{
		QGuiApplication app(argc, argv);
		InputRegionTest test;
		result = QTest::qExec(&test, argc, argv);
	}
	SetThreadDesktop(original);
	CloseDesktop(desktop);
	return result;
}

#include "input_region_test.moc"
