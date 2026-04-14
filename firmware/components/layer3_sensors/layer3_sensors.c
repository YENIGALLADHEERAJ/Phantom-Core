/**
 * @file layer3_sensors.c
 * @brief Sensor RTOS tasks, flash circular buffer, dead-reckoning estimator.
 *
 * Flash circular buffer layout (AT25SF321, 4 MB):
 *   Sector 0      : buffer metadata (head, tail, count) – 4 KB
 *   Sectors 1–N   : sensor_record_t records packed sequentially
 *
 * Each record is SENSOR_RECORD_SIZE bytes (≈30 bytes).
 * Buffer wraps at LOG_RECORDS_MAX records.
 *
 * Dead-reckoning:
 *   - Integrates accel (2×) for position delta
 *   - Integrates gyro  (1×) for heading
 *   - Uses magnetometer to correct heading drift
 *   - Uses barometer for altitude
 */

#include "layer3_sensors.h"
#include "phantom_core.h"
#include "../layer4_crypto/layer4_crypto.h"

#include "driver/i2c.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"

#include <string.h>
#include <math.h>

static const char *TAG = "SENSORS";

/* =========================================================================
 * I2C helpers
 * ========================================================================= */
#define I2C_TIMEOUT_MS  100

static esp_err_t i2c_write_reg(uint8_t dev_addr, uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_write_to_device(I2C_NUM_0, dev_addr, buf, 2,
                                      pdMS_TO_TICKS(I2C_TIMEOUT_MS));
}

static esp_err_t i2c_read_regs(uint8_t dev_addr, uint8_t reg,
                                 uint8_t *data, size_t len)
{
    return i2c_master_write_read_device(I2C_NUM_0, dev_addr, &reg, 1,
                                        data, len,
                                        pdMS_TO_TICKS(I2C_TIMEOUT_MS));
}

/* =========================================================================
 * LSM6DSO – IMU (accel + gyro)
 * ========================================================================= */
#define LSM6DSO_WHO_AM_I   0x0F
#define LSM6DSO_CTRL1_XL   0x10   /* accel control */
#define LSM6DSO_CTRL2_G    0x11   /* gyro control  */
#define LSM6DSO_OUTX_L_G   0x22   /* gyro X low    */
#define LSM6DSO_OUTX_L_A   0x28   /* accel X low   */

static phantom_err_t lsm6dso_init(void)
{
    uint8_t who = 0;
    if (i2c_read_regs(I2C_ADDR_LSM6DSO, LSM6DSO_WHO_AM_I, &who, 1) != ESP_OK
        || who != 0x6C) {
        ESP_LOGE(TAG, "LSM6DSO not found (WHO_AM_I=0x%02X)", who);
        return PHANTOM_ERR_SENSOR;
    }
    /* Accel: 26 Hz ODR, ±2 g */
    i2c_write_reg(I2C_ADDR_LSM6DSO, LSM6DSO_CTRL1_XL, 0x20);
    /* Gyro:  26 Hz ODR, 250 dps */
    i2c_write_reg(I2C_ADDR_LSM6DSO, LSM6DSO_CTRL2_G,  0x20);
    ESP_LOGI(TAG, "LSM6DSO initialised");
    return PHANTOM_OK;
}

static phantom_err_t lsm6dso_read(int16_t *ax, int16_t *ay, int16_t *az,
                                    int16_t *gx, int16_t *gy, int16_t *gz)
{
    uint8_t raw[12];
    if (i2c_read_regs(I2C_ADDR_LSM6DSO, LSM6DSO_OUTX_L_G, raw, 12) != ESP_OK) {
        return PHANTOM_ERR_SENSOR;
    }
    *gx = (int16_t)((raw[1]  << 8) | raw[0]);
    *gy = (int16_t)((raw[3]  << 8) | raw[2]);
    *gz = (int16_t)((raw[5]  << 8) | raw[4]);
    *ax = (int16_t)((raw[7]  << 8) | raw[6]);
    *ay = (int16_t)((raw[9]  << 8) | raw[8]);
    *az = (int16_t)((raw[11] << 8) | raw[10]);
    return PHANTOM_OK;
}

