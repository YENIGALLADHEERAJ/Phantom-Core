/**
 * @file layer1_power.h
 * @brief Power management for Phantom Core – supercapacitor monitoring,
 *        piezoelectric harvest gating, and LDO enable/disable.
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdbool.h>
#include "phantom_core.h"

/* Voltage thresholds (millivolts) as read from the supercap ADC divider */
#define POWER_SCAP_FULL_MV   3300u   /**< Considered full (stop harvest gate) */
#define POWER_SCAP_LOW_MV    2200u   /**< Low warning – reduce radio duty     */
#define POWER_SCAP_CRITICAL_MV 1800u /**< Critical – LDO dropout threshold    */

/** Power status snapshot */
typedef struct {
    uint32_t scap_mv;       /**< Supercap voltage in millivolts    */
    uint8_t  scap_pct;      /**< Charge level 0-100 %              */
    bool     vbat_present;  /**< True if main phone battery rail active */
    bool     piezo_active;  /**< True if piezo harvest path is open */
} power_status_t;

/**
 * @brief Initialise ADC and GPIO for power management.
 * @return PHANTOM_OK on success.
 */
phantom_err_t power_init(void);

/**
 * @brief Read current power status (ADC measurement).
 * @param[out] status  Populated power status structure.
 * @return PHANTOM_OK on success.
 */
phantom_err_t power_get_status(power_status_t *status);

/**
 * @brief Self-latch the LDO enable pin so the MCU keeps itself powered.
 *
 * Must be called as early as possible in main() to hold the LDO EN pin
 * high via GPIO output.  Without this, the phone power manager could cut
 * the LDO enable signal.
 *
 * @return PHANTOM_OK on success.
 */
phantom_err_t power_latch_enable(void);

/**
 * @brief Disable the LDO enable latch (emergency power-off from firmware).
 *
 * Used by the tamper handler's wipe cycle.  After this call the MCU loses
 * power within the LDO shutdown delay.
 */
void power_latch_disable(void);

/**
 * @brief Enable or disable the piezoelectric harvest gate MOSFET.
 * @param enable  true to allow harvest current to flow into SCAP.
 */
void power_piezo_gate(bool enable);

/**
 * @brief Enter deep-sleep, waking on tamper GPIO or timer.
 * @param wake_after_ms  Deep-sleep duration in milliseconds (0 = indefinite).
 */
void power_deep_sleep(uint32_t wake_after_ms);

#ifdef __cplusplus
}
#endif
