/**
 * @file layer2_radio.c
 * @brief Radio subsystem implementation: BLE rotating beacon, SX1276 LoRa TX,
 *        DW3000 UWB TWR responder.
 *
 * BLE uses the ESP-IDF NimBLE stack.
 * LoRa uses a thin SPI driver for the SX1276.
 * UWB uses the Qorvo/DecaWave DW3000 driver API.
 */

#include "layer2_radio.h"
#include "phantom_core.h"
#include "../layer4_crypto/layer4_crypto.h"

/* NimBLE */
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/util/util.h"

/* SPI */
#include "driver/spi_master.h"
#include "driver/gpio.h"

/* FreeRTOS */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/timers.h"

#include "esp_log.h"
#include <string.h>
#include <stdlib.h>

static const char *TAG = "RADIO";

/* =========================================================================
 * BLE – rotating UUID advertisement
 *
 * Advertisement structure (non-connectable, undirected):
 *  AD[0]: Flags (0x02 0x01 0x06)
 *  AD[1]: Complete Local Name "PHANTOM" (0x09 0x09 <7 bytes>)
 *  AD[2]: Manufacturer Specific (0xFF):
 *           Company ID  : 0xFFFF (test)
 *           UUID (16 B) : rotating pseudonymous UUID
 *           Payload(20B): signed beacon (lat/lon/ts/batt/flags/sig_trunc)
 * ========================================================================= */

#define BLE_MFR_ID_LEN     2u
#define BLE_UUID_LEN       16u
#define BLE_PAYLOAD_LEN    BEACON_PAYLOAD_LEN

static uint8_t  s_rotating_uuid[BLE_UUID_LEN];
static uint32_t s_uuid_rotate_counter = 0;
static bool     s_ble_advertising     = false;

/* Derive a pseudonymous rotating UUID from counter + device serial.
 * UUID = SHA256(serial || counter)[0:16]                                    */
static phantom_err_t rotate_uuid(void)
{
    uint8_t input[CRYPTO_SERIAL_LEN + sizeof(uint32_t)];
    uint8_t serial[CRYPTO_SERIAL_LEN];

    phantom_err_t err = crypto_get_serial(serial);
    if (err != PHANTOM_OK) return err;

    memcpy(input, serial, CRYPTO_SERIAL_LEN);
    memcpy(input + CRYPTO_SERIAL_LEN, &s_uuid_rotate_counter, 4);

    uint8_t digest[CRYPTO_SHA256_LEN];
    err = crypto_sha256(input, sizeof(input), digest);
    if (err != PHANTOM_OK) return err;

    memcpy(s_rotating_uuid, digest, BLE_UUID_LEN);
    s_uuid_rotate_counter++;
    return PHANTOM_OK;
}

/* Build manufacturer-specific advertising data */
static int build_adv_fields(const phantom_beacon_t *beacon,
                              struct ble_hs_adv_fields *fields,
                              uint8_t *mfr_buf, size_t mfr_buf_len)
{
    if (mfr_buf_len < BLE_MFR_ID_LEN + BLE_UUID_LEN + BLE_PAYLOAD_LEN) {
        return -1;
    }

    /* Company ID (0xFFFF) */
    mfr_buf[0] = 0xFF;
    mfr_buf[1] = 0xFF;
    /* Rotating UUID */
    memcpy(mfr_buf + BLE_MFR_ID_LEN, s_rotating_uuid, BLE_UUID_LEN);
    /* Beacon payload */
    memcpy(mfr_buf + BLE_MFR_ID_LEN + BLE_UUID_LEN, beacon, BLE_PAYLOAD_LEN);

    memset(fields, 0, sizeof(*fields));
    fields->flags                 = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields->flags_is_present      = 1;
    fields->mfg_data              = mfr_buf;
    fields->mfg_data_len          = BLE_MFR_ID_LEN + BLE_UUID_LEN + BLE_PAYLOAD_LEN;
    fields->name                  = (const uint8_t *)"PHANTOM";
    fields->name_len              = 7;
    fields->name_is_complete      = 1;
    return 0;
}

