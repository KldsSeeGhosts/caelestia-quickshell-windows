#pragma once

#include "native_desktop_accessor.hpp"
#include "virtual_desktops.hpp"

namespace qs::windows {

// QS_TEST-only access to the facade. Each fixture still owns its native fakes.
struct NativeDesktopFacadeTestHook {
	static void selectNative(VirtualDesktops& desktops) {
		desktops.nativeAccessor = true;
		desktops.testAvailability = DesktopAvailability::Disconnected;
	}
	static void observeSnapshots(VirtualDesktops& desktops) {
		desktops.bindNativeDesktopQueries();
	}
	static void observeDirect(VirtualDesktops& desktops) {
		initializeNativeDesktopQueries(&desktops, [&desktops] { desktops.applyNativeSnapshot(); });
	}
	static QVariantMap nativeCapability(VirtualDesktops& desktops) {
		const auto testMode = desktops.testMode;
		desktops.testMode = false;
		const auto capability = desktops.capability();
		desktops.testMode = testMode;
		return capability;
	}
	static bool pendingIsEmpty(const VirtualDesktops& desktops) {
		return !desktops.pendingSwitch && desktops.creationWaiters.isEmpty()
		    && !desktops.switchDeadline.isActive() && !desktops.creationTimer.isActive();
	}
	// Shorter intervals keep the production timer paths without the full wait.
	static void setObservationBudget(VirtualDesktops& desktops, int milliseconds) {
		desktops.switchDeadline.setInterval(milliseconds);
		desktops.creationTimer.setInterval(milliseconds);
	}
	static int call(VirtualDesktops& desktops, int (*operation)()) {
		return desktops.call(-1, operation);
	}
};

} // namespace qs::windows
