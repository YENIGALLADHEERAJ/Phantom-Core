/**
 * @file layer6_isolation.c
 * @brief One-way UART interface from Android AP to MCU (NMEA parsing).
 *
 * Only $GPGGA and $GPRMC sentences are processed.
 * All other AP traffic is silently discarded.
 *
 * OTP fuse: ESP32-C6 eFuse DIS_DOWNLOAD_ICACHE (bit in EFUSE_WR_DIS_KEY0_RD)
 * disables the ROM download-mode UART.  The separate manufacturer debug UART
 * (UART0) must also be disabled via EFUSE_DIS_USB_JTAG and
 * EFUSE_HARD_DIS_JTAG to achieve full isolation.
 */

#include "layer6_isolation.h"
#include "phantom_core.h"
#include "../layer3_sensors/layer3_sensors.h"

#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_efuse.h"
#include "esp_efuse_table.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <string.h>
#include <stdlib.h>
#include <math.h>

static const char *TAG = "ISOLATION";

#define NMEA_BUF_LEN    128
#define UART_RX_BUF     512

static TaskHandle_t s_uart_task = NULL;
static volatile bool s_running  = false;

/* =========================================================================
 * NMEA parser (minimal – $GPRMC and $GPGGA)
 * ========================================================================= */

/** Convert NMEA lat/lon ddmm.mmmm to decimal degrees */
static double nmea_to_decimal(const char *str, char hemi)
{
    if (!str || str[0] == '\0') return 0.0;
    double raw = strtod(str, NULL);
    int    deg = (int)(raw / 100);
    double min = raw - (double)(deg * 100);
    double dd  = deg + min / 60.0;
    if (hemi == 'S' || hemi == 'W') dd = -dd;
    return dd;
}

/** Validate NMEA checksum: *HH at end of sentence */
static bool nmea_checksum_valid(const char *sentence)
{
    if (sentence[0] != '$') return false;
    const char *star = strchr(sentence, '*');
    if (!star || strlen(star) < 3) return false;
    uint8_t calc = 0;
    for (const char *p = sentence + 1; p < star; p++) {
        calc ^= (uint8_t)*p;
    }
    uint8_t provided = (uint8_t)strtol(star + 1, NULL, 16);
    return calc == provided;
}

/**
 * Parse $GPRMC sentence:
 * $GPRMC,hhmmss.ss,A,llll.ll,a,yyyyy.yy,a,x.x,x.x,ddmmyy,x.x,a*hh
 */
static bool parse_gprmc(const char *sentence,
                          double *lat, double *lon, uint32_t *ts)
{
    if (strncmp(sentence, "$GPRMC", 6) != 0) return false;
    if (!nmea_checksum_valid(sentence)) return false;

    char buf[NMEA_BUF_LEN];
    strncpy(buf, sentence, NMEA_BUF_LEN - 1);
    buf[NMEA_BUF_LEN - 1] = '\0';

    /* Tokenise by comma */
    char *fields[13] = { NULL };
    int   nf = 0;
    char *tok = strtok(buf, ",");
    while (tok && nf < 13) {
        fields[nf++] = tok;
        tok = strtok(NULL, ",");
    }
    if (nf < 10) return false;
    if (fields[2] == NULL || fields[2][0] != 'A') return false; /* void fix */

    *lat = nmea_to_decimal(fields[3], fields[4] ? fields[4][0] : 'N');
    *lon = nmea_to_decimal(fields[5], fields[6] ? fields[6][0] : 'E');

    /* Parse time (hhmmss.ss) to seconds-since-midnight.
     * Full Unix timestamp requires also parsing date field[9] (ddmmyy)
     * and combining with a base epoch.  For dead-reckoning seeding,
     * seconds-within-day is sufficient; callers that need full Unix time
     * should use an RTC or NTP source.                                   */
    double hms = strtod(fields[1], NULL);
    int h = (int)(hms / 10000);
    int m = (int)((hms - h * 10000) / 100);
    int s = (int)(hms - h * 10000 - m * 100);
    *ts = (uint32_t)(h * 3600 + m * 60 + s);  /* seconds since midnight */

    return true;
}

/* =========================================================================
 * UART RX task
 * ========================================================================= */
