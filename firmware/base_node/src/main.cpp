#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <esp_now.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <esp_wifi.h>
#include <TFT_eSPI.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <time.h>
#include "sensor_packet.h"
#include "psychrometrics.h"
#include "packet_auth.h"
#include "site_config.h"
#include "secrets.h"

TFT_eSPI tft = TFT_eSPI();
Preferences prefs;   // NVS: growth stage persists across reboots

// Sensor MAC (physical board currently running sensor firmware)
uint8_t sensorMAC[] = {0x30, 0x76, 0xF5, 0xEE, 0xEB, 0xB8};

#define BUTTON_PIN 0
#define BTN_DUMP_MS 3000   // hold to dump the frost event CSV over serial

static const uint8_t MY_VINEYARD = 0;

// Site elevation for the base's own psychrometric math. Match this to the
// sensor nodes in the same vineyard; set over serial with "elev 400".
static float siteElevM = 400.0f;   // loaded from NVS in setup()

// ---- growth-stage critical temperatures ----
// Fixed thresholds were wrong at both ends of the season: dormant buds survive
// far below 0 C, and green tissue dies just below it. Table follows WSU
// cold-hardiness data (wine.wsu.edu/extension/cold-hardiness, Ferguson et al.
// 2014): budswell Merlot damaged at -3.9 C, Chardonnay at -2.8 C; post-budbreak
// green tissue Tc ~ -1.2 C across vinifera.
// Columns: {watch_c, warn_c, frost_c}; frost_c is actual tissue damage, warn
// and watch add margin so there is lead time before the damage line.
enum GrowthStage : uint8_t {
  STAGE_DORMANT   = 0,
  STAGE_BUDSWELL,
  STAGE_BUD_BREAK,
  STAGE_SHOOT,      // shoots out, 1-2 leaves
  STAGE_BLOOM,
  STAGE_COUNT,
};

static const float STAGE_THRESHOLDS[STAGE_COUNT][3] = {
    /* DORMANT   */ { -20.0f, -22.5f, -25.0f },  // peak-dormancy bud kill class; earlier lines cover dehardened buds
    /* BUDSWELL  */ { -2.0f,  -3.0f,  -3.9f },
    /* BUD BREAK */ {  0.5f,  -0.5f,  -1.2f },
    /* SHOOT     */ {  1.0f,   0.0f,  -1.0f },
    /* BLOOM     */ {  1.0f,   0.3f,  -0.5f },
};

static const char *stageName(GrowthStage s) {
  switch (s) {
    case STAGE_DORMANT:   return "DORMANT";
    case STAGE_BUDSWELL:  return "BUDSWELL";
    case STAGE_BUD_BREAK: return "BUDBREAK";
    case STAGE_SHOOT:     return "SHOOT";
    case STAGE_BLOOM:     return "BLOOM";
    default:              return "?";
  }
}

GrowthStage curStage = STAGE_BUD_BREAK;   // NVS-loaded in setup

float stageWatch() { return STAGE_THRESHOLDS[curStage][0]; }
float stageWarn()  { return STAGE_THRESHOLDS[curStage][1]; }
float stageFrost() { return STAGE_THRESHOLDS[curStage][2]; }

// ---- winter freeze mode (dormant season) ----
// January 2024 killed essentially every bud in the valley; these episodes are
// the site record of Arctic outflow events. Separate from spring episodes:
// opens well before hardiness limits (-15 C covers dehardened-bud risk),
// hysteresis close at -12 C.
#define WINTER_OPEN_C   -15.0f
#define WINTER_CLOSE_C  -12.0f
// night-minimum rollover, fixed PST (UTC-8): a "night" ends at 8 am local
#define NIGHT_UTC_OFFSET_S 57600UL

// ---- sprinkler go/no-go (BC Min Ag Frost Protection Guide, UC Davis rule) ----
// Start overhead irrigation as Tw approaches +1 C and run until ice melts off
// naturally (~2.5-3.8 mm/h protects down to about -9 C). Starting once Tw is
// already deep below zero drives tissue colder before latent heat catches up.
#define SPRK_GO_C    1.0f
#define SPRK_ARM_C   2.0f
#define SPRK_LATE_C  -3.0f

// wind machines only pay off over a real inversion; this much spread between
// the coldest and warmest fresh node reading says one exists
#define INV_VIABLE_C 2.0f

// ---- what drives the banner ----
// Air temp, not wet bulb. Tw <= T always holds, and classify() is monotonic,
// so a worse-of(T, Tw) banner reduces to classify(Tw) exactly: the air term
// was dead code and the banner was wet-bulb-only in disguise.
//
// That matters because Tw is the temperature *wet* tissue reaches. Dry buds on
// a night with no irrigation running sit near air temp. Banner-on-Tw at
// BUD_BREAK means flashing red FROST at +2.9 C air / 40 % RH, which is an
// ordinary clear April evening here: the alarm would be red most nights of the
// season and get ignored by the time it matters.
//
// The wet-bulb call is not lost, it is scoped correctly: drawWetBulb() colours
// Tw against its own threshold, and SPRINKLER ARMED/GO/TOO LATE is Tw-driven,
// which is the decision Tw actually governs.
//
// Set to 1 to restore the old worse-of behaviour (e.g. a block where overhead
// irrigation runs all night and tissue really is at Tw).
#define BANNER_ON_WET_BULB 0

static const uint16_t FLASH_PERIOD_MS = 500;

// 565 colour for orange
#define COL_ORANGE 0xFD20

// upload pacing (POST_PERIOD_MS and the silence timers come from site_config.h)
#define BUF_SIZE         128                     // ~21 hr at one packet/10min for 1 node
#define WIFI_TIMEOUT_MS  15000
#define NTP_TIMEOUT_MS   10000

// loopTask task-watchdog timeout. Must exceed the worst blocking stretch in
// loop(): ensureWifi (5 s) + HTTP POST (~5-10 s), with margin.
#define LOOP_WDT_TIMEOUT_S 30

enum FrostState : uint8_t {
  STATE_NONE = 0,
  STATE_OK,
  STATE_WATCH,
  STATE_WARN,
  STATE_FROST,
  STATE_FAULT,   // sensor fault packet: alive node, untrusted measurement
};

// telemetry buffer (ring, drop oldest on overflow)
static SensorPacket buf[BUF_SIZE];
static uint32_t     bufStamp[BUF_SIZE];
// cumulative per-node loss at the moment each row arrived. Uploaded as a
// monotonic counter so Grafana can difference() it; without this, packet loss
// existed only on the base's serial log and never reached the cloud.
static uint32_t     bufLost[BUF_SIZE];
static volatile uint16_t bufHead  = 0;
static volatile uint16_t bufCount = 0;
// total packets ever appended; lets the POST path drop exactly the rows it
// uploaded even if overflow evicted some of them while the batch was in flight
static volatile uint32_t bufTotal = 0;
static portMUX_TYPE bufMux = portMUX_INITIALIZER_UNLOCKED;

// per-node liveness and loss. Indexed by node_id, single vineyard for now;
// multi-site work will need this keyed on (vineyard_id, node_id).
struct NodeTrack {
  uint32_t lastSeenMs = 0;
  uint16_t lastSeq    = 0;
  bool     haveSeq    = false;
  uint32_t rx         = 0;
  uint32_t lost       = 0;
  bool     silent     = false;   // edge state for the serial alert
  uint32_t lastEpoch  = 0;       // recv-time UTC of the last packet
  float    lastTemp   = NAN;     // for the inversion delta
  float    lastTw     = NAN;     // overview's Tw for the coldest node
  // Last packet with a good sensor read, and when it landed. The overview
  // measures freshness from this, not lastSeenMs: a node whose probe died
  // keeps sending fault packets (health row stays green) but its temperature
  // is stale by definition and must not govern. The details row and sprinkler
  // verdict also render from lastGood so the screen tells one story.
  SensorPacket lastGood = {};
  uint32_t lastGoodMs = 0;
  float    nightMinT  = NAN;     // running minima since the 8 am rollover
  float    nightMinTw = NAN;
};
static NodeTrack nodes[NODE_COUNT];

