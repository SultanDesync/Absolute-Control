# Absolute Control

Flight controls for Starfield: HOTAS and HOSAS flight, decoupled 6DoF Newtonian flight,
head tracking, analog free camera, and walk speed, built on one input bus and configured
through a native in-game menu.

> **Status: 1.0.1.** It replaces AbsoluteHOTAS and Absolute Head Tracking: remove both before
> installing it. AbsoluteZero stays a separate mod and works beside it. The 0.3 suite's
> source is on [`release/0.3`](../../tree/release/0.3) and tag `v0.3.0-beta.1`.

## Why a rewrite

The 0.3 suite was five mods, a native menu built as a general configuration platform, an
SDK and a component catalog. Most of the maintenance cost sat in that platform scope and in
the boundaries between mods, not in flight control or the menu itself. This rewrite keeps
the flight-control features and the native menu, and drops the platform.

## Scope

| In | Out |
|---|---|
| HOTAS / HOSAS axes, lever throttle, and double-bound ship buttons | The SDK, component catalog and menu code generator |
| Experimental Decoupled 6DoF & Full Newtonian flight model (with Avro Arrow / *Ready from Orbit* link) | Third-party module support |
| Head tracking (OpenTrack) and weapon field-of-fire limit | Macros |
| Analog HOTAS Free Camera (`tfc`) with speed-limit lever and horizon roll | Absolute Power |
| Native Scaleform menu, HUD gauges (`AbsoluteWalkGauge`, `AbsoluteFlightMarker`), and INI importer | Absolute Workbench, the external configurator, research tooling |

Only the current Steam release of Starfield is supported (1.16.244 today).

## Architecture

```text
device providers ──► input bus ──► bindings + profiles ──► flight / 6DoF / camera outputs
 DirectInput          copied frames,                         one writer per output
 OpenTrack            device identity,
                      lifecycle, capture
                            │
                            ▼
                native menu (Scaleform) ── edits drafts, issues commands
```

- **Input bus** (`src/runtime/`). One runtime owns every device provider and publishes
  copied, sequenced frames. Readers never touch hardware. It starts independently of the
  menu and refuses to run beside AbsoluteHOTAS.
- **Native menu & HUD** (`src/ui/`, `src/scaleform/`, `interface/`). A Scaleform menu
  registered with the game, opened from the pause menu, the title screen or a hotkey,
  plus lightweight HUD overlays for walk speed and 6DoF telemetry (TVI, G-meter, boost
  heat, space brake, and G-LOC/redout vignette). Its pause-menu row is appended after
  existing entries and coexists with OSF UI. See
  [PauseMenu compatibility](docs/PAUSE-MENU-COMPATIBILITY.md) and
  [OSF UI compatibility](docs/OSF-UI-COMPATIBILITY.md).
- **Decoupled 6DoF & Ready from Orbit** (`DecoupledFlight`, `DecoupledFlightModel`). Replaces
  the game's velocity integrator when active with a Newtonian 6DoF / Full Newtonian flight
  law, overheat boost, space brake, optional coupled assist, G-strain simulation, and
  dedicated 6DoF / bespoke Avro Arrow inputs. Detects *Ready from Orbit* / RCSF Avro Arrow
  airframes and syncs live tuning and mode switches with the Parasite Bay console.
- **Head tracking & Free Camera** (`OpenTrackProvider`, `LookAxes`, `CameraLook`,
  `AimRestriction`, `FreeCamera`, `FreeCameraAxes`). OpenTrack publishes yaw, pitch and
  roll axes mixed with optional mini sticks, gated by the weapon field-of-fire cone.
  Free Camera hooks Starfield's `tfc` camera states for 6-axis analog flight, roll,
  rotation lock, and a continuous speed-limit lever.

The menu depends on about 20 engine mappings recovered for 1.16.244 that CommonLibSF does
not yet provide. The build overlays them onto CommonLibSF's `RE/IDs.h` (see
[CommonLibSF compatibility](docs/COMMONLIBSF-COMPATIBILITY.md)), and every game update
needs the [runtime update runbook](docs/RUNTIME-UPDATE-RUNBOOK.md). Contributing these
mappings upstream is the main lever for reducing that cost.

The design record behind these choices is in [`docs/history/`](docs/history/).

## What's in 1.0.0

- Six flight axes with shaping, a lever throttle with idle, reverse, cruise and boost zones,
  roll and sideways strafe together, and the pilot gate.
- Experimental Decoupled 6DoF & Full Newtonian flight with per-ship, Avro Arrow, or all-ships scope,
  dedicated 6DoF and bespoke Arrow HOSAS inputs (with KBM fallback); overheat boost;
  yielding/latched space brake; optional coupled assist; G-force blackout/redout; TVI HUD
  overlay; and *Ready from Orbit* Parasite Bay console sync.
- 25 ship buttons with primary and `(2nd)` double-bind slots that press your game keys and
  follow in-game rebinds, plus target system cycling.
- The reticle: the mouse, the flight stick, its own axes, or held centred (automatically
  handed back to auto-aim in Targeting Mode).
- Head tracking through OpenTrack, mini-stick look, and the weapon field-of-fire limit.
- Analog HOTAS Free Camera (`tfc`) with 6 dedicated axes, smoothing, expo curve, roll reset,
  rotation lock, and a speed-limit lever.
- Walk speed on an axis, with an on-screen gauge.
- One settings file, `AbsoluteControl.ini`, with a one-time import of AbsoluteHOTAS and
  Absolute Head Tracking settings, and a native menu page for each area.

## Building

Requires Visual Studio 2026 Build Tools (C++23) and xmake 3.x. Rebuilding the menu SWF
additionally needs the pinned Apache Flex `mxmlc` 4.16.1 (`tools/research/build-interface.ps1`);
the compiled SWF in `interface/dist/` matches the committed ActionScript sources.

```bash
git submodule update --init --recursive
xmake f -c -p windows -a x64 -m releasedbg -y
xmake -y
xmake test
```

Pass `-p windows` explicitly. From Git Bash, xmake otherwise selects Git's bundled MinGW
and package installs fail. The build never deploys itself. The plugin keeps the 0.3 file
name so it replaces the installed host in place:

- `build/windows/x64/releasedbg/AbsoluteControlPanel.dll` → `Data/SFSE/Plugins/`
- `config/AbsoluteControlPanel.ini` → `Data/SFSE/Plugins/`
- `interface/dist/AbsoluteControlPanelMenu.swf`, `AbsoluteWalkGauge.swf`, and `AbsoluteFlightMarker.swf` → `Data/Interface/`

## Known gaps

- Release acceptance for the September menu work is still open: both load orders with OSF UI,
  21:9 and 32:9, keyboard/mouse/controller activation and 25 open/close cycles. OSF UI is now
  2.0.0; coexistence was tested against 1.6.0.

## License

See [LICENSE](LICENSE), [CREDITS](CREDITS.md) and [third-party notices](THIRD-PARTY-NOTICES.md).
