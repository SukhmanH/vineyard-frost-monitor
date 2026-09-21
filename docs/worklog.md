# Worklog

Autonomous-session journal per AGENTS.md. Newest iterations on top.
The AWAITING APPROVAL section at the bottom is the commit ledger: the user
approves batches, nothing is ever committed without that.

## Iteration 3 - 2026-09-16 (grower overview on the base TFT)

Triggered by a fresh audit pass looking for grower-facing value. The highest-
impact gap was not a missing sensor, it was what the screen chooses to show.

Learned:
- The old big readout displayed the LAST packet to arrive. With top/mid on
  independent wake jitter, "last" is whoever transmitted most recently, so a
  warm mid reading could occupy the screen all night while the top of the
  slope sat three degrees into frost. For a single glance at the barn wall,
  the number the grower needs is the coldest fresh reading, not the newest.
- Freshness by nodeSilent() (any packet) is insufficient: a node whose probe
  died keeps transmitting fault packets, stays green on the health row, and
  would govern the overview with an hours-old temperature. Freshness must be
  measured from the last packet with a good sensor read.

Changed (all in firmware/base_node/src/main.cpp):
- New readFreshOverview(): scans non-base nodes, returns the coldest node
  whose last GOOD packet is younger than NODE_SILENCE_MS. Skips NaN temp/Tw.
- NodeTrack gains lastGood (packet) + lastGoodMs; set in the recv path
  alongside lastTemp/lastTw.
- renderPacket() rewritten around the overview: banner classifies the
  coldest fresh node's air temp (BANNER_ON_WET_BULB=1 still compiles and
  restores worse-of(T,Tw) on that node), the Tw row and details/sprinkler
  rows render from the governing node's lastGood packet, so the screen is
  one story instead of a mix of last-arrival fields.
- drawTempOverview(): big readout is the coldest fresh node with an
  "@top/@mid" provenance tag; all-stale shows "--.- C" instead of a lying
  number.
- loop() freshness tick every 5 s: the screen ages out the readout on its
  own clock, so a node going silent clears the banner without waiting for
  another packet to trigger a repaint.
- Pre-existing em dash in a comment fixed (style rule).

Evidence:
- All four envs green after every step (esp32dev + esp32dev_field, both
  projects). Base RAM 26.3 %, flash 79.2 %. BANNER_ON_WET_BULB=1 variant
  compiled once with esp32dev, then reverted.
- Self-diff against a pre-edit snapshot reviewed line by line; caught and
  fixed a BOM reintroduced by a PowerShell Set-Content pass and a merged
  drawBanner line from an early edit.
- UNVERIFIED-ON-HARDWARE: everything visual and behavioural. No board
  attached; the ice-box drill in docs/deployment-checklist.md should add a
  two-node case (cold top, warm mid) to watch the @name switch.

Uncertain:
- drawTempOverview provenance tag can overlap the big temp at extreme
  strings; "@top"/"@mid" widths leave enough margin, "UNSET" ids cannot be
  governing (never in nodes[]), but a future 4th node name would need a
  layout check.
- The 5 s tick calls renderPacket(latched) which redraws the status bar
  every packet; flash timing for STATE_FROST is driven by renderPacket's
  reset of lastFlashMs plus loop's own flash block, unchanged.

Next investigation:
- Backlog #9 (base self-read SHT40) remains the top structural gap: it
  fills NODE_BASE and gives the inversion delta a third endpoint.