// `incoming` is owned by the recv callback. `latched` is the copy loop() reads,
// published under bufMux together with newData.
SensorPacket incoming;
SensorPacket latched     = {};
uint32_t     latchedLost = 0;
volatile bool newData = false;

void pingHealthcheck();

bool lastBtnState = HIGH;

bool     wifiUp     = false;
bool     timeSynced = false;
uint8_t  rfChannel  = 1;
uint32_t lastPostMs   = 0;   // last upload ATTEMPT, drives POST scheduling
uint32_t lastPostOkMs = 0;   // last SUCCESSFUL upload, drives the "up:" age
uint32_t lastPostEpoch = 0;
bool     lastPostOk = false;

FrostState   curState     = STATE_NONE;
SensorPacket lastShown    = {};
bool         haveShown    = false;
bool         flashOn      = true;
uint32_t     lastFlashMs  = 0;

const char* nodeName(uint8_t id) {
  switch (id) {
    case NODE_TOP:  return "top";
    case NODE_MID:  return "mid";
    case NODE_BASE: return "base";
    default:        return "??";
  }
}

FrostState classify(float t) {
  if (isnan(t)) return STATE_NONE;
  if (t <= stageFrost()) return STATE_FROST;
  if (t <= stageWarn())  return STATE_WARN;
  if (t <= stageWatch()) return STATE_WATCH;
  return STATE_OK;
}

// enum order encodes severity, so max is the worse state
FrostState worstState(FrostState a, FrostState b) {
  return (a > b) ? a : b;
}

const char* stateLabel(FrostState s) {
  switch (s) {
    case STATE_OK:    return "OK";
    case STATE_WATCH: return "WATCH";
    case STATE_WARN:  return "WARNING";
    case STATE_FROST: return "FROST";
    case STATE_FAULT: return "SENSOR FAULT";
    default:          return "...";
  }
}

uint16_t stateColor(FrostState s) {
  switch (s) {
    case STATE_OK:    return TFT_DARKGREEN;
    case STATE_WATCH: return TFT_YELLOW;
    case STATE_WARN:  return COL_ORANGE;
    case STATE_FROST: return TFT_RED;
    case STATE_FAULT: return TFT_MAGENTA;
    default:          return TFT_DARKGREY;
  }
}

uint16_t stateTextColor(FrostState s) {
  return (s == STATE_WATCH) ? TFT_BLACK : TFT_WHITE;
}

uint32_t epochNow() {
  if (!timeSynced) return (uint32_t)(millis() / 1000);
  time_t now = time(nullptr);
  return (uint32_t)now;
}

void appendPacket(const SensorPacket &p, uint32_t epoch, uint32_t lost) {
  portENTER_CRITICAL(&bufMux);
  if (bufCount == BUF_SIZE) {
    bufHead = (bufHead + 1) % BUF_SIZE;
    bufCount--;
  }
  uint16_t slot = (bufHead + bufCount) % BUF_SIZE;
  buf[slot]      = p;
  bufStamp[slot] = epoch;
  bufLost[slot]  = lost;
  bufCount++;
  bufTotal++;
  portEXIT_CRITICAL(&bufMux);
}

// ---- frost episode logs (LittleFS CSV, the insurance artifact) ----
// Two streams. Spring episodes (/frost.csv) open at the current growth
// stage's warn line and track the worse of air and wet bulb. Winter episodes
// (/winter.csv) run on fixed deep-freeze thresholds during DORMANT.
// Hysteresis on both: close only after recovery past the watch/close line.
struct FrostEpisode {
  bool     active;
  uint32_t startEpoch;
  float    minT;
  float    minTw;
};
struct EpisodeSet {
  FrostEpisode ep[NODE_COUNT];
  bool         closePending[NODE_COUNT];
};
static EpisodeSet springEps;
static EpisodeSet winterEps;

static const char *EP_SPRING      = "/frost.csv";
static const char *EP_SPRING_PREV = "/frost.prev.csv";
static const char *EP_WINTER      = "/winter.csv";
static const char *EP_WINTER_PREV = "/winter.prev.csv";
#define EVENTS_ROTATE_BYTES (256UL * 1024UL)

// both streams share one shape: kind column distinguishes episode rows from
// the nightly-minimum summary rows winter.csv also carries
static const char *EP_ROW_HEADER =
    "kind,node,start_utc,end_utc,duration_s,min_air_c,min_wet_bulb_c";

void ensureHeader(const char *path) {
  if (LittleFS.exists(path)) return;
  File h = LittleFS.open(path, FILE_WRITE);
  if (h) { h.println(EP_ROW_HEADER); h.close(); }
}

void rotateIfFull(const char *path, const char *prevPath) {
  if (!LittleFS.exists(path)) return;
  File f = LittleFS.open(path, FILE_READ);
  size_t sz = f.size();
  f.close();
  if (sz > EVENTS_ROTATE_BYTES) {
    LittleFS.remove(prevPath);
    LittleFS.rename(path, prevPath);
    Serial.printf("events: %s full, rotated\n", path);
  }
}

void eventsInit() {
  if (!LittleFS.begin(true)) {
    Serial.println("events: LittleFS mount FAILED, logging disabled");
    return;
  }
  rotateIfFull(EP_SPRING, EP_SPRING_PREV);
  rotateIfFull(EP_WINTER, EP_WINTER_PREV);
}

void appendEpisodeRow(const char *path, uint8_t id,
                      const FrostEpisode &e, uint32_t endEpoch) {
  ensureHeader(path);
  File f = LittleFS.open(path, FILE_APPEND);
  if (!f) {
    Serial.println("events: append FAILED");
    return;
  }
  f.printf("episode,%s,%lu,%lu,%lu,%.2f,%.2f\n",
           nodeName(id),
           (unsigned long)e.startEpoch, (unsigned long)endEpoch,
           (unsigned long)(endEpoch - e.startEpoch), e.minT, e.minTw);
  f.close();
  Serial.printf("events: %s %s window closed (%lus, minT %.1fC minTw %.1fC)\n",
                path, nodeName(id),
                (unsigned long)(endEpoch - e.startEpoch), e.minT, e.minTw);
}

// Close everything still open: used when the stage changes mid-episode so a
// winter window never bleeds into spring thresholds or vice versa.
void closeAllEpisodes(uint32_t nowEpoch) {
  for (uint8_t id = NODE_TOP; id < NODE_COUNT; id++) {
    if (id == NODE_BASE) continue;
    if (springEps.ep[id].active) {
      springEps.ep[id].active = false;
      appendEpisodeRow(EP_SPRING, id, springEps.ep[id], nowEpoch);
    }
    if (winterEps.ep[id].active) {
      winterEps.ep[id].active = false;
      appendEpisodeRow(EP_WINTER, id, winterEps.ep[id], nowEpoch);
    }
  }
}

// Called from the recv callback: memory bookkeeping only. File writes are
// deferred to loop() via closePending, since LittleFS ops are too slow to run
// in WiFi task context.
void updateEpisodes(uint8_t id, float t, float tw, uint32_t nowEpoch) {
  if (id >= NODE_COUNT || id == NODE_BASE) return;
  if (!timeSynced || isnan(t) || isnan(tw)) return;

  bool        winter     = (curStage == STAGE_DORMANT);
  EpisodeSet &set        = winter ? winterEps : springEps;
  float       openAt     = winter ? WINTER_OPEN_C : stageWarn();
  float       recoverAbove = winter ? WINTER_CLOSE_C : stageWatch();

  FrostEpisode &e = set.ep[id];
  float eff = (tw < t) ? tw : t;
  if (!e.active) {
    if (eff <= openAt) {
      e.active     = true;
      e.startEpoch = nowEpoch;
      e.minT       = t;
      e.minTw      = tw;
      Serial.printf("events: %s episode open (%s)\n", nodeName(id),
                    winter ? "winter" : stageName(curStage));
    }
    return;
  }

  e.minT  = (t  < e.minT)  ? t  : e.minT;
  e.minTw = (tw < e.minTw) ? tw : e.minTw;
  if (t > recoverAbove && tw > recoverAbove) {
    e.active              = false;
    set.closePending[id]  = true;
  }
}