/* =========================================================================
 * LPS22HH – Barometer
 * ========================================================================= */
#define LPS22HH_WHO_AM_I    0x0F
#define LPS22HH_CTRL_REG1   0x10
#define LPS22HH_PRESS_OUT_XL 0x28
#define LPS22HH_TEMP_OUT_L   0x2B

static phantom_err_t lps22hh_init(void)
{
    uint8_t who = 0;
    if (i2c_read_regs(I2C_ADDR_LPS22HH, LPS22HH_WHO_AM_I, &who, 1) != ESP_OK
        || who != 0xB3) {
        ESP_LOGE(TAG, "LPS22HH not found (WHO_AM_I=0x%02X)", who);
        return PHANTOM_ERR_SENSOR;
    }
    /* ODR = 1 Hz, low-noise mode */
    i2c_write_reg(I2C_ADDR_LPS22HH, LPS22HH_CTRL_REG1, 0x10);
    ESP_LOGI(TAG, "LPS22HH initialised");
    return PHANTOM_OK;
}

static phantom_err_t lps22hh_read(int32_t *pressure_raw, int16_t *temp_raw)
{
    uint8_t raw[5];
    if (i2c_read_regs(I2C_ADDR_LPS22HH, LPS22HH_PRESS_OUT_XL, raw, 5)
        != ESP_OK) {
        return PHANTOM_ERR_SENSOR;
    }
    *pressure_raw = (int32_t)((raw[2] << 16) | (raw[1] << 8) | raw[0]);
    *temp_raw     = (int16_t)((raw[4] << 8)  |  raw[3]);
    return PHANTOM_OK;
}

/* =========================================================================
 * LIS3MDL – Magnetometer
 * ========================================================================= */
#define LIS3MDL_WHO_AM_I   0x0F
#define LIS3MDL_CTRL_REG1  0x20
#define LIS3MDL_CTRL_REG2  0x21
#define LIS3MDL_CTRL_REG3  0x22
#define LIS3MDL_OUT_X_L    0x28

static phantom_err_t lis3mdl_init(void)
{
    uint8_t who = 0;
    if (i2c_read_regs(I2C_ADDR_LIS3MDL, LIS3MDL_WHO_AM_I, &who, 1) != ESP_OK
        || who != 0x3D) {
        ESP_LOGE(TAG, "LIS3MDL not found (WHO_AM_I=0x%02X)", who);
        return PHANTOM_ERR_SENSOR;
    }
    /* OM=medium, DO=1 Hz, FAST_ODR=0, TEMP_EN=1 */
    i2c_write_reg(I2C_ADDR_LIS3MDL, LIS3MDL_CTRL_REG1, 0x90);
    /* FS=±4 gauss */
    i2c_write_reg(I2C_ADDR_LIS3MDL, LIS3MDL_CTRL_REG2, 0x00);
    /* Continuous conversion */
    i2c_write_reg(I2C_ADDR_LIS3MDL, LIS3MDL_CTRL_REG3, 0x00);
    ESP_LOGI(TAG, "LIS3MDL initialised");
    return PHANTOM_OK;
}

static phantom_err_t lis3mdl_read(int16_t *mx, int16_t *my, int16_t *mz)
{
    uint8_t raw[6];
    if (i2c_read_regs(I2C_ADDR_LIS3MDL, LIS3MDL_OUT_X_L | 0x80, raw, 6)
        != ESP_OK) {
        return PHANTOM_ERR_SENSOR;
    }
    *mx = (int16_t)((raw[1] << 8) | raw[0]);
    *my = (int16_t)((raw[3] << 8) | raw[2]);
    *mz = (int16_t)((raw[5] << 8) | raw[4]);
    return PHANTOM_OK;
}

/* =========================================================================
 * AT25SF321 Flash circular buffer
 * ========================================================================= */
#define FLASH_META_SECTOR    0u
#define FLASH_DATA_START     FLASH_SECTOR_SIZE
#define FLASH_TOTAL_SECTORS  ((4UL * 1024 * 1024) / FLASH_SECTOR_SIZE)

