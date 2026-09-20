# vineyard-frost-monitor

Wireless frost monitoring for vineyards. Battery-powered ESP32 sensor nodes read
temperature and humidity, send readings over ESP-NOW to an always-on base
station, and the base uploads batched telemetry to InfluxDB for dashboards and
alerting.

Spring frost damages primary buds after budbreak, and the difference between a
lost crop and an intact one is often a couple of degrees for a couple of hours.
Cold air drains downhill and pools in low spots, so a single thermometer at the
house tells you very little about the block at the bottom of the slope. This
system puts a sensor at each elevation that matters and reports the whole
picture in one place.

## Architecture

```
  sensor node (top of slope)  ──┐
                                ├── ESP-NOW ──►  base node  ──► WiFi ──► InfluxDB ──► Grafana
  sensor node (mid slope)     ──┘                (TFT display,
                                                  ring buffer)
```

**Sensor nodes** spend nearly all their time in deep sleep. On each wake they
read the SHT4x probe, compute dew point and wet bulb, broadcast one signed
packet, and sleep again.

**The base node** stays powered, receives packets, shows current frost state on a
TFT, buffers readings in RAM, and POSTs them to InfluxDB in batches.

| Path | Contents |
|---|---|
| `firmware/sensor_node/` | Deep-sleep sensor node firmware |
| `firmware/base_node/` | Always-on gateway: TFT UI, buffering, cloud upload |
| `firmware/shared/` | wire schema, psychrometrics, packet auth, bench/field config |
| `firmware/_tools/` | Minimal bench sketches: ESP-NOW tx/rx pair and an I2C/SHT4x probe |

## The packet

One packed struct is the contract between every node and the base:

```c
typedef struct __attribute__((packed)) {
  uint8_t  node_id;         // 0 = top, 1 = mid, 2 = base
  uint8_t  vineyard_id;
  float    temperature_c;
  float    humidity_pct;
  float    dew_point_c;
  float    wet_bulb_c;
  uint16_t battery_mv;
  uint16_t seq;             // per-node TX counter, base derives packet loss
  uint8_t  flags;           // bit0 = sensor fault (measurements are NaN)
  uint32_t timestamp;       // base stamps this for top/mid nodes
  uint8_t  packet_version;  // for OTA-safe schema migration
  uint8_t  auth[16];        // truncated HMAC-SHA256 over all preceding bytes
} SensorPacket;
```

`packet_version` is carried so a future base can accept more than one wire
format. **Today it is recorded, not acted on:** the base rejects any frame whose
length is not `sizeof(SensorPacket)`, so a schema bump means flashing both
firmwares together. The dual-length migration that makes `packet_version`
load-bearing is designed in `docs/schema-v4.md` and not yet applied.

## Implementation notes

**Dew point is computed on the sensor node**, using the Magnus formula with
Sonntag coefficients, so it travels inside the packet rather than being derived
later. Frost risk tracks dew point closely, and computing it at the source means
the reading survives even if downstream processing changes.

**SHT4x reads are CRC-validated.** The driver is written directly against the
sensor rather than pulled from a library: it issues the high-precision measure
command, validates both Sensirion CRC-8 checksums, and retries up to three times.
A corrupted read that passes silently is worse than no read, because it can
trigger or suppress a frost alert.

**Sends are broadcast, not unicast.** Broadcast requires no MAC-layer ACK, so a
node is not blocked by an unresponsive peer, and nodes are distinguished by
`node_id` in the payload instead. The application layer still waits for the
`onSent` callback and retries up to three times.

**A failed sensor read goes on air, not silent.** A node that cannot validate
an SHT4x read sends a flags-marked fault packet with NaN measurements. The
base shows a distinct SENSOR FAULT state, so a dead probe looks different from
a dead node: silence is reserved for a node that is truly gone.

**The base tracks per-node liveness and loss.** Each packet carries a sequence
counter; gaps accumulate per-node loss and the status bar shows last-heard
age, turning red once a node passes the silence threshold (roughly three
missed cycles). Serial logs raise and clear an alert on each transition.

**ESP-NOW peers are re-added on every wake.** Peer registration does not survive
deep sleep. The node also explicitly sets channel and TX power each cycle rather
than assuming radio state carries over.

**An I2C wedge cannot stall a wake cycle.** The Wire peripheral runs with a
timeout, and every failed read triggers a bus recovery pass: free the pins,
clock up to nine SCL pulses until the slave releases SDA, issue a STOP,
re-initialise. A slave left mid-frame by a brownout is unwedged on the very
next wake instead of hanging the node awake.

**Wake times are jittered.** Each cycle sleeps its base period plus a random
offset, so nodes that reset together (a cold snap tripping brownout detectors
across the block) drift apart instead of colliding on the air forever.