void dumpFrostLog() {
  const char *paths[] = { EP_SPRING, EP_WINTER };
  bool any = false;
  for (const char *path : paths) {
    File f = LittleFS.open(path, FILE_READ);
    if (!f) continue;
    if (!any) {
      Serial.println("---- frost events ----");
      Serial.println(EP_ROW_HEADER);
      any = true;
    }
    Serial.printf("[%s]\n", path);
    uint8_t chunk[512];
    int n;
    while ((n = f.read(chunk, sizeof(chunk))) > 0) Serial.write(chunk, n);
    f.close();
  }
  if (!any) Serial.println("events: no logs yet");
  else      Serial.println("---- end ----");
}

// Bench self-test for the auth path, on the short button press.
//
// This used to build a fake reading and esp_now_send() it unicast to the
// sensor's MAC. Nothing listened there, it never looped back to our own recv
// callback, and once HMAC landed it was not even signed, so it would have been
// dropped at the gate anyway. It proved nothing.
//
// What is worth proving on the bench is that signing and verification agree and
// that a tampered frame is rejected: the same property the "spoof check" drill
// in docs/deployment-checklist.md exercises with a third board.
void selfTestAuth() {
  SensorPacket t = {};
  t.node_id        = NODE_BASE;
  t.vineyard_id    = MY_VINEYARD;
  t.temperature_c  = 21.0f;
  t.humidity_pct   = 45.0f;
  t.dew_point_c    = dew_point_magnus_c(t.temperature_c, t.humidity_pct);
  t.wet_bulb_c     = wet_bulb_psychrometric_c(t.temperature_c, t.humidity_pct,
                                              station_pressure_hpa(siteElevM));
  t.battery_mv     = 0;
  t.timestamp      = epochNow();
  t.packet_version = SENSOR_PACKET_VERSION;

  packet_auth_sign(t);
  bool good = packet_auth_verify(t);

  SensorPacket tampered = t;
  tampered.temperature_c = -5.0f;         // the attack that matters: fake frost
  bool rejected = !packet_auth_verify(tampered);

  Serial.printf("selftest: sign+verify %s, tamper rejected %s  (Td %.2fC Tw %.2fC)\n",
                good ? "PASS" : "FAIL",
                rejected ? "PASS" : "FAIL",
                t.dew_point_c, t.wet_bulb_c);
}

// ---- sprinkler + inversion ----
bool nodeSilent(const NodeTrack &nt);   // defined with the liveness helpers

enum SprinklerVerdict : uint8_t { SPRK_OFF, SPRK_ARMED, SPRK_GO, SPRK_TOO_LATE };

SprinklerVerdict sprinklerVerdict(float tw) {
  if (isnan(tw))        return SPRK_OFF;
  if (tw <= SPRK_LATE_C) return SPRK_TOO_LATE;   // starting now overcools tissue
  if (tw <= SPRK_GO_C)   return SPRK_GO;
  if (tw <= SPRK_ARM_C)  return SPRK_ARMED;
  return SPRK_OFF;
}

const char *sprinklerLabel(SprinklerVerdict v) {
  switch (v) {
    case SPRK_OFF:     return "OFF";
    case SPRK_ARMED:   return "ARMED";
    case SPRK_GO:      return "GO";
    case SPRK_TOO_LATE:return "TOO LATE";
  }
  return "?";
}

// Spread between the freshest and coldest node readings. With top/mid/base on
// a slope this approximates inversion strength, which is what decides whether
// running the wind machine does anything.
bool inversionDelta(float &out) {
  float mx = -127.0f, mn = 127.0f;
  int n = 0;
  for (uint8_t id = 0; id < NODE_COUNT; id++) {
    const NodeTrack &nt = nodes[id];
    if (nt.rx == 0 || nodeSilent(nt) || isnan(nt.lastTemp)) continue;
    if (nt.lastTemp > mx) mx = nt.lastTemp;
    if (nt.lastTemp < mn) mn = nt.lastTemp;
    n++;
  }
  if (n < 2) return false;
  out = mx - mn;
  return true;
}

// Stage change closes any open episodes first: a winter window must not
// continue under spring thresholds or the reverse.
void setStage(GrowthStage s) {
  closeAllEpisodes(timeSynced ? epochNow() : 0);
  curStage = s;
  prefs.putUChar("stage", (uint8_t)s);
  haveShown = false;   // force full repaint under the new thresholds
  Serial.printf("stage: %s (watch %.1fC warn %.1fC frost %.1fC)\n",
                stageName(s), stageWatch(), stageWarn(), stageFrost());
}

void handleCommand(const char *line) {
  int s = -1;
  float v;
  if (sscanf(line, "stage %d", &s) == 1 && s >= 0 && s < STAGE_COUNT) {
    setStage((GrowthStage)s);
    return;
  }
  if (!strcmp(line, "stage")) {
    Serial.println("stages: 0=DORMANT 1=BUDSWELL 2=BUDBREAK 3=SHOOT 4=BLOOM");
    Serial.printf("current: %d=%s watch %.1f warn %.1f frost %.1f\n",
                  curStage, stageName(curStage),
                  stageWatch(), stageWarn(), stageFrost());
    return;
  }
  if (!strcmp(line, "dump")) {
    dumpFrostLog();
    return;
  }
  if (sscanf(line, "elev %f", &v) == 1) {
    siteElevM = v;
    prefs.putFloat("elev", v);
    Serial.printf("cal: elevation %.0fm\n", v);
    return;
  }
  Serial.println("cmds: stage [0-4] | stage | dump | elev <m>");
}

void onSent(const uint8_t *mac_addr, esp_now_send_status_t status) {
  Serial.println(status == ESP_NOW_SEND_SUCCESS ? "Sent OK" : "Failed");
}

// Tracks last successful ESP-NOW receive, used by the staleness recovery
// in loop() to re-init ESP-NOW if nothing has arrived for ESPNOW_STALE_MS.
uint32_t lastRxMs = 0;

