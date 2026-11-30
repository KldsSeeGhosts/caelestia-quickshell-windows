# Backend reduction, wave 2

- Base: `1b2778c334966fafdd4f59dc4898283366e91a10`.
- Baseline Windows configure, with `BUILD_TESTING=ON` and `CRASH_HANDLER=ON`, registered 89 CTests, 71 portable.
- Removed the upstream Wayland, X11, D-Bus, Bluetooth, networking, crash handler and Linux services. Retained all Windows compatibility directories.