**Firmware hangs reboot into the next cycle.** Both firmwares subscribe their
main task to the ESP32 task watchdog: 10 s on the sensor node, where a full
wake cycle is sub-second; 30 s on the base, sized above one blocking HTTPS
upload. The core ships the watchdog at 5 s watching only IDLE0, so both retake
it at boot with a window that fits the workload.

**The base recovers from silent ESP-NOW failures.** Receive can stop working
after certain WiFi events while the radio still appears healthy, so the base
tracks time since the last packet and tears down and re-initialises ESP-NOW if
nothing arrives within a timeout.

**Frames are HMAC-authenticated.** ESP-NOW sends are broadcast, so anyone in
range can transmit. Every packet carries a truncated SHA256-HMAC over its
payload under a pre-shared vineyard key (`firmware/shared/packet_auth.h`); the
base drops unauthenticated frames whole, before they can touch the buffer, UI,
liveness table, or event log. The digest is cut to 128 bits: forgery resistance
far beyond this threat model at half the airtime of a full hash. What this does
not stop: replaying captured old frames, and jamming.

**Frost episodes are logged on the base itself.** A window opens when the worse
of air temp and wet bulb reaches the active stage's **warn** line and closes
once both recover past its **watch** line (at bud break: open -0.5 °C, close
+0.5 °C), recording start/end UTC, duration, and minimum air/wet-bulb temps to a
CSV in LittleFS. WiFi outages do not touch it, which is precisely the point: frost
nights are connectivity nights. Logs rotate at 256 KB; hold the boot button for
3 s to dump the CSV over serial for insurance claims.

**Telemetry survives connectivity gaps.** Readings go into a spinlock-protected
ring buffer and are only dropped from it after a successful POST. The upload
path builds each batch from a locked snapshot of the ring, so a packet arriving
mid-upload can neither tear a row nor shift which rows get discarded. If the
upload fails the batch is retained and retried; if the buffer fills, the oldest
entries are dropped first.

## Frost states

Thresholds follow the vineyard's growth stage rather than fixed numbers,
following WSU cold-hardiness data: dormant buds tolerate about -25 °C at peak
hardiness, swelling buds damage around -3.9 °C, and green tissue after bud
break dies near -1.2 °C. The base classifies **air temperature** against the
active stage's damage line (`frost`), with `warn` and `watch` lines adding
margin above it. Stages are set over serial (`stage 0-4`) and persist in NVS.

Air, not wet bulb, drives the banner. Wet bulb is the temperature *wet* tissue
reaches, so it is the right number for the irrigation decision and the wrong one
for the damage call: dry buds on a night with no sprinklers running sit near air
temperature. A wet-bulb banner would show flashing red FROST at +2.9 °C air /
40 % RH at bud break, which is an ordinary clear April evening here, and an
alarm that red most nights is an alarm nobody reads by May. Wet bulb keeps its
own coloured row and drives the SPRINKLER verdict, which is the decision it
actually governs. (`BANNER_ON_WET_BULB` in the base firmware restores the old
worse-of behaviour for a block that irrigates all night.)

| State | Meaning | Display |
|---|---|---|
| OK | above the stage watch line | green |
| WATCH | at or below watch | yellow |
| WARNING | at or below warn | orange |
| FROST | at or below frost (tissue damage) | flashing red |
| SENSOR FAULT | flags bit0, measurements NaN | magenta |

## Sprinkler go/no-go and wind machine call

The details panel shows two decision lines alongside wet bulb:

- **SPRINKLER**: OFF / ARMED / GO / TOO LATE. Per the BC Ministry of
  Agriculture frost guide and UC Davis rules, start overhead irrigation as Tw
  approaches +1 °C and run until ice melts naturally (~2.5-3.8 mm/h protects
  down to about -9 °C). Starting once Tw is already deep below zero drives
  tissue colder before latent heat catches up, hence TOO LATE below -3 °C.
- **Inv**: temperature spread across fresh node readings, starred when the
  delta reaches 2 °C. Wind machines only mix air when an inversion exists;
  this tells the grower whether running one tonight does anything.

## Winter freeze mode

With the stage set to DORMANT the system switches to hardiness thresholds
(watch -20 / warn -22.5 / frost -25 °C) and logs deep-freeze episodes to
`/winter.csv` on their own thresholds (-15 °C open, -12 °C close), since the
January 2024 Arctic outflow killed essentially every bud in the Okanagan and
winter events are a distinct insurance record from spring frost. Nightly
per-node minima roll into the same file at 08:00 PST each morning as
`night,...` rows.

## Building

