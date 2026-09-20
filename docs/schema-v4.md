# Schema v4 design (APPLIED 2026-09-19)

APPLIED. Bundled ground_temp_x100 + fw_version in one bump rather than
spending v4 on the DS18B20 alone. RSSI stayed rejected (see alternatives).

Implementation note not in the original design: v3 signed its own 28-byte
prefix, v4 signs 32, so the base must verify each frame against the length
its SENDER hashed. packet_auth_verify_len() exists for that. Verifying a v3
frame against the v4 offset rejects every legitimate old frame as a forgery.

## Goals

1. Ground-level temperature per node: frost forms on the ground first; a
   DS18B20 at soil/canopy floor gives 15-20 min earlier warning than the
   SHT40 at 1.5 m.
2. Firmware version visibility server-side: OTA Option A exists, but Influx
   cannot answer "which nodes run which build".
3. Keep auth truncation and seq semantics untouched.

## Proposed layout

```
current v3 fields ........... 28 bytes
int16_t ground_temp_x100 .... +2   # DS18B20, 0.01 C resolution, NaN -> INT16_MIN
uint8_t fw_version .......... +1
uint8_t reserved ............ +1   # pad to even; first claimant takes it
uint8_t auth[16] ............ unchanged position, HMAC over preceding bytes
total 48 bytes, SENSOR_PACKET_VERSION = 4
```

Ground temp as int16 x100 instead of float: DS18B20 native resolution is
0.0625 C, so 0.01 C steps lose nothing, saves 2 bytes, and gives a natural
invalid marker (INT16_MIN) that survives line-protocol translation without
NaN handling.

## Migration order

Base accepts BOTH lengths during transition:

```
len == sizeof(SensorPacket)      -> parse per active version field
len == 44 (v3)                   -> parse v3, ground/fw absent
else                             -> reject
```

Flash base first (accepts both), then nodes one at a time; watch each node's
fw_version land in Grafana before flashing the next. After all nodes report
v4, drop the v3 branch in the next base release. No flag day, no bricked
nodes in an enclosure.

## Alternatives considered

| Option | Verdict | Why |
|---|---|---|
| RSSI / link quality byte in packet | rejected | RSSI is a property of the receiver's measurement of a frame, not something the sender knows. It belongs in base-side metrics (promiscuous mode callback or esp_wifi statistics), not on the wire. Putting it in the packet would measure nothing real. |
| Float ground temp (+4 B) | rejected | Wastes 2 bytes over int16 x100 for precision below sensor noise |
| Charger status as separate field | rejected | flags bits already reserved (PKT_FLAG_CHG_ACTIVE/DONE); costs zero bytes once TP4056 pins are wired |
| 32-bit seq | rejected | 16-bit wraps after 65536 wakes; base already handles backward jumps as reboots. At a 10-min cycle that is 455 days between wraps |
| Growing auth to 32 bytes | rejected | Forgery resistance already far past threat model; doubling auth airtime buys nothing |

## Open items before applying

- DS18B20 driver (1-Wire on a spare GPIO, CRC-checked reads matching the
  SHT40 pattern), bench-validate against ice bath.
- Decide whether ground temp participates in episode open/close thresholds
  or is logged/display-only. Recommendation: display-only at first; it
  changes the insurance-record semantics mid-season otherwise.
- Confirm ESP-NOW payload overhead stays comfortable: 48 < 250 limit.
