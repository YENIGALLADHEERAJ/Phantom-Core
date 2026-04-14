/**
 * @file layer4_crypto.c
 * @brief ATECC608B secure element driver – key provisioning, sign, verify.
 *
 * Uses Microchip's cryptoauthlib (libatcacert) under ESP-IDF.
 * CMakeLists.txt must list "cryptoauthlib" as a required component.
 *
 * ATECC608B I2C address: 0x60 (default, ADDRpin to GND).
 * I2C pins configured in phantom_core.h (PIN_I2C_SDA / PIN_I2C_SCL).
 *
 * Design notes:
 *  - Slot 0 : P-256 ECC private key (GenKey, non-exportable, locked)
 *  - Slot 1 : 80-byte data: device serial (0-8) + owner pubkey (16-79)
 *  - All signing uses Sign(External) with hardware SHA-256
 *  - Verify uses ATECC608B Verify(External) command – no software ECC
 */

#include "layer4_crypto.h"
#include "phantom_core.h"

#include "cryptoauthlib.h"
#include "atca_basic.h"
#include "atca_iface.h"

#include "esp_log.h"
#include "driver/i2c.h"

#include <string.h>
#include <stdlib.h>

/* =========================================================================
 * Private definitions
 * ========================================================================= */
static const char *TAG = "CRYPTO";

/* ATECC608B hardware configuration for cryptoauthlib */
static ATCAIfaceCfg s_atecc_cfg = {
    .iface_type        = ATCA_I2C_IFACE,
    .devtype           = ATECC608B,
    .atcai2c = {
        .address       = I2C_ADDR_ATECC608B,
        .bus           = 0,          /* I2C port 0 */
        .baud          = 100000,     /* 100 kHz    */
    },
    .wake_delay        = 1500,       /* µs */
    .rx_retries        = 20,
};

static bool s_initialised = false;

/* =========================================================================
 * Helpers
 * ========================================================================= */

/**
 * Map ATCA_STATUS to phantom_err_t and log on error.
 */
static phantom_err_t atca_to_phantom(ATCA_STATUS status, const char *ctx)
{
    if (status == ATCA_SUCCESS) {
        return PHANTOM_OK;
    }
    ESP_LOGE(TAG, "%s failed: ATCA status 0x%02X", ctx, (unsigned)status);
    return PHANTOM_ERR_SE;
}

/**
 * Ensure the library is initialised before use.
 */
static phantom_err_t require_init(void)
{
    if (!s_initialised) {
        ESP_LOGE(TAG, "crypto_init() not called");
        return PHANTOM_ERR_SE;
    }
    return PHANTOM_OK;
}

/* =========================================================================
 * Public API
 * ========================================================================= */

phantom_err_t crypto_init(void)
{
    if (s_initialised) {
        return PHANTOM_OK;
    }

    /* Initialise ESP-IDF I2C master bus if not already done by another
     * component.  We configure with internal pull-ups enabled.            */
    i2c_config_t conf = {
        .mode             = I2C_MODE_MASTER,
        .sda_io_num       = PIN_I2C_SDA,
        .scl_io_num       = PIN_I2C_SCL,
        .sda_pullup_en    = GPIO_PULLUP_ENABLE,
        .scl_pullup_en    = GPIO_PULLUP_ENABLE,
        .master.clk_speed = 100000,
    };
    esp_err_t rc = i2c_param_config(I2C_NUM_0, &conf);
    if (rc != ESP_OK) {
        ESP_LOGW(TAG, "I2C already configured (err %d) – continuing", rc);
    }
    rc = i2c_driver_install(I2C_NUM_0, I2C_MODE_MASTER, 0, 0, 0);
    if (rc != ESP_OK && rc != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "I2C driver install failed: %d", rc);
        return PHANTOM_ERR_SE;
    }

    /* Initialise cryptoauthlib with the ESP32 HAL */
    ATCA_STATUS status = atcab_init(&s_atecc_cfg);
    if (status != ATCA_SUCCESS) {
        ESP_LOGE(TAG, "atcab_init failed: 0x%02X", (unsigned)status);
        return PHANTOM_ERR_SE;
    }

    /* Quick sanity: read the serial number to confirm comms work */
    uint8_t serial[CRYPTO_SERIAL_LEN];
    status = atcab_read_serial_number(serial);
    if (status != ATCA_SUCCESS) {
        ESP_LOGE(TAG, "Serial read failed – ATECC not responding: 0x%02X",
                 (unsigned)status);
        atcab_release();
        return PHANTOM_ERR_SE;
    }

    ESP_LOGI(TAG, "ATECC608B online, SN: %02X%02X%02X%02X%02X%02X%02X%02X%02X",
             serial[0], serial[1], serial[2], serial[3], serial[4],
             serial[5], serial[6], serial[7], serial[8]);

    s_initialised = true;
    return PHANTOM_OK;
}