void onReceive(const uint8_t *mac_addr, const uint8_t *data, int len) {
  lastRxMs = millis();

  // v3 -> v4 rollout: accept both wire sizes so the base can be flashed first
  // and nodes migrated one at a time (docs/schema-v4.md). A short v3 frame is
  // zero-extended, then the absent fields take their invalid markers so nothing
  // downstream mistakes a missing ground probe for a real 0.00 C.
  // Drop the v3 branch once every node reports a fw_version.
  bool isV3 = (len == SENSOR_PACKET_V3_SIZE);
  if (len != (int)sizeof(SensorPacket) && !isV3) {
    Serial.printf("Bad packet len=%d expected=%u or %u\n", len,
                  (unsigned)sizeof(SensorPacket), (unsigned)SENSOR_PACKET_V3_SIZE);
    return;
  }
  incoming = SensorPacket{};
  memcpy(&incoming, data, (size_t)len);

  // A v3 frame carries auth[] where v4 keeps ground/fw, so lift it into place
  // before verification, which hashes every byte preceding auth[].
  if (isV3) {
    uint8_t v3auth[SENSOR_AUTH_LEN];
    memcpy(v3auth, data + (SENSOR_PACKET_V3_SIZE - SENSOR_AUTH_LEN), SENSOR_AUTH_LEN);
    incoming.ground_temp_x100 = GROUND_TEMP_INVALID;
    incoming.fw_version       = 0;
    incoming.reserved         = 0;
    incoming.flags           |= PKT_FLAG_GROUND_FAIL;
    memcpy(incoming.auth, v3auth, SENSOR_AUTH_LEN);
  }

  // Unauthenticated frames are dropped whole: nothing they claim, node_id
  // included, can be trusted, so they never reach the buffer, the UI, the
  // liveness table, or the event log.
  // v3 signed its own 28-byte prefix, v4 signs 32. Verify against what the
  // sender actually hashed, or every v3 frame reads as a forgery.
  size_t signedLen = isV3 ? (SENSOR_PACKET_V3_SIZE - SENSOR_AUTH_LEN)
                          : offsetof(SensorPacket, auth);
  if (!packet_auth_verify_len(incoming, signedLen)) {
    Serial.printf("AUTH FAIL from %02X:%02X:%02X:%02X:%02X:%02X, dropped\n",
                  mac_addr[0], mac_addr[1], mac_addr[2],
                  mac_addr[3], mac_addr[4], mac_addr[5]);
    return;
  }

  uint32_t now = epochNow();
  if (incoming.node_id != NODE_BASE) incoming.timestamp = now;

  if (incoming.node_id < NODE_COUNT) {
    NodeTrack &nt = nodes[incoming.node_id];
    nt.lastSeenMs = millis();
    nt.lastEpoch  = now;
    nt.rx++;
    if (!nt.haveSeq) {
      nt.haveSeq = true;
    } else {
      uint16_t d = (uint16_t)(incoming.seq - nt.lastSeq);
      if (d > 0x8000) {
        // counter ran backwards: node rebooted or power-cycled, resync silently
      } else if (d > 1) {
        nt.lost += d - 1;
      }
      // d == 0 is a duplicate, nothing to count
    }
    nt.lastSeq = incoming.seq;
  }

  // per-node latest values: inversion delta input + night minima
  if (incoming.node_id < NODE_COUNT && !isnan(incoming.temperature_c)) {
    NodeTrack &nt = nodes[incoming.node_id];
    nt.lastTemp = incoming.temperature_c;
    nt.lastTw   = incoming.wet_bulb_c;
    nt.lastGood = incoming;
    nt.lastGoodMs = millis();
    if (isnan(nt.nightMinT)  || incoming.temperature_c < nt.nightMinT) {
      nt.nightMinT = incoming.temperature_c;
    }
    if (isnan(nt.nightMinTw) || incoming.wet_bulb_c < nt.nightMinTw) {
      nt.nightMinTw = incoming.wet_bulb_c;
    }
  }

  updateEpisodes(incoming.node_id, incoming.temperature_c,
                 incoming.wet_bulb_c, now);

  uint32_t lostNow = (incoming.node_id < NODE_COUNT)
                   ? nodes[incoming.node_id].lost : 0;
  appendPacket(incoming, now, lostNow);

  // Hand loop() a private copy rather than letting it read `incoming` while
  // the next frame is landing in it. A 44 byte struct read against a
  // concurrent write is a torn row on the UI and in the upload.
  portENTER_CRITICAL(&bufMux);
  latched     = incoming;
  latchedLost = lostNow;
  newData     = true;
  portEXIT_CRITICAL(&bufMux);
}

// ---- liveness helpers ----
// bootMs anchors the never-seen grace window. Comparing millis() directly
// against the grace period broke at the 49.7 day wrap: a node that had NEVER
// reported flipped back to "alive" forever. A frost season is ~90 days, so
// that wrap is reachable in one deployment.
static uint32_t bootMs = 0;

bool nodeSilent(const NodeTrack &nt) {
  if (nt.rx == 0) return (millis() - bootMs) > FIRST_SEEN_GRACE_MS;
  return (millis() - nt.lastSeenMs) > NODE_SILENCE_MS;
}

void fmtNodeAge(const NodeTrack &nt, char *out, size_t cap) {
  if (nt.rx == 0) {
    snprintf(out, cap, "never");
    return;
  }
  uint32_t s = (millis() - nt.lastSeenMs) / 1000;
  if (s < 100) snprintf(out, cap, "%lus", (unsigned long)s);
  else         snprintf(out, cap, "%lum", (unsigned long)((s + 59) / 60));
}

// ---- TFT ----
void drawBanner(FrostState s, bool on) {
  uint16_t bg = on ? stateColor(s) : TFT_BLACK;
  uint16_t fg = on ? stateTextColor(s) : TFT_DARKGREY;
  tft.fillRect(0, 0, 320, 70, bg);
  tft.setTextColor(fg, bg);
  tft.setTextSize(4);
  const char *label = stateLabel(s);
  int16_t w = tft.textWidth(label);
  tft.setCursor((320 - w) / 2, 22);
  tft.print(label);
}

// ---- grower overview ----
// The screen answers one question: how cold is the block right now. The last
// packet to land is not that answer: with top/mid waking on independent jitter,
// whichever transmitted seconds ago wins, so a warm mid reading can sit on
// screen all night while the top of the slope is three degrees into frost.
//
// Overview = coldest node whose last GOOD packet is still fresh. Freshness
// reuses the silence window the health row goes red at, but measured from the
// last good packet, not lastSeenMs: a node whose probe died keeps sending
// fault packets and stays green on the health row, yet its temperature is
// stale by definition and must not govern. Returns false when no fresh good
// reading exists at all.
bool readFreshOverview(uint8_t &idOut, float &tOut, float &twOut) {
  uint8_t best = NODE_COUNT;
  for (uint8_t id = NODE_TOP; id < NODE_COUNT; id++) {
    if (id == NODE_BASE) continue;
    const NodeTrack &nt = nodes[id];
    if (isnan(nt.lastTemp) || isnan(nt.lastTw)) continue;
    if (nt.lastGoodMs == 0 || millis() - nt.lastGoodMs > NODE_SILENCE_MS) continue;
    if (best == NODE_COUNT || nt.lastTemp < nodes[best].lastTemp) best = id;
  }
  if (best == NODE_COUNT) return false;
  const NodeTrack &nt = nodes[best];
  if (isnan(nt.lastTw)) return false;   // coldest node's probe failed; no safe call
  idOut = best;
  tOut  = nt.lastTemp;
  twOut = nt.lastTw;
  return true;
}

void drawTemp(float t, FrostState s) {
  tft.fillRect(0, 78, 320, 56, TFT_BLACK);
  uint16_t col = (s == STATE_OK) ? TFT_WHITE : stateColor(s);
  tft.setTextColor(col, TFT_BLACK);
  tft.setTextSize(6);
  char buf[16];
  snprintf(buf, sizeof(buf), "%.1f C", t);
  int16_t w = tft.textWidth(buf);
  tft.setCursor((320 - w) / 2, 82);
  tft.print(buf);
}

void drawTempFault() {
  tft.fillRect(0, 78, 320, 56, TFT_BLACK);
  tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
  tft.setTextSize(6);
  const char *dash = "--.- C";
  int16_t w = tft.textWidth(dash);
  tft.setCursor((320 - w) / 2, 82);
  tft.print(dash);
}

// Big readout under the banner: the coldest fresh node, large, with its name
// tagged top-right. Provenance is the point: the grower must know which
// reading governs. No fresh readings at all shows dashes.
void drawTempOverview(bool haveOverview, uint8_t ovNode, float ovTemp) {
  tft.fillRect(0, 78, 320, 56, TFT_BLACK);
  if (!haveOverview) {
    drawTempFault();
    return;
  }
  drawTemp(ovTemp, classify(ovTemp));
  tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  tft.setTextSize(2);
  char where[20];
  snprintf(where, sizeof(where), "@%s", nodeName(ovNode));
  tft.setCursor(320 - tft.textWidth(where) - 6, 82);
  tft.print(where);
}

// One row, two questions. Left: wet bulb, coloured by its own threshold; on a
// dry night it crosses into red while air temp still reads safe, and that gap
// is the whole reason this line exists. Right: inversion spread across fresh
// nodes, starred when the delta says the wind machine will actually mix air.
void drawWetBulb(float tw, bool faulty) {
  tft.fillRect(0, 136, 320, 28, TFT_BLACK);
  tft.setTextSize(2);

  if (faulty) {
    tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
    tft.setCursor(10, 140);
    tft.print("Tw --.-C");
  } else {
    FrostState s = classify(tw);
    tft.setTextColor((s == STATE_OK) ? TFT_LIGHTGREY : stateColor(s), TFT_BLACK);
    tft.setCursor(10, 140);
    tft.printf("Tw %.1fC", tw);
  }

  float inv;
  if (inversionDelta(inv)) {
    bool viable = inv >= INV_VIABLE_C;
    tft.setTextColor(viable ? TFT_GREEN : TFT_DARKGREY, TFT_BLACK);
    tft.setCursor(190, 140);
    tft.printf("Inv %.1fC%s", inv, viable ? " *" : "");
  } else {
    tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
    tft.setCursor(190, 140);
    tft.print("Inv --");
  }
}

