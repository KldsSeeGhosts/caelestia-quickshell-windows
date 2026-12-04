#pragma once

#include <functional>
#include <optional>

#include <qt_windows.h>
#include <shellapi.h>

#include <qrect.h>
#include <qtclasshelpermacros.h>
#include <qtypes.h>

namespace qs::windows {

struct AppBarOwner {
	HWND hwnd = nullptr;
	DWORD processId = 0;
	DWORD threadId = 0;
	bool operator==(const AppBarOwner&) const = default;
};

[[nodiscard]] AppBarOwner currentAppBarOwner();

class WinAppBar {
public:
	WinAppBar() = default;
	~WinAppBar() { this->remove(); }
	Q_DISABLE_COPY_MOVE(WinAppBar);

	static UINT callbackMessage();
	static UINT taskbarCreatedMessage();
	static void removeStale();

	// Whether this window is not a known shell surface and covers a monitor.
	// Cloaked, maximized and own-process windows never qualify; untitled and
	// tool-window fullscreen renderers do. Seeds each monitor's panel stack
	// at registration, before that monitor receives AppBar callbacks.
	[[nodiscard]] static bool windowCoversMonitor(HWND hwnd);

	[[nodiscard]] bool registered() const { return this->mRegistered; }
	[[nodiscard]] bool removePending() const { return this->mRemovePending; }
	[[nodiscard]] HWND hwnd() const { return this->mHwnd; }
	[[nodiscard]] QRect reservedRect() const { return this->mReserved; }

	QRect reserve(HWND hwnd, UINT edge, const QRect& monitor, qint32 size);

	void remove();

	void invalidate();
	void invalidatePosition();

	void adopt(WinAppBar& other);

	void notifyActivate();
	void notifyWindowPosChanged();

#ifdef QS_TEST
	using BoundedMessageHook = std::function<std::optional<UINT_PTR>(DWORD, APPBARDATA&)>;
	static void setBoundedMessageHookForTesting(BoundedMessageHook hook);
	[[nodiscard]] static const BoundedMessageHook& boundedMessageHookForTesting();
#endif

private:
	bool ensureRegistered(HWND hwnd);

	HWND mHwnd = nullptr;
	bool mRegistered = false;
	UINT mEdge = 0;
	QRect mReserved;
	QRect mMonitor;
	qint32 mSize = 0;
	bool mPositionValid = false;
	bool mRemovePending = false;
	AppBarOwner mOwner;
};

} // namespace qs::windows