/* ------------------------------------------------------------------------- */

phantom_err_t crypto_provision(const crypto_pubkey_t *owner_pubkey,
                                crypto_provision_result_t *result)
{
    phantom_err_t err = require_init();
    if (err != PHANTOM_OK) return err;

    if (!owner_pubkey || !result) return PHANTOM_ERR_PARAM;

    /* ------------------------------------------------------------------
     * Check if slot 0 already has a key (data zone locked).
     * If locked, just read back the public key – provisioning is done.
     * ------------------------------------------------------------------ */
    bool config_locked = false;
    bool data_locked   = false;
    ATCA_STATUS status = atcab_is_locked(LOCK_ZONE_CONFIG, &config_locked);
    if (status != ATCA_SUCCESS) {
        return atca_to_phantom(status, "is_locked(CONFIG)");
    }
    status = atcab_is_locked(LOCK_ZONE_DATA, &data_locked);
    if (status != ATCA_SUCCESS) {
        return atca_to_phantom(status, "is_locked(DATA)");
    }

    /* Read device serial (always available) */
    status = atcab_read_serial_number(result->device_serial);
    if (status != ATCA_SUCCESS) {
        return atca_to_phantom(status, "read_serial");
    }

    if (data_locked) {
        /* Already provisioned – read public key from slot 0 */
        ESP_LOGI(TAG, "Device already provisioned (data zone locked)");
        uint8_t pubkey_raw[CRYPTO_PUBKEY_LEN];
        status = atcab_get_pubkey(SE_SLOT_DEVICE_KEYPAIR, pubkey_raw);
        if (status != ATCA_SUCCESS) {
            return atca_to_phantom(status, "get_pubkey");
        }
        memcpy(result->device_pubkey.x, pubkey_raw,      32);
        memcpy(result->device_pubkey.y, pubkey_raw + 32, 32);
        return PHANTOM_OK;
    }

    /* ------------------------------------------------------------------
     * First-time provisioning
     * ------------------------------------------------------------------ */

    /* 1. Lock config zone if not already locked.
     *    In production, the config zone is pre-programmed and locked
     *    at the factory.  Here we accept the factory-default config.     */
    if (!config_locked) {
        ESP_LOGW(TAG, "Config zone not locked – locking with default config");
        status = atcab_lock_config_zone();
        if (status != ATCA_SUCCESS) {
            return atca_to_phantom(status, "lock_config_zone");
        }
        ESP_LOGI(TAG, "Config zone locked");
    }

    /* 2. Generate P-256 keypair in slot 0 (GenKey command).
     *    The private key NEVER leaves the chip.                           */
    uint8_t pubkey_raw[CRYPTO_PUBKEY_LEN];
    status = atcab_genkey(SE_SLOT_DEVICE_KEYPAIR, pubkey_raw);
    if (status != ATCA_SUCCESS) {
        return atca_to_phantom(status, "genkey(slot0)");
    }
    memcpy(result->device_pubkey.x, pubkey_raw,      32);
    memcpy(result->device_pubkey.y, pubkey_raw + 32, 32);

    ESP_LOGI(TAG, "P-256 keypair generated in slot 0");
    ESP_LOGI(TAG, "Device pubkey X: %02X%02X...%02X",
             pubkey_raw[0], pubkey_raw[1], pubkey_raw[31]);

    /* 3. Write device serial to slot 1 (36 bytes, zero-padded).
     *    Write owner public key X to slot 2, Y to slot 3.                */
    uint8_t slot1_data[CRYPTO_SLOT1_TOTAL_LEN];
    memset(slot1_data, 0x00, sizeof(slot1_data));
    memcpy(slot1_data + CRYPTO_SLOT1_SERIAL_OFFSET,
           result->device_serial, CRYPTO_SERIAL_LEN);

    ATCA_STATUS s1 = atcab_write_bytes_zone(ATCA_ZONE_DATA,
                                             SE_SLOT_OWNER_DATA,
                                             0, slot1_data, sizeof(slot1_data));
    if (s1 != ATCA_SUCCESS) {
        return atca_to_phantom(s1, "write_bytes_zone(slot1-serial)");
    }

    /* Slot 2: owner pubkey X (32 bytes) padded to 36 bytes */
    uint8_t slot2_data[CRYPTO_SLOT2_PUBKEY_X_LEN];
    memset(slot2_data, 0x00, sizeof(slot2_data));
    memcpy(slot2_data, owner_pubkey->x, 32);
    ATCA_STATUS s2 = atcab_write_bytes_zone(ATCA_ZONE_DATA, 2 /* slot 2 */,
                                             0, slot2_data, sizeof(slot2_data));
    if (s2 != ATCA_SUCCESS) {
        return atca_to_phantom(s2, "write_bytes_zone(slot2-pubkeyX)");
    }

    /* Slot 3: owner pubkey Y (32 bytes) padded to 36 bytes */
    uint8_t slot3_data[CRYPTO_SLOT3_PUBKEY_Y_LEN];
    memset(slot3_data, 0x00, sizeof(slot3_data));
    memcpy(slot3_data, owner_pubkey->y, 32);
    ATCA_STATUS s3 = atcab_write_bytes_zone(ATCA_ZONE_DATA, 3 /* slot 3 */,
                                             0, slot3_data, sizeof(slot3_data));
    if (s3 != ATCA_SUCCESS) {
        return atca_to_phantom(s3, "write_bytes_zone(slot3-pubkeyY)");
    }

    ESP_LOGI(TAG, "Owner public key written to slots 2+3, serial to slot 1");

    /* 4. Lock the data zone (irreversible – write-protects all slots) */
    status = atcab_lock_data_zone();
    if (status != ATCA_SUCCESS) {
        return atca_to_phantom(status, "lock_data_zone");
    }
    ESP_LOGI(TAG, "Data zone locked – provisioning complete");

    return PHANTOM_OK;
}

