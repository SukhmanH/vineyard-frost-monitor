# InfluxDB schema

One measurement. Written by the base node every POST cycle, line protocol,
nanosecond timestamps, UTC.

```
vineyard,vineyard_id=0,node_id=top temp_c=1.85,humidity_pct=71.20,dew_point_c=-2.90,wet_bulb_c=-0.80,wet_bulb_depression_c=2.65,battery_mv=3900i,flags=0i,packet_version=3i,seq=418i,lost=2i,frost_state=1i,stage=2i 1756000000000000000
```

## Tags

| Tag | Values |
|---|---|
| `vineyard_id` | numeric site id from the packet |
| `node_id` | `top` / `mid` / `base` (from `nodeName()`, never the raw number) |

## Fields

| Field | Type | Notes |
|---|---|---|
| `temp_c` | float | air temperature as measured at the node |
| `humidity_pct` | float | 0-100 |
| `dew_point_c` | float | computed on the sensor node (Magnus/Sonntag) |
| `wet_bulb_c` | float | psychrometric solve on the sensor node; the sprinkler number |
| `wet_bulb_depression_c` | float | convenience: `temp_c - wet_bulb_c` |
| `battery_mv` | int | placeholder until the ADC divider is wired |
| `flags` | int | bit0 = sensor fault; charge bits reserved |
| `packet_version` | int | wire schema version |
| `seq` | int | per-node TX counter from the packet; wraps at 65536 |
| `lost` | int | cumulative per-node packets missed, monotonic; use `difference()` |
| `frost_state` | int | base verdict vs the ACTIVE growth stage: 1=OK 2=WATCH 3=WARN 4=FROST |
| `stage` | int | growth stage in force at upload: 0=DORMANT 1=BUDSWELL 2=BUDBREAK 3=SHOOT 4=BLOOM |

## Fault rows

A node with a failed SHT4x read sends a flags-marked packet with NaN
measurements. NaN is illegal in line protocol, so fault rows carry only
`flags`, `battery_mv`, `packet_version`, `seq`, `lost`. Queries that need
temperatures must not assume the fields exist on every point.

Fault rows deliberately carry **no** `frost_state`: there is no trustworthy
temperature to classify. The frost alert rules therefore cannot be fooled into
either firing or clearing by a dead probe; that case is the sensor-fault rule's
job.

## Timestamps

Rows are only uploaded once the base has NTP-synced; anything older than the
trust floor is dropped in `buildBatchPayload`. If Grafana shows points at
1970, that is a bug, not a data quirk.

## Why `frost_state` is computed on the base

The damage line depends on growth stage, which lives in the base's NVS and is
set over serial. Grafana has no way to know it. Re-deriving thresholds in Flux
would mean a second copy of `STAGE_THRESHOLDS` that goes stale the moment the
grower types `stage 3`, and a stale frost threshold is the failure this product
cannot have. The base sends its verdict; the cloud alerts on the verdict.

## Retention

Serverless free tier fills up fast at 10-minute resolution across nodes.
Suggested: keep raw for one season, then downsample to hourly aggregates for
multi-year comparisons (raw is already 10-minute, so anything finer than that
is not a downsample). Episode records do not depend on Influx: they live in
LittleFS CSVs on the base (`/frost.csv`, `/winter.csv`) precisely because they
must survive connectivity and account outages.

## Local episode logs (for reference)

Not in Influx. On-base CSV shapes:

```
frost.csv / winter.csv:
episode,<node>,<start_utc>,<end_utc>,<duration_s>,<min_air_c>,<min_wet_bulb_c>
night,<node>,<date>,<blank>,<blank>,<min_air_c>,<min_wet_bulb_c>     # winter.csv only
```
