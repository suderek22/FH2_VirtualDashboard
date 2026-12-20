# FH2 VirtualDashboard 1.5.0 specification

VirtualDashboard serves a browser dashboard and read-only JSON telemetry for Forza Horizon 2 on Azimuth. Version 1.5.0 prioritizes radio metadata, ignition state and a reliable feed for external instrument clusters, ESP32 controllers and multimedia displays. The receiving device owns gauge calibration, actuator limits, communication timeouts and vehicle-specific protocols such as Alfa Romeo CAN.

## Telemetry source policy

Read the game's per-car state and effective game outputs first, including native fields changed by mods. VirtualDashboard has no required gameplay companion mod. Use optional integration only for behavior that is private to another mod and has no observable game output with the required semantics.

The 1.5.0 prototype reads the per-car presentation flag and observes the effective cockpit material power after the game stores it. The latter is preferred when fresh and can reflect Engine Control's dashboard overrides without a compatibility patch. It remains off during Engine Control cranking and is not a dedicated starter signal. Engine Control's private cranking phase remains unavailable. For the radio, [RadioWheel 9b33e3e](https://github.com/suderek22/FH2-RadioWheel/tree/9b33e3e) identifies the native station selection and HUD artist/title events. The dashboard observes these directly and exposes only the metadata delivered by the game. The stock cockpit fuel getter also exposes a gauge fraction, which is independent of unverified capacity and consumption.

## Source review and feasibility

This specification is based on VirtualDashboard revision `8c12050` and [FH2-ANNA Engine Control revision a2bb71c](https://github.com/suderek22/FH2-ANNA-EngineControl/tree/a2bb71c). Findings are from source review. Availability on a running game, build compatibility and field semantics require in-game validation.

| Area | Evidence and implementation gate |
| --- | --- |
| Ignition | Engine Control's `src/native_ignition.hpp` and `src/game_interface.hpp` expose internal ignition and engine-running queries. Ignition has on, off and unavailable states. The observed per-car presentation flag and effective cockpit output are usable native sources. Validate a compatible provider only for a private state such as live cranking that cannot be observed in the game. Starter audio or a timing window alone cannot establish cranking. |
| Radio | Engine Control's `src/native_radio.cpp` reads a station identifier internally for stop/restore and recognizes `StationOff`. This is a candidate for a read-only station observer. A station display name requires a verified localized lookup. RadioWheel identifies a native HUD source for track title and artist. Playback and mixer data remain unconfirmed. |
| Lighting | Dashboard `read_sample` reads a headlight flag and three signal flags. The HUD path publishes latched signals while the watchdog uses raw flags. Establish which flags describe enabled signals and which describe lamp output across a blink cycle. Validate each other lamp independently, including Engine Control adaptive braking and emergency hazards. |
| Transmission | The dashboard publishes a raw integer and the browser renders values at or below zero as R. Engine Control supports optional Neutral and exposes transmission-related state internally. Capture actual gear values and mod Neutral transitions before defining decoded gear or selector positions. |
| Assists and cruise | Dashboard ABS/TCS/STM values come from HUD-path getters. Verify their enabled semantics against settings before adding aliases. Intervention remains unconfirmed. Engine Control already tracks cruise activity, target and speed units internally. Adaptive cruise, temporary driver override and stored target need explicit status semantics. |
| Auxiliary and identity | The dashboard samples boost and the browser applies a conversion for its gauge. A native cockpit gauge fraction is available. Fuel volumes, temperature, oil pressure and turbo fitment remain unverified. Vehicle name is available. Additional metadata and a lifecycle signal that distinguishes two loads of the same model require validation. |
| API and freshness | Exact routing, dynamic JSON, publish-time sample IDs and configurable sampling can be implemented in the dashboard. Current HTTP routing prefix-matches /api, serialization uses a 2048-byte buffer, and the 50-ms watchdog can republish a readable cached car after 100 ms without a HUD sample. The name comparison alone cannot establish live vehicle ownership. |

## API contract

Keep the installed dashboard and existing clients working at the current HTTP listener, default port 8080. The listener serves read-only data on a trusted LAN.

| GET path | Response |
| --- | --- |
| `/` | Existing browser dashboard. Keep layouts, settings, test controls and optional FnFNitro integration working. |
| `/api` | Legacy telemetry plus additive versioned fields. Keep existing keys, types, units, conventions and `valid` gating. |
| `/api/hardware` | Configurable compact vehicle feed with sample identity and supported gauge fields. Exclude debug offsets, world data and browser layout settings. |
| `/api/radio` | Independently refreshed radio snapshot with sample identity and availability. |
| `/api/info` | Mod and schema versions, supported routes, active provider versions, per-field capabilities and effective intervals. |

Match the path exactly after separating an optional query string. Return 404 for unknown or disabled routes. Responses use UTF-8 JSON with no caching and the correct byte length. Serve complete snapshots with escaped strings, locale-independent numbers and finite-value checks. Preserve existing legacy numeric sanitization where clients depend on it. Use JSON null for unavailable new values and omit optional capability groups that the API does not advertise. A known false, zero or off remains distinguishable from unavailable. An incompatible contract requires a new schema version.

| Envelope field | Type and semantics |
| --- | --- |
| `schemaVersion` | Integer, initially 1 for the new contract. |
| `sessionId` | Opaque string regenerated on game or mod restart. |
| `sequence` | Nonnegative integer increasing on publication within a session and stream, including validity transitions. /api and /api/hardware project the same vehicle stream. /api/radio has its own sequence. Compare sequences only within the same stream and session. HTTP reads never advance it. |
| `timestampMs` | Integer monotonic milliseconds since session start when the data was collected. An invalidation uses its observation time. No wall-clock synchronization is needed. |
| `valid` | Boolean. In the vehicle stream, fresh, verified local vehicle telemetry is available. In the radio stream, current radio state is available, including a confirmed off state. |
| `gameState` | String. `driving` means live gameplay even when stopped. `paused` means confirmed gameplay pause. `menu` means confirmed non-driving menu including car selection, `loading` means a confirmed transition, `garage` means a confirmed garage screen, `no_vehicle` means verified absence of a local player car and `unknown` means context cannot be classified. Game state and vehicle validity are independent. |
| `dataSource` | String enum `live`, `synthetic` or `replay`. Simulation and replay are opt-in future modes. |

Example hardware response with a valid stationary vehicle and no confirmed ignition provider:

```json
{
  "schemaVersion": 1,
  "sessionId": "example-session",
  "sequence": 156842,
  "timestampMs": 854250,
  "valid": true,
  "gameState": "driving",
  "dataSource": "live",
  "speed": 0.0,
  "rpm": 0.0,
  "gear": 0,
  "gearDisplay": null,
  "ignitionState": "unknown",
  "engineRunning": null,
  "engineStarting": null
}
```

### Vehicle fields

| Fields | Contract |
| --- | --- |
| `speed`, `rpm`, `redline`, `limiter` | Numbers in m/s and revolutions per minute respectively. |
| `throttle`, `brake`, `clutch`, `handbrake`, `steer` | Legacy numeric control readings in current game scale. Inputs do not establish effective lamps or assist intervention. |
| `power`, `torque`, `boost` | Legacy estimated kW, estimated NĂ‚Â·m and raw boost respectively. Add `boostBar` in gauge bar after validating raw reference and conversion. |
| `lights`, `ind`, `nitro` | Legacy integers. Headlight flag 0/1, signal code 0/1/2/3 for none/left/right/both, nitro percent 0Ă˘â‚¬â€ś100 with -1 for no integration. |
| `abs`, `tcs`, `stm` | Legacy integer getter outputs 0/1. Add nullable booleans `absEnabled`, `tcsEnabled`, `stmEnabled` after settings validation. Add `absActive`, `tcsActive`, `stmActive` only with verified intervention signals. |
| `car`, `x`, `y`, `z`, `time`, `w0`Ă˘â‚¬â€ś`w2`, `dbg`, `shownitro`, `showturbo`, `layout` | Legacy car label, world coordinates, game time, raw weather values, debug map and UI settings. Preserve the existing representation. These fields are outside the compact gauge contract. |
| `ignitionState`, `engineRunning`, `engineStarting` | Ignition enum `off` for positively switched off, `on` for positively switched on, `unknown` for missing, stale or inconclusive state. Independent nullable booleans indicate running and cranking. On with a stopped engine is valid. Zero RPM never implies ignition off. |
| `positionLights`, `lowBeam`, `highBeam`, `frontFogLights`, `rearFogLights`, `brakeLights`, `reverseLights`, `leftIndicator`, `rightIndicator`, `hazardLights` | Optional booleans. Lamp fields describe effective state. Indicators describe enabled signaling mode across blink phases. Both direction signals may be enabled with hazards, but the hazard field requires its own confirmed source. |
| `gear`, `gearDisplay`, `transmissionMode`, `gearSelectorPosition`, `gearCount` | Normalized integer with -1 for reverse, 0 for neutral and positive forward gears. gearRaw preserves the native integer (0 reverse, 9 neutral). Decoded display string R, N or a forward number. Optional mode enum `automatic`, `manual`, `manual_with_clutch`, optional selector enum P/R/N/D/M, optional forward-gear count integer. Clients needing the original native encoding must read gearRaw. |
| `cruiseControlAvailable`, `cruiseControlEnabled`, `cruiseControlActive`, `cruiseControlSetSpeed` | Booleans for compatible provider available, feature enabled and actively governing speed, plus nullable target in m/s. A remembered target may exist while inactive. Convert the provider's game-unit target once. Driver override during adaptive following must be distinguishable from active speed regulation. |
| `fuelLevel`, `fuelCapacity`, `fuelRemaining`, `fuelConsumption`, `estimatedRange`, `lowFuelWarning` | Optional percent (0Ă˘â‚¬â€ś100), liters, liters, liters/hour, kilometers and boolean. Confirm each source before release. Optional future simulation must explicitly identify simulated values and stay off by default. |
| `coolantTemperature`, `oilTemperature`, `oilPressure`, `intakeAirTemperature`, `transmissionTemperature`, `turboPresent` | Optional Ă‚Â°C temperatures, oil pressure in bar and boolean turbo fitment. Zero boost does not determine fitment. |
| `carId`, `manufacturer`, `model`, `modelYear`, `engineType`, `cylinderCount`, `drivetrain`, `vehicleInstanceId` | Optional identifiers or descriptive strings, with integer year and cylinder count. Vehicle instance IDs are opaque and change on replacement or reload even for the same model, when a real vehicle lifecycle source is available. Never expose pointer addresses as identifiers. |

### Radio fields

Each radio update carries a nested `radio` object. `enabled` is a nullable boolean for selected radio on/off. `stationId` and `trackId` are opaque strings. `station`, `artist`, `title` and `album` are display strings and preserve UTF-8. `playing` is a nullable boolean for confirmed playback, independent of station selection.

Optional playback fields are `elapsedSeconds` and `durationSeconds` as numbers, `volume` as a normalized 0Ă˘â‚¬â€ś1 number, `muted` as a boolean and `contentType` as `music`, `dj`, `advertisement`, `jingle` or `unknown`. Each field requires a validated source. No track rotation, soundtrack database or elapsed-time estimate alone can identify the currently playing track.

On station change, clear track information until it is verified for the new station. Clear track fields when radio turns off, the current content changes away from that track or the provider becomes unavailable. On confirmed off, set `enabled` and `playing` to false and clear station and track metadata. Unknown state uses null. Refresh on confirmed changes or a lower-frequency poll. Apply generation checks to late metadata updates.

```json
{
  "schemaVersion": 1,
  "sessionId": "example-session",
  "sequence": 94,
  "timestampMs": 854000,
  "valid": true,
  "dataSource": "live",
  "radio": {
    "enabled": true,
    "stationId": "example-station",
    "station": "Horizon Pulse",
    "trackId": null,
    "artist": null,
    "title": null,
    "album": null,
    "playing": null
  }
}
```

## Collection and interoperability

- Publish immutable snapshots. Build each vehicle sample with the same generation, assist values, identity and time. Assign publication order once and serialize each endpoint from that snapshot. HTTP workers read cached snapshots and never call game code.
- Confirm vehicle ownership and lifetime before sampling. Reject null, unreadable, stale or superseded vehicles. Invalidate once per loss or expiry and clear latched signals and provider state across generations. Allow fresh menu telemetry only when the car and context can still be validated. Coordinate watchdog and HUD updates so a delayed watchdog sample cannot supersede newer HUD data. If identity cannot be verified off-thread, expire the sample instead of refreshing it.
- Publish optional mod data through a proposed versioned, read-only snapshot interface following the optional discovery pattern used for FnFNitro. Use an explicit ABI version, caller-owned sized structs, availability bits, fixed-width values and copied strings. Provider snapshots should identify collection time and vehicle generation. Handle provider absent, unsupported, late-loaded, stale and detached. Keep game-thread reads on supported callbacks. No integration should invoke ignition, shifting, cruise or station setters to obtain data.
- Start with `TelemetryIntervalMs=30`, `RadioIntervalMs=500` and `HardwareAPI=1` under `[VirtualDashboard]`. Candidate vehicle profiles are 100, 50, 30 and 20 ms, approximately 10, 20, 33 and 50 Hz. Bound invalid settings and report effective intervals. Hook cadence limits throughput. A proposed vehicle expiry of 250 ms should be validated against menu transitions and reported via /api/info. Clients should measure receipt time locally, check valid and sequence progression, and enter their own timeout state when publication stops.

## Roadmap and acceptance

1. **1.5.0 core vehicle feed.** Implement exact routing, robust serialization, snapshot identity, stale handling and the compact endpoint. Verify ignition provider and station observer on the supported Azimuth build. Ship radio off and station changes when validated. Ship track metadata only once now-playing data is correlated with live transitions. Add validated light, gear and game-state fields as sources allow.
2. **Extended vehicle integration.** Add Engine Control cruise and Neutral integration, effective lamps, assist intervention, verified vehicle identification, auxiliary gauges and advanced radio fields as sources become available. Evaluate fuel or thermal simulation as a separately identified opt-in mode.
3. **Hardware API release and documentation.** Publish endpoint and field reference, units, enums, sample rates, capabilities, mod-version requirements, unavailable-value handling and complete valid and invalid examples. Validate with the bundled UI and an ESP32-class client at the supported intervals. Keep parity between full and compact projections.
4. **Development tooling.** Add disabled-by-default synthetic output through the same endpoints. Cover ignition/start, RPM and speed sweeps, gears, signals and hazards, warnings, fuel and temperature sweeps, cruise, interruption and radio changes. Add manual start/stop recording, timestamped JSON Lines export with optional CSV for flat samples, and timed replay via the hardware API using recorded sample gaps and a new session. Label both modes in every sample.

Release checks cover dashboard layouts and legacy clients, exact paths, long Unicode strings with quotes and backslashes, nonfinite numbers, repeated HTTP reads, session restart, pause/menu/loading/garage transitions, cached-pointer expiry, same-model reloads, missing or incompatible optional mods, zero-RPM ignition-on, cranking where observable, radio off and rapid station switches, and slow or disconnected hardware clients. Record the Azimuth and companion versions used, observed source semantics, unsupported fields and measured publication rates before enabling any conditional capability.

## Development build behavior

HoldTelemetryInMenus defaults on. If the HUD becomes unavailable, publish a held snapshot with stale=true while retaining the original observation timestamp. Hardware consumers can choose whether to display held readings. Disabling retention invalidates the feed on loss of HUD updates. The watchdog uses HUD absence as a freshness signal because specific menu and loading causes are unclassified.

The optional Engine Control v1 snapshot provides private assist state for the matching HUD car. The dashboard reads native telemetry independently. An announced radio title may be enriched from the installed game catalog using the exact station and title, with ambiguous entries ignored. Catalog duration is track metadata rather than a live playhead.

HUD-independent sampling uses a signature-checked controller callback and a fresh game-thread local-car reference. HUD reads take precedence when available. sampleSource identifies the active path. The effective native hazard path and optional Engine Control state both feed hazardLights and legacy ind; there is no separate emergency hazard output.

Configured assist values are read from native game options and exposed as absEnabled, tcsEnabled and stmEnabled. The brakingMode field distinguishes ABS on, ABS off and assisted braking. Menu settings and the legacy runtime getters are independent readings.

For the stock music stream, the native sample provides title, artist, sound key, duration and the song playhead. The playhead and FMOD playback observation follow the matching selected station. Other radio sources can continue using HUD metadata, with unavailable playback fields set to null.
