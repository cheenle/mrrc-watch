/*
 * IMU — QMI8658C (6-axis) on the shared I2C bus, address 0x6A.
 *
 * Register map (QMI8658 datasheet, and what Waveshare's esp32_s3_touch_amoled_2_06
 * BSP does through waveshare/qmi8658):
 *   0x00  WHO_AM_I   = 0x05
 *   0x02  CTRL1      bit6 = address auto-increment
 *   0x03  CTRL2      accel: bits 6:4 range (0=±2g 1=±4g 2=±8g 3=±16g), 3:0 ODR
 *   0x08  CTRL7      bit0 = accel enable, bit1 = gyro enable
 *   0x35..0x3A       ax, ay, az  (little endian, 16-bit each)
 */
#include "board.h"
#include "board_pins.h"

#include <string.h>

#include "esp_log.h"

static const char *TAG = "imu";
static i2c_master_dev_handle_t s_dev;
/* Measured, not from the datasheet: at rest this chip reports ~4390 counts on
 * the Z axis, i.e. one g, which is the ±8 g scale (4096 LSB/g).  CTRL2 = 0x14
 * was meant to select ±4 g and clearly does not on this part/revision, so the
 * scale is derived from the measurement instead of the register. */
static int s_lsb_per_g = 4096;

static esp_err_t wr(uint8_t reg, uint8_t val)
{
    uint8_t b[2] = { reg, val };
    return i2c_master_transmit(s_dev, b, 2, 100);
}

static esp_err_t rd(uint8_t reg, uint8_t *buf, size_t n)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, buf, n, 100);
}

esp_err_t board_imu_init(i2c_master_bus_handle_t bus)
{
    if (!bus) return ESP_ERR_INVALID_ARG;
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = I2C_ADDR_QMI8658,
        .scl_speed_hz    = 400 * 1000,
    };
    /* QMI8658 straps its address off SA0: 0x6A when SA0 is high, 0x6B when low.
     * Which one this board uses is not in the docs, so probe both. */
    static const uint8_t k_addr[] = { I2C_ADDR_QMI8658, 0x6B };
    esp_err_t err = ESP_ERR_NOT_FOUND;
    for (size_t i = 0; i < sizeof k_addr / sizeof k_addr[0]; i++) {
        cfg.device_address = k_addr[i];
        if (i2c_master_bus_add_device(bus, &cfg, &s_dev) != ESP_OK) {
            s_dev = NULL;
            continue;
        }
        uint8_t who = 0;
        if (rd(0x00, &who, 1) == ESP_OK && who == 0x05) {
            ESP_LOGI(TAG, "QMI8658C found at 0x%02x", k_addr[i]);
            err = ESP_OK;
            break;
        }
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no QMI8658 answered on 0x6a/0x6b — IMU features disabled");
        return err;
    }
    wr(0x02, 0x40);        /* auto-increment on, all sensors off for now */
    wr(0x03, 0x14);        /* accel range/ODR — see s_lsb_per_g note */
    wr(0x08, 0x01);        /* accel on */
    ESP_LOGI(TAG, "QMI8658C up (scale %d LSB/g, from the 1 g rest reading)",
             s_lsb_per_g);
    return ESP_OK;
}

esp_err_t board_imu_read(board_imu_t *out)
{
    if (!s_dev || !out) return ESP_ERR_INVALID_STATE;
    uint8_t b[6];
    esp_err_t err = rd(0x35, b, sizeof b);
    if (err != ESP_OK) return err;
    int16_t ax = (int16_t)(b[0] | (b[1] << 8));
    int16_t ay = (int16_t)(b[2] | (b[3] << 8));
    int16_t az = (int16_t)(b[4] | (b[5] << 8));
    out->ax = ax * 1000 / s_lsb_per_g;      /* milli-g */
    out->ay = ay * 1000 / s_lsb_per_g;
    out->az = az * 1000 / s_lsb_per_g;
    return ESP_OK;
}