typedef struct {
    uint32_t magic;    /* 0xDEAD5A5A */
    uint32_t head;     /* write pointer (record index) */
    uint32_t tail;     /* read pointer  (record index) */
    uint32_t count;    /* number of valid records       */
    uint16_t crc16;
} flash_meta_t;

#define FLASH_META_MAGIC  0xDEAD5A5AUL

static spi_device_handle_t s_flash_spi = NULL;
static SemaphoreHandle_t   s_flash_mutex = NULL;

/* Track which flash sectors have been freshly erased to avoid re-erasing
 * valid data on a second wrap through the same sector.                    */
static uint32_t s_last_erased_sector = UINT32_MAX;

/* CRC-16/CCITT-FALSE */
static uint16_t crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (int j = 0; j < 8; j++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021)
                                 : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

/* SPI flash command wrappers (AT25SF321) */
#define FLASH_CMD_WRITE_ENABLE  0x06
#define FLASH_CMD_SECTOR_ERASE  0x20
#define FLASH_CMD_PAGE_PROGRAM  0x02
#define FLASH_CMD_READ          0x03
#define FLASH_CMD_READ_STATUS   0x05

static void flash_wait_ready(void)
{
    uint8_t tx[2] = { FLASH_CMD_READ_STATUS, 0 };
    uint8_t rx[2] = { 0 };
    do {
        spi_transaction_t t = {
            .length = 16, .tx_buffer = tx, .rx_buffer = rx
        };
        spi_device_transmit(s_flash_spi, &t);
    } while (rx[1] & 0x01);  /* WIP bit */
}

static void flash_write_enable(void)
{
    uint8_t tx = FLASH_CMD_WRITE_ENABLE;
    spi_transaction_t t = { .length = 8, .tx_buffer = &tx };
    spi_device_transmit(s_flash_spi, &t);
}

static void flash_sector_erase(uint32_t addr)
{
    flash_write_enable();
    uint8_t tx[4] = { FLASH_CMD_SECTOR_ERASE,
                      (uint8_t)(addr >> 16), (uint8_t)(addr >> 8),
                      (uint8_t)(addr) };
    spi_transaction_t t = { .length = 32, .tx_buffer = tx };
    spi_device_transmit(s_flash_spi, &t);
    flash_wait_ready();
}

static void flash_page_write(uint32_t addr, const uint8_t *data, size_t len)
{
    /* AT25SF321 page = 256 bytes; caller must ensure no page crossing */
    flash_write_enable();
    uint8_t hdr[4] = { FLASH_CMD_PAGE_PROGRAM,
                       (uint8_t)(addr >> 16), (uint8_t)(addr >> 8),
                       (uint8_t)(addr) };
    spi_transaction_t th = { .length = 32, .tx_buffer = hdr };
    spi_device_transmit(s_flash_spi, &th);

    spi_transaction_t td = { .length = len * 8, .tx_buffer = data };
    spi_device_transmit(s_flash_spi, &td);
    flash_wait_ready();
}

static void flash_read(uint32_t addr, uint8_t *buf, size_t len)
{
    uint8_t cmd[4] = { FLASH_CMD_READ,
                       (uint8_t)(addr >> 16), (uint8_t)(addr >> 8),
                       (uint8_t)(addr) };
    spi_transaction_t tc = { .length = 32, .tx_buffer = cmd };
    spi_device_transmit(s_flash_spi, &tc);

    spi_transaction_t td = { .length = len * 8, .rx_buffer = buf };
    spi_device_transmit(s_flash_spi, &td);
}

/* Circular buffer state */
static flash_meta_t s_meta = { 0 };

static void meta_save(void)
{
    s_meta.magic = FLASH_META_MAGIC;
    s_meta.crc16 = crc16((const uint8_t *)&s_meta,
                          sizeof(s_meta) - sizeof(uint16_t));
    flash_sector_erase(FLASH_META_SECTOR * FLASH_SECTOR_SIZE);
    flash_page_write(FLASH_META_SECTOR * FLASH_SECTOR_SIZE,
                     (const uint8_t *)&s_meta, sizeof(s_meta));
}