/* ------------------------------------------------------------------------- */

phantom_err_t crypto_get_serial(uint8_t serial[CRYPTO_SERIAL_LEN])
{
    phantom_err_t err = require_init();
    if (err != PHANTOM_OK) return err;
    if (!serial) return PHANTOM_ERR_PARAM;

    ATCA_STATUS status = atcab_read_serial_number(serial);
    return atca_to_phantom(status, "read_serial_number");
}

/* ------------------------------------------------------------------------- */

phantom_err_t crypto_get_device_pubkey(crypto_pubkey_t *pubkey)
{
    phantom_err_t err = require_init();
    if (err != PHANTOM_OK) return err;
    if (!pubkey) return PHANTOM_ERR_PARAM;

    uint8_t raw[CRYPTO_PUBKEY_LEN];
    ATCA_STATUS status = atcab_get_pubkey(SE_SLOT_DEVICE_KEYPAIR, raw);
    if (status != ATCA_SUCCESS) {
        return atca_to_phantom(status, "get_pubkey(slot0)");
    }
    memcpy(pubkey->x, raw,      32);
    memcpy(pubkey->y, raw + 32, 32);
    return PHANTOM_OK;
}

/* ------------------------------------------------------------------------- */

phantom_err_t crypto_get_owner_pubkey(crypto_pubkey_t *owner_pubkey)
{
    phantom_err_t err = require_init();
    if (err != PHANTOM_OK) return err;
    if (!owner_pubkey) return PHANTOM_ERR_PARAM;

    /* Slot 2: owner pubkey X */
    uint8_t slot2[CRYPTO_SLOT2_PUBKEY_X_LEN];
    ATCA_STATUS s2 = atcab_read_bytes_zone(ATCA_ZONE_DATA, 2, 0,
                                            slot2, sizeof(slot2));
    if (s2 != ATCA_SUCCESS) {
        return atca_to_phantom(s2, "read_bytes_zone(slot2)");
    }

    /* Slot 3: owner pubkey Y */
    uint8_t slot3[CRYPTO_SLOT3_PUBKEY_Y_LEN];
    ATCA_STATUS s3 = atcab_read_bytes_zone(ATCA_ZONE_DATA, 3, 0,
                                            slot3, sizeof(slot3));
    if (s3 != ATCA_SUCCESS) {
        return atca_to_phantom(s3, "read_bytes_zone(slot3)");
    }

    memcpy(owner_pubkey->x, slot2, 32);
    memcpy(owner_pubkey->y, slot3, 32);
    return PHANTOM_OK;
}

/* ------------------------------------------------------------------------- */

phantom_err_t crypto_sha256(const uint8_t *data, size_t data_len,
                             uint8_t digest[CRYPTO_SHA256_LEN])
{
    phantom_err_t err = require_init();
    if (err != PHANTOM_OK) return err;
    if (!data || !digest) return PHANTOM_ERR_PARAM;

    ATCA_STATUS status = atcab_sha(data_len, data, digest);
    return atca_to_phantom(status, "atcab_sha");
}

/* ------------------------------------------------------------------------- */

phantom_err_t crypto_sign_digest(const uint8_t digest[CRYPTO_SHA256_LEN],
                                  crypto_sig_t *sig)
{
    phantom_err_t err = require_init();
    if (err != PHANTOM_OK) return err;
    if (!digest || !sig) return PHANTOM_ERR_PARAM;

    /* atcab_sign() uses slot 0 private key implicitly */
    uint8_t raw_sig[CRYPTO_SIG_LEN];
    ATCA_STATUS status = atcab_sign(SE_SLOT_DEVICE_KEYPAIR, digest, raw_sig);
    if (status != ATCA_SUCCESS) {
        return atca_to_phantom(status, "atcab_sign");
    }

    memcpy(sig->r, raw_sig,      32);
    memcpy(sig->s, raw_sig + 32, 32);
    return PHANTOM_OK;
}

