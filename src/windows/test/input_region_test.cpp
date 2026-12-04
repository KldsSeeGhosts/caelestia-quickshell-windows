#include <array>
#include <cstdio>
#include <thread>

#include <qcoreapplication.h>
#include <qt_windows.h>
#include <qtest.h>

#include "../panel_geometry.hpp"
#include "../panel_input_region.hpp"

namespace {

using namespace qs::windows;
constexpr auto WINDOW_CLASS = L"QuickshellInputRegionTest";
constexpr RECT WINDOW_BOUNDS {40, 40, 160, 160};
constexpr POINT INSIDE {55, 55};
constexpr POINT HOLE {64, 64};
constexpr POINT OUTSIDE {120, 120};
constexpr POINT JUST_BEFORE_SCALED_EDGE {50, 55};

HWND createWindow() {
	return CreateWindowExW(
	    WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
	    WINDOW_CLASS,
	    L"",
	    WS_POPUP,
	    WINDOW_BOUNDS.left,
	    WINDOW_BOUNDS.top,
	    WINDOW_BOUNDS.right - WINDOW_BOUNDS.left,
	    WINDOW_BOUNDS.bottom - WINDOW_BOUNDS.top,
	    nullptr,
	    nullptr,
	    GetModuleHandleW(nullptr),
	    nullptr
	);
}

QRegion partialMask() {
	return toPhysicalRegion(QRegion(7, 8, 32, 32) - QRegion(14, 14, 4, 4), 1.5, RegionEdges::HitTest);
}

class InputRegionTest: public QObject {
	Q_OBJECT;

private slots:
	void initTestCase() {
		WNDCLASSW cls {};
		cls.lpfnWndProc = DefWindowProcW;
		cls.hInstance = GetModuleHandleW(nullptr);
		cls.lpszClassName = WINDOW_CLASS;
		QVERIFY(RegisterClassW(&cls) != 0);
	}

	void init() {
		this->underlay = createWindow();
		this->overlay = createWindow();
		QVERIFY(this->underlay != nullptr && this->overlay != nullptr);
		ShowWindow(this->underlay, SW_SHOWNOACTIVATE);
	}

	void cleanup() {
		if (this->overlay != nullptr) DestroyWindow(this->overlay);
		if (this->underlay != nullptr) DestroyWindow(this->underlay);
	}

	void firstShowAlreadyPassesThrough() {
		PanelInputRegion mask;
		QVERIFY(mask.apply(this->overlay, partialMask(), false));
		ShowWindow(this->overlay, SW_SHOWNOACTIVATE);

		// No mask evaluation, mouse hook or Qt event loop has run since show.
		QCOMPARE(WindowFromPoint(INSIDE), this->overlay);
		QCOMPARE(WindowFromPoint(HOLE), this->underlay);
		QCOMPARE(WindowFromPoint(OUTSIDE), this->underlay);
		QCOMPARE(WindowFromPoint(JUST_BEFORE_SCALED_EDGE), this->underlay);

		// Negative control: without a mask, the overlay owns the same points.
		QVERIFY(mask.apply(this->overlay, std::nullopt, false));
		QCOMPARE(WindowFromPoint(HOLE), this->overlay);
		QCOMPARE(WindowFromPoint(OUTSIDE), this->overlay);
	}

	void routesWhileWindowThreadIsBlocked() {
		PanelInputRegion mask;
		QVERIFY(mask.apply(this->overlay, partialMask(), false));
		ShowWindow(this->overlay, SW_SHOWNOACTIVATE);

		auto* desktop = GetThreadDesktop(GetCurrentThreadId());
		std::array<HWND, 4> hits {};
		bool attached = false;
		std::thread probe([&] {
			attached = SetThreadDesktop(desktop);
			if (!attached) return;
			// These are Win32 hit tests, not synthetic input. The calling
			// thread has no windows and the window owner cannot pump messages.
			hits = {
			    WindowFromPoint(INSIDE),
			    WindowFromPoint(HOLE),
			    WindowFromPoint(OUTSIDE),
			    WindowFromPoint(INSIDE)
			};
		});
		probe.join();

		QVERIFY(attached);
		QCOMPARE(hits[0], this->overlay);
		QCOMPARE(hits[1], this->underlay);
		QCOMPARE(hits[2], this->underlay);
		QCOMPARE(hits[3], this->overlay);
	}

	void restoresInteractiveRegionAfterWholeWindowPassthrough() {
		PanelInputRegion mask;
		QVERIFY(mask.apply(this->overlay, partialMask(), false));
		ShowWindow(this->overlay, SW_SHOWNOACTIVATE);

		QVERIFY(mask.apply(this->overlay, std::nullopt, true));
		QVERIFY((GetWindowLongPtrW(this->overlay, GWL_EXSTYLE) & WS_EX_TRANSPARENT) != 0);

		// Check that a closing or visual-only panel can still draw its entire
		// surface rather than disappearing behind an empty drawing region.
		auto* native = CreateRectRgn(0, 0, 0, 0);
		QVERIFY(native != nullptr);
		auto rc = GetWindowRgn(this->overlay, native);
		DeleteObject(native);
		QCOMPARE(rc, ERROR);

		QVERIFY(mask.apply(this->overlay, partialMask(), false));
		QVERIFY((GetWindowLongPtrW(this->overlay, GWL_EXSTYLE) & WS_EX_TRANSPARENT) == 0);
		QCOMPARE(WindowFromPoint(INSIDE), this->overlay);
		QCOMPARE(WindowFromPoint(OUTSIDE), this->underlay);
	}

private:
	HWND underlay = nullptr;
	HWND overlay = nullptr;
};

} // namespace

int main(int argc, char** argv) {
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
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
		QCoreApplication app(argc, argv);
		InputRegionTest test;
		result = QTest::qExec(&test, argc, argv);
	}
	SetThreadDesktop(original);
	CloseDesktop(desktop);
	return result;
}

#include "input_region_test.moc"