phantom_err_t ble_start_advertising(const phantom_beacon_t *beacon)
{
    if (!beacon) return PHANTOM_ERR_PARAM;

    phantom_err_t err = rotate_uuid();
    if (err != PHANTOM_OK) return err;

    static uint8_t mfr_buf[BLE_MFR_ID_LEN + BLE_UUID_LEN + BLE_PAYLOAD_LEN];
    struct ble_hs_adv_fields fields;
    if (build_adv_fields(beacon, &fields, mfr_buf, sizeof(mfr_buf)) != 0) {
        return PHANTOM_ERR_RADIO;
    }

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_set_fields error: %d", rc);
        return PHANTOM_ERR_RADIO;
    }

    struct ble_gap_adv_params adv_params = {
        .conn_mode   = BLE_GAP_CONN_MODE_NON,
        .disc_mode   = BLE_GAP_DISC_MODE_GEN,
        .itvl_min    = (BLE_ADV_INTERVAL_MIN_MS * 1000) / 625,
        .itvl_max    = (BLE_ADV_INTERVAL_MAX_MS * 1000) / 625,
        .channel_map = 0x07,  /* all three channels */
    };

    rc = ble_gap_adv_start(BLE_OWN_ADDR_RANDOM, NULL, BLE_HS_FOREVER,
                            &adv_params, NULL, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "ble_gap_adv_start error: %d", rc);
        return PHANTOM_ERR_RADIO;
    }

    s_ble_advertising = true;
    ESP_LOGI(TAG, "BLE advertising started (UUID rotated, counter=%" PRIu32 ")",
             s_uuid_rotate_counter - 1);
    return PHANTOM_OK;
}

phantom_err_t ble_update_payload(const phantom_beacon_t *beacon)
{
    if (s_ble_advertising) {
        ble_gap_adv_stop();
        s_ble_advertising = false;
    }
    return ble_start_advertising(beacon);
}

void ble_stop_advertising(void)
{
    ble_gap_adv_stop();
    s_ble_advertising = false;
}

/* =========================================================================
 * SX1276 LoRa driver (minimal SPI implementation)
 * ========================================================================= */

/* SX1276 register addresses */
#define REG_FIFO            0x00
#define REG_OP_MODE         0x01
#define REG_FRF_MSB         0x06
#define REG_FRF_MID         0x07
#define REG_FRF_LSB         0x08
#define REG_PA_CONFIG       0x09
#define REG_LNA             0x0C
#define REG_FIFO_ADDR_PTR   0x0D
#define REG_FIFO_TX_BASE    0x0E
#define REG_FIFO_RX_BASE    0x0F
#define REG_FIFO_RX_CURRENT 0x10
#define REG_IRQ_FLAGS_MASK  0x11
#define REG_IRQ_FLAGS       0x12
#define REG_PAYLOAD_LEN     0x22
#define REG_MODEM_CONFIG1   0x1D
#define REG_MODEM_CONFIG2   0x1E
#define REG_PREAMBLE_MSB    0x20
#define REG_PREAMBLE_LSB    0x21
#define REG_SYNC_WORD       0x39
#define REG_DIO_MAPPING1    0x40
#define REG_VERSION         0x42
#define REG_PA_DAC          0x4D

/* Op modes */
#define MODE_LONG_RANGE     0x80
#define MODE_SLEEP          0x00
#define MODE_STDBY          0x01
#define MODE_TX             0x03
#define MODE_RX_CONTINUOUS  0x05

/* IRQ flags */
#define IRQ_TX_DONE         0x08

static spi_device_handle_t s_lora_spi = NULL;

static uint8_t lora_read_reg(uint8_t reg)
{
    spi_transaction_t t = {
        .length    = 16,
        .tx_data   = { reg & 0x7F, 0x00 },
        .flags     = SPI_TRANS_USE_TXDATA | SPI_TRANS_USE_RXDATA,
    };
    spi_device_transmit(s_lora_spi, &t);
    return t.rx_data[1];
}

static void lora_write_reg(uint8_t reg, uint8_t val)
{
    spi_transaction_t t = {
        .length  = 16,
        .tx_data = { reg | 0x80, val },
        .flags   = SPI_TRANS_USE_TXDATA,
    };
    spi_device_transmit(s_lora_spi, &t);
}

static void lora_write_fifo(const uint8_t *data, size_t len)
{
    lora_write_reg(REG_FIFO_ADDR_PTR, 0x00);
    for (size_t i = 0; i < len; i++) {
        lora_write_reg(REG_FIFO, data[i]);
    }
    lora_write_reg(REG_PAYLOAD_LEN, (uint8_t)len);
}