// Three compact rows: measurements, identity/stage/wind call, then the
// sprinkler verdict from the BC guide rules.
void drawDetails(const SensorPacket &p, bool faulty) {
  tft.fillRect(0, 166, 320, 46, TFT_BLACK);
  tft.setTextSize(1);

  // row 1: measurements
  tft.setTextColor(faulty ? TFT_DARKGREY : TFT_WHITE, TFT_BLACK);
  tft.setCursor(10, 168);
  if (faulty) tft.printf("RH --%%   Dew --.-C   Bat %umV", p.battery_mv);
  else        tft.printf("RH %.0f%%   Dew %.1fC   Bat %umV",
                         p.humidity_pct, p.dew_point_c, p.battery_mv);

  // row 2: node, growth stage, wind machine call
  float inv;
  bool windOk = inversionDelta(inv) && inv >= INV_VIABLE_C;
  tft.setCursor(10, 182);
  tft.printf("%s#%u  stage:%s  wind:%s", nodeName(p.node_id), p.seq,
             stageName(curStage), windOk ? "OK" : "--");

  // row 3: sprinkler go/no-go
  SprinklerVerdict sv = faulty ? SPRK_OFF : sprinklerVerdict(p.wet_bulb_c);
  uint16_t col;
  switch (sv) {
    case SPRK_GO:       col = TFT_RED;      break;
    case SPRK_ARMED:    col = COL_ORANGE;   break;
    case SPRK_TOO_LATE: col = TFT_MAGENTA;  break;
    default:            col = TFT_DARKGREY; break;
  }
  tft.setTextColor(col, TFT_BLACK);
  tft.setCursor(10, 196);
  tft.printf("SPRINKLER: %s (start at Tw<=%.1fC)", sprinklerLabel(sv), SPRK_GO_C);
}

void drawStatusBar() {
  bool wifiNow = (WiFi.status() == WL_CONNECTED);
  tft.fillRect(0, 215, 320, 13, TFT_BLACK);
  tft.setTextSize(1);
  tft.setTextColor(wifiNow ? TFT_GREEN : TFT_RED, TFT_BLACK);
  tft.setCursor(5, 218);
  tft.printf("wifi:%s", wifiNow ? "OK" : "DOWN");

  tft.setTextColor(timeSynced ? TFT_GREEN : TFT_DARKGREY, TFT_BLACK);
  tft.setCursor(75, 218);
  tft.printf("ntp:%s", timeSynced ? "OK" : "--");

  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.setCursor(140, 218);
  tft.printf("buf:%u", (unsigned)bufCount);

  // Age is measured from the last SUCCESSFUL upload. Measuring it from the
  // last attempt made a base that had not uploaded in six hours read "up:3s".
  tft.setTextColor(lastPostOk ? TFT_GREEN : TFT_DARKGREY, TFT_BLACK);
  tft.setCursor(200, 218);
  if (lastPostOkMs == 0) {
    tft.print("up:never");
  } else {
    uint32_t s = (millis() - lastPostOkMs) / 1000;
    if (s < 100) tft.printf("up:%lus", (unsigned long)s);
    else         tft.printf("up:%lum", (unsigned long)((s + 59) / 60));
  }
}

// Bottom row: per-node freshness, red once a node passes the silence
// threshold. Channel stays on screen here since it left the serial heartbeat.
void drawNodeHealth() {
  tft.fillRect(0, 228, 320, 12, TFT_BLACK);
  tft.setTextSize(1);
  int16_t x = 5;
  for (uint8_t id = NODE_TOP; id < NODE_COUNT; id++) {
    if (id == NODE_BASE) continue;   // base liveness shows up as up:/wifi:
    const NodeTrack &nt = nodes[id];
    char age[10];
    fmtNodeAge(nt, age, sizeof(age));
    uint16_t col = (nt.rx == 0) ? TFT_DARKGREY
                                : (nodeSilent(nt) ? TFT_RED : TFT_LIGHTGREY);
    tft.setTextColor(col, TFT_BLACK);
    tft.setCursor(x, 231);
    tft.printf("%s:%s", nodeName(id), age);
    x += 110;
  }
  // red when the router has drifted off the channel the nodes transmit on:
  // otherwise that failure looks exactly like every node dying at once
  bool chOk = (rfChannel == ESPNOW_CHANNEL);
  tft.setTextColor(chOk ? TFT_DARKGREY : TFT_RED, TFT_BLACK);
  tft.setCursor(245, 231);
  if (chOk) tft.printf("ch%u", rfChannel);
  else      tft.printf("ch%u!=%u", rfChannel, (unsigned)ESPNOW_CHANNEL);
}

void drawIdle() {
  tft.fillScreen(TFT_BLACK);
  tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
  tft.setTextSize(2);
  tft.setCursor(40, 110);
  tft.println("Waiting for packet...");
  drawStatusBar();
  drawNodeHealth();
}

void renderPacket(const SensorPacket &p) {
  bool faulty = (p.flags & PKT_FLAG_SENSOR_FAIL) != 0 || isnan(p.temperature_c);

  // Overview first: the coldest FRESH node is what the screen speaks about,
  // not necessarily the node that just transmitted. The BANNER_ON_WET_BULB
  // note above still holds: this is air-temp classification; Tw keeps its own
  // row and the sprinkler verdict. When no fresh good reading exists at all,
  // the banner falls back to "SENSOR FAULT" (newest packet was one) or the
  // no-data dots, instead of leaving a stale cold number on screen.
  uint8_t ovId  = 0;
  float   ovTemp = NAN, ovTw = NAN;
  bool    haveOv  = readFreshOverview(ovId, ovTemp, ovTw);
  FrostState ovState = haveOv ? classify(ovTemp) : STATE_NONE;

  FrostState newState;
  if (haveOv) {
#if BANNER_ON_WET_BULB
    FrostState tState = classify(ovTemp);
    FrostState wState = classify(ovTw);
    newState = worstState(tState, wState);
#else
    newState = (ovState > STATE_OK) ? ovState : STATE_OK;
#endif
  } else {
    newState = faulty ? STATE_FAULT : STATE_NONE;
  }

  // details row follows the GOVERNING node when there is one (its RH/dew/bat,
  // its sprinkler verdict), so the screen stays one story. Falls back to the
  // packet that triggered this repaint when nothing is fresh.
  const SensorPacket &shown = haveOv ? nodes[ovId].lastGood : p;
  bool shownFaulty = haveOv ? false : faulty;

  bool stateChanged = (newState != curState);
  bool tempChanged  = !haveShown || lastShown.temperature_c != ovTemp;
  bool wetBulbChanged = !haveShown || lastShown.wet_bulb_c != ovTw;
  bool detailsChanged = !haveShown
      || lastShown.humidity_pct != shown.humidity_pct
      || lastShown.dew_point_c  != shown.dew_point_c
      || lastShown.battery_mv   != shown.battery_mv
      || lastShown.node_id      != shown.node_id
      || lastShown.seq          != shown.seq;

  curState = newState;
  flashOn  = true;
  lastFlashMs = millis();

  if (stateChanged || !haveShown) drawBanner(curState, flashOn);
  if (tempChanged  || stateChanged || !haveShown) drawTempOverview(haveOv, ovId, ovTemp);
  if (wetBulbChanged || stateChanged || !haveShown) drawWetBulb(ovTw, !haveOv);
  if (detailsChanged || stateChanged || !haveShown) drawDetails(shown, shownFaulty);

  lastShown = shown;
  haveShown = true;
}

