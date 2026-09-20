#include <Arduino.h>
#include <Wire.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <esp_now.h>
#include <esp_ota_ops.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <esp_wifi.h>
#include "sensor_packet.h"
#include "psychrometrics.h"
#include "packet_auth.h"
#include "site_config.h"

// Optional: real values live in include/ota_config.h (gitignored). Without it
// the firmware compiles with OTA disabled and never touches WiFi.
#if __has_include("ota_config.h")
#include "ota_config.h"
#else
#define OTA_ENABLED 0
#endif

// Bump this on every release you publish to OTA_VERSION_URL's companion bin.
#define SENSOR_FW_VERSION 1

// Broadcast destination — every ESP32 in range on the same channel sees these.
// No MAC-layer ACK required, so we don't depend on a single peer being responsive.
// Multiple-sensor topology distinguishes nodes via node_id inside the payload.
uint8_t baseMAC[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

// Role lives in NVS, not in the image: one identical binary flashes to every
// node and is told who it is over serial. Hardcoding this meant every node
// claimed NODE_MID, so two nodes collapsed into one NodeTrack at the base
// (fabricated loss counts) and the inversion delta could never see the two
// distinct readings it needs.
//
// NODE_ID_UNSET is deliberate: an unconfigured node must be obvious on the
// bench rather than silently impersonating mid.
#define NODE_ID_UNSET 0xFF
static uint8_t myNodeId   = NODE_ID_UNSET;
static uint8_t myVineyard = 0;

// 5 s bench / 600 s field comes from site_config.h; SLEEP_JITTER_S is a
// desync knob, not an environment difference, so it lives here.
#define SLEEP_JITTER_S     3     // random +/- offset so nodes never sync-wake
#define SEND_TIMEOUT_MS    200    // per-attempt onSent wait (project spec)
#define SEND_MAX_ATTEMPTS  3
#define SEND_RETRY_GAP_MS  30

// A full wake cycle is well under a second; if it somehow hangs, the task
// watchdog reboots instead of leaving the node awake and draining the battery.
#define NODE_WDT_TIMEOUT_S 10

// ESPNOW_CHANNEL now lives in site_config.h so the base can check it too.

// SHT40 wiring
//   red    -> 3V3
//   black  -> GND
//   green  -> SDA  (GPIO 21)
//   yellow -> SCL  (GPIO 22)
#define SDA_PIN            21
#define SCL_PIN            22
#define I2C_HZ             100000
#define I2C_TIMEOUT_MS     50
#define SHT4X_ADDR         0x44
#define SHT4X_READ_RETRIES 3

RTC_DATA_ATTR static uint32_t bootCount = 0;
RTC_DATA_ATTR static uint16_t txSeq = 0;   // survives deep sleep; base derives loss from gaps

// Per-node calibration and site config, persisted in NVS. Set over serial in
// the first moments after a monitor-open reset:
//   cal -0.4   temperature offset in deg C (ice-bath reference: offset = 0 - reading)
//   elev 400   site elevation m ASL, feeds the station-pressure term of Tw
static Preferences prefs;
static float calTempOff = 0.0f;
static float siteElevM  = 400.0f;

volatile bool sendDone = false;
volatile bool sendOk   = false;

void onSent(const uint8_t *mac, esp_now_send_status_t status) {
  sendOk   = (status == ESP_NOW_SEND_SUCCESS);
  sendDone = true;
}

// Sensirion CRC-8, polynomial 0x31, init 0xFF
static uint8_t sht_crc8(const uint8_t *data, uint8_t len) {
  uint8_t crc = 0xFF;
  for (uint8_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (uint8_t b = 0; b < 8; b++) {
      crc = (crc & 0x80) ? (crc << 1) ^ 0x31 : (crc << 1);
    }
  }
  return crc;
}

// One I2C read attempt against an SHT4x. Returns true on success + good CRC.
static bool readSHT4xOnce(float &t_c, float &rh_pct) {
  Wire.beginTransmission(SHT4X_ADDR);
  Wire.write(0xFD);                             // measure with high precision
  if (Wire.endTransmission() != 0) return false;

  delay(15);                                    // ~8.2 ms typ measurement time

  if (Wire.requestFrom((uint8_t)SHT4X_ADDR, (uint8_t)6) != 6) return false;

  uint8_t buf[6];
  for (uint8_t i = 0; i < 6; i++) buf[i] = Wire.read();

  if (sht_crc8(buf,     2) != buf[2]) return false;
  if (sht_crc8(buf + 3, 2) != buf[5]) return false;

  uint16_t t_raw  = ((uint16_t)buf[0] << 8) | buf[1];
  uint16_t rh_raw = ((uint16_t)buf[3] << 8) | buf[4];

  t_c    = -45.0f + 175.0f * (float)t_raw  / 65535.0f;
  rh_pct =  -6.0f + 125.0f * (float)rh_raw / 65535.0f;
  if (rh_pct > 100.0f) rh_pct = 100.0f;
  if (rh_pct <   0.0f) rh_pct =   0.0f;
  return true;
}

// Unwedge a slave stuck holding SDA low (mid-frame glitch, brownout): free
// the pins from the peripheral, clock up to 9 SCL pulses until SDA releases,
// issue a STOP, then hand the pins back. Harmless when the bus is healthy:
// SDA reads high and nothing is toggled.
static void i2cRecover() {
  Wire.end();
  pinMode(SCL_PIN, OUTPUT_OPEN_DRAIN);
  pinMode(SDA_PIN, OUTPUT_OPEN_DRAIN);
  digitalWrite(SCL_PIN, HIGH);
  digitalWrite(SDA_PIN, HIGH);
  delayMicroseconds(5);
  if (digitalRead(SDA_PIN) == LOW) {
    Serial.println("i2c: SDA held low, recovering bus");
    for (int i = 0; i < 9 && digitalRead(SDA_PIN) == LOW; i++) {
      digitalWrite(SCL_PIN, LOW);
      delayMicroseconds(5);
      digitalWrite(SCL_PIN, HIGH);
      delayMicroseconds(5);
    }
    digitalWrite(SDA_PIN, LOW);          // STOP: SDA low->high while SCL high
    delayMicroseconds(5);
    digitalWrite(SCL_PIN, HIGH);
    delayMicroseconds(5);
    digitalWrite(SDA_PIN, HIGH);
    delayMicroseconds(5);
  }
  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(I2C_HZ);
  Wire.setTimeOut(I2C_TIMEOUT_MS);       // so a hung transfer can't stall a wake
}

// Try a few times. Bus glitches can drop a single read; CRC catches them.
// Each failure also runs a recovery pass before the next attempt.
static bool readSensor(float &t_c, float &rh_pct) {
  for (uint8_t i = 0; i < SHT4X_READ_RETRIES; i++) {
    if (readSHT4xOnce(t_c, rh_pct)) {
      if (i > 0) Serial.printf("sensor: ok on retry %u\n", i + 1);
      Serial.printf("sensor: T=%.2fC RH=%.1f%%\n", t_c, rh_pct);
      return true;
    }
    Serial.printf("sensor: read fail (attempt %u/%u)\n", i + 1, SHT4X_READ_RETRIES);
    i2cRecover();
    delay(20);
  }
  return false;
}

bool sendWithRetry(const SensorPacket &pkt) {
  for (uint8_t attempt = 1; attempt <= SEND_MAX_ATTEMPTS; attempt++) {
    sendDone = false;
    sendOk   = false;

    esp_err_t r = esp_now_send(baseMAC, (uint8_t *)&pkt, sizeof(pkt));
    if (r != ESP_OK) {
      Serial.printf("attempt %u: esp_now_send err=%d\n", attempt, r);
    } else {
      uint32_t t0 = millis();
      while (!sendDone && (millis() - t0) < SEND_TIMEOUT_MS) {
        delay(2);
      }
    }

    if (sendDone && sendOk) {
      Serial.printf("send: OK on attempt %u/%u  T=%.2fC RH=%.1f%% Td=%.2fC Tw=%.2fC\n",
                    attempt, SEND_MAX_ATTEMPTS,
                    pkt.temperature_c, pkt.humidity_pct,
                    pkt.dew_point_c, pkt.wet_bulb_c);
      return true;
    }

    Serial.printf("attempt %u: %s\n", attempt, !sendDone ? "TIMEOUT" : "FAIL");
    if (attempt < SEND_MAX_ATTEMPTS) delay(SEND_RETRY_GAP_MS);
  }
  Serial.printf("send: GIVE UP after %u attempts\n", SEND_MAX_ATTEMPTS);
  return false;
}

void goToSleep() {
  esp_now_deinit();
  WiFi.mode(WIFI_OFF);
  // +/- jitter so multiple nodes drift apart instead of waking in lockstep
  // (a cold snap resets every node's brownout detector at the same moment)
  int32_t secs = SLEEP_SECONDS
               + (int32_t)(esp_random() % (2 * SLEEP_JITTER_S + 1))
               - SLEEP_JITTER_S;
  Serial.printf("sleep %ld s\n", (long)secs);
  Serial.flush();
  esp_sleep_enable_timer_wakeup((uint64_t)secs * 1000000ULL);
  esp_deep_sleep_start();
}

// ---- OTA: WiFi pull, Option A ----
// Runs after the reading is already on the air, so telemetry never waits on
// it. Every OTA_CHECK_CYCLES wakes (and always on the first boot after a
// flash), the node associates with site WiFi, compares a tiny version file,
// and pulls new firmware if it is behind. Success reboots inside
// httpUpdate.update(); every failure path returns and the node sleeps as if
// nothing happened.
//
// The task watchdog is unsubscribed for the duration: association + download
// can legitimately take longer than NODE_WDT_TIMEOUT_S, and a watchdog panic
// mid-download would just reboot into the old app anyway. TCP timeouts bound
// the worst-case hang. Skipped entirely when the battery looks weak.
static void maybeRunOta(uint16_t battery_mv) {
#if OTA_ENABLED
  if (!(bootCount == 1 || bootCount % OTA_CHECK_CYCLES == 0)) return;
  if (battery_mv < 3500) {
    Serial.printf("ota: skipped, battery %umV too low\n", battery_mv);
    return;
  }
  if (OTA_WIFI_SSID[0] == '\0') return;   // config present but unfilled
  Serial.println("ota: checking");
  esp_task_wdt_delete(NULL);

  WiFi.mode(WIFI_STA);
  WiFi.begin(OTA_WIFI_SSID, OTA_WIFI_PASS);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < OTA_WIFI_TIMEOUT_MS) {
    delay(50);
  }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("ota: no wifi, skipping");
    return;
  }
  Serial.printf("ota: wifi up %s\n", WiFi.localIP().toString().c_str());

  WiFiClientSecure client;
  client.setInsecure();   // TODO: pin cert for v1 deploy, same as base

  HTTPClient http;
  int latest = -1;
  if (http.begin(client, OTA_VERSION_URL)) {
    int code = http.GET();
    if (code == 200) latest = http.getString().toInt();
    http.end();
  }
  Serial.printf("ota: latest=%d mine=%d\n", latest, SENSOR_FW_VERSION);
  if (latest <= SENSOR_FW_VERSION) return;

  Serial.printf("ota: pulling %s\n", OTA_FW_URL);
  HTTPUpdateResult r = httpUpdate.update(client, OTA_FW_URL);
  // success never gets here; httpUpdate reboots into the new image
  Serial.printf("ota: update failed (%d)\n", (int)r);
