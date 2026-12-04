# Stale Windows key recovery

- Reproduced the failure path from the Dec 4 log on backend pin `73376478`.
  At 11:49:18.834 the panel saw a Win-up without a hook callback. Five
  Super drags started before the keyboard hook re-armed at 11:49:31.814.
  The panel guard did not invalidate the hook's Win state. A swallowed Win
  down is invisible to `GetAsyncKeyState`, so a missed release can leave the
  keyboard and mouse hooks using an old hold.
- The watchdog detects missing callbacks, not the reason Windows stopped
  delivering them. The 141 ms line measures arrival age, not callback time.
- Panel and watchdog gap evidence now invalidates an old Win hold before
  either hook can use it again. The keyboard thread samples native state
  without claiming an unobserved down. The mouse hook ends an interrupted drag
  and treats a new physical press as the end of any old swallowed sequence.
- The hook no longer waits on routing snapshot publication or posts a Qt
  event for late-input reporting. Cross-window placement, DWM inspection and
  process queries for Super drag remain on workers. The optional elevated
  helper reads Win through `GetAsyncKeyState`; `nativeSuperTap` only disables
  its Win tap binding. The log does not show the relay connected.
- Built the backend and fixtures with the `caelestia-dev` toolchain. All
  70 portable CTest suites passed offscreen, including both keyboard hook
  configurations. Six unrelated cases skipped inside passing suites.
  No live shell, system input or desktop hook was used for validation.
