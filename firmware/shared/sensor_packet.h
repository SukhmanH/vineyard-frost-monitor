#pragma once

#include <stdint.h>

// v3 adds seq (per-node loss measurement at the base), flags (sensor and
// charger health), and a truncated HMAC so a stray ESP32 in range cannot
// inject fake readings. Base rejects packets whose length does not match, so
// sensor and base must be flashed together across this bump.
//
// v4 adds ground_temp_x100 (DS18B20 at the canopy floor, where frost forms
// first) and fw_version (Influx can then answer which node runs which build).
// See docs/schema-v4.md. The base accepts v3 and v4 lengths during the
// transition, so flash the base first, then nodes one at a time.
#define SENSOR_PACKET_VERSION 4

// Wire size of the frozen v3 layout, still accepted by the base during the
// v3 -> v4 node rollout.
#define SENSOR_PACKET_V3_SIZE 44

enum NodeId : uint8_t {
  NODE_TOP  = 0,
  NODE_MID  = 1,
  NODE_BASE = 2,
  NODE_COUNT,
};

// flags bits
#define PKT_FLAG_SENSOR_FAIL 0x01   // SHT40 read failed; temp/RH/Td/Tw are NaN
#define PKT_FLAG_CHG_ACTIVE  0x02   // TP4056 CHRG asserted (pin not wired yet)
#define PKT_FLAG_CHG_DONE    0x04   // TP4056 STANDBY asserted (pin not wired yet)
#define PKT_FLAG_GROUND_FAIL 0x08   // DS18B20 read failed; ground_temp_x100 is invalid
#define PKT_FLAG_BATT_LOW    0x10   // cell at or below the chemistry knee

#define SENSOR_AUTH_LEN      16     // SHA256-HMAC truncated, see packet_auth.h

// DS18B20 ground temperature travels as hundredths of a degree. Native sensor
// resolution is 0.0625 C, so 0.01 C steps lose nothing and this saves 2 bytes
// over a float while giving an in-band invalid marker that needs no NaN
// handling on the way to line protocol.
#define GROUND_TEMP_INVALID  INT16_MIN

typedef struct __attribute__((packed)) {
  uint8_t  node_id;
  uint8_t  vineyard_id;
  float    temperature_c;
  float    humidity_pct;
  float    dew_point_c;
  float    wet_bulb_c;      // sprinkler decisions are made on this, not temperature_c
  uint16_t battery_mv;
  uint16_t seq;             // per-node TX counter, wraps; base derives packet loss
  uint8_t  flags;
  uint32_t timestamp;       // base fills this for top/mid AFTER verifying
  uint8_t  packet_version;
  int16_t  ground_temp_x100; // DS18B20 at canopy floor; GROUND_TEMP_INVALID if unread
  uint8_t  fw_version;      // sender build id, so Influx can see what each node runs
  uint8_t  reserved;        // pad to even; first claimant takes it
  uint8_t  auth[SENSOR_AUTH_LEN];   // HMAC over every byte before this field
} SensorPacket;

// The base rejects any frame whose length is not sizeof(SensorPacket), so the
// wire format is load-bearing. Fail the build rather than the field if padding
// or a stray field ever changes it.
static_assert(sizeof(SensorPacket) == 48, "SensorPacket wire size changed");
