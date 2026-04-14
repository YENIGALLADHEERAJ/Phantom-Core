/**
 * @file layer5_tamper.c
 * @brief Tamper mesh GPIO ISR, emergency beacon broadcast, flash logging.
 *
 * Debounce: 10 ms hardware timer started on falling edge; if GPIO is still
 * LOW after 10 ms the tamper response is triggered.
 *
 * Emergency broadcast sequence:
 *   1. BLE extended advertisement at max power (+7 dBm) – 5 s
 *   2. LoRa TX at max power (+20 dBm) on 865 MHz
 *   3. UWB ranging responder enabled for 30 s
 *   All three can run concurrently if the RTOS scheduler allows.
 */

#include "layer5_tamper.h"
#include "phantom_core.h"
#include "../layer2_radio/layer2_radio.h"
#include "../layer3_sensors/layer3_sensors.h"
#include "../layer4_crypto/layer4_crypto.h"

#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <string.h>

static const char *TAG = "TAMPER";

/* Flash address for tamper event log (last 4 KB sector of 4 MB flash) */
#define TAMPER_FLASH_ADDR   (4UL * 1024 * 1024 - 4096)
#define TAMPER_MAGIC        0xDECAFBADUL

typedef struct {
    uint32_t      magic;
    tamper_event_t event;
    uint32_t      crc32;
} tamper_flash_record_t;

static esp_timer_handle_t  s_debounce_timer   = NULL;
static volatile bool       s_tamper_triggered = false;
static volatile uint8_t    s_trigger_source   = 0;
static TaskHandle_t        s_debounce_task    = NULL;

/* =========================================================================
 * CRC-32 (simple)
 * ========================================================================= */
static uint32_t crc32_compute(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFUL;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int j = 0; j < 8; j++) {
            crc = (crc & 1) ? (crc >> 1) ^ 0xEDB88320UL : (crc >> 1);
        }
    }
    return ~crc;
}

/* =========================================================================
 * Emergency response task
 * ========================================================================= */
