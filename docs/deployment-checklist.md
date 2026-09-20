# Deployment validation checklist

Nothing in this repo is verified on hardware beyond early bench sessions.
Run every line here before an enclosure closes. Order matters: cheaper tests
first, destructive ones last.

## 0. Bench bring-up (per board)

- [ ] Flash `esp32dev` envs (bench timers), open serial at 115200.
- [ ] **Set the node role before anything else**: `node 0` (top) or `node 1`
      (mid), then `vineyard <n>`. A fresh node boots with the role UNSET and
      reports as `??` at the base. Two nodes left unset, or both set to the
      same id, collapse into one NodeTrack: fabricated loss counts and an
      inversion delta that can never be computed. Confirm with `node`.
- [ ] Base boots: banner shows stage/elev lines, WiFi+NTP go OK or degrade honestly.
- [ ] Sensor wakes: wake count, T/RH/Td/Tw lines, send OK, jittered sleep seconds visible.
- [ ] Base RX line shows `seq= lost= sprk= inv=`; status bar node ages tick.

## 1. Calibration drill (ice bath)

- [ ] Crushed ice + distilled water, stirred, probe tip mid-bath 3+ min.
- [ ] Note reported temp on each node across several wakes; compute offset = 0 - reading.
- [ ] Send `cal <offset>` within ~2 s of opening the monitor (board resets on monitor open).
- [ ] Verify next-wake reading reads 0.00 C +-0.05 and Tw/Td moved consistently.
- [ ] Repeat against a second reference point if available (e.g. boiling-water
      altitude-corrected) to catch slope error, not just offset.

## 2. Link checks

- [ ] `ESPNOW_CHANNEL` == router channel; base heartbeat prints matching ch.
      The base warns at boot and shows `chX!=Y` in red on the status row when
      they disagree. **Pin the router to a fixed channel**: auto-channel
      selection is the consumer default and re-picks on reboot, which takes
      every node off the air with no other symptom.
- [ ] Range walk: carry a node to the farthest intended mount point, confirm
      RX continues (watch base serial silence counter).
- [ ] Silence drill: power off one node >3 cycles -> `ALERT: top silent` on
      serial, status-bar cell red; power back -> `CLEAR:` line. Grafana rule
      fires only when cloud path is live.

## 3. Fault-path drills

- [ ] Disconnect SHT40 SDA mid-run: node sends fault packets (`flags` bit0),
      base banner goes SENSOR FAULT magenta, dashed readouts, Influx rows
      lose temp fields but keep liveness fields.
- [ ] Hold SDA low before a wake (jumper to GND): expect `i2c: SDA held low,
      recovering bus` and a clean read after recovery.
- [ ] Spoof check: transmit a garbage/garbled frame from a third board ->
      `AUTH FAIL ... dropped`, nothing else reacts.
- [ ] Short-press the base boot button: `selftest: sign+verify PASS, tamper
      rejected PASS`. Cheap standing check that the auth path is live before
      trusting the spoof drill above.

## 4. Frost E2E (freezer)

- [ ] Node in freezer beside a reference thermometer; watch stage thresholds:
      WATCH -> WARNING -> FROST transitions at the active stage's lines.
- [ ] Episode opens at warn line, minT/minTw track the true minimum,
      closes with hysteresis on warm-up; row lands in `/frost.csv`
      (`dump` over serial).
- [ ] Condensation on probe after removal: readings recover; note whether a
      heater pulse is needed (SHT40 has one, unused today).

## 5. OTA dry run

- [ ] Serve version file + bin locally (any static server); fill
      `ota_config.h`; bump `SENSOR_FW_VERSION`.
- [ ] Confirm `ota: latest=N mine=N-1` then pull; node reboots into new image.
- [ ] Rollback drill: flash an intentionally broken build (e.g. send always
      fails) via OTA; confirm it reverts on its next cycle because the image
      is never confirmed valid.
- [ ] Battery gate: set battery_mv constant below 3500 in a test build;
      confirm `ota: skipped`.

## 6. Field flash procedure

- [ ] Rebuild BOTH projects from `esp32dev_field`; bench-timer units in
      enclosures are the classic silent killer.
- [ ] Sensor and base must carry the same `SENSOR_PACKET_VERSION`; mismatched
      pairs reject frames silently at the length gate.
- [ ] Re-set `node <n>` on every sensor after a field flash if NVS was erased
      (`pio run -t erase` wipes it; a plain upload does not).
- [ ] Fill real secrets.h (WiFi/Influx/healthchecks URL) and ota_config.h.
- [ ] `elev <site>` on every device; `stage <n>` matching block phenology.
- [ ] Confirm in Grafana that both nodes appear with distinct `node_id` tags and
      that `frost_state` and `lost` are populated. If `lost` climbs steadily on
      one node, that is a link problem, not a sensor problem.
