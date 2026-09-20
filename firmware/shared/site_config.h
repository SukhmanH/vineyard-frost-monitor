#pragma once

// Every knob that differs between bench life and a field enclosure, in one
// place. Default build = bench timers. Flash field units from the field env:
//   pio run -e esp32dev_field -t upload
// Mismatched timers are how a bench unit ends up in a tree waking every 5 s
// and flattening its battery in a day.

#ifdef FIELD_BUILD

// ---- field ----
#define SLEEP_SECONDS       600                    // sensor node: 10 min cycle
#define POST_PERIOD_MS      (300UL * 1000UL)       // base: 5 min batches per PROJECT.md
#define NODE_SILENCE_MS     (30UL * 60UL * 1000UL) // ~3 missed node cycles
#define FIRST_SEEN_GRACE_MS (2UL * 60UL * 60UL * 1000UL)
#define ESPNOW_STALE_MS     (12UL * 60UL * 1000UL) // assumes >=2 nodes at 10 min: worst legit gap ~5 min

#else

// ---- bench ----
#define SLEEP_SECONDS       5
#define POST_PERIOD_MS      (20UL * 1000UL)
#define NODE_SILENCE_MS     (15UL * 1000UL)
#define FIRST_SEEN_GRACE_MS (120UL * 1000UL)
#define ESPNOW_STALE_MS     (60UL * 1000UL)

#endif

// ESP-NOW channel, shared so the base can detect a mismatch instead of just
// going quiet. The base follows the router's channel once associated; the
// sensor nodes are deep asleep and cannot, so this constant must equal the
// router's channel and the router must be pinned to it. Consumer routers
// default to auto-channel and move on reboot, which silently kills the link.
// The base warns loudly at boot and on screen when the two disagree.
#define ESPNOW_CHANNEL       9

// ---- battery sensing (sensor node) ----
//
// 1S LiFePO4 (Soshine 18650) charged by a TP5000 in 3.6 V mode. LiFePO4 is
// NOT interchangeable with Li-ion here: its discharge curve is famously flat,
// roughly 3.65 V on the charger, a long 3.3 V plateau, a knee near 3.0 V and
// empty at ~2.5 V. Voltage is therefore a poor state-of-charge estimate for
// this chemistry and these thresholds deliberately answer only two questions:
// is it safe to start an OTA write, and is the cell nearly dead.
#define BATT_ADC_PIN         34      // ADC1 only: ADC2 is unusable while WiFi is on

// Divider from cell+ to BATT_ADC_PIN, low leg to GND. Only the RATIO matters
// to the math below, so any matched pair reads correctly; the values decide
// standby drain.
//
// BENCH ONLY at present: 4.7k/4.7k draws ~350 uA continuously, which on a
// 1800 mAh cell is roughly a 4-month self-drain and would dominate the entire
// power budget. Fine on USB, not fine on battery. Change both to 220000UL
// (~7 uA) before anything ships on a cell.
#define BATT_DIV_HIGH_OHMS   4700UL
#define BATT_DIV_LOW_OHMS    4700UL

// Median of several reads: the ADC is noisy and one bad sample must not gate
// an OTA or raise a false low-battery alarm.
#define BATT_ADC_SAMPLES     9

// OTA is a flash write that must not be interrupted by a brownout. 3100 mV is
// below the 3.3 V plateau but above the ~3.0 V knee, so it blocks a genuinely
// depleted cell without blocking a healthy one. The old 3500 mV value was a
// Li-ion number: on LiFePO4 it sits ABOVE the normal operating plateau and
// would refuse OTA on a perfectly good cell for its entire service life.
#define BATT_OTA_MIN_MV      3100
#define BATT_LOW_MV          3000    // knee: report low, keep transmitting
#define BATT_CRITICAL_MV     2800    // near empty for this chemistry

// OTA check cadence (sensor node, WiFi pull). First boot after any reset
// always checks regardless of this.
#ifdef FIELD_BUILD
#define OTA_CHECK_CYCLES     6        // hourly at a 10 min cycle
#else
#define OTA_CHECK_CYCLES     20       // ~every 100 s on the 5 s bench cycle
#endif
#define OTA_WIFI_TIMEOUT_MS  10000