// ---- WiFi / NTP ----
bool connectWifi() {
  // AP_STA, not STA: the dummy AP role keeps the WiFi MAC permissive enough
  // to receive ESP-NOW frames from non-associated stations. With pure STA
  // mode the driver filters out random sender MACs once associated to an AP.
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP("frost-base-internal", nullptr, /*channel=*/1, /*hidden=*/1);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("WiFi");
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < WIFI_TIMEOUT_MS) {
    delay(250);
    esp_task_wdt_reset();   // harmless before the watchdog is subscribed
    Serial.print('.');
  }
  Serial.println();
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WiFi: FAILED, continuing offline");
    return false;
  }
  // power-save flips the radio off between AP beacons; that confuses concurrent
  // ESP-NOW and (more importantly here) gets us silently disassociated under
  // sparse traffic. Disable it for the always-on base.
  WiFi.setSleep(false);
  rfChannel = WiFi.channel();
  // belt + suspenders: force everything that affects ESP-NOW receive reliability
  WiFi.setTxPower(WIFI_POWER_19_5dBm);
  esp_wifi_set_ps(WIFI_PS_NONE);
  esp_wifi_set_channel(rfChannel, WIFI_SECOND_CHAN_NONE);
  Serial.printf("WiFi: connected ch=%u IP=%s RSSI=%d\n",
                rfChannel, WiFi.localIP().toString().c_str(), WiFi.RSSI());
  Serial.printf("BASE STA MAC: %s\n", WiFi.macAddress().c_str());
  return true;
}

// best-effort reconnect with short timeout. Called before each POST so a
// transient drop doesn't lose a 5-min batch.
bool ensureWifi(uint32_t timeout_ms = 5000) {
  if (WiFi.status() == WL_CONNECTED) return true;
  Serial.print("WiFi reconnect");
  WiFi.disconnect();
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < timeout_ms) {
    delay(250);
    esp_task_wdt_reset();   // a slow AP must not look like a hung loop
    Serial.print('.');
  }
  Serial.println();
  bool ok = (WiFi.status() == WL_CONNECTED);
  if (ok) {
    WiFi.setSleep(false);
    Serial.printf("WiFi: back ch=%u RSSI=%d\n", WiFi.channel(), WiFi.RSSI());
  } else {
    Serial.println("WiFi: still down");
  }
  return ok;
}

void syncTime() {
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  Serial.print("NTP");
  uint32_t t0 = millis();
  time_t now = 0;
  while ((now = time(nullptr)) < 1700000000 && millis() - t0 < NTP_TIMEOUT_MS) {
    delay(250);
    Serial.print('.');
  }
  Serial.println();
  if (now < 1700000000) {
    Serial.println("NTP: FAILED, using millis-based timestamps");
    timeSynced = false;
  } else {
    Serial.printf("NTP: epoch=%lu\n", (unsigned long)now);
    timeSynced = true;
  }
}

// ---- Influx ----
// Builds from caller-owned arrays. The live ring is never read here: the recv
// callback appends from another task and a torn 25-byte float would poison a
// data point silently.
// Rows stamped below this are millis()-fallback garbage from before the first
// NTP sync (epoch seconds near zero, i.e. Jan 1970). They never upload; they
// age out of the ring like any other old row.
#define STAMP_FLOOR_UTC 1600000000ULL

// `built` counts rows actually emitted; `consumed` counts rows taken off the
// head, including ones skipped by the timestamp floor. The caller must drop
// `consumed`, not `built`: dropping `built` left the skipped rows in place and
// re-uploaded that many good rows on the next cycle.
size_t buildBatchPayload(const SensorPacket *pkts, const uint32_t *stamps,
                         const uint32_t *losts, uint16_t n,
                         char *out, size_t cap,
                         uint16_t &built, uint16_t &consumed) {
  size_t off = 0;
  built    = 0;
  consumed = 0;
  for (uint16_t i = 0; i < n && off < cap; i++) {
    if ((uint64_t)stamps[i] < STAMP_FLOOR_UTC) { consumed++; continue; }
    const SensorPacket &p = pkts[i];
    uint64_t tsNs = (uint64_t)stamps[i] * 1000000000ULL;

    // Line protocol has no NaN, so an unread ground probe omits the field
    // entirely rather than uploading a sentinel that would skew a mean.
    char gnd[32] = "";
    if (p.ground_temp_x100 != GROUND_TEMP_INVALID) {
      snprintf(gnd, sizeof(gnd), ",ground_temp_c=%.2f", p.ground_temp_x100 / 100.0f);
    }

    int w;
    if (p.flags & PKT_FLAG_SENSOR_FAIL) {
      // NaN is illegal in line protocol; fault rows carry liveness fields only
      w = snprintf(out + off, cap - off,
        "vineyard,vineyard_id=%u,node_id=%s "
        "flags=%ui,battery_mv=%ui,packet_version=%ui,fw_version=%ui,"
        "seq=%ui,lost=%ui%s "
        "%llu\n",
        (unsigned)p.vineyard_id, nodeName(p.node_id),
        (unsigned)p.flags, (unsigned)p.battery_mv, (unsigned)p.packet_version,
        (unsigned)p.fw_version,
        (unsigned)p.seq, (unsigned)losts[i], gnd,
        (unsigned long long)tsNs);
    } else {
      // frost_state is the base's own verdict (1=OK 2=WATCH 3=WARN 4=FROST),
      // uploaded so the cloud can alert on frost at all. Grafana has no access
      // to the growth stage (it lives in the base's NVS), so re-deriving the
      // damage line in Flux would mean a second copy of STAGE_THRESHOLDS that
      // silently goes stale the moment the grower types "stage 3". Sending the
      // verdict keeps one source of truth and makes the alert track stage
      // changes for free. `stage` rides along so a chart can explain why a
      // threshold moved. Rows are classified under the stage active at upload,
      // which for a 5 min batch is the stage they arrived under.
      w = snprintf(out + off, cap - off,
        "vineyard,vineyard_id=%u,node_id=%s "
        "temp_c=%.2f,humidity_pct=%.2f,dew_point_c=%.2f,wet_bulb_c=%.2f,"
        "wet_bulb_depression_c=%.2f,battery_mv=%ui,flags=%ui,packet_version=%ui,"
        "fw_version=%ui,seq=%ui,lost=%ui,frost_state=%ui,stage=%ui%s "
        "%llu\n",
        (unsigned)p.vineyard_id, nodeName(p.node_id),
        p.temperature_c, p.humidity_pct, p.dew_point_c, p.wet_bulb_c,
        p.temperature_c - p.wet_bulb_c,
        (unsigned)p.battery_mv, (unsigned)p.flags, (unsigned)p.packet_version,
        (unsigned)p.fw_version, (unsigned)p.seq, (unsigned)losts[i],
        (unsigned)classify(p.temperature_c), (unsigned)curStage, gnd,
        (unsigned long long)tsNs);
    }
    if (w < 0 || (size_t)w >= cap - off) break;   // row did not fit, not consumed
    off += (size_t)w;
    built++;
    consumed++;
  }
  return off;
}

bool postToInflux(const char *payload, size_t len) {
  if (!ensureWifi()) {
    Serial.println("POST: skipped, WiFi down");
    wifiUp = false;
    return false;
  }
  wifiUp = true;
  WiFiClientSecure client;
  client.setInsecure();   // TODO: pin InfluxData CA for v1 deploy
  HTTPClient http;

  String url = String(INFLUX_URL) + "/api/v2/write?bucket=" + INFLUX_BUCKET
             + "&org=" + INFLUX_ORG + "&precision=ns";
  if (!http.begin(client, url)) {
    Serial.println("POST: http.begin failed");
    return false;
  }
  http.addHeader("Authorization", String("Token ") + INFLUX_TOKEN);
  http.addHeader("Content-Type", "text/plain; charset=utf-8");

  int code = http.POST((uint8_t *)payload, len);
  bool ok = (code >= 200 && code < 300);
  Serial.printf("POST: %d %s (%u bytes)\n", code, ok ? "OK" : "FAIL", (unsigned)len);
  if (!ok) {
    String body = http.getString();
    if (body.length()) Serial.println(body);
  }
  http.end();
  return ok;
}

