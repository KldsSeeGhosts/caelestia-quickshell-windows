# Agent guidelines

These rules apply to every coding agent in this repository, the Windows
Quickshell backend for
[caelestia-windows](https://github.com/KldsSeeGhosts/caelestia-windows).
Read [CONTRIBUTING.md](CONTRIBUTING.md) for contribution rules,
[BUILD.md](BUILD.md) for build commands and [HACKING.md](HACKING.md) for style.

## Tests

- Build the affected targets, then run the `portable` CTest tier once. Always
  pass `-L '^portable$'`, as shown in
  [BUILD.md](BUILD.md#public-windows-regression-tests).
- Never run unfiltered CTest on a personal desktop. The `native`, `desktop`,
  `gpu` and `machine` tiers must be chosen deliberately. `desktop` also needs the
  shell stopped, so get the owner's agreement first. See
  [the fixture guide](src/windows/test/README.md).
- Add a focused fixture for a behavior fix when one can reproduce it. Don't
  re-run passing tests or benchmark unless the change is about performance.
- Report the revision tested, skipped cases and anything not verified.

## Merge order

Backend changes merge here first. The shell repository then moves its
`windows/deps/quickshell` gitlink and `windows/sources.lock.json` together, to a
commit already on this repository's `main`. Mark dependent work as a draft.

## Reviews and scope

- Verify each finding before acting on it. These block a merge: data loss,
  crashes or hangs, security or privacy leaks, and anything broken in normal
  use. List theoretical or cosmetic findings as follow-ups.
- Logs must never contain monitor names or keys, window contents or account
  data. Use the existing `logId()` helper for identifiers.
- Do what was asked. List other work worth doing at the end and leave it alone.
