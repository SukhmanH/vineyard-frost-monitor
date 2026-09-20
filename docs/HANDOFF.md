# HANDOFF: vineyard-frost-monitor

Written for any engineer or AI picking this repo up cold. Everything here is
reconstructable from the code, but this saves the archaeology.

## What this project is

Wireless frost monitoring for Okanagan Valley vineyards (BC, Canada). Battery
ESP32 sensor nodes sleep, wake, read an SHT40 probe, compute dew point and wet
bulb on-node, broadcast one HMAC-authenticated packet over ESP-NOW, and sleep
again. An always-on base node collects packets, renders a frost-state UI on a
TFT, tracks per-node liveness/loss/episodes, logs insurance-grade CSV records
to LittleFS, and batches telemetry to InfluxDB Cloud for Grafana dashboards.

Commercial target: BC grape growers. First deployment: family vineyard,
spring 2026 frost season. Frost kills buds within a couple of degrees for a
couple of hours; wet-bulb (not air temp) governs sprinkler decisions; wind
machines only work over inversions. January 2024 Arctic outflow killed ~95%
of the BC grape crop, hence winter freeze mode.

## Repo map

| Path | Purpose |
|---|---|
| `firmware/sensor_node/` | deep-sleep node firmware (PlatformIO project) |
| `firmware/base_node/` | always-on gateway firmware (PlatformIO project) |
| `firmware/shared/` | wire schema + math + config shared by both |
| `firmware/test_psychrometrics/` | native Unity host tests for the humidity math |
| `firmware/_tools/` | bench sketches (tx/rx pair, I2C probe) |
| `cloud/` | InfluxDB schema notes, alert runbook, Grafana dashboard + provisioning |
| `.github/workflows/ci.yml` | builds both firmwares x both envs, runs host tests, cppcheck |
| `AGENTS.md` | standing instructions for autonomous AI sessions |
| `docs/worklog.md` | iteration journal + AWAITING APPROVAL commit ledger |
| `PROJECT.md` | project brief; GITIGNORED on purpose, local only |

## Wire protocol (v3, treat as load-bearing)

`SensorPacket`, packed, 44 bytes, `static_assert`ed in
`firmware/shared/sensor_packet.h`:

```
node_id u8 | vineyard_id u8 | temperature_c f32 | humidity_pct f32
dew_point_c f32 | wet_bulb_c f32 | battery_mv u16 | seq u16 | flags u8
timestamp u32 | packet_version u8 | auth[16]
```

- `auth` = truncated SHA256-HMAC over all preceding 28 bytes under a
  pre-shared vineyard key (`shared/packet_auth.h`; dev key is public, rotate
  per site). Base drops unauthenticated frames whole, before anything touches
  buffer/UI/liveness/log.
- `seq` per-node TX counter (RTC-persistent) drives loss accounting at base.
- `flags` bit0 = sensor fault: measurements are NaN, base shows SENSOR FAULT
  state, uploads liveness-only rows to Influx (NaN is illegal in line
  protocol).
- Base rejects any frame whose length != sizeof(SensorPacket). Schema bumps =
  version field bump + both firmwares flashed together. Next bump is designed
  in `docs/schema-v4.md`, not yet applied.

## Feature inventory (where things live)

Base (`firmware/base_node/src/main.cpp`):
- Ring buffer with copy-out snapshot upload: `tryPostBatch()` builds from a
  locked staging copy; drop-after-POST uses absolute indices so overflow
  during upload cannot mis-drop. Timestamp floor rejects pre-NTP millis()
  garbage stamps.
- Per-node `NodeTrack`: last-seen, seq wrap/reboot handling, loss count,
  last temp, night minima. Silence alarm edge-triggered in `loop()`.
- Growth-stage thresholds from WSU data: `STAGE_THRESHOLDS[5][3]`
  (watch/warn/frost per stage DORMANT..BLOOM), serial-settable (`stage 0-4`),
  NVS-persisted via Preferences ("frost" namespace).
