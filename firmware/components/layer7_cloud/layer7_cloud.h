/**
 * @file layer7_cloud.h
 * @brief Cloud backend API client stubs for Phantom Core.
 *
 * The cloud backend (separate service, not running on MCU) exposes:
 *   POST /beacon           – ingest signed beacon payload
 *   GET  /location/{id}    – retrieve encrypted location history
 *   POST /forensic_log     – submit signed sensor log with RFC 3161 timestamp
 *   GET  /tamper_events/{id} – retrieve timestamped tamper event log
 *
 * On the MCU side, these functions format and queue payloads for
 * transmission over LoRa / BLE when a gateway/phone is within range.
 * They do NOT make direct HTTP calls (MCU has no IP stack in this design).
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdbool.h>
#include "phantom_core.h"
#include "../layer4_crypto/layer4_crypto.h"

/* =========================================================================
 * Cloud payload types
 * ========================================================================= */

/** Beacon upload payload (sent to POST /beacon) */
typedef struct {
    uint8_t  device_serial[CRYPTO_SERIAL_LEN]; /**< 9-byte device ID         */
    phantom_beacon_t beacon;                    /**< Signed 20-byte beacon    */
    crypto_sig_t     signature;                 /**< Full 64-byte ECDSA sig   */
} cloud_beacon_payload_t;

/** Forensic log upload header (sent before raw log blob) */
typedef struct {
    uint8_t  device_serial[CRYPTO_SERIAL_LEN];
    uint32_t start_timestamp;   /**< Oldest record timestamp  */
    uint32_t end_timestamp;     /**< Newest record timestamp  */
    uint32_t record_count;      /**< Number of records in blob */
    uint8_t  log_digest[CRYPTO_SHA256_LEN]; /**< SHA-256 of log blob      */
    crypto_sig_t signature;     /**< Signature over this header            */
} cloud_forensic_header_t;

/* =========================================================================
 * MCU-side queue API
 * ========================================================================= */

/**
 * @brief Enqueue a beacon for transmission to the cloud.
 *
 * The payload is serialised into a compact binary format and stored in
 * the outbox queue.  When a LoRa gateway or owner BLE connection is
 * available, the queue is drained by the radio task.
 *
 * @param beacon    Signed beacon (sig_trunc must be populated).
 * @param sig       Full 64-byte ECDSA signature.
 * @return PHANTOM_OK on success, PHANTOM_ERR_RADIO if queue is full.
 */
phantom_err_t cloud_enqueue_beacon(const phantom_beacon_t *beacon,
                                    const crypto_sig_t *sig);

/**
 * @brief Enqueue the full sensor log for forensic upload.
 *
 * Reads the flash circular buffer, computes SHA-256, signs the header,
 * and queues the upload.  The blob is fragmented for LoRa if needed.
 *
 * @return PHANTOM_OK on success.
 */
phantom_err_t cloud_enqueue_forensic_log(void);

/**
 * @brief Flush the outbox queue using the specified transport.
 *
 * @param use_lora  true = LoRa, false = BLE (owner-authenticated session)
 * @return Number of items successfully delivered, negative on error.
 */
int cloud_flush_outbox(bool use_lora);

/**
 * @brief Check how many items are waiting in the outbox queue.
 */
uint32_t cloud_outbox_count(void);

#ifdef __cplusplus
}
#endif
