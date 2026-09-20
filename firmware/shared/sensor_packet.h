#pragma once

#include <stdint.h>

// v3 adds seq (per-node loss measurement at the base), flags (sensor and
// charger health), and a truncated HMAC so a stray ESP32 in range cannot
// inject fake readings. Base rejects packets whose length does not match, so
// sensor and base must be flashed together across this bump.
#define SENSOR_PACKET_VERSION 3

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

#define SENSOR_AUTH_LEN      16     // SHA256-HMAC truncated, see packet_auth.h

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
  uint8_t  auth[SENSOR_AUTH_LEN];   // HMAC over every byte before this field
} SensorPacket;

// The base rejects any frame whose length is not sizeof(SensorPacket), so the
// wire format is load-bearing. Fail the build rather than the field if padding
// or a stray field ever changes it.
static_assert(sizeof(SensorPacket) == 44, "SensorPacket wire size changed");
