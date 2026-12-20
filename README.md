# VirtualDashboard v1.5.0

A mod for Forza Horizon 2 (Azimuth 1.0.0.64) that serves a live dashboard on your local network. Open it on your phone or tablet to see speed, RPM, gear and more while you drive.

## Features

- Speedometer (tap to switch km/h and mph) with the scale adjusting to your speed.
- RPM gauge with the redline read from the current car. The digital RPM is rounded to 50 by default; tap the gauge to toggle.
- Gear (tap it to swap with the speed), headlights icon, and turn-signal and hazard arrows (blinking like the game).
- Car name, plus a gauge sweep animation on every car change.
- A hidden list of raw telemetry values (arrow button): speed, rpm, gear, throttle, brake, clutch, handbrake, turbo boost, approximate power and torque, game time and weather, with a footer under it.
- Keeps showing live data in game menus (including the in-game Telemetry screen).
- Optional nitro gauge (pink, four segments, left of the speedometer) fed by FnFNitro 1.4.0. A red outline marks an empty tank and pulses for 2 s after the tank runs out.
- Optional small turbo gauge (-1 to 3 bar) at the top right of the RPM gauge. It appears once a non-zero boost is read and stays until the next car change, game start or page refresh, so it never shows on cars without a turbo.
- Three layouts, chosen in the game: **Default** (two dials), **Alternative** (red needles, nitro and boost as straight strips under the dials) and **Revuelto** (one central rev counter with a white filling line, tick marks, italic digits, gear, speed, indicators, headlights, clock and boost gauge; the nitro tank wraps the rev counter as a blue ring in four quarters).
- Turn signals and hazards are read from the game itself.
- ABS, TCS and STM state are read from the game (the same getters the HUD uses).
- Works in portrait and landscape.

## Requirements

