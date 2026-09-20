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
#define ESPNOW_CHANNEL       1

// OTA check cadence (sensor node, WiFi pull). First boot after any reset
// always checks regardless of this.
#ifdef FIELD_BUILD
#define OTA_CHECK_CYCLES     6        // hourly at a 10 min cycle
#else
#define OTA_CHECK_CYCLES     20       // ~every 100 s on the 5 s bench cycle
#endif
#define OTA_WIFI_TIMEOUT_MS  10000
