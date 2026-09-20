# Alerting: the secondary path

Rule from PROJECT.md: single-path alerting is unacceptable for a frost
product. There are now two independent paths, and they are independent on
purpose: if one chain dies, the other must still fire.

## Provisioning the Grafana rules

`grafana-alert-rules.yaml` provisions all eight rules below as one file. Copy
it into Grafana's `provisioning/alerting/` directory (or mount it in Docker)
after replacing the `INFLUX_DATASOURCE_UID` placeholder everywhere; the YAML
parses clean and follows the 10.x schema, but import has not been exercised
against a live instance from this repo, so diff one UI-exported rule against
these fields before a fleet rollout.

Per-rule acceptance tests, run once after import:

| Rule | How to force it | Expected |
|---|---|---|
| top/mid silent | unplug or cover-disable the node for >50 min | critical alert ~10 min past the 40 min window |
| no telemetry any | pull base power 20 min | critical alert, plus healthchecks firing |
| sensor fault | disconnect SHT40 SDA on a node | warning within ~35 min of first fault packet |
| battery low | temporarily lower the 3300 mV constant in a test build, or wait for winter | warning after 6 h sustained |
| FROST | freezer drill, or `stage 4` (BLOOM, frost line -0.5 C) on a mild night | critical, immediate |
| frost WARNING | `stage 4` puts the warn line at +0.3 C; a cool evening trips it | warning after 5 min sustained |
| sprinkler window | `stage` independent: needs Tw <= +1 C, so a dry cool evening does it | warning, immediate |
| healthchecks | stop the base >2x POST period | email/Pushover per your integration |

**Verify the silence rules do not fire while healthy.** Their threshold
condition (`lt -1000000`) exists only so that `noDataState: Alerting` is the
sole path to firing. If you ever see top/mid/no-data sitting in Alerting with
packets arriving normally, the evaluator has been inverted back to `gt` and
every silence alert is meaningless.

## Path 1: healthchecks.io (implemented in firmware)

After every successful Influx batch, the base GETs its `HEALTHCHECK_PING_URL`
(secrets.h). This watches the *base itself*: hung firmware (task watchdog
should catch it first), power loss, WiFi death, or a broken upload path all
show up as missing pings.

Setup:

1. Create a check at healthchecks.io; copy the ping URL into `secrets.h`.
2. Set the schedule to match `POST_PERIOD_MS` (5 min field) with a grace of
   2x. Too tight and you get flapping alerts during ordinary WiFi hiccups.
3. Enable the integration you actually read at 3 am: email + Pushover at
   minimum. Twilio SMS if this becomes a product.
4. Test it: pull the base's power for longer than the grace period and confirm
   the notification arrives.

This path works even when InfluxDB Cloud and Grafana are both down, which is
exactly when you need it.

## Path 2: Grafana alert rules (watches the nodes and the weather)

Grafana evaluates against InfluxDB Cloud (Flux queries). Eight rules, in two
families: liveness (is the system telling me anything?) and frost (is it cold?).

### Node silence ("top hasn't reported in 40 minutes")

The most important liveness rule: no alert is the worst outcome.

- Query:
  ```flux
  from(bucket: "frost")
    |> range(start: v.timeRangeStart)
    |> filter(fn: (r) => r._measurement == "vineyard" and r._field == "temp_c"
                        and r.node_id == "top")
    |> last()
  ```
- Window: `relativeTimeRange` 2400 s (40 min)
- Condition: `noDataState: Alerting`. The threshold condition is deliberately
  unsatisfiable (`lt -1000000`) so noData is the only way this fires.
- Evaluate: every 5 m, pending (`for:`) 10 m, so ~50 min to page
- One rule per node_id (`frost-top-silent`, `frost-mid-silent`)

### FROST and frost WARNING (the alarm the product exists for)

- Query: `_field == "frost_state"`, `last() |> group()`
- Condition: reducer `max` (worst node), `> 3.5` for FROST, `> 2.5` for WARNING
- `frost_state` is the **base's** verdict against the active growth stage
  (1=OK 2=WATCH 3=WARN 4=FROST), not a fixed temperature. Grafana cannot know
  the stage, so re-deriving the damage line in Flux would duplicate
  `STAGE_THRESHOLDS` and go stale the moment the grower changes stage.
- Fault rows carry no `frost_state`, so a dead probe can neither raise nor
  clear this. That is the sensor-fault rule's job.
- WARNING carries `for: 5m` for lead time without flapping; FROST is immediate.

### Sprinkler window

- Query: `_field == "wet_bulb_c"`, reducer `min`, `< 1.0`
- Mirrors `SPRK_GO_C` in the base firmware. Separate from the frost rules on
  purpose: this says "start overhead irrigation now", not "tissue is dying".
  Wet bulb is the number that governs the irrigation decision; air temperature
  is the number that governs the damage call.

### Sensor fault (node alive, probe dead)

- Query: same shape, `_field == "flags"`
- Condition: `last() > 0`
- Meaning: packets still arriving with bit0 set. Distinct severity from
  silence: the radio and battery are fine, the measurement cannot be trusted.

### Battery low

- Query: `_field == "battery_mv"` over `-7d`, `min()`
- Condition: `< 3300` for 6 h
- Winter solar shortfalls show up here weeks before nodes start dying.

### Base dead (catch-all)

Same query as node silence but with no `node_id` filter over `-45m`. If
*nothing* has uploaded, either the base or the whole chain is gone. Healthchecks
(Path 1) should also be firing by then; two alarms beating is correct.

## Routing

- Contact point: Pushover for WARN-level (battery, frost warning, sprinkler),
  Pushover highest priority plus Twilio SMS for critical (silence, FROST).
- Grafana notification policies: route by label `class`, which is one of
  `node-silence`, `sensor-fault`, `power`, `frost`, `sprinkler`. Quiet hours
  OFF during April-May.
- Weekly drill during frost season: unplug one sensor node for an hour,
  confirm the silence alert lands on the phone. Alerts that never fire in
  practice are alerts that will not work when it counts.
