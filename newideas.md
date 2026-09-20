1. Wet-bulb temperature, not just air temperature. If you add a humidity sensor, you can compute dew point and wet-bulb temp. This is the single biggest upgrade — sprinkler-based frost protection decisions are made on wet-bulb, not dry-bulb, because evaporative cooling can drop plant tissue several degrees below air temp on a dry night. A grower who turns sprinklers on at 0°C air temp on a dry night is already too late.

2. Inversion strength detection. Wind machines only work when warm air sits above cold air. Two sensors at different heights (say 1.5m and 10m on a mast, or one node in a low spot and one on a hill) let you report the inversion delta. That tells a grower whether running a $300/night wind machine will actually do anything — a genuinely rare feature even in commercial systems.

3. Growth-stage-aware thresholds. The critical temperature isn't fixed: dormant buds survive -10°C, but at bud break damage starts around -2°C, and at full bloom it's roughly -0.5°C. Let the grower set the current phenological stage (or estimate it from accumulated growing degree days) and shift alert thresholds automatically. Alerts that match actual risk get trusted; fixed thresholds get ignored by April.

4. Time-to-threshold prediction. On radiative frost nights the cooling curve is smooth and predictable. Fit the evening's cooling rate and alert with lead time: "projected to reach -1°C around 4:10am." Waking a grower at 2am with two hours of warning is far more useful than an alarm that fires the moment the threshold is crossed.

5. Silence-is-danger heartbeat. If a node dies at midnight on a frost night, no alert is the worst possible outcome. A dead-node alarm ("Block 3 sensor hasn't reported in 20 minutes") is arguably more important than the frost alarm itself.

6. Frost event records for insurance. Timestamped logs of duration below critical temperature per location are exactly what crop insurance adjusters ask for after a damage claim. Cheap to build, high value.

7. Forecast fusion. Pull a free forecast API (Open-Meteo, NWS) and send an evening heads-up when a frost night is likely, so the grower preps equipment before bed instead of reacting at 3am. Comparing forecast vs. your on-site readings over time also shows the grower how much colder their frost pockets run than the regional forecast — usually 2–4°C, which is why the system exists.

If I had to pick one: wet-bulb (#1) plus time-to-threshold prediction (#4) together turn the system from "a thermometer that texts you" into an actual decision tool. Want me to sketch what any of these would take to implement?