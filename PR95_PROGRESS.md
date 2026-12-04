# PR #95 progress

- Started from PR #95 head `56a7f0c`. Its branch is already checked out in another worktree, so this worktree uses a local branch at the same commit and will push explicitly to the PR branch.
- PR #96 merged as `c4e09c0`. Restore the existing mask tracker before integrating that commit so its late-input reporting needs no changes.
- Keep the existing desktop-child clip. Make the top-level drawing clip an explicit Windows panel property. Verify both routes on an unswitched private desktop.
- Integrated `c4e09c0` without a conflict. Routed default masks through the tracker and exposed `PanelWindow.nativeInputMask`. Resolve pending QML geometry at Qt's pre-show event, then arm transparency before the native show and evaluate immediately afterward.