static void lora_set_frequency(uint32_t freq_hz)
{
    uint64_t frf = ((uint64_t)freq_hz << 19) / 32000000ULL;
    lora_write_reg(REG_FRF_MSB, (uint8_t)(frf >> 16));
    lora_write_reg(REG_FRF_MID, (uint8_t)(frf >>  8));
    lora_write_reg(REG_FRF_LSB, (uint8_t)(frf >>  0));
}

phantom_err_t lora_init(void)
{
    /* SPI bus init (shared with DW3000 and AT25SF321 via CS lines) */
    spi_bus_config_t bus_cfg = {
        .mosi_io_num = PIN_SPI_MOSI,
        .miso_io_num = PIN_SPI_MISO,
        .sclk_io_num = PIN_SPI_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,   /* large enough for 4 KB flash sector ops */
    };
    /* Bus may already be initialised by UWB or Flash init – ignore dup error */
    esp_err_t rc = spi_bus_initialize(SPI2_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (rc != ESP_OK && rc != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "SPI bus init failed: %d", rc);
        return PHANTOM_ERR_RADIO;
    }

    spi_device_interface_config_t dev_cfg = {
        .clock_speed_hz = 1000000,   /* 1 MHz – SX1276 max 10 MHz */
        .mode           = 0,
        .spics_io_num   = PIN_LORA_CS,
        .queue_size     = 4,
    };
    if (spi_bus_add_device(SPI2_HOST, &dev_cfg, &s_lora_spi) != ESP_OK) {
        return PHANTOM_ERR_RADIO;
    }

    /* Reset */
    gpio_set_direction(PIN_LORA_RST, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_LORA_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_LORA_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));

    /* Check silicon version */
    uint8_t version = lora_read_reg(REG_VERSION);
    if (version != 0x12) {
        ESP_LOGE(TAG, "SX1276 not found (version=0x%02X)", version);
        return PHANTOM_ERR_RADIO;
    }

    /* Switch to sleep and enable LoRa mode */
    lora_write_reg(REG_OP_MODE, MODE_LONG_RANGE | MODE_SLEEP);
    vTaskDelay(pdMS_TO_TICKS(10));

    /* Configure modem: BW=125kHz, CR=4/5, explicit header */
    lora_write_reg(REG_MODEM_CONFIG1, 0x72);  /* BW=125, CR=4/5, explicit */
    /* SF=9, TX CRC on */
    lora_write_reg(REG_MODEM_CONFIG2, 0x94);

    lora_set_frequency(LORA_FREQUENCY_HZ);

    lora_write_reg(REG_PREAMBLE_MSB, 0x00);
    lora_write_reg(REG_PREAMBLE_LSB, LORA_PREAMBLE_LEN);
    lora_write_reg(REG_SYNC_WORD, LORA_SYNC_WORD);

    /* PA_BOOST, max power +20 dBm */
    lora_write_reg(REG_PA_CONFIG, 0x8F);
    lora_write_reg(REG_PA_DAC, 0x87);

    /* FIFO base addresses */
    lora_write_reg(REG_FIFO_TX_BASE, 0x00);
    lora_write_reg(REG_FIFO_RX_BASE, 0x00);

    /* Standby */
    lora_write_reg(REG_OP_MODE, MODE_LONG_RANGE | MODE_STDBY);

    ESP_LOGI(TAG, "SX1276 initialised at %" PRIu32 " Hz", LORA_FREQUENCY_HZ);
    return PHANTOM_OK;
}