static void meta_load(void)
{
    flash_read(FLASH_META_SECTOR * FLASH_SECTOR_SIZE,
               (uint8_t *)&s_meta, sizeof(s_meta));
    uint16_t calc = crc16((const uint8_t *)&s_meta,
                           sizeof(s_meta) - sizeof(uint16_t));
    if (s_meta.magic != FLASH_META_MAGIC || s_meta.crc16 != calc) {
        ESP_LOGW(TAG, "Flash metadata invalid – reinitialising buffer");
        memset(&s_meta, 0, sizeof(s_meta));
        meta_save();
    }
}

static void buffer_append(const sensor_record_t *rec)
{
    if (!s_flash_mutex) return;
    xSemaphoreTake(s_flash_mutex, portMAX_DELAY);

    uint32_t addr = FLASH_DATA_START +
                    (s_meta.head % LOG_RECORDS_MAX) * SENSOR_RECORD_SIZE;

    /* Erase sector only when entering a new sector for the first time
     * (identified by sector base address ≠ last erased sector).          */
    uint32_t sector_base = (addr / FLASH_SECTOR_SIZE) * FLASH_SECTOR_SIZE;
    if (sector_base != s_last_erased_sector) {
        flash_sector_erase(sector_base);
        s_last_erased_sector = sector_base;
    }

    flash_page_write(addr, (const uint8_t *)rec, SENSOR_RECORD_SIZE);

    s_meta.head = (s_meta.head + 1) % LOG_RECORDS_MAX;
    if (s_meta.count < LOG_RECORDS_MAX) {
        s_meta.count++;
    } else {
        /* Buffer full – advance tail (oldest data overwritten) */
        s_meta.tail = (s_meta.tail + 1) % LOG_RECORDS_MAX;
    }
    meta_save();

    xSemaphoreGive(s_flash_mutex);
}

/* =========================================================================
 * Dead-reckoning state
 * ========================================================================= */
static dead_reckoning_t s_pos      = { 0 };
static SemaphoreHandle_t s_pos_mutex = NULL;

/* Simple complementary filter constants */
#define DR_DT_IMU   0.1f    /* 10 Hz sample period */
#define EARTH_R     6371000.0   /* Earth radius in metres */
#define DEG2RAD(x)  ((x) * M_PI / 180.0)
#define RAD2DEG(x)  ((x) * 180.0 / M_PI)

static void dr_update(int16_t ax, int16_t ay, int16_t az,
                       int16_t gx, int16_t gy, int16_t gz,
                       int16_t mx, int16_t my)
{
    /* Convert to SI: accel LSB = 0.061 mg, gyro LSB = 4.375 mdps */
    float ax_ms2 = ax * 0.000061f * 9.81f;
    float ay_ms2 = ay * 0.000061f * 9.81f;
    (void)az;

    float gz_rads = gz * 0.000004375f * (float)M_PI / 180.0f;

    xSemaphoreTake(s_pos_mutex, portMAX_DELAY);

    /* Integrate gyro Z for heading (crude – no tilt compensation) */
    s_pos.heading_deg += RAD2DEG(gz_rads * DR_DT_IMU);
    if (s_pos.heading_deg <   0.0f) s_pos.heading_deg += 360.0f;
    if (s_pos.heading_deg > 360.0f) s_pos.heading_deg -= 360.0f;

    /* Magnetic heading correction (simple) */
    if (mx != 0 || my != 0) {
        float mag_heading = RAD2DEG(atan2f((float)my, (float)mx));
        if (mag_heading < 0) mag_heading += 360.0f;
        /* Complementary filter: 95% gyro, 5% mag */
        s_pos.heading_deg = 0.95f * s_pos.heading_deg +
                             0.05f * mag_heading;
    }

    /* Integrate acceleration → velocity → position */
    float head_rad = DEG2RAD(s_pos.heading_deg);
    float vx = ax_ms2 * DR_DT_IMU;  /* rough: assume previous v=0 */
    float vy = ay_ms2 * DR_DT_IMU;

    /* Ground speed (magnitude) */
    s_pos.speed_ms = sqrtf(vx * vx + vy * vy);

    /* Position delta (metres) projected onto heading */
    float delta_n = (vx * cosf(head_rad) - vy * sinf(head_rad)) * DR_DT_IMU;
    float delta_e = (vx * sinf(head_rad) + vy * cosf(head_rad)) * DR_DT_IMU;

    /* Convert metres to degrees */
    s_pos.latitude  += RAD2DEG(delta_n / EARTH_R);
    s_pos.longitude += RAD2DEG(delta_e / (EARTH_R * cos(DEG2RAD(s_pos.latitude))));

    xSemaphoreGive(s_pos_mutex);
}

