# Elevated helper for Windows

`caelestia-elevated-helper.exe` builds and installs next to `qs.exe`. It does
not link Qt, launch processes, or write files or registry keys. It never
requests elevation and exits immediately if started with a Medium token.

## Phase 2 Shell integration

Import `Quickshell.Windows` and read:

- `Hotkeys.elevatedHelperSupported`: constant `true` for a backend with this
  API. It does not report whether the task is enrolled or the binary staged.
- `Hotkeys.elevatedHelperConnected`: `true` once the client has verified a
  same-user, same-session High-integrity process and the helper has installed
  its hook. It notifies through `elevatedHelperConnectionChanged`.

The backend never creates or starts the Scheduled Task. The opt-in task must
run the helper under the same interactive user with `RunLevel: Highest`.
**Only point the task at an administrator-protected installation path.** The
executable, containing directories and task action must not be writable or
replaceable by Medium-integrity users. Never enroll a task pointing into a
development checkout or user-writable staging directory. The helper takes no
arguments. It waits for the shell for up to 30 seconds and exits when its
authenticated shell disconnects. A restarted shell needs a fresh task run.

## Runtime behavior

The local pipe uses message boundaries plus a versioned, size-checked binary
frame. Its DACL grants only the account and Administrators the specific pipe
access they need. Both ends verify the process token before accepting a
handshake, and the helper checks the shell's initial message token under
identification-only impersonation. The helper also checks that the client
process image is the `qs.exe` beside it. The pipe name is not a secret.

The helper uses the active binding map, including registered hotkeys and
`nativeSuperTap`. The helper refuses reserved OS chords and requires Ctrl,
Alt or Super for combos other than F13 through F24 and media/volume keys.
Only configured hotkey IDs and phases cross the pipe. A
Medium or unknown foreground goes through the existing Windows hook chain.
The client never replays placement requests on a replacement connection.

Placement requests carry a window handle, its PID, an on-screen physical
rectangle, and a bounded geometry/show policy. The helper fixes the Win32
flags so a request cannot change activation or z-order. It revalidates the
target and refuses foreign, shell, critical, hidden, child and cloaked
windows. Only measured frame borders may extend past the virtual screen.

## Implementation progress

- Built the standalone helper with clang-cl 20.1.8 and VS 2022 14.44.
- Wired authenticated hotkey routing, tiling and QML status into the Windows backend.
- Passed all nine focused CTests and all 71 portable CTests with offscreen Qt.
- Confirmed `cmake --install` puts the helper beside `qs.exe`, its PE imports
  contain only Windows DLLs, and a Medium-integrity launch exits with 740
  (`ERROR_ELEVATION_REQUIRED`). No Scheduled Task was enrolled for validation.
- Round 2 enforces the shared reserved-chord policy in the helper's decoder
  and checks the shell's image path before accepting a session.
- The connected relay only takes over Hold presses for a known blocked
  foreground. The Medium hook still posts holds when foreground integrity is
  unknown or a bypassed Super press blocks normal chord handling.
- The Medium hook sees the relay as connected only after the client accepts
  a `Ready` message for the initial snapshot.
- The native fixture exercises a real Medium window refusal and disconnect
  cleanup for both a queued and an in-flight placement.
- Rebuilt the helper, changed shell objects, and all Windows fixtures with
  VS 2022 14.44, clang-cl 20.1.8, and Qt 6.11.3. All 9 focused CTests and
  all 71 portable CTests passed with offscreen Qt and software rendering.