void tryPostBatch() {
  // copy-out under the lock, then build from the copy: the recv callback can
  // append (and overflow-evict) freely while the payload is being built
  static SensorPacket stagePkt[BUF_SIZE];
  static uint32_t     stageStamp[BUF_SIZE];
  static uint32_t     stageLost[BUF_SIZE];
  uint16_t n;
  uint32_t firstAbs;

  // Two memcpys (ring wrap = at most two contiguous runs) instead of a
  // 128-iteration modulo loop, so the interrupts-off window stays short.
  portENTER_CRITICAL(&bufMux);
  n = bufCount;
  firstAbs = bufTotal - bufCount;   // absolute index of the oldest row copied
  uint16_t first = (uint16_t)(BUF_SIZE - bufHead);
  if (first > n) first = n;
  memcpy(stagePkt,   &buf[bufHead],      first * sizeof(SensorPacket));
  memcpy(stageStamp, &bufStamp[bufHead], first * sizeof(uint32_t));
  memcpy(stageLost,  &bufLost[bufHead],  first * sizeof(uint32_t));
  if (n > first) {
    uint16_t rest = (uint16_t)(n - first);
    memcpy(stagePkt   + first, &buf[0],      rest * sizeof(SensorPacket));
    memcpy(stageStamp + first, &bufStamp[0], rest * sizeof(uint32_t));
    memcpy(stageLost  + first, &bufLost[0],  rest * sizeof(uint32_t));
  }
  portEXIT_CRITICAL(&bufMux);

  if (n == 0) {
    Serial.println("POST: nothing to send");
    lastPostMs = millis();
    return;
  }

  // worst case ~200 bytes/line; cap at 24 KB for headroom on 320 KB DRAM
  static char payload[24 * 1024];
  uint16_t built = 0, consumed = 0;
  size_t len = buildBatchPayload(stagePkt, stageStamp, stageLost, n,
                                 payload, sizeof(payload), built, consumed);

  if (built == 0) {
    // Nothing uploadable, but pre-NTP rows were still consumed. Drop them here
    // or they sit at the head forever and are re-scanned every cycle.
    if (consumed > 0) {
      portENTER_CRITICAL(&bufMux);
      uint32_t ev = (bufTotal - bufCount) - firstAbs;
      uint16_t d  = (consumed > ev) ? (uint16_t)(consumed - ev) : 0;
      if (d > bufCount) d = bufCount;
      bufHead   = (bufHead + d) % BUF_SIZE;
      bufCount -= d;
      portEXIT_CRITICAL(&bufMux);
    }
    Serial.println("POST: skipped, no trusted timestamps yet");
    lastPostMs = millis();
    return;
  }

  if (postToInflux(payload, len)) {
    portENTER_CRITICAL(&bufMux);
    // drop exactly the consumed prefix. If overflow evicted part of it while
    // we were uploading, that part is already gone and must not be counted.
    uint32_t evicted = (bufTotal - bufCount) - firstAbs;
    uint16_t drop = (consumed > evicted) ? (uint16_t)(consumed - evicted) : 0;
    if (drop > bufCount) drop = bufCount;
    bufHead   = (bufHead + drop) % BUF_SIZE;
    bufCount -= drop;
    portEXIT_CRITICAL(&bufMux);
    lastPostOk    = true;
    lastPostOkMs  = millis();
    lastPostEpoch = epochNow();
    pingHealthcheck();
  } else {
    lastPostOk = false;
    // keep packets, ring will drop oldest on overflow
  }
  lastPostMs = millis();
}

// Independent alert path: after every successful batch, ping healthchecks.io.
// If these pings stop (base hung, power lost, WiFi dead), healthchecks emails
// or SMSes within the grace period. Deliberately bypasses Influx and Grafana:
// a monitoring chain that shares fate with the data path is not an alert path.
// Best-effort; failure here never blocks telemetry.
void pingHealthcheck() {
#ifdef HEALTHCHECK_PING_URL
  if (HEALTHCHECK_PING_URL[0] == '\0') return;
  WiFiClientSecure client;
  client.setInsecure();   // same trust posture as the Influx upload
  HTTPClient http;
  http.setTimeout(5000);
  if (!http.begin(client, HEALTHCHECK_PING_URL)) return;
  int code = http.GET();
  Serial.printf("hc: ping %d\n", code);
  http.end();
#endif
}

// ---- ESP-NOW init / recovery ----
// Wraps init + peer add + recv callback. Safe to call multiple times.
// ESPNOW_STALE_MS comes from site_config.h

bool initEspNow() {
  esp_now_deinit();   // safe even if not previously initialized

  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW Init FAILED");
    return false;
  }
  esp_now_register_send_cb(onSent);
  esp_now_register_recv_cb(onReceive);

  // unicast peer (sensor) for any send-to-sensor we might do
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, sensorMAC, 6);
  peer.channel = rfChannel;
  peer.encrypt = false;
  esp_now_add_peer(&peer);

  // also accept broadcasts (sensor uses broadcast for its readings)
  esp_now_peer_info_t bpeer = {};
  for (int i = 0; i < 6; i++) bpeer.peer_addr[i] = 0xFF;
  bpeer.channel = rfChannel;
  bpeer.encrypt = false;
  esp_now_add_peer(&bpeer);

  Serial.printf("ESP-NOW: ready on ch=%u\n", rfChannel);
  return true;
}

// ---- setup / loop ----
void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.printf("=== BASE NODE === reset=%d\n", (int)esp_reset_reason());

  bootMs = millis();   // anchors the never-seen grace window, see nodeSilent()

  pinMode(BUTTON_PIN, INPUT_PULLUP);

  tft.init();
  tft.setRotation(1);
  drawIdle();

  eventsInit();

  prefs.begin("frost", false);
  curStage = (GrowthStage)prefs.getUChar("stage", STAGE_BUD_BREAK);
  siteElevM = prefs.getFloat("elev", 400.0f);
  Serial.printf("stage: %s (watch %.1fC warn %.1fC frost %.1fC)\n",
                stageName(curStage), stageWatch(), stageWarn(), stageFrost());
  Serial.printf("elev: %.0fm\n", siteElevM);
  Serial.println("cmds: stage [0-4] | stage | dump | elev <m>");

  wifiUp = connectWifi();
  if (wifiUp) syncTime();

  // The base follows the router's channel; sleeping sensor nodes cannot, so
  // they transmit on the fixed ESPNOW_CHANNEL. If the router has moved (auto
  // channel selection is the default on most consumer gear and it re-picks on
  // reboot), every node goes silent with no other symptom. Say so out loud.
  if (rfChannel != ESPNOW_CHANNEL) {
    Serial.printf("WARN: router is on ch%u but nodes transmit on ch%u. "
                  "Pin the router to ch%u or reflash nodes; RX will not work.\n",
                  rfChannel, (unsigned)ESPNOW_CHANNEL, (unsigned)ESPNOW_CHANNEL);
  }

  if (!initEspNow()) return;

  // A hung base is a silent outage; the watchdog turns a hang into a reboot.
  // The core boots the TWDT at 5 s watching IDLE0, which is tighter than one
  // blocking HTTPS upload, so retake it with a workable window first. This
  // stays late in setup so boot-time WiFi/NTP blocking can't trip it either.
  disableCore0WDT();
  esp_task_wdt_deinit();                     // legal: IDLE0 was the sole subscriber
  esp_task_wdt_init(LOOP_WDT_TIMEOUT_S, true);
  enableCore0WDT();                          // restore stock idle-starvation cover
  esp_task_wdt_add(NULL);                    // current task = loopTask

  lastRxMs = millis();
  Serial.printf("READY. POST every %lu s, channel %u\n",
                (unsigned long)(POST_PERIOD_MS / 1000), rfChannel);
  drawStatusBar();
  lastPostMs = millis();
}