- Banner state = classify(AIR temp) against the active stage. Changed in
  iteration 2: worse-of(T, Tw) provably reduced to classify(Tw) because
  Tw <= T always, so the banner was wet-bulb-only and showed FROST at +2.9 C
  air / 40 % RH at bud break. Wet bulb now drives only its own coloured row
  and the SPRINKLER verdict, which is the decision it governs. Revert with
  BANNER_ON_WET_BULB = 1. Fault packets show magenta SENSOR FAULT.
- Winter freeze mode (stage DORMANT): hardiness thresholds (-20/-22.5/-25),
  separate episode stream, nightly minima flushed at fixed PST 08:00.
- Episode CSVs in LittleFS: `/frost.csv`, `/winter.csv` (+`.prev.csv`
  rotation at 256 KB), hysteresis open/close, close-on-node-silence using the
  node's last packet epoch, deferred writes out of the recv callback. Serial
  `dump` streams both files.
- Sprinkler verdict OFF/ARMED/GO/TOO LATE from Tw bands (+2/+1/-3 C), BC Min
  Ag guide logic. Inversion delta = spread of fresh node temps, starred when
  >= 2 C (wind machine viable). NOTE: needs two nodes with DISTINCT NVS roles;
  before iteration 2 every node was hardcoded NODE_MID so this could never
  fire on any deployment.
- Influx payload carries seq, lost, frost_state, stage in addition to the
  measurements. frost_state (1=OK 2=WATCH 3=WARN 4=FROST) is the base's own
  verdict and is what the Grafana frost rules alert on, because Grafana cannot
  see the growth stage. Fault rows carry no frost_state by design.
- Button: short press = selfTestAuth() (sign/verify/tamper-reject, PASS/FAIL on
  serial), hold 3 s = dump episode CSVs.
- Boot warning plus red `chX!=Y` on the status row when the router's channel
  differs from ESPNOW_CHANNEL. That failure otherwise looks exactly like every
  node dying at once.
- healthchecks.io ping after every successful upload (`pingHealthcheck()`,
  URL in secrets.h): independent base-death alert path.
- Task watchdog retaken at boot (core ships TWDT at 5 s panic watching IDLE0;
  `disableCore0WDT` -> deinit -> init(30 s) -> re-enable -> add loopTask).
  ESP-NOW staleness re-init retained.