#else
  (void)battery_mv;
#endif
}

static const char *nodeIdName(uint8_t id) {
  switch (id) {
    case NODE_TOP:  return "top";
    case NODE_MID:  return "mid";
    case NODE_BASE: return "base";
    default:        return "UNSET";
  }
}

static void handleCalLine(const char *line) {
  float v;
  int n;
  // Role first: an unconfigured node is the one thing that must be settable
  // before anything else makes sense. NODE_BASE is rejected here; a sensor
  // claiming the base slot would poison the base's own row.
  if (sscanf(line, "node %d", &n) == 1) {
    if (n < 0 || n >= NODE_COUNT || n == NODE_BASE) {
      Serial.println("node: expect 0=top 1=mid (2=base is reserved for the base)");
      return;
    }
    myNodeId = (uint8_t)n;
    prefs.putUChar("node", myNodeId);
    Serial.printf("node: id %u (%s)\n", myNodeId, nodeIdName(myNodeId));
    return;
  }
  if (!strcmp(line, "node")) {
    Serial.printf("node: id %u (%s)  vineyard %u\n",
                  myNodeId, nodeIdName(myNodeId), myVineyard);
    return;
  }
  if (sscanf(line, "vineyard %d", &n) == 1 && n >= 0 && n <= 255) {
    myVineyard = (uint8_t)n;
    prefs.putUChar("vy", myVineyard);
    Serial.printf("node: vineyard %u\n", myVineyard);
    return;
  }
  if (sscanf(line, "cal %f", &v) == 1) {
    calTempOff = v;
    prefs.putFloat("toff", v);
    Serial.printf("cal: temp offset %.2fC\n", v);
    return;
  }
  if (!strcmp(line, "cal")) {
    Serial.printf("cal: temp offset %.2fC (ice-bath: send 0 minus the reading)\n",
                  calTempOff);
    return;
  }
  if (sscanf(line, "elev %f", &v) == 1) {
    siteElevM = v;
    prefs.putFloat("elev", v);
    Serial.printf("cal: elevation %.0fm\n", v);
    return;
  }
  if (!strcmp(line, "elev")) {
    Serial.printf("cal: elevation %.0fm\n", siteElevM);
    return;
  }
}

