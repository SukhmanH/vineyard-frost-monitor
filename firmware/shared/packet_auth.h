#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <mbedtls/md.h>

#include "sensor_packet.h"

// Frame authentication for the ESP-NOW broadcast. Broadcast means anyone in
// radio range can transmit; without this, a stray ESP32 could inject a fake
// -5 C reading and either trigger or suppress frost response.
//
// Pre-shared key, identical on every node of one vineyard. The dev key below
// is public (it ships in a public repo); generate a fresh random 32-byte key
// per site before any real deployment and distribute it with the build.

static const uint8_t PACKET_HMAC_KEY[32] = {
    'f', 'r', 'o', 's', 't', '-', 'p', 'i', 'l', 'o', 't', '-', 'k', 'e', 'y', '-',
    '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f',
};

// What this buys, honestly: integrity + origin within the key holders. It does
// NOT stop replay of captured old frames, and it does not stop jamming. Both
// need real time sync / channel agility, out of scope for the pilot.

// Sign in place: HMAC-SHA256 over the payload bytes preceding auth[], truncated
// to SENSOR_AUTH_LEN. 128-bit forgery resistance is far past what a jammer can
// brute-force; a full 32-byte digest would double the auth airtime for nothing.
static inline void packet_auth_sign(SensorPacket &pkt) {
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    uint8_t mac[32];
    mbedtls_md_hmac(md, PACKET_HMAC_KEY, sizeof(PACKET_HMAC_KEY),
                    (const uint8_t *)&pkt, offsetof(SensorPacket, auth), mac);
    memcpy(pkt.auth, mac, SENSOR_AUTH_LEN);
}

// Constant-shape compare: same work whether the first byte matches or not.
//
// signed_len is how many leading bytes the SENDER hashed. It equals
// offsetof(SensorPacket, auth) for a current-version frame, but a v3 node
// signed only its own shorter prefix, so the base passes that length while
// migrating. Getting this wrong rejects every legitimate frame from an
// older node, so it is explicit rather than inferred.
static inline bool packet_auth_verify_len(const SensorPacket &pkt, size_t signed_len) {
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    uint8_t mac[32];
    mbedtls_md_hmac(md, PACKET_HMAC_KEY, sizeof(PACKET_HMAC_KEY),
                    (const uint8_t *)&pkt, signed_len, mac);
    uint8_t d = 0;
    for (uint8_t i = 0; i < SENSOR_AUTH_LEN; i++) d |= mac[i] ^ pkt.auth[i];
    return d == 0;
}

static inline bool packet_auth_verify(const SensorPacket &pkt) {
    return packet_auth_verify_len(pkt, offsetof(SensorPacket, auth));
}
