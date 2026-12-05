# VP-V GUI side

VP's parts of the executable's GUI, out of `VideoProcessorDlg.cpp` and `StatsOverlayWindow.cpp`
(Bill's files), which keep one call per site (WP-11, `docs/design/wp11-callsites.md`).

| File | One job |
|---|---|
| `VpStatusAdapter.h` | The one place the dialog gets VP's status lines (a thin client of the one status reader, `modules/control/diagnostics/StatusExtension`, W1-C14): one poll of the renderer's VP module (`vpv.modules.v1` Status through `VpvCalls::GetModuleStatus`, module `vp`), the Ctrl+I extension rows, the crash-state keys, the Ctrl+Alt+D bundle lines, the content/room/key-override lines, and the VP shortcut dispatcher. MFC side, header-only |
| `ShortcutObserverStatus.h` / `.cpp` | The report key's default global action in VP-V code (owner 2026-11-12 Q4, 2026-11-15: Bill's file keeps its text). While `[shortcuts] global_actions` is absent (VP-V pathways only), `global_hotkeys` and `foreground_only` are off and the report key has a chord, VP-V's own low-level keyboard hook (its own thread, the `.cpp`) posts the report command to the dialog when that chord is pressed in another application; the key is never taken, and with VP or VP's Config in front it is theirs (ConfigurationLiveApply's shared rules, AltGr excluded). A `DialogExtension` on the existing `DialogExtension::OnTimer()` tick (no payload): it reads its facts from the configuration file with the shared readers every tick, so an explicit value or a new chord applies within a second; the pathway in force is read once (a `[vpv]` change takes effect at the next start). While the hook is wanted but not running, the "global shortcuts" Fallbacks entry (rule 5): `VpStatusAdapter.h` `Poll` adds it to the Fallbacks line, so the Config status and the one-time notice show it, and Ctrl+I, the crash state and the Ctrl+Alt+D bundle while a renderer runs. The `.cpp` registers it statically (GUI executable only, `build/VideoProcessor-GUI.items.props`, GUI precompiled header) |
| `VpShortcuts.h` | VP's command ids (moved out of `Resource.h`, same values), their `[shortcuts]` keys and their place in the binding order (`Merge`). Pure |
| `HostFallbacks.h` | The "Fallbacks engaged" registry for fallbacks the dialog side decides (not the renderer); `VpvGui::WithHostFallbacks` adds its entries to every poll |
| `RendererRetryPolicy.h` | Cap and delay of the automatic renderer retry, and the shutdown retirement / LED-restore timeouts |
| `VpExtendedShortcuts.h` | VP-V-only extended shortcut table (included by VP-V sources only, never by Bill's dialog) |
| `VpvShortcutPolicy.h` | Shortcut policy helpers moved out of Bill's ConfigurationLiveApply.h: AltGr, global-safe, background dispatch and Config window-title rules |
| `VpvDialogState.h` / `VpvDialogState.cpp` | The VP-V dialog/app extension state, kept in a thread-safe map keyed by owner pointer so Bill's dialog header stays untouched; the registry lives in the `.cpp` |
| `VpvGuiController.h` | The free-function interface of every VP-V GUI helper in this folder (explicit context structs, public Bill APIs, `VpvCalls::*`) |
| `VpvGuiHost.h` / `VpvGuiHost.cpp` | The host bridge Bill's dialog calls (OnInitDialog, EnterCaptureFrame): window subclass, one-second timer, vpv.cfg live reload, sidecar RPC server start, thread shortcut hook, shutdown guards |
| `VpvAppBootstrap.cpp` | Start-up configuration and command-line bootstrap, help text, crash-state lifecycle, bounded dialog teardown |
| `VpvDialogConfig.cpp` | Start-up, staging and live-publish of the runtime dialog settings (Delta 6) |
| `VpvDisplaySession.cpp` | Target-only display topology session and its bounded restore at shutdown |
| `VpvShutdownAndRetry.cpp` | Renderer failure retry, fullscreen teardown, shutdown deadline / watchdog, forced exit, LED restore, session end |
| `VpvShortcutHook.cpp` | The dialog's global shortcut observer (WH_KEYBOARD_LL, global_hotkeys / explicit global_actions / Config-editor key) and the chord helpers; never runs at the same time as the report-key hook in `ShortcutObserverStatus.cpp` |
| `VpvStateReport.cpp` | Report-a-problem, diagnostic stats recording, VP command dispatch, DV compare capture toggle |
| `VpvKeyOverrides.cpp` | HDR inference switches, key override tracking, dialog status polling |
| `VpvHdrInference.cpp` | HDR inference, SDR picture veto, Dolby Vision tunnel hand-off |
| `VpvAmbientIntent.cpp` | Ambient light, content intent, intent interpreter and start-up active-picture look-ahead |
| `VpvQueuePolicyBridge.cpp` | Unified queue target-latency and active-picture look-ahead policy bridge |
| `VpvCaptureTelemetry.cpp` | Records capture events into the diagnostic history (`DialogTelemetry`) |
| `VpvActivityToast.h` / `VpvActivityToast.cpp` | Live Activity Corner Toast: GDI stack rasteriser, `[vpv]` loader and UI-thread controller (timer active only while toasts show) |
| `VpvRpcSidecarServer.h` / `VpvRpcSidecarServer.cpp` | The TCP sidecar RPC server for VP-V operations (projector test 0x0100, calibration 0x0101) beside Bill's configuration RPC |
| `VpvRpcSidecarPolicy.h` | Who may reach the sidecar: loopback only by default, LAN only with `[vpv] rpc_sidecar_allow_lan` (bind address and peer filter; pure) |
| `VpvRpcExtensions.cpp` | The projector RS-232 connection test and automatic calibration request handlers the sidecar posts to the dialog |

The wording and order live in `core/StatusText.h` (pure, CPU-tested). Tests:
`tests/StatusTextTests.cpp` (pure) and `tests/VpStatusAdapterTests.cpp` (old dialog code vs the
adapter, byte for byte, for representative states); `tests/ShortcutObserverStatusTests.cpp` (the
default report key: the facts read from a configuration file, the plan, the hook's key rules, the
restarts on a plan change, and the "global shortcuts" entry: wanted + failed gives one entry and one
notice, none in the Original pathway or while the hook runs).

Adding a VP status line: give the renderer's module a new key in `core/StatusText.h` (no plugin
API change), read it in `VpStatusAdapter.h`, add its row or crash-state key there, and add a
case to the tests. Adding a VP shortcut: a `ShortcutDefaults.h` entry, an id in the VP block of
`VpShortcuts.h`, a `kDefinitions` entry naming the key it follows, and a case in
`VpvGui::DispatchCommand` (renderer-side actions go through `InvokeModuleCommand`).