void loop() {
  esp_task_wdt_reset();

  // serial commands: stage [0-4] | stage | dump
  static char cmd[24];
  static uint8_t cmdLen = 0;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r' || c == '\n') {
      if (cmdLen) { cmd[cmdLen] = 0; handleCommand(cmd); cmdLen = 0; }
      continue;
    }
    if (cmdLen < sizeof(cmd) - 1) cmd[cmdLen++] = c;
  }

  // short press runs the auth self-test. Hold >= BTN_DUMP_MS dumps the frost
  // event CSV over serial.
  static uint32_t btnDownMs = 0;
  bool currentBtn = digitalRead(BUTTON_PIN);
  if (lastBtnState == HIGH && currentBtn == LOW) btnDownMs = millis();
  if (lastBtnState == LOW && currentBtn == HIGH && btnDownMs != 0) {
    uint32_t held = millis() - btnDownMs;
    btnDownMs = 0;
    if (held >= BTN_DUMP_MS) dumpFrostLog();
    else                     selfTestAuth();
  }
  lastBtnState = currentBtn;

  if (newData) {
    SensorPacket p;
    uint32_t     lost;
    portENTER_CRITICAL(&bufMux);
    p       = latched;
    lost    = latchedLost;
    newData = false;
    portEXIT_CRITICAL(&bufMux);

    char gndStr[10] = "--";
    if (p.ground_temp_x100 != GROUND_TEMP_INVALID)
      snprintf(gndStr, sizeof(gndStr), "%.2fC", p.ground_temp_x100 / 100.0f);
    char invStr[8] = "--";
    float inv;
    if (inversionDelta(inv)) snprintf(invStr, sizeof(invStr), "%.1f", inv);
    Serial.printf("RX node=%s seq=%u lost=%u T=%.2fC RH=%.1f%% Td=%.2fC Tw=%.2fC gnd=%s bat=%umV ver=%u fw=%u  sprk=%s inv=%s  buf=%u\n",
                  nodeName(p.node_id),
                  p.seq,
                  (unsigned)lost,
                  p.temperature_c,
                  p.humidity_pct,
                  p.dew_point_c,
                  p.wet_bulb_c,
                  gndStr,
                  p.battery_mv,
                  p.packet_version,
                  p.fw_version,
                  sprinklerLabel(sprinklerVerdict(p.wet_bulb_c)),
                  invStr,
                  (unsigned)bufCount);
    renderPacket(p);
  }

  if (curState == STATE_FROST) {
    uint32_t now = millis();
    if (now - lastFlashMs >= FLASH_PERIOD_MS) {
      flashOn = !flashOn;
      lastFlashMs = now;
      drawBanner(curState, flashOn);
    }
  }

  if (millis() - lastPostMs >= POST_PERIOD_MS) {
    tryPostBatch();
    drawStatusBar();
  }

  // silence alarm, edge-triggered per node: a node that stops reporting is
  // arguably a worse outcome than a cold reading nobody sees
  for (uint8_t id = NODE_TOP; id < NODE_COUNT; id++) {
    if (id == NODE_BASE) continue;
    NodeTrack &nt = nodes[id];
    bool silent = nodeSilent(nt);
    if (silent && !nt.silent) {
      nt.silent = true;
      char age[10];
      fmtNodeAge(nt, age, sizeof(age));
      Serial.printf("ALERT: %s silent (last: %s)\n", nodeName(id), age);
    } else if (!silent && nt.silent) {
      nt.silent = false;
      Serial.printf("CLEAR: %s reporting again\n", nodeName(id));
    }

    // a node dying mid-episode must still yield its row, or the insurance log
    // has a hole exactly where the frost was worst. Close on the last packet's
    // timestamp after two silence windows, in both episode streams.
    EpisodeSet *sets[2]  = { &springEps, &winterEps };
    const char *paths[2] = { EP_SPRING, EP_WINTER };
    for (uint8_t k = 0; k < 2; k++) {
      FrostEpisode &e = sets[k]->ep[id];
      if (e.active && !sets[k]->closePending[id]
          && nt.rx > 0 && millis() - nt.lastSeenMs > 2 * NODE_SILENCE_MS) {
        e.active = false;
        appendEpisodeRow(paths[k], id, e,
                         nt.lastEpoch ? nt.lastEpoch : epochNow());
        Serial.println("events: closed by node silence");
      }
    }
  }

  // deferred episode writes from the recv callback
  for (uint8_t id = NODE_TOP; id < NODE_COUNT; id++) {
    if (id == NODE_BASE) continue;
    if (springEps.closePending[id]) {
      springEps.closePending[id] = false;
      appendEpisodeRow(EP_SPRING, id, springEps.ep[id], epochNow());
    }
    if (winterEps.closePending[id]) {
      winterEps.closePending[id] = false;
      appendEpisodeRow(EP_WINTER, id, winterEps.ep[id], epochNow());
    }
  }

  // nightly minimum rollover at 8 am PST: flush per-node night minima into the
  // winter log and start fresh. Fixed UTC-8, no DST; close enough for a daily
  // minimum boundary.
  static uint32_t lastNightKey = UINT32_MAX;
  if (timeSynced) {
    uint32_t nightKey = (epochNow() - NIGHT_UTC_OFFSET_S) / 86400UL;
    if (lastNightKey == UINT32_MAX) lastNightKey = nightKey;
    if (nightKey != lastNightKey && lastNightKey != UINT32_MAX) {
      lastNightKey = nightKey;
      time_t dayEnd = (time_t)(nightKey * 86400UL + NIGHT_UTC_OFFSET_S);
      struct tm tmUtc;
      gmtime_r(&dayEnd, &tmUtc);
      char dateStr[12];
      strftime(dateStr, sizeof(dateStr), "%Y-%m-%d", &tmUtc);
      ensureHeader(EP_WINTER);
      bool wrote = false;
      for (uint8_t id = NODE_TOP; id < NODE_COUNT; id++) {
        if (id == NODE_BASE) continue;
        NodeTrack &nt = nodes[id];
        if (isnan(nt.nightMinT)) continue;
        File f = LittleFS.open(EP_WINTER, FILE_APPEND);
        if (f) {
          // kind,node,start_utc(date),end_utc,duration_s left blank for night rows
          f.printf("night,%s,%s,,,%.2f,%.2f\n",
                   nodeName(id), dateStr, nt.nightMinT,
                   isnan(nt.nightMinTw) ? -999.9f : nt.nightMinTw);
          f.close();
          wrote = true;
        }
        nt.nightMinT  = NAN;
        nt.nightMinTw = NAN;
      }
      if (wrote) Serial.println("events: night minima logged");
    }
  }

  // heartbeat so we can confirm base is alive and on channel during silent stretches
  static uint32_t lastHeartbeatMs = 0;
  if (millis() - lastHeartbeatMs >= 10000) {
    lastHeartbeatMs = millis();
    uint8_t cur_ch;
    wifi_second_chan_t sec_ch;
    esp_wifi_get_channel(&cur_ch, &sec_ch);
    char topAge[12], midAge[12];
    fmtNodeAge(nodes[NODE_TOP], topAge, sizeof(topAge));
    fmtNodeAge(nodes[NODE_MID], midAge, sizeof(midAge));
    uint32_t silence_s = (millis() - lastRxMs) / 1000;
    Serial.printf("alive: ch=%u  wifi=%s  RSSI=%d  buf=%u  uptime=%lus  silence=%lus  top=%s/%lu  mid=%s/%lu  stage=%s\n",
                  cur_ch,
                  WiFi.status() == WL_CONNECTED ? "OK" : "DOWN",
                  WiFi.RSSI(),
                  (unsigned)bufCount,
                  (unsigned long)(millis() / 1000),
                  (unsigned long)silence_s,
                  topAge, (unsigned long)nodes[NODE_TOP].lost,
                  midAge, (unsigned long)nodes[NODE_MID].lost,
                  stageName(curStage));
  }

  // ESP-NOW receive can silently break after some WiFi events. If we go
  // ESPNOW_STALE_MS without any packet, tear it down and re-init.
  if (millis() - lastRxMs >= ESPNOW_STALE_MS) {
    Serial.println("ESP-NOW stale, re-initialising");
    esp_wifi_set_channel(rfChannel, WIFI_SECOND_CHAN_NONE);
    initEspNow();
    lastRxMs = millis();   // give it another window before retrying
  }

  // refresh "up:Xs" age once a second so it doesn't look frozen
  static uint32_t lastStatusMs = 0;
  if (millis() - lastStatusMs >= 1000) {
    lastStatusMs = millis();
    drawStatusBar();
    drawNodeHealth();
  }

  // Overview freshness tick: a node can go silent without a packet arriving,
  // so the screen must age out the coldest-node readout on its own clock or
  // it shows a stale number until something else transmits. Re-renders from
  // current state; harmless when nothing has changed.
  static uint32_t lastOverviewTickMs = 0;
  if (millis() - lastOverviewTickMs >= 5000) {
    lastOverviewTickMs = millis();
    if (haveShown) renderPacket(latched);
  }

  delay(10);
}
