/**
 * @file layer2_radio.h
 * @brief Radio subsystem header for Phantom Core.
 *
 * Manages three independent radios:
 *   (a) BLE 5.3 – rotating-UUID advertisement with encrypted, signed payload
 *   (b) SX1276 LoRa – 865 MHz (India band), periodic TX + LoRaWAN OTAA fallback
 *   (c) Qorvo DW3000 UWB – TWR ranging responder mode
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
 * BLE configuration
 * ========================================================================= */
#define BLE_ADV_INTERVAL_MIN_MS    500u   /**< Advertising interval min 500 ms */
#define BLE_ADV_INTERVAL_MAX_MS   1000u   /**< Advertising interval max 1 s    */
#define BLE_UUID_ROTATE_INTERVAL_S  30u   /**< Rotate UUID every 30 seconds    */
#define BLE_TX_POWER_DBM            7     /**< +7 dBm (BLE max on ESP32-C6)   */

/* =========================================================================
 * LoRa (SX1276) configuration – 865 MHz India ISM band
 * ========================================================================= */
#define LORA_FREQUENCY_HZ    865000000UL  /**< 865.0 MHz                       */
#define LORA_BANDWIDTH_KHZ       125u     /**< 125 kHz                         */
#define LORA_SF                    9u     /**< Spreading factor 9               */
#define LORA_CR                    5u     /**< Coding rate 4/5                  */
#define LORA_PREAMBLE_LEN          8u
#define LORA_TX_POWER_DBM         20      /**< +20 dBm (SX1276 max)            */
#define LORA_TX_INTERVAL_S        90u     /**< TX every 90 seconds             */
#define LORA_SYNC_WORD          0x12u     /**< Private network sync word        */

/* =========================================================================
 * UWB (DW3000) configuration
 * ========================================================================= */
#define UWB_CHANNEL               5u     /**< UWB channel 5 (6.5 GHz)         */
#define UWB_PRF                  64u     /**< 64 MHz PRF                       */
#define UWB_PREAMBLE_LEN        128u
#define UWB_DATARATE           6810u     /**< 6.81 Mbps                        */

/* =========================================================================
 * Data types
 * ========================================================================= */

/** Transmit status returned by radio TX functions */
typedef enum {
    RADIO_TX_OK      = 0,
    RADIO_TX_FAILED  = 1,
    RADIO_TX_TIMEOUT = 2,
} radio_tx_status_t;

/* =========================================================================
 * Initialisation
 * ========================================================================= */

/**
 * @brief Initialise all radio subsystems (BLE, LoRa, UWB).
 * @return PHANTOM_OK on success.
 */
phantom_err_t radio_init(void);

/* =========================================================================
 * BLE API
 * ========================================================================= */

/**
 * @brief Start BLE advertising with rotating UUID and signed payload.
 *
 * Builds a 20-byte beacon from the supplied @p beacon, signs it with the
 * ATECC608B, and starts BLE advertisement.  UUID is rotated automatically
 * every BLE_UUID_ROTATE_INTERVAL_S seconds using a counter + HMAC.
 *
 * @param beacon  Current beacon payload (lat, lon, time, battery, flags).
 * @return PHANTOM_OK on success.
 */
phantom_err_t ble_start_advertising(const phantom_beacon_t *beacon);

/**
 * @brief Update the BLE advertisement payload with a new beacon.
 *
 * Can be called while advertising is running.  The new payload takes effect
 * on the next advertisement PDU.
 *
 * @param beacon  Updated beacon payload.
 * @return PHANTOM_OK on success.
 */
phantom_err_t ble_update_payload(const phantom_beacon_t *beacon);

/**
 * @brief Stop BLE advertising.
 */
void ble_stop_advertising(void);

/* =========================================================================
 * LoRa API
 * ========================================================================= */

/**
 * @brief Initialise the SX1276 over SPI.
 * @return PHANTOM_OK on success.
 */
phantom_err_t lora_init(void);

/**
 * @brief Transmit a single LoRa packet (raw, non-LoRaWAN).
 *
 * Payload is the signed beacon structure plus a full 64-byte ECDSA signature.
 *
 * @param beacon   Beacon payload to transmit.
 * @param sig      Full 64-byte ECDSA signature (r||s).
 * @return PHANTOM_OK on success.
 */
phantom_err_t lora_tx_beacon(const phantom_beacon_t *beacon,
                              const crypto_sig_t *sig);

/**
 * @brief Attempt LoRaWAN OTAA join and uplink if a gateway is heard.
 *
 * Listens for a LoRaWAN beacon window before transmitting.  If a gateway
 * is detected, performs OTAA join and sends the payload as an uplink.
 * Falls back to raw LoRa if no gateway responds within 5 seconds.
 *
 * @param payload      Application payload (signed beacon bytes).
 * @param payload_len  Length of payload (max 51 bytes for SF9/125 kHz).
 * @return PHANTOM_OK on success.
 */
phantom_err_t lorawan_tx(const uint8_t *payload, size_t payload_len);

/**
 * @brief Periodic LoRa TX task (call from lora_task or a timer).
 *
 * Builds the current beacon, signs it, and calls lora_tx_beacon().
 * Should be called every LORA_TX_INTERVAL_S seconds.
 */
void lora_periodic_tx_task(void *arg);

/* =========================================================================
 * UWB API
 * ========================================================================= */

/**
 * @brief Initialise the DW3000 over SPI.
 * @return PHANTOM_OK on success.
 */
phantom_err_t uwb_init(void);

/**
 * @brief Start UWB TWR responder mode.
 *
 * The DW3000 continuously listens for a ranging initiation message (RIM)
 * from a rescuer's device.  On reception it sends a ranging response (RRM)
 * and a final confirmation message to enable Two-Way Ranging distance
 * estimation on the initiator side.
 *
 * @return PHANTOM_OK on success.
 */
phantom_err_t uwb_start_responder(void);

/**
 * @brief Stop the UWB responder and put DW3000 into deep-sleep.
 */
void uwb_stop_responder(void);

#ifdef __cplusplus
}
#endif
