# Stale Windows key recovery

- Reproduced the failure path from the Dec 4 log on backend pin `73376478`.
  At 11:49:18.834 the panel saw a Win-up without a hook callback. Five
  Super drags started before the keyboard hook re-armed at 11:49:31.814.
  The panel guard did not invalidate the hook's Win state. A swallowed Win
  down is invisible to `GetAsyncKeyState`, so a missed release can leave the
  keyboard and mouse hooks using an old hold.
- The watchdog detects missing callbacks, not the reason Windows stopped
  delivering them. The 141 ms line measures arrival age, not callback time.
