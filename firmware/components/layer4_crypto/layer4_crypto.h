/**
 * @file layer4_crypto.h
 * @brief ATECC608B secure-element interface for Phantom Core.
 *
 * Provides:
 *  - Key provisioning (P-256 keypair generation in locked slot 0)
 *  - Owner public-key and device-serial storage (slot 1)
 *  - sign()   – ECDSA-P256 signature of beacon/log payloads
 *  - verify() – Owner command authentication
 *
 * The ATECC608B is accessed over I2C.  All private-key material is
 * non-exportable and never leaves the secure element.
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdbool.h>
#include "phantom_core.h"

/* =========================================================================
 * Constants
 * ========================================================================= */
#define CRYPTO_SHA256_LEN        32u
#define CRYPTO_PUBKEY_LEN        64u  /**< Uncompressed P-256 (x||y, no 0x04 prefix) */
#define CRYPTO_SIG_LEN           64u  /**< ECDSA-P256 (r||s, 32+32 bytes)            */
#define CRYPTO_SERIAL_LEN        9u   /**< ATECC608B 9-byte device serial            */
#define CRYPTO_OWNER_PUBKEY_LEN  64u

/* Slot data layout – each ATECC608B data slot holds 36 bytes:
 *   Slot 1 (36 bytes): device serial (9 B) + zeroes (27 B padding)
 *   Slot 2 (36 bytes): owner public key X component (32 B) + 4 B padding
 *   Slot 3 (36 bytes): owner public key Y component (32 B) + 4 B padding
 */
#define CRYPTO_SLOT1_SERIAL_OFFSET    0u
#define CRYPTO_SLOT1_TOTAL_LEN        36u   /* one full slot = 36 bytes    */
#define CRYPTO_SLOT2_PUBKEY_X_LEN     36u
#define CRYPTO_SLOT3_PUBKEY_Y_LEN     36u

/* =========================================================================
 * Data types
 * ========================================================================= */

/** Full 64-byte uncompressed P-256 public key */
typedef struct {
    uint8_t x[32];
    uint8_t y[32];
} crypto_pubkey_t;

/** ECDSA-P256 signature (r, s components) */
typedef struct {
    uint8_t r[32];
    uint8_t s[32];
} crypto_sig_t;

/** Provisioning context returned after key_provision() */
typedef struct {
    uint8_t        device_serial[CRYPTO_SERIAL_LEN];
    crypto_pubkey_t device_pubkey;  /**< Public key corresponding to slot 0 */
} crypto_provision_result_t;

/* =========================================================================
 * API
 * ========================================================================= */

/**
 * @brief Initialise the secure element (I2C wake, validate config zone).
 *
 * Must be called once at startup before any other crypto_ function.
 *
 * @return PHANTOM_OK on success.
 */
phantom_err_t crypto_init(void);

/**
 * @brief Provision the device: generate P-256 keypair in slot 0 (ONCE).
 *
 * This function checks whether slot 0 already contains a key.  If yes it
 * returns immediately (idempotent).  If no, it generates a new P-256
 * keypair using the ATECC608B internal TRNG, locks slot 0, and returns
 * the public key.
 *
 * @param[in]  owner_pubkey  Owner's P-256 public key (64 bytes) to store
 *                           in slot 1 alongside the device serial.
 * @param[out] result        Populated with device serial and device public key.
 * @return PHANTOM_OK on success.
 */
phantom_err_t crypto_provision(const crypto_pubkey_t *owner_pubkey,
                                crypto_provision_result_t *result);

/**
 * @brief Read device serial number from ATECC608B config zone (9 bytes).
 *
 * @param[out] serial  Buffer of at least CRYPTO_SERIAL_LEN bytes.
 * @return PHANTOM_OK on success.
 */
phantom_err_t crypto_get_serial(uint8_t serial[CRYPTO_SERIAL_LEN]);