// Calibration commands ride the same USB serial as diagnostics. Opening a
// monitor resets the board, so every wake listens: quiet for 200 ms is idle,
// but once bytes arrive keep reading until the line ends or ~2.5 s total.
static void pollCalSerial() {
  static char buf[32];
  uint8_t n = 0;
  uint32_t started = millis();
  uint32_t lastByte = started;
  bool sawData = false;
  while (true) {
    while (Serial.available()) {
      sawData = true;
      lastByte = millis();
      char c = (char)Serial.read();
      if (c == '\n' || c == '\r') {
        if (n) { buf[n] = 0; handleCalLine(buf); n = 0; }
      } else if (n < sizeof(buf) - 1) {
        buf[n++] = c;
      }
    }
    uint32_t now = millis();
    if ((sawData && now - lastByte > 300) || (!sawData && now - started > 200)) break;
    if (now - started > 2500) break;
    delay(2);
  }
}

void setup() {
  Serial.begin(115200);
  delay(200);

  // Whole wake cycle is well under a second; if it hangs anyway, reboot into
  // the next cycle instead of lying awake draining the battery. The core
  // boots the TWDT at 5 s watching IDLE0, so retake it to own the window.
  disableCore0WDT();
  esp_task_wdt_deinit();                     // legal: IDLE0 was the sole subscriber
  esp_task_wdt_init(NODE_WDT_TIMEOUT_S, true);
  enableCore0WDT();
  esp_task_wdt_add(NULL);                    // current task = loopTask

  bootCount++;
  Serial.printf("\n--- wake #%lu  cause=%d ---\n",
                (unsigned long)bootCount,
                (int)esp_sleep_get_wakeup_cause());

  prefs.begin("cal", false);
  calTempOff = prefs.getFloat("toff", 0.0f);
  siteElevM  = prefs.getFloat("elev", 400.0f);
  myNodeId   = prefs.getUChar("node", NODE_ID_UNSET);
  myVineyard = prefs.getUChar("vy", 0);
  Serial.printf("role: node=%u (%s) vineyard=%u  cmds: node <0|1> | vineyard <n> | cal <c> | elev <m>\n",
                myNodeId, nodeIdName(myNodeId), myVineyard);
  if (myNodeId == NODE_ID_UNSET) {
    Serial.println("role: NODE ID UNSET, send 'node 0' (top) or 'node 1' (mid) now");
  }
  pollCalSerial();

  // I2C up first so a bad read can short-circuit the psychrometrics.
  // Recovery pass doubles as the initial begin(), and unwedges a bus left
  // mid-frame by whatever reset us.
  i2cRecover();

  float t_c = 0, rh_pct = 0;
  bool sensorOk = readSensor(t_c, rh_pct);
  if (sensorOk && calTempOff != 0.0f) {
    t_c += calTempOff;   // offset before psychrometrics: Tw/Td inherit it
    Serial.printf("sensor: offset %+.2fC applied -> T=%.2fC\n", calTempOff, t_c);
  }

  // A failed read still goes on air, flagged and with NaN measurements, so the
  // base can tell a dead probe from a dead node. Silence is reserved for a
  // node that is truly gone.
  // An unset node still transmits, carrying NODE_ID_UNSET. The base's
  // node_id < NODE_COUNT guards keep it out of the liveness table and the
  // episode log, so it shows up as "??" on the UI: visible and obviously
  // misconfigured, which beats a silent node or a second fake "mid".
  SensorPacket out = {};
  out.node_id        = myNodeId;
  out.vineyard_id    = myVineyard;
  out.temperature_c  = sensorOk ? t_c : NAN;
  out.humidity_pct   = sensorOk ? rh_pct : NAN;
  out.dew_point_c    = sensorOk ? dew_point_magnus_c(t_c, rh_pct) : NAN;
  out.wet_bulb_c     = sensorOk ? wet_bulb_psychrometric_c(t_c, rh_pct,
                                                          station_pressure_hpa(siteElevM))
                                : NAN;
  if (sensorOk) {
    Serial.printf("sensor: Td=%.2fC Tw=%.2fC (dep %.2fC)\n",
                  out.dew_point_c, out.wet_bulb_c,
                  out.temperature_c - out.wet_bulb_c);
  }
  out.battery_mv     = 3900;          // placeholder until ADC divider is wired
  out.seq            = txSeq++;
  out.flags          = sensorOk ? 0 : PKT_FLAG_SENSOR_FAIL;
  out.timestamp      = 0;             // base stamps on receive
  out.packet_version = SENSOR_PACKET_VERSION;
  if (!sensorOk) Serial.println("sensor: sending fault packet");

  WiFi.mode(WIFI_STA);
  // Note: deliberately NOT calling WiFi.disconnect() — on some core versions it
  // puts the radio into a state that interferes with ESP-NOW.
  esp_wifi_set_ps(WIFI_PS_NONE);          // never power-down the radio
  WiFi.setTxPower(WIFI_POWER_19_5dBm);    // explicit max TX power
  esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE);

  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW init failed");
    goToSleep();
  }
  esp_now_register_send_cb(onSent);

  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, baseMAC, 6);
  peer.channel = ESPNOW_CHANNEL;
  peer.encrypt = false;
  if (esp_now_add_peer(&peer) != ESP_OK) {
    Serial.println("Failed to add peer");
    goToSleep();
  }

  // verify radio state right before sending
  uint8_t prim_ch;
  wifi_second_chan_t sec_ch;
  esp_wifi_get_channel(&prim_ch, &sec_ch);
  Serial.printf("radio: my MAC=%s  ch=%u  -> base MAC=%02X:%02X:%02X:%02X:%02X:%02X\n",
                WiFi.macAddress().c_str(), prim_ch,
                baseMAC[0], baseMAC[1], baseMAC[2], baseMAC[3], baseMAC[4], baseMAC[5]);

  packet_auth_sign(out);   // last step: covers every field set above
  bool sent = sendWithRetry(out);

  // An OTA'd image boots in pending-verify state, and the next reset,
  // including a routine deep-sleep wake, rolls back to the old partition
  // unless the app confirms itself. Confirm only after the reading made it on
  // the air: a build that cannot reach the base reverts instead of sticking.
  // No-op on non-OTA boots.
  if (sent) esp_ota_mark_app_valid_cancel_rollback();

  maybeRunOta(out.battery_mv);

  goToSleep();
}

void loop() {
  // unreachable: deep sleep restarts from setup() on every wake
}