static void emergency_beacon_task(void *arg)
{
    uint8_t source = *((uint8_t *)arg);
    free(arg);

    ESP_LOGW(TAG, "*** TAMPER BREACH DETECTED (source=%u) ***", source);

    /* Build tamper beacon */
    phantom_beacon_t beacon = { 0 };
    sensors_get_beacon(&beacon);
    beacon.flags |= BEACON_FLAG_TAMPER;

    /* Sign the beacon */
    crypto_sig_t sig = { 0 };
    crypto_sign((const uint8_t *)&beacon, sizeof(phantom_beacon_t), &sig);

    /* Truncate signature into beacon header */
    memcpy(beacon.sig_trunc, sig.r, sizeof(beacon.sig_trunc));

    /* --- 1. BLE emergency advertisement --- */
    phantom_err_t rc = ble_start_advertising(&beacon);
    if (rc != PHANTOM_OK) {
        ESP_LOGW(TAG, "BLE emergency adv failed: %d", rc);
    }

    /* --- 2. LoRa emergency TX (repeat 3 times) --- */
    for (int i = 0; i < 3; i++) {
        rc = lora_tx_beacon(&beacon, &sig);
        if (rc == PHANTOM_OK) {
            ESP_LOGI(TAG, "LoRa emergency TX %d/3 sent", i + 1);
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }

    /* --- 3. UWB ranging responder (30 s) --- */
    uwb_start_responder();
    vTaskDelay(pdMS_TO_TICKS(30000));
    uwb_stop_responder();

    /* Stop BLE */
    ble_stop_advertising();

    ESP_LOGW(TAG, "Emergency broadcast complete – entering LOCKED state");
    /* The main FSM will transition to STATE_LOCKED after this task exits */

    vTaskDelete(NULL);
}

/* =========================================================================
 * Debounce task – woken by ISR notification
 * ========================================================================= */
static void debounce_task_fn(void *arg)
{
    (void)arg;
    while (1) {
        /* Block indefinitely until notified from GPIO ISR */
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        /* 10 ms debounce delay in task context (safe, non-ISR) */
        vTaskDelay(pdMS_TO_TICKS(10));
        /* Re-read GPIO to confirm breach (not a transient glitch) */
        if (gpio_get_level(PIN_TAMPER_MESH) == 0 && !s_tamper_triggered) {
            s_tamper_triggered = true;
            uint8_t *src = malloc(1);
            if (src) {
                *src = s_trigger_source;
                xTaskCreate(emergency_beacon_task, "tamper_emgcy", 8192,
                            src, configMAX_PRIORITIES - 1, NULL);
            }
        }
    }
}

/* =========================================================================
 * GPIO ISR – falling edge on tamper mesh pin
 *
 * The ISR simply notifies the debounce task; it does NOT call
 * esp_timer_start_once() (which is not ISR-safe).
 * ========================================================================= */
static void IRAM_ATTR tamper_isr_handler(void *arg)
{
    (void)arg;
    s_trigger_source = 0;  /* mesh break */
    BaseType_t higher_woken = pdFALSE;
    if (s_debounce_task) {
        vTaskNotifyGiveFromISR(s_debounce_task, &higher_woken);
    }
    portYIELD_FROM_ISR(higher_woken);
}

/* =========================================================================
 * Flash helpers (re-use spi_master via layer3 hooks – simplified here)
 * ========================================================================= */
static void tamper_log_to_flash(const tamper_event_t *evt)
{
    /* Build record */
    tamper_flash_record_t rec = {
        .magic = TAMPER_MAGIC,
        .event = *evt,
    };
    rec.crc32 = crc32_compute((const uint8_t *)&rec,
                               sizeof(rec) - sizeof(uint32_t));
    /* NOTE: In a full implementation call flash_sector_erase + flash_page_write
     * at TAMPER_FLASH_ADDR.  Here we log via ESP_LOGE for portability.       */
    ESP_LOGE(TAG, "TAMPER LOG ts=%" PRIu32 " lat=%" PRId32 " lon=%" PRId32,
             evt->timestamp, evt->latitude_1e6, evt->longitude_1e6);
    (void)rec;
}

/* =========================================================================
 * Public API
 * ========================================================================= */

phantom_err_t tamper_init(void)
{
    /* Configure tamper pin: input, pull-up, falling-edge interrupt */
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << PIN_TAMPER_MESH),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_NEGEDGE,
    };
    if (gpio_config(&cfg) != ESP_OK) {
        return PHANTOM_ERR_SE;
    }

    /* Create debounce task that waits for ISR notification */
    if (xTaskCreate(debounce_task_fn, "tamper_dbnc", 2048, NULL,
                    configMAX_PRIORITIES - 2, &s_debounce_task) != pdPASS) {
        return PHANTOM_ERR_SE;
    }

    /* The esp_timer handle is kept but only used via task notification now.
     * Remove the timer creation – debounce is done in debounce_task_fn.   */
    s_debounce_timer = NULL;  /* timer not used in this implementation */

    /* Install GPIO ISR service and hook our handler */
    gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
    gpio_isr_handler_add(PIN_TAMPER_MESH, tamper_isr_handler, NULL);

    s_tamper_triggered = false;

    /* Check if tamper was already triggered before reboot */
    if (gpio_get_level(PIN_TAMPER_MESH) == 0) {
        ESP_LOGW(TAG, "Tamper mesh already breached at boot");
        tamper_trigger(0);
    }

    ESP_LOGI(TAG, "Tamper monitor active on GPIO %d", PIN_TAMPER_MESH);
    return PHANTOM_OK;
}

bool tamper_mesh_intact(void)
{
    return gpio_get_level(PIN_TAMPER_MESH) == 1;
}

bool tamper_event_pending(void)
{
    return s_tamper_triggered;
}

phantom_err_t tamper_read_event(tamper_event_t *event)
{
    if (!event) return PHANTOM_ERR_PARAM;
    /* In a full implementation: read from TAMPER_FLASH_ADDR, verify CRC.
     * Here return last known position.                                     */
    phantom_beacon_t beacon = { 0 };
    sensors_get_beacon(&beacon);
    event->timestamp     = beacon.timestamp;
    event->latitude_1e6  = beacon.latitude_1e6;
    event->longitude_1e6 = beacon.longitude_1e6;
    event->battery_pct   = beacon.battery_pct;
    return PHANTOM_OK;
}

void tamper_trigger(uint8_t source)
{
    if (s_tamper_triggered) return;  /* idempotent */
    s_tamper_triggered = true;
    s_trigger_source   = source;

    tamper_event_t evt = { 0 };
    phantom_beacon_t beacon = { 0 };
    sensors_get_beacon(&beacon);
    evt.timestamp     = beacon.timestamp;
    evt.latitude_1e6  = beacon.latitude_1e6;
    evt.longitude_1e6 = beacon.longitude_1e6;
    evt.battery_pct   = beacon.battery_pct;
    evt.trigger_source = source;

    tamper_log_to_flash(&evt);

    uint8_t *src_arg = malloc(1);
    if (src_arg) {
        *src_arg = source;
        xTaskCreate(emergency_beacon_task, "tamper_sw", 8192,
                    src_arg, configMAX_PRIORITIES - 1, NULL);
    }
}