/* =========================================================================
 * RTOS tasks
 * ========================================================================= */
static volatile bool s_tasks_running = false;
static TaskHandle_t  s_imu_task  = NULL;
static TaskHandle_t  s_baro_task = NULL;

/* Shared baro/temp values (updated at 1 Hz by baro_mag_task) */
static volatile int16_t s_pressure_pa10 = 0;
static volatile int16_t s_temp_c10      = 0;

/* Shared magnetometer sample (updated at 1 Hz, read by IMU task) */
static volatile int16_t s_mx = 0, s_my = 0, s_mz = 0;
{
    (void)arg;
    uint32_t sample_count = 0;

    while (s_tasks_running) {
        int16_t ax, ay, az, gx, gy, gz;
        if (lsm6dso_read(&ax, &ay, &az, &gx, &gy, &gz) == PHANTOM_OK) {
            /* Update dead-reckoning */
            dr_update(ax, ay, az, gx, gy, gz, s_mx, s_my);

            /* Build and store sensor record every 10th sample (1 Hz) */
            if (sample_count % 10 == 0) {
                sensor_record_t rec;
                memset(&rec, 0, sizeof(rec));
                rec.magic            = SENSOR_RECORD_MAGIC;
                rec.accel_x          = ax;
                rec.accel_y          = ay;
                rec.accel_z          = az;
                rec.gyro_x           = gx;
                rec.gyro_y           = gy;
                rec.gyro_z           = gz;
                rec.mag_x            = s_mx;
                rec.mag_y            = s_my;
                rec.mag_z            = s_mz;
                rec.pressure_pa10    = s_pressure_pa10;
                rec.temperature_c10  = s_temp_c10;
                rec.crc16 = crc16((const uint8_t *)&rec,
                                   SENSOR_RECORD_SIZE - sizeof(uint16_t));
                buffer_append(&rec);
            }
            sample_count++;
        }
        vTaskDelay(pdMS_TO_TICKS(100));  /* 10 Hz */
    }
    vTaskDelete(NULL);
}

static void baro_mag_task_fn(void *arg)
{
    (void)arg;
    while (s_tasks_running) {
        /* Barometer */
        int32_t press_raw = 0;
        int16_t temp_raw  = 0;
        lps22hh_read(&press_raw, &temp_raw);

        /* Update shared pressure/temp for IMU task CRC inclusion */
        float press_pa = (float)press_raw / 4096.0f;  /* LPS22HH scale */
        s_pressure_pa10 = (int16_t)(press_pa * 10.0f);
        /* LPS22HH temp LSB = 0.01 °C; convert to 0.1 °C units */
        s_temp_c10 = (int16_t)(temp_raw / 10);

        /* Magnetometer */
        int16_t mx = 0, my = 0, mz = 0;
        lis3mdl_read(&mx, &my, &mz);
        s_mx = mx; s_my = my; s_mz = mz;

        /* Update altitude estimate from barometric pressure */
        /* p0 = 101325 Pa (sea level), barometric formula */
        if (press_pa > 0.0f) {
            float alt = 44330.0f * (1.0f - powf(press_pa / 101325.0f,
                                                  1.0f / 5.255f));
            xSemaphoreTake(s_pos_mutex, portMAX_DELAY);
            s_pos.altitude_m = alt;
            xSemaphoreGive(s_pos_mutex);
        }

        vTaskDelay(pdMS_TO_TICKS(1000));  /* 1 Hz */
    }
    vTaskDelete(NULL);
}