Sensor (`firmware/sensor_node/src/main.cpp`):
- Role on NVS (iteration 2, backlog #5 closed): node_id and vineyard_id come
  from NVS, set with `node 0|1` and `vineyard <n>` over serial. Default is
  NODE_ID_UNSET (0xFF), which transmits and shows as `??` at the base rather
  than silently impersonating mid. One image flashes to every node.
- Wake cycle: role/cal/elev NVS load -> serial calibration listener -> I2C bus
  recovery (`i2cRecover()`, 9-clock unwedge + Wire timeout) -> SHT40 CRC-
  validated read w/ retries -> offset applied before psychrometrics ->
  psychrometrics -> sign packet -> send with retry (broadcast, onSent wait)
  -> OTA check maybe -> confirm image valid if sent -> jittered deep sleep.
- Read failure sends a fault packet instead of staying silent.
- OTA Option A (`maybeRunOta()`): every N cycles or first boot, associate
  site WiFi, GET version file, HTTPUpdate pull if behind. Battery-gated
  3500 mV. Config in gitignored `include/ota_config.h` (absent = compiled
  out). CRITICAL: bootloader rollback is enabled in this core; images boot
  pending-verify and are confirmed only after a successful send
  (`esp_ota_mark_app_valid_cancel_rollback()`), else the next deep-sleep
  wake would revert them.
- Task watchdog 10 s, whole cycle sub-second.

Shared:
- `psychrometrics.h`: Magnus/Sonntag dew point, ISA station pressure,
  thermodynamic Tw by bisection (over-water coefficient below freezing,
  errs cold = errs safe). Pinned by host tests.
- `site_config.h`: every bench-vs-field timing knob plus ESPNOW_CHANNEL;
  `-D FIELD_BUILD` selects field values; both projects have `esp32dev_field`
  envs.

## Environment facts (this machine)

- Windows, PowerShell 5.1: no `&&`, use `; if ($?) { }`.
- PlatformIO: `& "$env:USERPROFILE\.platformio\penv\Scripts\pio.exe"`.
- Build matrix that must stay green: sensor_node esp32dev +
  esp32dev_field, base_node esp32dev + esp32dev_field.
- Installed platform is espressif32 6.13.0 = Arduino core 2.0.17 (IDF 4.4),
  and platformio.ini now PINS it. Do not unpin: core 3.x changes
  esp_task_wdt_init() to a config-struct signature and the ESP-NOW recv
  callback to (const esp_now_recv_info_t *, ...). Both firmwares use the 2.x
  forms. Unpinned, a clean CI runner resolves 3.x and the build fails.
- NO local gcc: `pio test -d firmware/test_psychrometrics` fails here by
  design; CI (ubuntu) runs it. Expected values were cross-checked with an
  equivalent Python computation.
- No boards attached: everything since the last bench session is
  UNVERIFIED-ON-HARDWARE. Serial-command UX (cal/stage/dump/elev), TFT
  layout, OTA flow all need a bench pass.
- secrets: `firmware/base_node/include/secrets.h` exists locally, gitignored,
  never edit values. Same for sensor `ota_config.h`.

## Decisions already made (do not relitigate without new evidence)

- Broadcast sends, not unicast; nodes distinguished by payload id.
- HMAC truncated to 16 bytes; replay/jamming documented as out of scope for
  pilot (see backlog).
- REVERSED in iteration 2: the banner is air temp, not worst-of(T, Tw). The
  worst-of formulation was mathematically identical to Tw-only (Tw <= T
  always), which meant flashing red FROST on ordinary dry April evenings. Tw
  is the temperature WET tissue reaches, so it belongs to the irrigation
  decision (SPRINKLER verdict, its own row), not the damage call for dry
  tissue. Do not revert without new evidence; BANNER_ON_WET_BULB exists for a
  block that irrigates all night.
- Thresholds are stage-relative tissue-damage lines (frost = actual Tc), so
  the red line is -1.2 C at bud break, deliberately less jumpy than the old
  fixed 0 C.
- Episode logs live on-base (LittleFS), not only cloud, because frost nights
  are connectivity nights.
- Healthchecks chosen as the independent path because it shares no fate with
  Influx/Grafana.
- OTA = WiFi pull while ESP-NOW channel must equal router channel anyway;
  ESP-NOW relay (Option B) deferred until after schema v4.
- Frost alerting in the cloud keys on the base-computed frost_state field, not
  on a temperature threshold re-derived in Flux. Grafana cannot see the growth
  stage, and a duplicated threshold table goes stale the moment the grower
  changes stage.
- Grafana silence rules fire ONLY via noDataState: Alerting. Their threshold
  condition is deliberately unsatisfiable (`lt -1000000`). If you ever see
  `gt -1000000` there again it is a bug: every real reading satisfies it and
  the rules alert permanently while healthy.

## Open questions (blocking-ish)

1. Commits: working tree holds one large uncommitted feature set; AGENTS.md
   forbids committing without user approval. Ledger in docs/worklog.md.
2. Real WiFi/Influx credentials and healthchecks UUID not provisioned.
3. SITE_ELEVATION_M default 400 m must be set per vineyard (`elev` cmd).
   Same for node role: a freshly flashed sensor is NODE_ID_UNSET until `node`
   is sent, and two unset nodes cannot produce an inversion delta.
4. Grafana provisioning YAML targets a datasource UID placeholder; validate
   against the running Grafana version before trusting import.

## Where to continue

Read `docs/worklog.md` (journal + prioritized backlog + AWAITING APPROVAL),
then `AGENTS.md` ground rules, then work the top backlog item. Build green
before you stop.
