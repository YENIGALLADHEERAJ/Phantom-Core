/**
 * @file layer6_isolation.h
 * @brief One-way hardware isolation between tracking MCU and Android AP.
 *
 * Interface design:
 *  - UART RX only: AP sends NMEA GPS sentences → MCU parses and seeds DR
 *  - No TX from MCU to AP (PIN_AP_UART_TX is not connected / tristated)
 *  - No command interface: AP cannot instruct the MCU in any way
 *  - Firmware update requires physical manufacturer UART on a separate port
 *    which is DISABLED in production via OTP eFuse (ESP32-C6 DIS_DOWNLOAD_ICACHE)
 *
 * Hardware isolation:
 *  - One-way optocoupler (e.g. TLP2361) between AP TX and MCU RX
 *  - 3.3 V logic level from AP side through 4.7 kΩ current-limit resistor
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdbool.h>
#include "phantom_core.h"

/**
 * @brief Initialise the one-way AP UART receive interface.
 *
 * Configures UART1 in RX-only mode at 9600 baud.  No TX pin is assigned.
 * Starts a background task that continuously reads NMEA sentences and
 * forwards GPS fixes to the sensor layer via sensors_seed_gps().
 *
 * @return PHANTOM_OK on success.
 */
phantom_err_t isolation_init(void);

/**
 * @brief Stop the AP UART receive task and disable the UART peripheral.
 */
void isolation_stop(void);

/**
 * @brief Check if OTP firmware-update UART disable fuse is burned.
 *
 * In production devices this returns true (fuse burned = debug port disabled).
 * In development builds returns false.
 *
 * @return true if debug UART is permanently disabled.
 */
bool isolation_fw_update_disabled(void);

/**
 * @brief Burn the OTP eFuse to permanently disable the firmware-update UART.
 *
 * THIS IS IRREVERSIBLE.  Call only during manufacturing provisioning.
 * Requires "efuse" component in ESP-IDF build.
 *
 * @return PHANTOM_OK on success.
 */
phantom_err_t isolation_burn_fw_disable_fuse(void);

#ifdef __cplusplus
}
#endif
