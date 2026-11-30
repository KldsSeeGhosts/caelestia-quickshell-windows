# Backend reduction, wave 2

- Base: `1b2778c334966fafdd4f59dc4898283366e91a10`.
- Baseline Windows configure, with `BUILD_TESTING=ON` and `CRASH_HANDLER=ON`, registered 89 CTests, 71 portable.
- Removed the upstream Wayland, X11, D-Bus, Bluetooth, networking, crash handler and Linux services. Retained all Windows compatibility directories.

## Windows consumer audit

Searched tracked text across `caelestia-windows` `origin/main` at
`7ca6faab64bd8a6f02cf422fe0cc0d37b371396f` with `git grep -n -I -i -E`.
Checked backend references by QML type, helper names and include filenames.
The removed types had no production callers outside their own implementations.

| Removed type | Downstream grep alternatives | Hits |
| --- | --- | --- |
| `AccountAge` | `AccountAge\|account_age` | 0 |
| `CalendarEvents` | `CalendarEvents\|calendar_events\|calendar_ics` | One historical idle-work inventory reference |
| `EqualizerApo` | `EqualizerApo\|equalizer_apo` | One limitations document; backend's only external reference was its dedicated fixture |
| `FileIndex` | `FileIndex\|file_index` | 0 |
| `ImageTools` | `ImageTools\|image_tools\|RegionFinder\|region_finder` | 0 |
| `NightLight` | `NightLight\|night_light` | One screen hotplug document; shared gamma stays |
| `Ocr` | `\bOcr\b\|ocr_backend\|ocr_worker` | One roadmap entry for shell capture, no type reference |
| `ScreenRecorder` | `ScreenRecorder\|screen_recorder\|region_capture\|mp4_writer\|audio_dsp` | Four documentation matches and two `utilitiesScreenRecorder` object names; no type use |
| `TerminalColors` | `TerminalColors\|terminal_colors` | 0 |
| `Thumbnailer` | `Thumbnailer` | 0 |
| `TimeZones` | `TimeZones\|time_zones` | 0 |
| `WebApps` | `WebApps` | 0 |

Kept `DesktopDrop`, which `input_mask.cpp` calls, and `ShellSurfaces`, which
the downstream `windows/shell/shell.qml` uses. Kept `mfplat` and `mfuuid`
for video wallpaper, and the Material Color license for downstream packaging.

The Windows module no longer links Qt Network directly after `CalendarEvents`
was removed, and no remaining production module uses `mfreadwrite`. The shared
IPC target still links Qt Network. The CTest inventory fell from 89 to 88;
only the `equalizer_apo` registration was removed.