/* =========================================================================
 * Public API
 * ========================================================================= */

phantom_err_t sensors_init(void)
{
    /* I2C should already be up from crypto_init().
     * Initialise all three sensors.                   */
    phantom_err_t err;
    err = lsm6dso_init();  if (err != PHANTOM_OK) return err;
    err = lps22hh_init();  if (err != PHANTOM_OK) return err;
    err = lis3mdl_init();  if (err != PHANTOM_OK) return err;

    /* SPI flash */
    spi_device_interface_config_t flash_cfg = {
        .clock_speed_hz = 10000000,
        .mode           = 0,
        .spics_io_num   = PIN_FLASH_CS,
        .queue_size     = 4,
    };
    if (spi_bus_add_device(SPI2_HOST, &flash_cfg, &s_flash_spi) != ESP_OK) {
        return PHANTOM_ERR_FLASH;
    }

    s_flash_mutex = xSemaphoreCreateMutex();
    s_pos_mutex   = xSemaphoreCreateMutex();

    meta_load();

    memset(&s_pos, 0, sizeof(s_pos));

    ESP_LOGI(TAG, "Sensors initialised, buffer has %" PRIu32 " records",
             s_meta.count);
    return PHANTOM_OK;
}

phantom_err_t sensors_start_tasks(void)
{
    s_tasks_running = true;

    if (xTaskCreate(imu_task_fn, "imu", 4096, NULL, 6, &s_imu_task) != pdPASS) {
        return PHANTOM_ERR_SENSOR;
    }
    if (xTaskCreate(baro_mag_task_fn, "baro_mag", 2048, NULL, 5,
                    &s_baro_task) != pdPASS) {
        return PHANTOM_ERR_SENSOR;
    }
    ESP_LOGI(TAG, "Sensor tasks started");
    return PHANTOM_OK;
}

void sensors_stop_tasks(void)
{
    s_tasks_running = false;
    vTaskDelay(pdMS_TO_TICKS(200));
}

void sensors_seed_gps(double lat, double lon, float alt, uint32_t ts)
{
    xSemaphoreTake(s_pos_mutex, portMAX_DELAY);
    s_pos.latitude   = lat;
    s_pos.longitude  = lon;
    s_pos.altitude_m = alt;
    s_pos.timestamp  = ts;
    s_pos.gps_seeded = true;
    xSemaphoreGive(s_pos_mutex);
    ESP_LOGI(TAG, "GPS seed: %.6f, %.6f", lat, lon);
}

phantom_err_t sensors_get_position(dead_reckoning_t *pos)
{
    if (!pos) return PHANTOM_ERR_PARAM;
    xSemaphoreTake(s_pos_mutex, portMAX_DELAY);
    memcpy(pos, &s_pos, sizeof(*pos));
    xSemaphoreGive(s_pos_mutex);
    return PHANTOM_OK;
}

phantom_err_t sensors_get_beacon(phantom_beacon_t *beacon)
{
    if (!beacon) return PHANTOM_ERR_PARAM;

    dead_reckoning_t pos;
    sensors_get_position(&pos);

    beacon->latitude_1e6  = (int32_t)(pos.latitude  * 1e6);
    beacon->longitude_1e6 = (int32_t)(pos.longitude * 1e6);
    beacon->timestamp     = pos.timestamp;
    beacon->flags = pos.gps_seeded ? BEACON_FLAG_GPS_VALID
                                   : BEACON_FLAG_DEAD_RECK;
    memset(beacon->sig_trunc, 0, sizeof(beacon->sig_trunc));
    return PHANTOM_OK;
}

int sensors_flush_buffer(bool use_lora)
{
    /* Placeholder – actual implementation calls lora_tx_beacon or BLE update
     * for each buffered record batch. Returns count flushed.              */
    (void)use_lora;
    ESP_LOGI(TAG, "Buffer flush: %" PRIu32 " records pending", s_meta.count);
    return (int)s_meta.count;
}

uint32_t sensors_buffer_count(void)
{
    return s_meta.count;
}