- Schema v4 (#4) still deliberately unapplied.

Top priority:
- User approval of the ledger below.

## Iteration 2 - 2026-08-27 (external review pass: correctness fixes)

Triggered by a full review of the working tree rather than a new feature. Fixed
every defect found, firmware through cloud through docs. Highest-value item was
not a missing feature: it was that two shipped alarms were wired backwards.

Learned:
- Grafana classic_conditions with noDataState: Alerting needs a threshold that
  real data can NEVER satisfy. The three silence rules used `gt -1000000`,
  which every real temperature satisfies, so they sat in Alerting permanently
  while nodes were healthy. `lt -1000000` is the correct polarity. The design
  note in the file was right; the implementation inverted it.
- Tw <= T holds unconditionally (bisection bracket is [Td, T]) and classify()
  is monotonic, so worstState(classify(T), classify(Tw)) reduces exactly to
  classify(Tw). The "worse of air and wet bulb" banner was wet-bulb-only with
  the air term as dead code. Quantified at 400 m: at BUD_BREAK the FROST line
  trips at +2.9 C air / 40 % RH, +3.8 C at 30 % RH. That is an ordinary clear
  April evening here, so the banner would have been red most nights.
- `platform = espressif32` unpinned resolves to the latest release on a clean
  CI runner (Arduino core 3.x / IDF 5.x). Both firmwares use core-2.x-only
  APIs: esp_task_wdt_init(uint32_t, bool) and the (const uint8_t *mac, ...)
  ESP-NOW recv callback. Local was green only because 6.13.0 happened to be
  installed. CI would have failed on its first ever run, and the cppcheck
  job's continue-on-error would not have masked it.

Changed:
- ASSUMPTION REVERSED (AGENTS.md rule 4, backlog #15 banner/Tw item): banner
  now classifies AIR temperature. Wet bulb is the temperature wet tissue
  reaches, so it governs the irrigation decision, not the damage call for dry
  tissue. Tw keeps its own coloured row and drives the SPRINKLER verdict,
  unchanged. BANNER_ON_WET_BULB restores the old behaviour in one line for a
  block that irrigates all night.
- cloud/grafana-alert-rules.yaml: three inverted evaluators fixed; sensor-fault
  reducer last -> max and battery reducer last -> min (with >1 node, `last`
  picked an arbitrary series, so a fault on the wrong node was missed); added
  frost-critical, frost-warning, frost-sprinkler-window. Eight rules total.
- THE PRODUCT HAD NO FROST ALERT. Five rules existed, all liveness or hardware
  health. cloud/alerts.md already documented routing for a FROST class that was
  never written. Frost alerting now works off a new frost_state field that the
  base computes against the ACTIVE growth stage, because Grafana cannot know
  the stage (it lives in base NVS) and a second copy of STAGE_THRESHOLDS in
  Flux would go stale the moment the grower types `stage 3`.
- Role-on-NVS done (backlog #5, was open): sensor node_id/vineyard_id load from
  NVS with node/vineyard serial commands, default NODE_ID_UNSET. Previously
  MY_NODE_ID was a hardcoded NODE_MID with a TODO, so one image could only ever
  be one node. Consequence nobody had noticed: inversionDelta() requires two
  fresh distinct nodes, NODE_BASE never reports, so the inversion delta and the
  wind-machine call could never fire on any deployment. A headline feature was
  unreachable, not broken.
- Influx payload gained seq, lost, frost_state, stage. seq was never uploaded
  at all, so the dashboard's "Reporting gaps by node" panel queried a field
  that does not exist and was permanently empty, and packet loss lived only on
  base serial.
- buildBatchPayload now returns consumed as well as built. Rows skipped by the
  timestamp floor were consumed from the head but not counted, so the drop math
  under-dropped and re-uploaded good rows every cycle. Pre-NTP rows are now also
  dropped in the built == 0 path instead of sitting at the head forever.
- `up:` age now measured from lastPostOkMs, not the last attempt. A base that
  had not uploaded in six hours displayed up:3s.
- nodeSilent(): never-seen branch anchored to bootMs. `millis() >
  FIRST_SEEN_GRACE_MS` inverted at the 49.7 day wrap and marked a node that had
  NEVER reported as alive. A frost season is ~90 days.
- recv callback publishes a `latched` copy under bufMux; loop() no longer reads
  `incoming` while the next frame lands in it.
- tryPostBatch copy-out is two memcpys instead of a 128-iteration modulo loop,
  shortening the interrupts-off window.
- Base button short-press: the old "self packet" built an UNSIGNED frame and
  sent it unicast to the sensor's MAC, where nothing listens and which could
  never loop back to our own recv callback. Dead since HMAC landed. Replaced
  with selfTestAuth(): sign, verify, tamper, verify-rejected, PASS/FAIL on
  serial. Complements the spoof drill in the checklist.
- ESPNOW_CHANNEL moved to shared/site_config.h; base warns at boot and shows
  chX!=Y in red when the router has drifted off the nodes' fixed channel. That
  failure previously looked identical to every node dying at once.
- ci.yml stubs ota_config.h for sensor builds. The entire maybeRunOta() body is
  behind #if OTA_ENABLED and had never been compiled by CI even once.
- platform pinned to espressif32@6.13.0 in all five projects.
- Docs corrected against code: README claimed packet_version enables mixed-
  version parsing (base hard-rejects on length), claimed episodes open at +1 C
  and close +2 C (actually stage warn/watch lines), called the ring buffer
  mutex-protected (spinlock), and described the banner as worse-of. alerts.md
  said "four rules" and documented a 20 min / 30 min silence window against a
  YAML that used 40 min. influx-schema.md proposed downsampling 10-minute raw
  data to 5-minute aggregates. deployment-checklist.md never mentioned setting
  node id at all, so following it verbatim shipped two nodes both claiming mid.

Evidence:
- Four-env pio builds green after every step, including a run with ota_config.h
  present so the OTA path actually compiles (it does). Base RAM 85004 -> 86064
  bytes, flash 79.2% -> 79.1%.
- grafana-alert-rules.yaml parses under PyYAML: 8 rules, no duplicate uids,
  every rule's condition refId resolves, evaluator/reducer pairs printed and
  eyeballed.
- psychrometrics.h re-verified independently: Python reimplementation of the
  exact algorithm reproduces every constant in test_psychrometrics.cpp inside
  its stated tolerance, and the Td <= Tw <= T sweep passes at all 40 points.
  That math was already correct and was not touched.
- Banner threshold table computed from the same reimplementation (air temp at
  which each stage line trips, per RH) is what justifies the banner change.

Uncertain:
- Grafana provisioning field names still UNVERIFIED against a live instance.
  The polarity fix is reasoned from classic_conditions semantics, not observed
  firing. First import must confirm the silence rules sit in Normal while data
  flows. Written into the acceptance table in alerts.md.
- frost_state classifies rows under the stage active at UPLOAD, not at receive.
  For a 5 min batch these are the same stage except across a manual stage
  change; accepted deliberately, noted in influx-schema.md.
- The banner change is a product judgement, not a measurement. It is one
  #define to revert and the reasoning is in the code.

Failed-and-why:
- Could not run cppcheck locally (not installed on this machine), so the CI
  static-analysis baseline is still untriaged. Unchanged from iteration 1.
- Could not run the native Unity tests locally (still no gcc). Verified the
  expected values by independent reimplementation instead, same method as
  iteration 1.

Next investigation:
- Base self-read SHT40 (#9): now the single biggest gap, because it is what
  fills NODE_BASE and gives the inversion delta a third endpoint.
- Power budget December math (#11), replay defense (#10).

Top priority:
- User approval of the ledger below. Then first CI run (it should now pass,
  where before the pin it could not have) and a live Grafana import to confirm
  the silence rules are Normal while healthy.

## Iteration 1 - 2026-08-25 (provisioning, design, handoff)

Learned:
- PyYAML exists locally, so CI and Grafana YAML can be validated before push;
  no local gcc remains the ceiling for native tests.
- Grafana provisioning supports `noDataState: Alerting`, which is a cleaner
  silence detector than any threshold gymnastics.

Changed:
- cloud/grafana-alert-rules.yaml: five provisioned rules (top/mid silent,
  catch-all dead, sensor fault, battery low) with acceptance tests added to
  cloud/alerts.md. Backlog #2 closed as far as possible without a live
  Grafana instance.
- .github/workflows/ci.yml: cppcheck job, non-blocking
  (`continue-on-error: true`) until first CI run is triaged. Backlog #12 done
  pending that run.
- docs/schema-v4.md: full bump design (ground temp int16 x100 + fw_version,
  48 B total, dual-length migration window). RSSI-in-packet explicitly
  rejected with rationale (receiver property). Backlog #4 designed, not
  applied by design.
- docs/deployment-checklist.md: hardware-in-loop drill list. Backlog #3
  drafted; execution requires boards.
- docs/HANDOFF.md: cross-engineer/cross-AI state document.

Evidence:
- Both YAML files parse under PyYAML; rule list + noDataState fields verified
  programmatically.
- No firmware source changed this iteration; last known build state green in
  all four envs (re-verified after this iteration).

Uncertain:
- Grafana provisioning field names against the actual running Grafana
  version (documented in-file; diff one UI-exported rule first).
- cppcheck baseline cleanliness on CI (suppressed system includes; unknown
  Arduino macro noise).

Failed-and-why:
- Nothing failed this iteration. (Earlier same-day note: local native test
  run is impossible without gcc; expected-value verification was done via an
  equivalent Python computation instead.)

Next investigation:
- Power budget numbers (#11), base self-read design (#9), role-on-NVS (#5).

Top priority:
- User approval of the AWAITING APPROVAL ledger below, then OTA dry run on
  real hardware per deployment-checklist section 5.

## Iteration 0 - 2026-08-25 (baseline: the pre-journal session)

Recorded for continuity since it predates this journal. Full detail lives in
git history once approved; summary here.

Changed: schema v3 (seq/flags/HMAC auth, 44 B); ring-buffer race fix with
exact-prefix drop; per-node liveness/loss/silence alarm; task watchdogs
retaken from the core's 5 s default on both nodes; I2C bus recovery +
Wire timeout; wake jitter; sensor fault packets; worst-of(T,Tw) banner;
stage-based WSU thresholds w/ NVS + serial cmds; winter freeze mode with
/winter.csv episodes + night minima; sprinkler GO/ARMED/OFF/TOO LATE;
inversion delta; LittleFS episode logs + rotation + serial dump; healthchecks
ping; bench/field config split via site_config.h + _field envs; cal/elev NVS
commands; OTA Option A with pending-verify confirm-after-success semantics;
host psychrometrics tests; CI workflow; cloud docs + dashboard JSON.

Key evidence: four-env builds green repeatedly; test constants verified via
Python reimplementation; core sdkconfig inspected to confirm TWDT defaults
and CONFIG_APP_ROLLBACK_ENABLE (drove the confirm-after-send design).

## Open questions

1. Commit approval for the ledger below (the only true blocker).
2. Grafana version in use, so provisioning can be trusted end-to-end.
3. Site WiFi reachability at node mount points (determines whether OTA A is
   viable or Option B jumps the queue).
4. Battery chemistry decision (Li-ion vs LiFePO4) - affects the OTA 3500 mV
   gate meaning and TP4056 cold-charge risk.

## Backlog (rolling)

| # | Item | Status |
|---|---|---|
| 2 | Grafana provisioning | 8 rules incl. frost; polarity bug fixed; UNVERIFIED live import |
| 3 | Deployment checklist | drafted; needs hardware runs |
| 4 | Schema v4 | designed; deliberately unapplied |
| 5 | Role-on-NVS | DONE iter 2; unblocks the inversion delta |
| 6 | Multi-vineyard audit | open |
| 7 | Time-to-threshold prediction | open |
| 8 | ECCC forecast fusion | open |
| 9 | Base self-read SHT40 | open |
| 10 | Replay defense evaluation | open |
| 11 | Power budget December math | open |
| 12 | cppcheck in CI | non-blocking; platform now pinned so CI can actually run |
| 13 | Influx retention plan | open |
| 14 | OTA Option B design | blocked behind v4 application |

## AWAITING APPROVAL

Proposed commit series covering the entire working tree, revised after the
iteration 2 review pass. Nothing has been committed yet, so iteration 2's fixes
fold into the same commits rather than sitting on top as fixups. Order matters
only for review sanity; C1 must precede C2/C3 (shared headers first).
All commits: verified by four-env pio builds on this machine unless noted;
hardware-dependent claims labeled in HANDOFF.md.

FLASH ORDERING FOR THE WHOLE SERIES: base and both sensor nodes must be flashed
together. SENSOR_PACKET_VERSION is unchanged at 3 and the wire format is
untouched, so a stale node still talks to a new base, but the base will not
compute an inversion delta until at least two nodes carry distinct NVS roles.
After flashing each sensor node, set its role over serial before mounting it:
`node 0` (top) or `node 1` (mid), then `vineyard <n>`, `elev <m>`, `cal <c>`.
A node with no role transmits as NODE_ID_UNSET and shows as `??` at the base.

### C1 shared: wire schema v3, auth, site config, tests-backed math
Files: firmware/shared/sensor_packet.h (M), firmware/shared/psychrometrics.h
(A), firmware/shared/packet_auth.h (A), firmware/shared/site_config.h (A),
firmware/shared/dew_point.h (D)
Why: single source of truth for the wire format, HMAC signing/verification,
psychrometric math, and bench/field timing split. dew_point.h superseded by
psychrometrics.h earlier in the season. site_config.h now also owns
ESPNOW_CHANNEL so the base can detect a router channel drift instead of just
going quiet.
Build status: green (header-only, exercised by C2/C3 builds and C4 tests).
Flash ordering: none yet; consumers land next.

### C2 sensor_node: v3 TX, resilience, calibration, role-on-NVS, OTA pull
Files: firmware/sensor_node/src/main.cpp (M),
firmware/sensor_node/platformio.ini (M),
firmware/sensor_node/include/ota_config.h.example (A), .gitignore (M)
Why: seq/flags/auth signing, fault packets, I2C recovery, jittered sleep, task
watchdog, NVS cal/elev with serial listener, OTA Option A with
confirm-after-success rollback semantics. Iteration 2 adds role-on-NVS
(node_id/vineyard_id in NVS, `node`/`vineyard` commands, NODE_ID_UNSET default)
which closes backlog #5 and is what makes a second node, and therefore the
inversion delta, possible at all. Platform pinned to espressif32@6.13.0.
Build status: green, esp32dev and esp32dev_field, with and without
ota_config.h present.
UNVERIFIED-ON-HARDWARE: serial listener window, OTA flow end-to-end, role
persistence across a real deep-sleep power cycle.

### C3 base_node: liveness, stages, winter mode, episodes, decisions UI
Files: firmware/base_node/src/main.cpp (M), firmware/base_node/platformio.ini (M)
Why: copy-out batch upload; NodeTrack + silence alarm; HMAC drop gate; stage
thresholds + winter freeze mode; spring/winter episode CSVs with rotation and
deferred writes; sprinkler verdict + inversion delta; healthchecks ping;
watchdog retake; NTP timestamp floor.
Iteration 2 corrections folded in:
- banner classifies AIR temp, not worse-of (which reduced to Tw-only and would
  have shown FROST at +2.9 C air / 40 % RH at bud break). BANNER_ON_WET_BULB
  reverts it in one line.
- Influx payload gains seq, lost, frost_state, stage. seq was never uploaded,
  which left a dashboard panel permanently empty and packet loss invisible.
- buildBatchPayload returns consumed as well as built, fixing an under-drop that
  re-uploaded rows; pre-NTP rows now actually leave the ring.
- `up:` age from last SUCCESSFUL post, not last attempt.
- nodeSilent() never-seen branch anchored to bootMs (49.7 day wrap bug).
- recv callback publishes a latched copy; loop() no longer reads a struct that
  is being overwritten.
- copy-out is two memcpys, shorter interrupts-off window.
- button short-press runs selfTestAuth() instead of sending an unsigned packet
  nothing listened for.
- boot warning + red `chX!=Y` when the router leaves the nodes' ESP-NOW channel.
- Platform pinned to espressif32@6.13.0.
Iteration 3 folded in:
- Grower overview: banner, big readout, Tw row, details and sprinkler verdict
  all derive from the coldest node whose last GOOD packet is fresh, with an
  @name provenance tag, instead of the last packet to arrive. 5 s freshness
  tick ages the screen out when nodes go silent.
Build status: green, esp32dev and esp32dev_field. RAM 26.3%, flash 79.2%.
UNVERIFIED-ON-HARDWARE: everything behaviour-level. Nothing here has met a
board since these edits.

### C4 tests: host-side psychrometrics pins
Files: firmware/test_psychrometrics/platformio.ini (A),
firmware/test_psychrometrics/test/test_psychrometrics.cpp (A)
Why: the wet-bulb number decides sprinklers; pin it. Expected values
cross-checked twice now via independent Python reimplementation (iteration 1
and again in iteration 2); execution happens in CI (no local gcc).
Build status: not locally executable. Unchanged by iteration 2.

### C5 ci: matrix builds, native tests, cppcheck
Files: .github/workflows/ci.yml (A)
Why: two firmwares sharing headers should fail CI, not the bench. cppcheck
non-blocking until triaged. Iteration 2 adds an ota_config.h stub step so the
sensor's OTA path is compiled at all, which it never was.
Build status: NOT YET RUN. The platform pin in C2/C3 is what makes this job
capable of passing; unpinned it would have resolved Arduino core 3.x and failed
on esp_task_wdt_init and the ESP-NOW recv callback signature.

### C6 cloud: schema notes, alert path, dashboard, provisioning
Files: cloud/influx-schema.md (A), cloud/alerts.md (A),
cloud/grafana-dashboard.json (A), cloud/grafana-alert-rules.yaml (A)
Why: repo conventions promised these; alerting becomes mechanical import plus
written acceptance tests. Iteration 2 fixes the three inverted silence
evaluators (gt -> lt, they fired permanently while healthy), corrects two
reducers, and adds the three rules the product was missing: frost-critical,
frost-warning, frost-sprinkler-window. Eight rules total.
Build status: YAML and JSON both parse; 8 rules, no duplicate uids.
UNVERIFIED: live Grafana import. First import must confirm the silence rules
read Normal while packets flow.

### C7 docs: README refresh, AGENTS master prompt, handoff, designs
Files: README.md (M), AGENTS.md (A), docs/HANDOFF.md (A),
docs/schema-v4.md (A), docs/deployment-checklist.md (A), docs/worklog.md (A)
Why: any future engineer or AI gets current instructions, full state, and the
validation drills. PROJECT.md intentionally stays gitignored. Iteration 2
corrects four README claims that contradicted the code, the alerts runbook's
rule count and silence window, an impossible downsampling suggestion, and adds
the node-role commissioning step the checklist was missing entirely.
Build status: n/a.

Not included: newideas.md (user scratch file, left untracked by choice).

---

## 2026-09-19 Bench session: channel fix, hardware bring-up, schema v4 applied

### Learned (verified on hardware this session)

First end-to-end verification on real boards. Everything below was reasoned or
build-only before today:

- ESP-NOW link, HMAC auth, SHT40 read, psychrometrics, Influx POST: all work.
  Base logged `RX ... T=26.77C RH=62.7% Td=19.06C Tw=21.38C` with seq
  incrementing and `lost=0`, and `POST: 204 OK (226 bytes)`.
  Td < Tw < T ordering at 63% RH is consistent, so the Magnus/psychrometric
  path produces sane numbers on device, not just non-NaN ones.
- Fault-packet path works as designed: with the DS18B20 absent the SHT40 also
  failed (`i2cRead returned Error 263` = ESP_ERR_TIMEOUT), the node retried 3x,
  sent a flagged NaN packet, and the base rendered it without crashing.
- NODE_ID_UNSET path works: unprovisioned node transmits as 255, base renders
  `node=??` and keeps it out of the liveness table. Still unprovisioned as of
  session end; `node 0` was never successfully sent.

### Changed

1. ESPNOW_CHANNEL 1 -> 9 (site_config.h). The site router (TP-Link, LAN
   192.168.68.1) auto-selected ch9; the base follows the router, sleeping nodes
   cannot, so RX was dead. User could not locate the channel setting in the
   router UI, so the firmware moved instead.
2. Schema v4 applied, bundling ground_temp_x100 + fw_version (see
   docs/schema-v4.md). DS18B20 driver added to the sensor node.

### Evidence

- All four envs build green (esp32dev + esp32dev_field, both projects).
- static_assert(sizeof(SensorPacket) == 48) compiles, so the packed layout is
  exactly as designed: 28 v3 bytes + 2 + 1 + 1 + 16 auth.
- Channel fix verified on hardware: `READY ... channel 9`, no WARN, real RX.

### Uncertain / UNVERIFIED-ON-HARDWARE

- The entire v4 change. Written and compiled after the boards were last
  flashed; no v4 frame has ever been on air.
- DS18B20 driver: bit-banged 1-Wire, timings from the Maxim datasheet, never
  run against a real probe. Ice-bath validation still owed.
- The v3-acceptance branch in the base. Its correctness depends on
  packet_auth_verify_len being given the sender's signed length; reasoned, not
  observed, because no v3 node will exist again once both boards are reflashed.
  Worth testing deliberately before trusting it in a mixed-version field.

### Failed and why

- Two attempts to patch main.cpp via bash heredoc corrupted C string literals:
  the shell collapsed backslash-n into real newlines inside Serial.printf
  strings, producing "missing terminating character" on four lines. Fixed by
  writing the patch script to a file instead of piping it through a heredoc.
  Lesson: heredoc + Python + C escapes is three escaping layers, use a file.

### Next investigation

1. Provision the node id (`node 0`) - blocks per-node tracking and inversion
   delta, both of which read as empty right now.
2. Flash v4 to both boards and confirm ground temp appears end to end.
3. Ice-bath drill for the DS18B20 (docs/deployment-checklist.md).
4. Pin the router channel. ch9 in firmware matches the router today, but
   TP-Link re-runs auto-selection on reboot, which silently kills RX.
   This replaces "fixed ch1" in the assumption list; the assumption was not
   that ch1 was right, it was that the router would hold still.

### Current top priority

Pinning the router channel, not more firmware. The link is one router reboot
away from dying silently, and the failure mode is a frost night with no data.

---

## AWAITING APPROVAL

### D1 firmware: ESP-NOW channel 1 -> 9 to match site router

Commit message:

    firmware: move ESP-NOW to channel 9 to match site router

    The base follows the router's channel once associated; deep-sleeping
    sensor nodes cannot, so the two must agree by construction. The site
    router auto-selected ch9 and its UI did not expose a manual channel
    setting, so the firmware moves rather than the router.

    This is a workaround, not a fix. Auto-channel selection re-runs on
    router reboot, so RX can die silently at any time. Pinning the router
    to a fixed channel remains the real answer.

    Verified on hardware: base and node both on ch9, packets received,
    Influx POST 204.

Files:
- firmware/shared/site_config.h (M): ESPNOW_CHANNEL 1 -> 9, one line.

Build status: all four envs green (esp32dev + esp32dev_field, both projects).
Flash ordering: BOTH boards together. A node on ch1 and a base on ch9 do not
talk. Already flashed and verified this session.

### D2 firmware: apply schema v4 (ground probe + fw_version)

Commit message:

    firmware: apply schema v4 with DS18B20 ground probe and fw_version

    Frost forms at ground level first, so a probe at the canopy floor gives
    earlier warning than the SHT40 at 1.5 m. Bundled with fw_version rather
    than spending the bump on one field, per docs/schema-v4.md.

    SensorPacket grows 44 -> 48 bytes: int16 ground_temp_x100 (0.01 C steps,
    GROUND_TEMP_INVALID sentinel), uint8 fw_version, uint8 reserved.

    The base accepts both 44- and 48-byte frames during the rollout so it can
    be flashed first and nodes migrated one at a time. v3 signed its own
    28-byte prefix and v4 signs 32, so verification now takes the sender's
    signed length explicitly; using the v4 offset for a v3 frame would reject
    every legitimate old frame as a forgery.

    DS18B20 is bit-banged 1-Wire on GPIO4 rather than pulling in a library:
    the protocol is three primitives and a library adds its own timing
    assumptions. 11-bit resolution (0.125 C, 400 ms) keeps awake time down;
    the 0.5 C decisions this feeds do not need 12-bit. Reads are CRC-8
    checked and retried like the SHT40, and the 85.0 C power-on default is
    treated as a failed conversion.

    UNVERIFIED ON HARDWARE: no v4 frame has been on air and the DS18B20
    driver has never met a real probe.

Files:
- firmware/shared/sensor_packet.h (M): v4 fields, VERSION 4,
  SENSOR_PACKET_V3_SIZE, PKT_FLAG_GROUND_FAIL, GROUND_TEMP_INVALID,
  static_assert 44 -> 48.
- firmware/shared/packet_auth.h (M): packet_auth_verify_len(); the existing
  packet_auth_verify() delegates to it, so no other call site changes.
- firmware/sensor_node/src/main.cpp (M): DS18B20 driver (reset/read/write
  primitives, Dallas CRC-8, scratchpad read), readGroundTemp() retry wrapper,
  populates the three new packet fields.
- firmware/base_node/src/main.cpp (M): dual-length RX gate, v3 field
  back-fill, length-correct auth verify, ground temp on the RX serial line
  and TFT-adjacent log, ground_temp_c + fw_version in both Influx line
  builders (field omitted when invalid, since line protocol has no NaN).
- docs/schema-v4.md (M): NOT APPLIED -> APPLIED, plus the auth-length note
  that the original design missed.

Build status: all four envs green. static_assert confirms the 48-byte layout.

Flash ordering: base FIRST (it accepts both lengths), then the sensor node.
Flashing the node first leaves it sending 48-byte frames to a base that only
accepts 44, and every frame is dropped at the length gate.

Not included: the node-id provisioning step (`node 0`), which is a runtime
NVS action, not a code change.

---

## 2026-09-20 Bench session 2: v4 verified on hardware, 1-Wire timing bug, battery ADC

Supersedes the UNVERIFIED caveats in the 2026-09-19 entry. Everything v4
claimed as reasoned-only has now been observed on real boards.

### Learned

- Schema v4 works end to end: base logs `ver=4 fw=1`, ground temp renders,
  and Influx accepts the new fields (`POST: 204 OK`). InfluxDB's field list
  shows ground_temp_c and fw_version alongside the v3 fields.
- The DS18B20 driver shipped yesterday was WRONG in a way that compiled,
  passed CRC, and produced believable numbers. First bench run gave
  gnd = 12.38, 11.13, 3.25, -0.25, -5.25, -8.25, ... while the SHT40 sat
  steady at 27.7 C. Root cause: the read slot sampled ~13 us after the
  falling edge. The DS18B20 holds its bit for only 15 us, and the RC rise
  through the 4.7k pull-up eats into that, so the sample landed after the
  slave released the line. Dallas CRC-8 is 8 bits, so garbage passed often
  enough to look like data.
  Fix: sample at ~9 us, widen the write-1 slot 6 -> 8 us for Arduino HAL
  call overhead, and validate the scratchpad's datasheet-fixed bytes
  (sp[5]==0xFF, sp[7]==0x10) plus the config register readback rather than
  trusting CRC alone. After the fix: gnd=25.38 C steady across a dozen reads
  against 24.95 C air, and an unplugged probe now reports honest read
  failures instead of numbers.
  Lesson worth keeping: an 8-bit CRC is not a correctness oracle on a
  marginal bus. Check what the protocol guarantees is constant.
- Battery ADC works. eFuse Vref calibration is present on this chip
  (`batt: adc cal=eFuse Vref`). Divider on GPIO34 reads 3138-3312 mV against
  a 3V3 rail, spread consistent with ADC noise at this scale.
- The OTA battery gate fired correctly for the first time:
  `ota: skipped, battery 284mV too low`. It had been inert for the entire
  project, because battery_mv was hardcoded to 3900 and never below 3500.

### Changed

1. DS18B20 1-Wire read/write slot timings + scratchpad validation.
2. Battery sensing: calibrated ADC read on GPIO34 (esp_adc_cal, median of 9),
   replacing the hardcoded 3900 placeholder.
3. LiFePO4 thresholds in site_config.h. This resolves the standing backlog
   assumption about the OTA gate: 3500 mV was a Li-ion number and sits ABOVE
   a 1S LiFePO4's normal 3.3 V plateau, so it would have refused OTA on a
   healthy cell for the node's entire service life. Now 3100 mV, below the
   plateau and above the ~3.0 V knee. Confirmed against the BOM (TP5000 in
   3.6 V mode, Soshine LiFePO4 18650).
4. PKT_FLAG_BATT_LOW so a cell at the knee is visible server-side.

### Evidence

- All four envs green after every step.
- gnd steady at 25.38 C vs 24.95 C air, a plausible sensor-to-sensor offset,
  where the pre-fix driver wandered over a 20 C range in 90 seconds.
- bat 3138-3312 mV on a known 3V3 rail through a 1:1 divider.

### Uncertain

- Divider is 4.7k/4.7k, BENCH ONLY. ~350 uA continuous, which on a 1800 mAh
  cell is roughly a 4-month self-drain and would dominate the power budget.
  Must become 220k before anything runs on a battery.
- Power budget estimate: ~14 months on a full cell at the 10 min field
  cadence, after cold derate, BMS quiescent and TX retry margin. This rests
  almost entirely on an ASSUMED 20 uA deep-sleep current. Dev boards often
  draw 1-10 mA because of onboard regulators and USB-serial chips, which
  would cut this to weeks. One measurement collapses most of the uncertainty
  and none has been taken.
- The v3-acceptance branch in the base is still unobserved. No v3 node exists
  any more, so exercising it needs a deliberately downgraded node.
- Ice-bath calibration for the DS18B20 still owed.
- Breadboard divider joint failed open once mid-session (seven consecutive
  284 mV reads, the floating-pin value, until reseated). Solder before any
  enclosure work.

### Failed and why

- Three separate main.cpp patches corrupted C string literals: a bash
  heredoc collapsed backslash-n into real newlines inside Serial.printf
  strings. Each produced "missing terminating character" and a failed build.
  Fixed by writing patch scripts to files rather than piping heredocs.
  Heredoc + Python + C escapes is three escaping layers; use a file.

### Next investigation

1. Provision the node id. Still unset after several attempts, because the
   command kept going to the base node's serial, which has no `node` command.
   Everything still reads node=??, inv=--, top=never/0.
2. Measure real deep-sleep current. Largest single unknown in the project.
3. Swap to 220k divider, solder the joint.
4. Pin the router channel. ch9 in firmware matches the router today; TP-Link
   re-runs auto-selection on reboot and the link dies silently.
5. Ice-bath drill for the ground probe.

### Current top priority

Deep-sleep current measurement. Every battery and solar-sizing claim in this
project currently rests on an assumed number, and backlog item 11 cannot be
answered honestly without it.

---

## AWAITING APPROVAL

### D3 firmware: fix DS18B20 1-Wire read timing, add battery sensing

Commit message:

    firmware: fix DS18B20 read timing, add calibrated battery sensing

    The 1-Wire read slot sampled ~13 us after the falling edge. The DS18B20
    presents each bit for only 15 us and the RC rise through the 4.7k
    pull-up eats into that window, so the sample landed after the slave had
    released the line. The result passed Dallas CRC-8 often enough to look
    like real data: ground temp wandered from +12 C to -8 C while the SHT40
    held steady. Sample at ~9 us instead, widen the write-1 slot for Arduino
    HAL call overhead, and validate the scratchpad's datasheet-fixed bytes
    and config readback rather than trusting an 8-bit CRC on a marginal bus.

    Battery voltage was hardcoded to 3900 mV, which also made the OTA
    brownout gate inert for the whole project. Read it properly: calibrated
    ADC on GPIO34 (ADC1, since ADC2 is unusable while WiFi is up), median of
    nine samples, eFuse Vref applied.

    Thresholds are LiFePO4, matching the deployment BOM. The old 3500 mV OTA
    gate was a Li-ion figure that sits above a 1S LiFePO4's 3.3 V plateau and
    would have refused OTA on a healthy cell for its entire service life.

    Verified on hardware: ground 25.38 C steady against 24.95 C air, battery
    3138-3312 mV on a 3V3 rail, and the gate correctly refusing at 284 mV.

Files:
- firmware/sensor_node/src/main.cpp (M): read/write slot timings, scratchpad
  validation, readBatteryMv() with esp_adc_cal, populates battery_mv.
- firmware/shared/site_config.h (M): BATT_* config block, LiFePO4 thresholds,
  4.7k divider values marked BENCH ONLY with the 220k replacement named.
- firmware/shared/sensor_packet.h (M): PKT_FLAG_BATT_LOW.
- firmware/base_node/src/main.cpp (M): no functional change, rebuilt against
  the shared headers.
- docs/worklog.md (M), docs/schema-v4.md (M).

Build status: all four envs green.
Flash ordering: both boards, shared headers changed. Already flashed and
verified this session.

Known-unfinished, deliberately: the 4.7k divider is bench-only and must
become 220k before battery operation.

---

## 2026-09-20 (later): SHT40 failure, i2cRecover bug, node provisioned

### Learned

- Node id provisioning works and persists: `role: node=0 (top)` survives deep
  sleep and reflash. Earlier attempts failed for a dull reason worth recording:
  the command was being typed into the BASE node's serial, whose command set is
  `stage | dump | elev` and which silently reprints its usage line for anything
  else. The `node` command only exists on the sensor node.
- i2cRecover had a real bug. It sampled the bus with
  `pinMode(pin, OUTPUT_OPEN_DRAIN)` then `digitalRead()`. On the ESP32 Arduino
  core an open-drain OUTPUT does not enable the pin's input buffer, so that
  read does not report the true line state and returns LOW on a healthy bus.
  Effect: "i2c: SDA held low, recovering bus" fired on essentially every wake,
  and the routine then drove an unnecessary STOP sequence at the SHT40 before
  each transaction. Fixed by sampling as INPUT (external pull-ups hold the
  lines) and only switching to OUTPUT_OPEN_DRAIN to drive.
  A multimeter reading 3.3 V on SDA is what exposed this: the firmware and the
  hardware disagreed, and the hardware was right.
- The SHT40 is dead, or its cable is open. Elimination, in order:
  firmware ruled out by flashing 35fc0a6's main.cpp (byte-identical
  readSHT4xOnce to current, and the build that read 25.54 C this morning) and
  observing the identical failure; pins confirmed green->21, yellow->22;
  power and ground measured at 3.3 V; the DS18B20 shares those rails and reads
  fine; SDA and SCL both idle HIGH by meter and by a temporary bus scan; no
  device ACKs at 0x44. A part with power, ground, correct pins and healthy
  pull-ups that will not ACK its own address is dead.
  The scan's phantom ACKs (0x05, then 0x40/0x41/0x4C, then none, then sixteen
  addresses including 0x73-0x78) are a floating line being misread as
  acknowledgements, not devices. Varying wildly between runs is the tell.

### Changed

- i2cRecover line-state sampling (above). Not yet committed.

### Failed and why

- The temporary I2C bus scanner sweeps 126 addresses at a 50 ms timeout and
  outran the node's 10 s watchdog, so it aborted mid-scan and rebooted in a
  loop. Partial scans are what produced the inconsistent address lists. A
  diagnostic that runs inside a watchdog-supervised wake has to feed the
  watchdog; obvious in hindsight, and it cost a flash cycle to learn.
- Three wrong theories offered to the user before measuring: swapped yellow
  wires, the 4-pin probe connector, and a missing pull-up. All were plausible
  and none were checked against an instrument first. The meter settled in one
  step what three rounds of reasoning did not. Measure before theorising when
  an instrument is available.

### Uncertain

- Dead sensor vs open cable is unresolved. The distinguishing test is a
  current measurement on the sensor's VDD (a working SHT40 draws a few hundred
  uA during conversion, ~0 if dead), but the user's multimeter current range
  reads 0 on everything, most likely a blown fuse. No spare SHT40 on hand to
  swap in, which would have settled it immediately.
- What killed it is unknown. The node ran for a period with GND disconnected
  while 3V3 was present, which can damage an I2C part through its protection
  diodes, but the timeline is not tight enough to call that the cause.

### Next investigation

1. Replace the SHT40 (~$4; order two, a deployed system wants a spare).
   Keep the dead one for a post-mortem once a working meter exists.
2. Commit the i2cRecover fix.
3. Rotate the InfluxDB token. It was printed in a session transcript today.
4. 220k divider resistors before any battery operation.
5. Push latest.txt to the otaUpdates repo; `ota: latest=-1` is a failed fetch,
   and the OTA path is otherwise confirmed working (wifi joins, version check
   runs, battery gate enforces correctly).

### Current top priority

Replacement SHT40. Air temperature and humidity are the primary measurement;
without them Td, Tw and every frost verdict are NaN, and the sprinkler
decision the product exists to make cannot be computed. Ground temp alone is
an early-warning supplement, not a substitute.

---

## AWAITING APPROVAL

CONFIRMED on independent hardware (same session, later): the SHT40 was moved
to the BASE node, green->21 yellow->22, and probed there with a temporary
scan. Result: no ACK on the 0xFD measure command, no device at 0x44, and a
different set of phantom addresses than the sensor node produced. A second
ESP32, different board, different wiring, same failure. The sensor node is
exonerated; the part or its cable is dead. Order two replacements.

### D4 firmware: fix i2cRecover bus-state sampling

Commit message:

    firmware: sample I2C lines as INPUT in bus recovery

    i2cRecover checked for a stuck bus by configuring SDA as
    OUTPUT_OPEN_DRAIN and calling digitalRead(). On the ESP32 Arduino core
    an open-drain OUTPUT does not enable the pin input buffer, so that read
    does not report the real line state and comes back LOW on a healthy bus.

    The routine therefore announced "SDA held low" on nearly every wake and
    drove an unnecessary STOP sequence at the sensor before each
    transaction. Sample as INPUT, where the external pull-ups hold the lines,
    and switch to OUTPUT_OPEN_DRAIN only to drive the recovery clocks.

    Found by disagreement between the firmware and a multimeter: the meter
    read 3.3 V on SDA while the firmware insisted it was low.

Files:
- firmware/sensor_node/src/main.cpp (M): i2cRecover sampling.

Build status: esp32dev and esp32dev_field both green.
Flash ordering: sensor node only. No wire-format change.

Note: this fix does NOT resolve the current SHT40 failure, which is a
hardware fault (see above). It is a real bug found while investigating one.
