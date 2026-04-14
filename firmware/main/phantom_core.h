/**
 * @file phantom_core.h
 * @brief Global types, constants and configuration for Phantom Core firmware.
 *
 * Phantom Core is a seven-layer hardware anti-theft tracking system for Android
 * smartphones.  It operates independently of the main battery, SIM card, OS
 * and firmware, surviving battery removal (72 h), SIM destruction, factory
 * reset, OS reflash, and Faraday-cage scenarios.
 *
 * Hardware target:
 *   MCU    : ESP32-C6  (BLE 5.3 + 802.15.4)
 *   LoRa   : SX1276    (865 MHz, India band)
 *   UWB    : Qorvo DW3000
 *   SE     : Microchip ATECC608B
 *   IMU    : STMicro LSM6DSO
 *   Baro   : STMicro LPS22HH
 *   Mag    : STMicro LIS3MDL
 *   Power  : 2 F supercap + MCP73831 + piezo harvest
 *   Flash  : AT25SF321 (4 MB SPI)
 *   Tamper : Fine-wire mesh on GPIO interrupt
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdbool.h>

/* =========================================================================
 * Version
 * ========================================================================= */
#define PHANTOM_CORE_VERSION_MAJOR  1
#define PHANTOM_CORE_VERSION_MINOR  0
#define PHANTOM_CORE_VERSION_PATCH  0

/* =========================================================================
 * GPIO pin assignments  (ESP32-C6 GPIO numbers)
 * ========================================================================= */
#define PIN_SPI_SCK         6
#define PIN_SPI_MOSI        7
#define PIN_SPI_MISO        2

/* SX1276 LoRa */
#define PIN_LORA_CS         10
#define PIN_LORA_RST        3
#define PIN_LORA_DIO0       4    /* TX-done / RX-done IRQ */
#define PIN_LORA_DIO1       5

/* DW3000 UWB */
#define PIN_UWB_CS          11
#define PIN_UWB_RST         8
#define PIN_UWB_IRQ         9

/* AT25SF321 SPI Flash */
#define PIN_FLASH_CS        12

/* ATECC608B (I2C) */
#define PIN_I2C_SDA         21
#define PIN_I2C_SCL         22

/* Sensors (I2C shared bus) */
/* LSM6DSO, LPS22HH, LIS3MDL share the same I2C bus as ATECC608B */

/* Tamper mesh */
#define PIN_TAMPER_MESH     13   /* active-low, pull-up; breach → LOW */

/* One-way UART from Android AP */
#define PIN_AP_UART_RX      18   /* MCU receive only; AP TX only */
#define UART_AP_PORT        UART_NUM_1
#define UART_AP_BAUD        9600

/* Power management */
#define PIN_MCU_ENABLE_LATCH 15  /* self-latch via GPIO to LDO EN */
#define PIN_SCAP_ADC        ADC1_CHANNEL_0  /* GPIO0 – SCAP voltage divider */

/* =========================================================================
 * I2C addresses
 * ========================================================================= */
#define I2C_ADDR_ATECC608B  0x60
#define I2C_ADDR_LSM6DSO    0x6A
#define I2C_ADDR_LPS22HH    0x5C
#define I2C_ADDR_LIS3MDL    0x1E

/* =========================================================================
 * ATECC608B slot assignments
 * ========================================================================= */
#define SE_SLOT_DEVICE_KEYPAIR   0   /* P-256 non-exportable private key */
#define SE_SLOT_OWNER_DATA       1   /* device serial + owner public key  */
#define SE_SLOT_EPHEMERAL        2   /* ephemeral ECDH key (session)      */

/* =========================================================================
 * Beacon payload layout  (20 bytes)
 *
 *  Byte  0-3  : latitude  (int32, degrees × 1e6, signed)
 *  Byte  4-7  : longitude (int32, degrees × 1e6, signed)
 *  Byte  8-11 : unix timestamp (uint32)
 *  Byte 12    : battery / supercap level (uint8, 0-100 %)
 *  Byte 13    : flags (bit0 = tamper, bit1 = GPS valid, bit2 = dead-reckoning)
 *  Byte 14-19 : ECDSA-P256 signature truncated to first 6 bytes (full 64-byte
 *               sig is appended in LoRa/BLE extended advertising packets)
 * ========================================================================= */