static void uart_rx_task(void *arg)
{
    (void)arg;
    char    line[NMEA_BUF_LEN];
    size_t  pos = 0;

    while (s_running) {
        uint8_t ch = 0;
        int len = uart_read_bytes(UART_AP_PORT, &ch, 1, pdMS_TO_TICKS(100));
        if (len <= 0) continue;

        if (ch == '\n' || ch == '\r') {
            if (pos > 0) {
                line[pos] = '\0';
                pos = 0;

                double lat = 0.0, lon = 0.0;
                uint32_t ts = 0;
                if (parse_gprmc(line, &lat, &lon, &ts)) {
                    ESP_LOGI(TAG, "GPS fix: %.6f, %.6f ts=%" PRIu32,
                             lat, lon, ts);
                    sensors_seed_gps(lat, lon, 0.0f, ts);
                }
                /* $GPGGA altitude parsing can be added here */
            }
        } else {
            if (pos < NMEA_BUF_LEN - 1) {
                line[pos++] = (char)ch;
            } else {
                /* Line too long – discard and reset */
                pos = 0;
            }
        }
    }
    vTaskDelete(NULL);
}

/* =========================================================================
 * Public API
 * ========================================================================= */

phantom_err_t isolation_init(void)
{
    /* UART1 RX-only: no TX pin assigned (-1 disables TX) */
    uart_config_t cfg = {
        .baud_rate  = UART_AP_BAUD,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    if (uart_param_config(UART_AP_PORT, &cfg) != ESP_OK) {
        return PHANTOM_ERR_SE;
    }
    /* RX only – TX pin is explicitly NOT connected */
    if (uart_set_pin(UART_AP_PORT,
                     UART_PIN_NO_CHANGE,   /* TX – not used */
                     PIN_AP_UART_RX,       /* RX from AP    */
                     UART_PIN_NO_CHANGE,
                     UART_PIN_NO_CHANGE) != ESP_OK) {
        return PHANTOM_ERR_SE;
    }
    if (uart_driver_install(UART_AP_PORT, UART_RX_BUF, 0, 0, NULL, 0)
        != ESP_OK) {
        return PHANTOM_ERR_SE;
    }

    s_running = true;
    if (xTaskCreate(uart_rx_task, "ap_uart_rx", 4096, NULL, 4,
                    &s_uart_task) != pdPASS) {
        return PHANTOM_ERR_SE;
    }

    ESP_LOGI(TAG, "One-way AP UART interface active on GPIO %d (RX only)",
             PIN_AP_UART_RX);
    return PHANTOM_OK;
}

void isolation_stop(void)
{
    s_running = false;
    vTaskDelay(pdMS_TO_TICKS(200));
    uart_driver_delete(UART_AP_PORT);
}

bool isolation_fw_update_disabled(void)
{
    /* Read DIS_DOWNLOAD_ICACHE eFuse bit */
    uint8_t val = 0;
    esp_efuse_read_field_blob(ESP_EFUSE_DIS_DOWNLOAD_ICACHE, &val, 1);
    return val == 1;
}

phantom_err_t isolation_burn_fw_disable_fuse(void)
{
    ESP_LOGW(TAG, "*** BURNING OTP FUSE – FIRMWARE UPDATE UART WILL BE "
             "PERMANENTLY DISABLED ***");

    /* Disable ROM download mode */
    esp_err_t rc = esp_efuse_batch_write_begin();
    if (rc != ESP_OK) return PHANTOM_ERR_SE;

    uint8_t one = 1;
    esp_efuse_write_field_blob(ESP_EFUSE_DIS_DOWNLOAD_ICACHE,  &one, 1);
    esp_efuse_write_field_blob(ESP_EFUSE_DIS_DOWNLOAD_DCACHE,  &one, 1);
    esp_efuse_write_field_blob(ESP_EFUSE_DIS_DOWNLOAD_MODE,    &one, 1);
    /* Disable JTAG as well */
    esp_efuse_write_field_blob(ESP_EFUSE_HARD_DIS_JTAG,        &one, 1);

    rc = esp_efuse_batch_write_commit();
    if (rc != ESP_OK) {
        esp_efuse_batch_write_cancel();
        return PHANTOM_ERR_SE;
    }

    ESP_LOGW(TAG, "OTP fuses burned – firmware update path permanently closed");
    return PHANTOM_OK;
}