/**
 * @brief Read device public key from slot 0 of the secure element.
 *
 * @param[out] pubkey  Populated P-256 public key structure.
 * @return PHANTOM_OK on success.
 */
phantom_err_t crypto_get_device_pubkey(crypto_pubkey_t *pubkey);

/**
 * @brief Read owner public key from slot 1 of the secure element.
 *
 * @param[out] owner_pubkey  Populated P-256 public key structure.
 * @return PHANTOM_OK on success.
 */
phantom_err_t crypto_get_owner_pubkey(crypto_pubkey_t *owner_pubkey);

/**
 * @brief Sign a beacon or sensor-log payload using the device private key.
 *
 * Computes SHA-256 of @p data, then signs the digest using the ATECC608B's
 * non-exportable P-256 private key stored in slot 0.
 *
 * @param[in]  data     Pointer to data to sign.
 * @param[in]  data_len Length of data in bytes.
 * @param[out] sig      Output 64-byte ECDSA signature (r||s).
 * @return PHANTOM_OK on success.
 */
phantom_err_t crypto_sign(const uint8_t *data, size_t data_len,
                           crypto_sig_t *sig);

/**
 * @brief Sign a pre-computed SHA-256 digest using the device private key.
 *
 * @param[in]  digest   32-byte SHA-256 digest.
 * @param[out] sig      Output 64-byte ECDSA signature (r||s).
 * @return PHANTOM_OK on success.
 */
phantom_err_t crypto_sign_digest(const uint8_t digest[CRYPTO_SHA256_LEN],
                                  crypto_sig_t *sig);

/**
 * @brief Verify an ECDSA-P256 signature against the owner's public key.
 *
 * Used to authenticate commands received from the owner.  The owner public
 * key is read from slot 1 of the secure element.
 *
 * @param[in] data     Data whose signature is to be verified.
 * @param[in] data_len Length of data.
 * @param[in] sig      Signature to verify.
 * @return PHANTOM_OK if signature is valid, PHANTOM_ERR_CRYPTO otherwise.
 */
phantom_err_t crypto_verify_owner(const uint8_t *data, size_t data_len,
                                   const crypto_sig_t *sig);

/**
 * @brief Verify an ECDSA-P256 digest-level signature against a given pubkey.
 *
 * @param[in] digest   32-byte SHA-256 digest.
 * @param[in] sig      Signature to verify.
 * @param[in] pubkey   Signer's public key.
 * @return PHANTOM_OK if valid.
 */
phantom_err_t crypto_verify_digest(const uint8_t digest[CRYPTO_SHA256_LEN],
                                    const crypto_sig_t *sig,
                                    const crypto_pubkey_t *pubkey);

/**
 * @brief Compute SHA-256 using the ATECC608B hardware accelerator.
 *
 * @param[in]  data     Input data.
 * @param[in]  data_len Input length.
 * @param[out] digest   32-byte output digest.
 * @return PHANTOM_OK on success.
 */
phantom_err_t crypto_sha256(const uint8_t *data, size_t data_len,
                             uint8_t digest[CRYPTO_SHA256_LEN]);

/**
 * @brief Generate random bytes using ATECC608B internal TRNG.
 *
 * @param[out] buf  Output buffer.
 * @param[in]  len  Number of random bytes required (max 32 per call).
 * @return PHANTOM_OK on success.
 */
phantom_err_t crypto_random(uint8_t *buf, size_t len);

/**
 * @brief Lock the ATECC608B configuration zone (one-time, irreversible).
 *
 * This must be called during manufacturing provisioning ONLY.
 * After locking, key slots and configuration cannot be changed.
 *
 * @return PHANTOM_OK on success.
 */
phantom_err_t crypto_lock_device(void);

/**
 * @brief Check whether the device is fully provisioned and locked.
 *
 * @return true if config zone and data zone are both locked.
 */
bool crypto_is_provisioned(void);

#ifdef __cplusplus
}
#endif