/* ------------------------------------------------------------------------- */

phantom_err_t crypto_sign(const uint8_t *data, size_t data_len,
                           crypto_sig_t *sig)
{
    if (!data || !sig) return PHANTOM_ERR_PARAM;

    uint8_t digest[CRYPTO_SHA256_LEN];
    phantom_err_t err = crypto_sha256(data, data_len, digest);
    if (err != PHANTOM_OK) return err;

    return crypto_sign_digest(digest, sig);
}

/* ------------------------------------------------------------------------- */

phantom_err_t crypto_verify_digest(const uint8_t digest[CRYPTO_SHA256_LEN],
                                    const crypto_sig_t *sig,
                                    const crypto_pubkey_t *pubkey)
{
    phantom_err_t err = require_init();
    if (err != PHANTOM_OK) return err;
    if (!digest || !sig || !pubkey) return PHANTOM_ERR_PARAM;

    /* Pack r||s and x||y into contiguous buffers expected by cryptoauthlib */
    uint8_t raw_sig[CRYPTO_SIG_LEN];
    memcpy(raw_sig,      sig->r, 32);
    memcpy(raw_sig + 32, sig->s, 32);

    uint8_t raw_pubkey[CRYPTO_PUBKEY_LEN];
    memcpy(raw_pubkey,      pubkey->x, 32);
    memcpy(raw_pubkey + 32, pubkey->y, 32);

    bool is_verified = false;
    ATCA_STATUS status = atcab_verify_extern(digest, raw_sig,
                                             raw_pubkey, &is_verified);
    if (status != ATCA_SUCCESS) {
        return atca_to_phantom(status, "atcab_verify_extern");
    }

    return is_verified ? PHANTOM_OK : PHANTOM_ERR_CRYPTO;
}

/* ------------------------------------------------------------------------- */

phantom_err_t crypto_verify_owner(const uint8_t *data, size_t data_len,
                                   const crypto_sig_t *sig)
{
    if (!data || !sig) return PHANTOM_ERR_PARAM;

    /* Hash the message */
    uint8_t digest[CRYPTO_SHA256_LEN];
    phantom_err_t err = crypto_sha256(data, data_len, digest);
    if (err != PHANTOM_OK) return err;

    /* Read owner public key from slot 1 */
    crypto_pubkey_t owner_pubkey;
    err = crypto_get_owner_pubkey(&owner_pubkey);
    if (err != PHANTOM_OK) return err;

    return crypto_verify_digest(digest, sig, &owner_pubkey);
}

/* ------------------------------------------------------------------------- */

phantom_err_t crypto_random(uint8_t *buf, size_t len)
{
    phantom_err_t err = require_init();
    if (err != PHANTOM_OK) return err;
    if (!buf || len == 0 || len > 32) return PHANTOM_ERR_PARAM;

    uint8_t rand32[32];
    ATCA_STATUS status = atcab_random(rand32);
    if (status != ATCA_SUCCESS) {
        return atca_to_phantom(status, "atcab_random");
    }
    memcpy(buf, rand32, len);
    return PHANTOM_OK;
}

/* ------------------------------------------------------------------------- */

phantom_err_t crypto_lock_device(void)
{
    phantom_err_t err = require_init();
    if (err != PHANTOM_OK) return err;

    bool config_locked = false;
    bool data_locked   = false;
    atcab_is_locked(LOCK_ZONE_CONFIG, &config_locked);
    atcab_is_locked(LOCK_ZONE_DATA, &data_locked);

    ATCA_STATUS status;
    if (!config_locked) {
        status = atcab_lock_config_zone();
        if (status != ATCA_SUCCESS) {
            return atca_to_phantom(status, "lock_config_zone");
        }
        ESP_LOGI(TAG, "Config zone locked");
    }
    if (!data_locked) {
        status = atcab_lock_data_zone();
        if (status != ATCA_SUCCESS) {
            return atca_to_phantom(status, "lock_data_zone");
        }
        ESP_LOGI(TAG, "Data zone locked");
    }
    return PHANTOM_OK;
}

/* ------------------------------------------------------------------------- */

bool crypto_is_provisioned(void)
{
    if (!s_initialised) return false;

    bool config_locked = false;
    bool data_locked   = false;
    atcab_is_locked(LOCK_ZONE_CONFIG, &config_locked);
    atcab_is_locked(LOCK_ZONE_DATA, &data_locked);
    return config_locked && data_locked;
}