phantom_err_t lora_tx_beacon(const phantom_beacon_t *beacon,
                              const crypto_sig_t *sig)
{
    if (!beacon || !sig) return PHANTOM_ERR_PARAM;

    /* Build 84-byte LoRa payload: 20-byte beacon + 64-byte full signature */
    uint8_t pkt[BEACON_PAYLOAD_LEN + CRYPTO_SIG_LEN];
    memcpy(pkt, beacon, BEACON_PAYLOAD_LEN);
    memcpy(pkt + BEACON_PAYLOAD_LEN, sig->r, 32);
    memcpy(pkt + BEACON_PAYLOAD_LEN + 32, sig->s, 32);

    /* Load into FIFO and transmit */
    lora_write_reg(REG_OP_MODE, MODE_LONG_RANGE | MODE_STDBY);
    lora_write_fifo(pkt, sizeof(pkt));

    /* DIO0 → TxDone mapping */
    lora_write_reg(REG_DIO_MAPPING1, 0x40);

    /* Start TX */
    lora_write_reg(REG_OP_MODE, MODE_LONG_RANGE | MODE_TX);

    /* Wait for TX done using elapsed-time check to handle TickType_t wrap */
    TickType_t start = xTaskGetTickCount();
    const TickType_t timeout_ticks = pdMS_TO_TICKS(5000);
    while ((TickType_t)(xTaskGetTickCount() - start) < timeout_ticks) {
        uint8_t irq = lora_read_reg(REG_IRQ_FLAGS);
        if (irq & IRQ_TX_DONE) {
            lora_write_reg(REG_IRQ_FLAGS, IRQ_TX_DONE);  /* clear */
            lora_write_reg(REG_OP_MODE, MODE_LONG_RANGE | MODE_STDBY);
            ESP_LOGI(TAG, "LoRa TX done (%zu bytes)", sizeof(pkt));
            return PHANTOM_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    ESP_LOGE(TAG, "LoRa TX timeout");
    lora_write_reg(REG_OP_MODE, MODE_LONG_RANGE | MODE_STDBY);
    return PHANTOM_ERR_TIMEOUT;
}

/* Stub – full LoRaWAN OTAA join requires an LMIC/Arduino-LoRaWAN stack */
phantom_err_t lorawan_tx(const uint8_t *payload, size_t payload_len)
{
    (void)payload;
    (void)payload_len;
    ESP_LOGW(TAG, "LoRaWAN OTAA: not implemented in this build – using raw LoRa");
    return PHANTOM_ERR_RADIO;
}

void lora_periodic_tx_task(void *arg)
{
    (void)arg;
    while (1) {
        /* The sensor / main task will call lora_tx_beacon directly with the
         * current beacon; this task just enforces the 90-second interval.   */
        vTaskDelay(pdMS_TO_TICKS(LORA_TX_INTERVAL_S * 1000));
    }
}

/* =========================================================================
 * DW3000 UWB – TWR responder (SS-TWR protocol)
 *
 * Message sequence:
 *   Initiator → Responder : Poll (RIM)
 *   Responder → Initiator : Response (RRM)  [with Tx timestamp]
 *   Initiator → Responder : Final (ACK)
 *   Responder computes ToF = ( (Tresp_rx – Tpoll_rx) – (Tresp_tx – ...) ) / 2
 * ========================================================================= */

/* DW3000 register IDs (simplified – refer to DW3000 User Manual §9) */
#define DW3000_SYS_CFG        0x04
#define DW3000_SYS_STATUS     0x0F
#define DW3000_TX_FCTRL       0x24
#define DW3000_TX_BUFFER      0x14
#define DW3000_RX_BUFFER0     0x12
#define DW3000_RX_TIME        0x15
#define DW3000_TX_TIME        0x17
#define DW3000_SYS_CTRL       0x0D

/* System status bits */
#define DW3000_RXFCG          (1UL << 13)  /* RX frame CRC good */
#define DW3000_TXFRS          (1UL << 7)   /* TX frame sent     */

static spi_device_handle_t s_uwb_spi = NULL;
static bool                s_uwb_running = false;
static TaskHandle_t        s_uwb_task_handle = NULL;

static void uwb_write_reg(uint8_t reg_id, uint32_t val, uint8_t len)
{
    uint8_t tx[6] = { (uint8_t)(reg_id | 0x80), 0x00,
                      (uint8_t)(val), (uint8_t)(val >> 8),
                      (uint8_t)(val >> 16), (uint8_t)(val >> 24) };
    spi_transaction_t t = {
        .length  = (2 + len) * 8,
        .tx_buffer = tx,
    };
    spi_device_transmit(s_uwb_spi, &t);
}

static uint32_t uwb_read_reg(uint8_t reg_id, uint8_t len)
{
    uint8_t tx[6] = { reg_id & 0x7F, 0x00, 0, 0, 0, 0 };
    uint8_t rx[6] = { 0 };
    spi_transaction_t t = {
        .length     = (2 + len) * 8,
        .tx_buffer  = tx,
        .rx_buffer  = rx,
    };
    spi_device_transmit(s_uwb_spi, &t);
    return (uint32_t)rx[2] | ((uint32_t)rx[3] << 8) |
           ((uint32_t)rx[4] << 16) | ((uint32_t)rx[5] << 24);
}

static void uwb_responder_task(void *arg)
{
    (void)arg;
    static const uint8_t resp_msg[] = { 0x41, 0x88, 0, 0xCA, 0xDE,
                                        'R', 'E', 0xE1, 0, 0 };
    while (s_uwb_running) {
        /* Enable RX */
        uwb_write_reg(DW3000_SYS_CTRL, 0x100, 2);  /* RXENAB bit */

        /* Wait for good RX frame */
        uint32_t status = 0;
        TickType_t rx_start = xTaskGetTickCount();
        const TickType_t rx_timeout = pdMS_TO_TICKS(2000);
        while ((TickType_t)(xTaskGetTickCount() - rx_start) < rx_timeout) {
            status = uwb_read_reg(DW3000_SYS_STATUS, 4);
            if (status & DW3000_RXFCG) break;
            vTaskDelay(1);
        }

        if (!(status & DW3000_RXFCG)) {
            /* Timeout, loop back */
            continue;
        }

        /* Clear status */
        uwb_write_reg(DW3000_SYS_STATUS, DW3000_RXFCG, 4);

        /* Load response into TX buffer and send */
        for (size_t i = 0; i < sizeof(resp_msg); i++) {
            uint8_t tx_hdr[3] = { (uint8_t)(DW3000_TX_BUFFER | 0x80),
                                   (uint8_t)i, resp_msg[i] };
            spi_transaction_t t = { .length = 24, .tx_buffer = tx_hdr };
            spi_device_transmit(s_uwb_spi, &t);
        }
        uwb_write_reg(DW3000_TX_FCTRL, (uint32_t)(sizeof(resp_msg) + 2) << 0,
                      4);
        uwb_write_reg(DW3000_SYS_CTRL, 0x02, 1);  /* TXSTRT */

        /* Wait TX done using elapsed-time check */
        TickType_t tx_start = xTaskGetTickCount();
        const TickType_t tx_timeout = pdMS_TO_TICKS(100);
        while ((TickType_t)(xTaskGetTickCount() - tx_start) < tx_timeout) {
            if (uwb_read_reg(DW3000_SYS_STATUS, 4) & DW3000_TXFRS) break;
            vTaskDelay(1);
        }
        ESP_LOGD(TAG, "UWB TWR response sent");
    }
    vTaskDelete(NULL);
}

phantom_err_t uwb_init(void)
{
    spi_device_interface_config_t dev_cfg = {
        .clock_speed_hz = 8000000,
        .mode           = 0,
        .spics_io_num   = PIN_UWB_CS,
        .queue_size     = 4,
    };
    if (spi_bus_add_device(SPI2_HOST, &dev_cfg, &s_uwb_spi) != ESP_OK) {
        return PHANTOM_ERR_RADIO;
    }

    gpio_set_direction(PIN_UWB_RST, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_UWB_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(5));
    gpio_set_level(PIN_UWB_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(5));

    /* Basic config: standard SHR, 64-MHz PRF, channel 5 */
    uwb_write_reg(DW3000_SYS_CFG, 0x00000200, 4);

    ESP_LOGI(TAG, "DW3000 UWB initialised");
    return PHANTOM_OK;
}

phantom_err_t uwb_start_responder(void)
{
    s_uwb_running = true;
    if (xTaskCreate(uwb_responder_task, "uwb_resp", 4096, NULL, 5,
                    &s_uwb_task_handle) != pdPASS) {
        return PHANTOM_ERR_RADIO;
    }
    ESP_LOGI(TAG, "UWB TWR responder started");
    return PHANTOM_OK;
}

void uwb_stop_responder(void)
{
    s_uwb_running = false;
    if (s_uwb_task_handle) {
        vTaskDelay(pdMS_TO_TICKS(100));  /* give task time to exit */
        s_uwb_task_handle = NULL;
    }
}

/* =========================================================================
 * Radio subsystem init
 * ========================================================================= */

phantom_err_t radio_init(void)
{
    /* NimBLE host initialisation */
    nimble_port_init();

    phantom_err_t err = lora_init();
    if (err != PHANTOM_OK) {
        ESP_LOGE(TAG, "LoRa init failed");
        return err;
    }

    err = uwb_init();
    if (err != PHANTOM_OK) {
        ESP_LOGE(TAG, "UWB init failed");
        return err;
    }

    ESP_LOGI(TAG, "All radios initialised");
    return PHANTOM_OK;
}
