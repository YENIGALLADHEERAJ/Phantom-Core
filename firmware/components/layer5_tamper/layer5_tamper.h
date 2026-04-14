/**
 * @file layer5_tamper.h
 * @brief Tamper mesh monitoring and emergency response for Phantom Core.
 *
 * The fine-wire tamper mesh is connected to PIN_TAMPER_MESH (active-low,
 * internal pull-up).  Mesh continuity = HIGH; breach = LOW.
 *
 * On breach:
 *  1. Immediately broadcast emergency beacon on all three radios at max power
 *  2. Log tamper event with timestamp and last known position to flash
 *  3. Enter LOCKED state (no further normal operation)
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdbool.h>
#include "phantom_core.h"

/** Tamper event record stored in flash */
typedef struct {
    uint32_t timestamp;       /**< Unix timestamp of breach               */
    int32_t  latitude_1e6;    /**< Last known latitude  (×1e6 degrees)   */
    int32_t  longitude_1e6;   /**< Last known longitude (×1e6 degrees)   */
    uint8_t  battery_pct;     /**< Supercap charge at time of breach      */
    uint8_t  trigger_source;  /**< 0=mesh break, 1=voltage anomaly, 2=SW  */
    uint16_t reserved;
} tamper_event_t;

/**
 * @brief Initialise tamper GPIO and ISR.
 * @return PHANTOM_OK on success.
 */
phantom_err_t tamper_init(void);

/**
 * @brief Check whether the tamper mesh is currently intact.
 * @return true if mesh is intact (GPIO HIGH), false if breached.
 */
bool tamper_mesh_intact(void);

/**
 * @brief Check whether a tamper event has been recorded in flash.
 * @return true if a tamper event exists.
 */
bool tamper_event_pending(void);

/**
 * @brief Read the most recent tamper event from flash.
 * @param[out] event  Populated tamper event structure.
 * @return PHANTOM_OK if event exists and was read, PHANTOM_ERR_FLASH otherwise.
 */
phantom_err_t tamper_read_event(tamper_event_t *event);

/**
 * @brief Manually trigger the tamper response (for testing or software tamper).
 *
 * Same effect as a physical mesh breach.
 * @param source  Trigger source code (0=mesh, 1=voltage, 2=software).
 */
void tamper_trigger(uint8_t source);

#ifdef __cplusplus
}
#endif
