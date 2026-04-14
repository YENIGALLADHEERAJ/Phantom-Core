/**
 * @file layer7_cloud.c
 * @brief Cloud API payload formatting and outbox queue.
 */

#include "layer7_cloud.h"
#include "phantom_core.h"
#include "../layer2_radio/layer2_radio.h"
#include "../layer3_sensors/layer3_sensors.h"
#include "../layer4_crypto/layer4_crypto.h"

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_log.h"

#include <string.h>

static const char *TAG = "CLOUD";

/* =========================================================================
 * Outbox queue
 * ========================================================================= */
#define OUTBOX_MAX_ITEMS  16

typedef enum {
    OUTBOX_TYPE_BEACON  = 1,
    OUTBOX_TYPE_FORENSIC = 2,
} outbox_type_t;

typedef struct {
    outbox_type_t type;
    union {
        cloud_beacon_payload_t   beacon;
        cloud_forensic_header_t  forensic;
    };
} outbox_item_t;

static QueueHandle_t s_outbox = NULL;

static void ensure_queue(void)
{
    if (!s_outbox) {
        s_outbox = xQueueCreate(OUTBOX_MAX_ITEMS, sizeof(outbox_item_t));
    }
}

/* =========================================================================
 * Public API
 * ========================================================================= */

phantom_err_t cloud_enqueue_beacon(const phantom_beacon_t *beacon,
                                    const crypto_sig_t *sig)
{
    if (!beacon || !sig) return PHANTOM_ERR_PARAM;
    ensure_queue();

    outbox_item_t item = { .type = OUTBOX_TYPE_BEACON };
    crypto_get_serial(item.beacon.device_serial);
    memcpy(&item.beacon.beacon, beacon, sizeof(*beacon));
    memcpy(&item.beacon.signature, sig, sizeof(*sig));

    if (xQueueSend(s_outbox, &item, 0) != pdPASS) {
        ESP_LOGW(TAG, "Outbox full – dropping beacon");
        return PHANTOM_ERR_RADIO;
    }
    ESP_LOGD(TAG, "Beacon enqueued (queue depth: %u)",
             (unsigned)uxQueueMessagesWaiting(s_outbox));
    return PHANTOM_OK;
}

phantom_err_t cloud_enqueue_forensic_log(void)
{
    ensure_queue();

    cloud_forensic_header_t hdr = { 0 };
    crypto_get_serial(hdr.device_serial);
    hdr.record_count  = sensors_buffer_count();
    /* start/end timestamps: not available without iterating buffer – stub 0 */
    hdr.start_timestamp = 0;
    hdr.end_timestamp   = 0;

    /* In a real implementation: iterate flash buffer, SHA-256 all records */
    memset(hdr.log_digest, 0xAB, CRYPTO_SHA256_LEN);  /* placeholder */

    /* Sign the header */
    crypto_sign((const uint8_t *)&hdr,
                sizeof(hdr) - sizeof(crypto_sig_t), &hdr.signature);

    outbox_item_t item = { .type = OUTBOX_TYPE_FORENSIC };
    memcpy(&item.forensic, &hdr, sizeof(hdr));

    if (xQueueSend(s_outbox, &item, 0) != pdPASS) {
        ESP_LOGW(TAG, "Outbox full – dropping forensic log");
        return PHANTOM_ERR_RADIO;
    }
    ESP_LOGI(TAG, "Forensic log header enqueued (%" PRIu32 " records)",
             hdr.record_count);
    return PHANTOM_OK;
}

int cloud_flush_outbox(bool use_lora)
{
    ensure_queue();
    int flushed = 0;
    outbox_item_t item;

    while (xQueueReceive(s_outbox, &item, 0) == pdPASS) {
        if (item.type == OUTBOX_TYPE_BEACON) {
            phantom_err_t rc;
            if (use_lora) {
                rc = lora_tx_beacon(&item.beacon.beacon,
                                     &item.beacon.signature);
            } else {
                rc = ble_update_payload(&item.beacon.beacon);
            }
            if (rc == PHANTOM_OK) {
                flushed++;
            } else {
                /* Re-queue on failure (best-effort, ignore if full) */
                xQueueSendToFront(s_outbox, &item, 0);
                break;
            }
        }
        /* OUTBOX_TYPE_FORENSIC: fragmentation / HTTP upload handled by
         * a gateway-side relay – MCU just retains header for re-sign.      */
    }
    ESP_LOGI(TAG, "Flushed %d items via %s", flushed,
             use_lora ? "LoRa" : "BLE");
    return flushed;
}

uint32_t cloud_outbox_count(void)
{
    if (!s_outbox) return 0;
    return (uint32_t)uxQueueMessagesWaiting(s_outbox);
}