#define BEACON_PAYLOAD_LEN   20

typedef struct {
    int32_t  latitude_1e6;    /**< Latitude  in units of 1e-6 degrees  */
    int32_t  longitude_1e6;   /**< Longitude in units of 1e-6 degrees  */
    uint32_t timestamp;       /**< Unix timestamp (UTC)                 */
    uint8_t  battery_pct;     /**< Supercap charge level 0-100         */
    uint8_t  flags;           /**< Status flags                        */
    uint8_t  sig_trunc[6];    /**< First 6 bytes of ECDSA signature    */
} __attribute__((packed)) phantom_beacon_t;

/* Flags bit-field */
#define BEACON_FLAG_TAMPER   (1u << 0)
#define BEACON_FLAG_GPS_VALID (1u << 1)
#define BEACON_FLAG_DEAD_RECK (1u << 2)

/* =========================================================================
 * Flash circular buffer record  (sensor log entry)
 * ========================================================================= */
#define SENSOR_RECORD_MAGIC  0xA5C3u

typedef struct {
    uint16_t magic;           /**< SENSOR_RECORD_MAGIC                 */
    uint32_t timestamp;       /**< Unix timestamp                      */
    int16_t  accel_x;         /**< Acceleration X (LSB = 0.061 mg)    */
    int16_t  accel_y;
    int16_t  accel_z;
    int16_t  gyro_x;          /**< Angular rate X (LSB = 4.375 mdps)  */
    int16_t  gyro_y;
    int16_t  gyro_z;
    int16_t  mag_x;           /**< Magnetic field X (LSB = 0.15 µT)   */
    int16_t  mag_y;
    int16_t  mag_z;
    int16_t  pressure_pa10;   /**< Pressure in units of 0.1 Pa        */
    int16_t  temperature_c10; /**< Temperature in units of 0.1 °C     */
    uint16_t crc16;           /**< CRC-16/CCITT of bytes [0..N-3]     */
} __attribute__((packed)) sensor_record_t;

/* Flash sector / buffer sizing */
#define FLASH_SECTOR_SIZE    4096u
#define SENSOR_RECORD_SIZE   sizeof(sensor_record_t)     /* ~30 bytes */
#define SAMPLE_RATE_HZ       10
#define LOG_DURATION_H       72
/* Theoretical records at 10 Hz for 72 h: 2 592 000 × 30 B ≈ 77 MB.
 * The 4 MB AT25SF321 can store a 1 Hz (decimated) log for ≈ 48 h.
 * sensor_task stores one record per second (every 10th sample).          */
#define LOG_RECORDS_1HZ_MAX  ((4UL * 1024 * 1024) / SENSOR_RECORD_SIZE)
/* Alias kept for backward compatibility */
#define LOG_RECORDS_MAX      LOG_RECORDS_1HZ_MAX

/* =========================================================================
 * System states
 * ========================================================================= */
typedef enum {
    STATE_NORMAL    = 0,   /**< Monitoring, periodic beacons             */
    STATE_TAMPER    = 1,   /**< Tamper detected – emergency beacon       */
    STATE_LOCKED    = 2,   /**< Post-tamper locked state                 */
    STATE_RECOVERY  = 3,   /**< Owner-authenticated recovery             */
} phantom_state_t;

/* =========================================================================
 * Error codes
 * ========================================================================= */
typedef enum {
    PHANTOM_OK              =  0,
    PHANTOM_ERR_SE          = -1,   /**< Secure element error             */
    PHANTOM_ERR_RADIO       = -2,   /**< Radio subsystem error            */
    PHANTOM_ERR_FLASH       = -3,   /**< Flash storage error              */
    PHANTOM_ERR_SENSOR      = -4,   /**< Sensor read error                */
    PHANTOM_ERR_TAMPER      = -5,   /**< Tamper event                     */
    PHANTOM_ERR_CRYPTO      = -6,   /**< Cryptographic failure            */
    PHANTOM_ERR_PARAM       = -7,   /**< Invalid parameter                */
    PHANTOM_ERR_TIMEOUT     = -8,   /**< Operation timed out              */
} phantom_err_t;

#ifdef __cplusplus
}
#endif
