/**
 * @file layer1_power.c
 * @brief Power management implementation for Phantom Core.
 *
 * Monitors the supercapacitor voltage via ADC (voltage divider:
 * SCAP → R_top:1MΩ → GPIO0/ADC1_CH0 → R_bot:1MΩ → GND, giving Vout = Vscap/2).
 * Controls the LDO enable self-latch, piezo harvest gate, and deep-sleep.
 */

#include "layer1_power.h"
#include "phantom_core.h"

#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "driver/gpio.h"
#include "esp_sleep.h"
#include "esp_log.h"

#include <stddef.h>

static const char *TAG = "POWER";

/* ADC handle */
static adc_oneshot_unit_handle_t s_adc_handle  = NULL;
static adc_cali_handle_t         s_adc_cali    = NULL;

/* Voltage divider ratio: SCAP voltage = ADC_voltage × 2 */
#define ADC_DIVIDER_RATIO    2u

/* GPIO for piezo harvest gate (N-ch MOSFET: HIGH = harvest enabled) */
#define PIN_PIEZO_GATE       14

/* GPIO for VBAT presence detect (pulled HIGH by phone rail via 1 MΩ) */
#define PIN_VBAT_DETECT      16

/* =========================================================================
 * Private helpers
 * ========================================================================= */

static phantom_err_t init_adc(void)
{
    adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id  = ADC_UNIT_1,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    if (adc_oneshot_new_unit(&unit_cfg, &s_adc_handle) != ESP_OK) {
        ESP_LOGE(TAG, "ADC unit init failed");
        return PHANTOM_ERR_SE;
    }

    adc_oneshot_chan_cfg_t chan_cfg = {
        .bitwidth = ADC_BITWIDTH_DEFAULT,
        .atten    = ADC_ATTEN_DB_11,   /* 0-3.3 V range */
    };
    if (adc_oneshot_config_channel(s_adc_handle, ADC_CHANNEL_0,
                                   &chan_cfg) != ESP_OK) {
        ESP_LOGE(TAG, "ADC channel config failed");
        return PHANTOM_ERR_SE;
    }

    /* Calibration (line-fitting scheme, falls back to curve fitting) */
    adc_cali_line_fitting_config_t cali_cfg = {
        .unit_id  = ADC_UNIT_1,
        .atten    = ADC_ATTEN_DB_11,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    esp_err_t cali_rc = adc_cali_create_scheme_line_fitting(&cali_cfg,
                                                             &s_adc_cali);
    if (cali_rc != ESP_OK) {
        ESP_LOGW(TAG, "ADC calibration not available – using raw values");
        s_adc_cali = NULL;
    }

    return PHANTOM_OK;
}

/* =========================================================================
 * Public API
 * ========================================================================= */

phantom_err_t power_init(void)
{
    phantom_err_t err = init_adc();
    if (err != PHANTOM_OK) return err;

    /* LDO enable latch pin */
    gpio_config_t latch_cfg = {
        .pin_bit_mask = (1ULL << PIN_MCU_ENABLE_LATCH),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&latch_cfg);

    /* Piezo harvest gate pin */
    gpio_config_t gate_cfg = {
        .pin_bit_mask = (1ULL << PIN_PIEZO_GATE),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&gate_cfg);
    gpio_set_level(PIN_PIEZO_GATE, 0);  /* harvest OFF by default */

    /* VBAT detect – input with pull-down */
    gpio_config_t vbat_cfg = {
        .pin_bit_mask = (1ULL << PIN_VBAT_DETECT),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&vbat_cfg);

    ESP_LOGI(TAG, "Power subsystem initialised");
    return PHANTOM_OK;
}

/* ------------------------------------------------------------------------- */

phantom_err_t power_get_status(power_status_t *status)
{
    if (!status) return PHANTOM_ERR_PARAM;

    /* Read ADC raw value */
    int raw = 0;
    if (adc_oneshot_read(s_adc_handle, ADC_CHANNEL_0, &raw) != ESP_OK) {
        return PHANTOM_ERR_SE;
    }

    /* Convert to millivolts */
    int adc_mv = 0;
    if (s_adc_cali) {
        adc_cali_raw_to_voltage(s_adc_cali, raw, &adc_mv);
    } else {
        /* Rough approximation: 12-bit ADC, 3300 mV full scale */
        adc_mv = (raw * 3300) / 4095;
    }

    /* Scale by voltage divider – cast before multiply to avoid overflow */
    status->scap_mv = (uint32_t)adc_mv * ADC_DIVIDER_RATIO;

    /* Clamp to physical range */
    if (status->scap_mv > 3600) status->scap_mv = 3600;

    /* Calculate percentage: 1800 mV = 0%, 3300 mV = 100% */
    if (status->scap_mv <= POWER_SCAP_CRITICAL_MV) {
        status->scap_pct = 0;
    } else if (status->scap_mv >= POWER_SCAP_FULL_MV) {
        status->scap_pct = 100;
    } else {
        uint32_t range = POWER_SCAP_FULL_MV - POWER_SCAP_CRITICAL_MV;
        status->scap_pct = (uint8_t)(
            ((status->scap_mv - POWER_SCAP_CRITICAL_MV) * 100u) / range);
    }

    status->vbat_present = (gpio_get_level(PIN_VBAT_DETECT) == 1);
    status->piezo_active = (gpio_get_level(PIN_PIEZO_GATE) == 1);

    return PHANTOM_OK;
}

/* ------------------------------------------------------------------------- */

phantom_err_t power_latch_enable(void)
{
    gpio_set_level(PIN_MCU_ENABLE_LATCH, 1);
    ESP_LOGI(TAG, "LDO enable latched HIGH");
    return PHANTOM_OK;
}

/* ------------------------------------------------------------------------- */

void power_latch_disable(void)
{
    ESP_LOGW(TAG, "LDO enable latch released – system shutting down");
    gpio_set_level(PIN_MCU_ENABLE_LATCH, 0);
}

/* ------------------------------------------------------------------------- */

void power_piezo_gate(bool enable)
{
    gpio_set_level(PIN_PIEZO_GATE, enable ? 1 : 0);
    ESP_LOGD(TAG, "Piezo harvest gate %s", enable ? "OPEN" : "CLOSED");
}

/* ------------------------------------------------------------------------- */

void power_deep_sleep(uint32_t wake_after_ms)
{
    ESP_LOGI(TAG, "Entering deep-sleep (wake in %" PRIu32 " ms)", wake_after_ms);

    /* ESP32-C6 uses gpio wakeup, not the legacy ext0 API */
    gpio_wakeup_enable(PIN_TAMPER_MESH, GPIO_INTR_LOW_LEVEL);
    esp_sleep_enable_gpio_wakeup();

    if (wake_after_ms > 0) {
        esp_sleep_enable_timer_wakeup((uint64_t)wake_after_ms * 1000ULL);
    }

    esp_deep_sleep_start();
    /* Does not return */
}