Built with [PlatformIO](https://platformio.org/). Each firmware directory is
its own project, with two environments each:

```bash
cd firmware/sensor_node && pio run -e esp32dev        -t upload   # bench timers
cd firmware/sensor_node && pio run -e esp32dev_field  -t upload   # 10 min cycles
cd firmware/base_node   && pio run -e esp32dev_field  -t upload
```

### Commissioning a node

One binary flashes to every sensor node; identity lives in NVS, not in the
image. Over the serial monitor (the board resets when the monitor opens, so send
within a couple of seconds of the wake banner):

```
node 0        # 0 = top, 1 = mid. Unset nodes report as "??" until you set this
vineyard 0    # site id, only matters once there is a second vineyard
elev 400      # metres ASL, feeds the station-pressure term of the wet bulb
cal -0.4      # ice-bath offset: offset = 0 - reading
```

Two nodes left at the default would both claim the same id, collapse into one
row at the base, and make the inversion delta impossible. `node` with no
argument prints the current role.

On the base: `stage 0-4`, `elev <m>`, `dump` (episode CSV over serial). Short
press on the boot button runs the packet-auth self-test; hold 3 s to dump.

Bench versus field is one switch: `FIELD_BUILD` selects between timer sets in
`firmware/shared/site_config.h`. Field units must be flashed from the
`_field` env; a bench-timer unit in an enclosure wakes every few seconds and
flattens its battery.

CI builds both firmwares in both environments and runs the psychrometrics
tests on every push (`.github/workflows/ci.yml`). The host-side tests live in
`firmware/test_psychrometrics` (`pio test -d firmware/test_psychrometrics`)
and pin the dew point / wet bulb math against reference values.

The base node needs credentials before it will build:

```bash
cp firmware/base_node/include/secrets.h.example firmware/base_node/include/secrets.h
```

Fill in WiFi and InfluxDB details, and optionally a healthchecks.io ping URL
for the independent base-alive alert path (see `cloud/alerts.md`).
`secrets.h` is gitignored.

ESP-NOW and WiFi share one radio, so **the base node's ESP-NOW channel must match
the WiFi channel of the access point it associates with.** Mismatched channels
are the most common reason packets stop arriving.

## Configuration and calibration

Both nodes take commands over USB serial. The base is always listening; a
sensor node listens for the first moments after a monitor-open reset (opening
the serial monitor resets it).

| Command | Node | Effect |
|---|---|---|
| `stage 0-4` | base | growth stage: DORMANT / BUDSWELL / BUDBREAK / SHOOT / BLOOM |
| `stage` | base | show current stage and thresholds |
| `dump` | base | stream both episode CSVs over serial |
| `elev <m>` | both | site elevation in m ASL, feeds the station-pressure term of Tw |
| `cal <degC>` | sensor | temperature offset, applied before Td/Tw are computed |
| `cal` | sensor | show current offset |

Stage and elevation persist in NVS. Calibration procedure: ice bath, probe
stabilized at 0.00 °C, send `cal` minus the reported reading (e.g. reads
+0.3 °C → `cal -0.3`). The offset is applied before the psychrometric solve,
so dew point and wet bulb inherit it.

## OTA updates

Sensor nodes pull firmware over WiFi; no cable after first flash. Telemetry
always comes first: on a check cycle the node sends its reading as usual,
then briefly associates with site WiFi, compares a plain-text integer at
`OTA_VERSION_URL` against its built-in `SENSOR_FW_VERSION`, and pulls
`OTA_FW_URL` via HTTPUpdate when behind. Any failure returns to the normal
sleep cycle; checks are skipped under 3500 mV battery.

To ship a release:

1. Bump `SENSOR_FW_VERSION` in `firmware/sensor_node/src/main.cpp`.
2. Copy `include/ota_config.h.example` to `ota_config.h` (gitignored) and
   fill in site WiFi plus both URLs. Any static host works for the pair of
   files: version file contains just the number, binary is
   `.pio/build/esp32dev_field/firmware.bin`.
3. Nodes pick it up within `OTA_CHECK_CYCLES` (hourly in field); the first
   boot after any reset always checks.

Rollback is real: updated images boot in pending-verify state and are only
confirmed after their first successful send, so a build that cannot reach the
base reverts to the previous partition instead of sticking.

The base node has no OTA yet; it lives on a bench with USB access. ESP-NOW
relay from the base (for sites without node-visible WiFi) is the pre-
commercial work item.

## Hardware

- ESP32-WROOM-32U dev boards
- SHT4x temperature/humidity probe on I2C (SDA 21, SCL 22)
- ST7789 320x240 TFT on the base node, driven via TFT_eSPI

Sensor nodes are intended for solar and 18650 power in IP65 plastic enclosures.
Metal enclosures block 2.4 GHz.

## Status

Field-tested prototype, not a certified product. Frost alerting is only as
reliable as the link and the power budget behind it. Do not use this as the sole
input to a decision that a crop depends on.

## License

Copyright (C) 2026 Sukhman Herr

Licensed under the GNU General Public License v3.0. You may use, modify, and
redistribute this firmware, but any derivative work must also be released under
the GPL-3.0. See [LICENSE](LICENSE).

For commercial licensing outside these terms, contact the author.
