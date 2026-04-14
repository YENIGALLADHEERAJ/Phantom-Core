/**
 * @file layer3_sensors.h
 * @brief RTOS sensor tasks, flash circular buffer, and dead-reckoning
 *        position estimator for Phantom Core.
 *
 * Sensors:
 *   LSM6DSO  – IMU (accel + gyro) sampled at 10 Hz
 *   LPS22HH  – Barometer sampled at 1 Hz
 *   LIS3MDL  – Magnetometer sampled at 1 Hz
 *
 * All signed records are stored in a flash circular buffer (AT25SF321).
 * On radio availability the buffer is flushed via BLE or LoRa.
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdbool.h>
#include "phantom_core.h"

/* =========================================================================
 * Dead-reckoning position estimate
 * ========================================================================= */
typedef struct {
    double   latitude;     /**< Estimated latitude  (degrees) */
    double   longitude;    /**< Estimated longitude (degrees) */
    float    altitude_m;   /**< Estimated altitude  (m)       */
    float    heading_deg;  /**< Magnetic heading    (degrees) */
    float    speed_ms;     /**< Estimated speed     (m/s)     */
    uint32_t timestamp;    /**< Last update unix time         */
    bool     gps_seeded;   /**< True if seeded with real GPS  */
} dead_reckoning_t;

/* =========================================================================
 * API
 * ========================================================================= */

/**
 * @brief Initialise sensor I2C devices and flash circular buffer.
 * @return PHANTOM_OK on success.
 */
phantom_err_t sensors_init(void);

/**
 * @brief Start the RTOS sensor sampling tasks.
 *
 * Creates three tasks:
 *  - imu_task    : samples LSM6DSO at 10 Hz, writes to flash buffer
 *  - baro_task   : samples LPS22HH at 1 Hz, writes to flash buffer
 *  - mag_task    : samples LIS3MDL at 1 Hz, writes to flash buffer (merged)
 *
 * @return PHANTOM_OK on success.
 */
phantom_err_t sensors_start_tasks(void);

/**
 * @brief Stop all sensor tasks.
 */
void sensors_stop_tasks(void);

/**
 * @brief Seed the dead-reckoning estimator with a known GPS fix.
 *
 * @param lat  Latitude  in degrees.
 * @param lon  Longitude in degrees.
 * @param alt  Altitude  in metres.
 * @param ts   Unix timestamp of the GPS fix.
 */
void sensors_seed_gps(double lat, double lon, float alt, uint32_t ts);

/**
 * @brief Get the latest dead-reckoning position estimate.
 *
 * @param[out] pos  Populated with latest estimate.
 * @return PHANTOM_OK on success.
 */
phantom_err_t sensors_get_position(dead_reckoning_t *pos);

/**
 * @brief Get the latest beacon snapshot (position + power + flags).
 *
 * Convenience function that fills a phantom_beacon_t from sensor state.
 *
 * @param[out] beacon  Populated beacon structure (unsigned – call crypto_sign).
 * @return PHANTOM_OK on success.
 */
phantom_err_t sensors_get_beacon(phantom_beacon_t *beacon);

/**
 * @brief Flush buffered sensor records via LoRa or BLE.
 *
 * Iterates the circular buffer from oldest to newest, transmitting records
 * using whichever radio is currently available.
 *
 * @param use_lora  true = use LoRa, false = use BLE extended advertising.
 * @return Number of records flushed, or negative on error.
 */
int sensors_flush_buffer(bool use_lora);

/**
 * @brief Return the number of records currently stored in the flash buffer.
 */
uint32_t sensors_buffer_count(void);

#ifdef __cplusplus
}
#endif