- Forza Horizon 2 running through Azimuth, version 1.0.0.64.
- [FH2 Mod Platform](https://github.com/Trinculo54/FH2-Mod-Platform) v2.8.0 or newer (needed for the layout selector).
- [FnFNitro](https://fh2mods.com/) 1.4.0 is optional, only for the nitro gauge.
- Extra Options (`winmm.dll`) is needed only for the turn-signal and hazard controls.
- PC and phone on the same Wi-Fi or LAN.

## Installation

1. Close the game.
2. Copy the `fh2-mods` folder from this package into the folder that contains your FH2 Mod Platform. Allow merging. This places `VirtualDashboard.dll` and `VirtualDashboard.ini` in your existing `fh2-mods` folder.
3. Start the game. The log (`fh2-mods\platform.log`) should show `[VirtualDashboard] 1.4.0 registered`.
4. Allow `azimuth` through Windows Firewall for **private** networks when prompted. If the prompt didn't appear, allow it manually in Windows Defender Firewall.
5. Find your PC's IPv4 address (`ipconfig`) and open `http://<PC-IP>:8080/` on your phone, for example `http://192.168.178.85:8080/`.

## Settings

- **In game:** Mods page, "Phone dashboard", turns the server on or off.
- **In game:** Mods page, "Dashboard layout" (Default / Alternative / Revuelto), "Dashboard nitro gauge" and "Dashboard turbo gauge", show or hide the gauges. Telemetry is always read.
- **`fh2-mods\VirtualDashboard.ini`:**
  ```
  [VirtualDashboard]
  Enabled=1
  Port=8080
  NitroGauge=1
  TurboGauge=1
  Layout=0
  ```
  Change `Port` if 8080 is taken. Restart the game after changing it.

## Notes

- The dashboard keeps working in menus. It shows "Waiting for a car in the game..." during loading screens, after a car swap, or when the connection is lost.
- Power and torque are approximations and may differ from the in-game Telemetry page. Boost is shown in bar.
- Turn signals and hazards: the game has none of its own; Extra Options adds them (hold D-pad left/right 0.5 s, up for hazards). The dashboard reads the resulting state, see "How the turn signals are read" below. The blinking itself is animated on the page.
- A JSON feed is available at `http://<PC-IP>:8080/api`. It now includes `nitro` (percent, -1 when FnFNitro is not loaded) and `abs`, `tcs`, `stm` (0/1).
- The server has no password and is meant for a trusted home network. Don't expose the port to the internet.

## How the turn signals are read (for modders)

- Flags: three bytes on the local player's car object, `car + 0x51BB` hazards, `+0x51BC` left, `+0x51BD` right (0 or 1). The car pointer is `hud + 0xE8` in the HUD hook at `game + 0x783E67`; it equals the player's car from the player manager (`*(game + 0x34ABA60)` -> `game + 0x21E0C0(mgr, 0)` -> `game + 0x2DA060(player, &car)`).
- Extra Options sets the bytes right before the game's car update (`game + 0x2A9400`) and the game clears them during it, so a once-per-frame read from a HUD hook sees zeros.
- VirtualDashboard runs a tight polling thread over the three bytes and keeps the time each was last seen set; a signal is on if seen within the last 250 ms. The published `ind` is 0 off, 1 left, 2 right, 3 hazards (or both sides).
- Reads are wrapped in `__try/__except`; `Indicators now N` is logged on every change.

## Updates

The FH2 Mod Platform checks https://github.com/suderek22/FH2_VirtualDashboard for new releases (needs Platform 2.7.1 or newer).

## Uninstall

Delete `VirtualDashboard.dll` and `VirtualDashboard.ini` from `fh2-mods`.

Created by suderek. [Visit FH2mods](https://fh2mods.com/)








## 1.5.0 development telemetry

- /api and /api/hardware report gear as -1 for Reverse, 0 for Neutral, and the forward gear number otherwise. gearDisplay is the matching display label and gearRaw preserves the original game value.
- /api/hardware shares the vehicle sample ID and timestamp, with compact JSON for external gauges.
- /api/radio reads station selection and observes title and artist changes from the native HUD. When the game announces a title with no artist, an unambiguous station/title match in the installed RadioInfo_EN.xml supplies the artist, sound key and catalog duration. For the stock music stream, elapsedSeconds comes from the game playhead, and playing reflects the native playback and pause state. Unsupported streams or unavailable readings use null.
- /api/info reports the schema version, configured intervals and freshness settings.

VirtualDashboard reads the effective native cockpit power output when freshly available. Check ignitionSource for the reading in use. fuelLevel is the normalized native cockpit fuel gauge in percent.

A companion build exposing FH2ANNAEngineControl_ReadTelemetryV1 adds wiper mode, cruise and driver override, adaptive cruise selection, instrumented parking ends and detected obstacle gaps, transmission and drive mode, selector position, launch control, emergency signals and cranking. Cruise set speed is m/s. Parking gaps are meters and null when no obstacle is detected. Wiper mode describes the selected setting. Both manual and automatic modes use native vehicle telemetry even without the bridge.

INI options under [VirtualDashboard] include TelemetryIntervalMs=30, RadioIntervalMs=500, HardwareAPI=1 and HoldTelemetryInMenus=1. When the HUD is hidden, the game controller update can sample the current local car. Check sampleSource for hud or controller. The default retains the last vehicle and radio readings when both paths stop producing fresh samples. Held snapshots set stale=true and keep their original timestamps. The watchdog never refreshes held data from cached car pointers. Disable the option in MODS or the INI to restore invalidation after 250 ms.

The unified hazardLights field and legacy ind=3 indicate both native and emergency hazards. With the ignition off, live RPM reads zero. Turning the ignition on starts the browser gauge sweep again. The optional Engine Control fields still require a fresh sample from the companion.

The full and hardware feeds expose nullable difficulty settings in absEnabled, tcsEnabled and stmEnabled. Switch an off-warning lamp on only when its field is false. brakingMode reports abs_on, abs_off or assisted. The existing abs, tcs and stm retain their runtime getter values.

The hardware feed includes keyboard.keys for X, C, comma, period, slash, semicolon, apostrophe and backslash. Each entry has down and a session-scoped presses count. Compare presses to the last received count to detect taps between requests. Keyboard sequence and timestamp are independent of vehicle samples, including while vehicle readings are held. Focus loss clears down and keeps counts. A key held while returning focus needs a release before it can count as a new press. Punctuation uses the corresponding Windows OEM keys.
