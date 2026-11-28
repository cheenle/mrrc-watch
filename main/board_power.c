/*
 * Power — AXP2101 PMIC on the shared I2C bus (0x34).
 *
 * Minimal, read-mostly driver: this board boots with the rails already set by
 * the PMIC defaults, so we only need battery state for the UI.  The register
 * numbers come from the AXP2101 datasheet / XPowersLib (Waveshare's own
 * example 01_AXP2101 uses XPowersLib for the same chip):
 *
 *   0x00  PMU status 1        bit 3 = VBUS good, bit 5 = battery present
 *   0x01  PMU status 2        bit 2..4 = charge state (1 = charging, ...)
 *   0xA4  fuel gauge high byte (percent, when the gauge is enabled)
 *   0xA5  fuel gauge low byte
 */
#include "board.h"
#include "board_pins.h"

#include "esp_log.h"

static const char *TAG = "power";

static i2c_master_dev_handle_t s_dev;
static uint8_t s_status1, s_status2;

static esp_err_t rd(uint8_t reg, uint8_t *buf, size_t n)
{
    if (!s_dev) return ESP_ERR_INVALID_STATE;
    return i2c_master_transmit_receive(s_dev, &reg, 1, buf, n, 100);
}

void board_power_dump(void)
{
    if (!s_dev) return;
    uint8_t ldo[1] = { 0 }, v[8] = { 0 };
    rd(0x90, ldo, 1);
    rd(0x92, v, sizeof v);
    ESP_LOGI(TAG, "LDO enable 0x90=0x%02x  [ALDO1..4=0x92..0x95 BLDO1..2=0x96..0x97 "
             "CPUSLDO=0x98 DLDO1=0x99]", ldo[0]);
    ESP_LOGI(TAG, "rail volts: %u %u %u %u | %u %u | %u %u (x100 mV)",
             v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
}

esp_err_t board_power_init(i2c_master_bus_handle_t bus)
{
    if (!bus) return ESP_ERR_INVALID_ARG;
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = I2C_ADDR_AXP2101,
        .scl_speed_hz    = 100 * 1000,
    };
    esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AXP2101 not on the bus (%s)", esp_err_to_name(err));
        return err;
    }
    uint8_t id = 0;
    rd(0x03, &id, 1);                      /* chip ID: 0x4A on AXP2101 */
    ESP_LOGI(TAG, "AXP2101 chip id 0x%02x (expect 0x4a)", id);

    board_power_dump();
    return ESP_OK;
}

/* Software power-off.
 *
 * AXP2101 register 0x10 (COMMON_CONFIG) bit 0 turns every rail off except VRTC —
 * that is exactly what XPowersLib's AXP2101::shutdown() writes, and it is the
 * same register whose bit 1 is a restart.  Read-modify-write so the other
 * COMMON_CONFIG bits (power-on levels, etc.) are preserved.
 *
 * This is what makes a 2 s press of PWR a clean shutdown; the PMIC's own ~6 s
 * hardware path still works and cannot be intercepted by firmware. */
esp_err_t board_power_off(void)
{
    if (!s_dev) return ESP_ERR_INVALID_STATE;
    uint8_t reg = 0x10, v = 0;
    esp_err_t err = rd(reg, &v, 1);
    if (err != ESP_OK) return err;
    v |= 0x01;
    uint8_t b[2] = { 0x10, v };
    err = i2c_master_transmit(s_dev, b, 2, 100);
    ESP_LOGW(TAG, "power off requested (reg 0x10 = 0x%02x)", v);
    return err;
}

bool board_power_vbus(void)
{
    if (rd(0x00, &s_status1, 1) != ESP_OK) return false;
    return (s_status1 & 0x08) != 0;        /* VBUS good */
}

bool board_power_charging(void)
{
    if (rd(0x01, &s_status2, 1) != ESP_OK) return false;
    /* bits 2..4: 1 = trickle, 2 = pre-charge, 3 = constant current, 4 = CV */
    uint8_t st = (s_status2 >> 2) & 0x07;
    return st >= 1 && st <= 4;
}

int board_power_battery_pct(void)
{
    uint8_t g[2] = { 0, 0 };
    if (rd(0xA4, g, 2) != ESP_OK) return -1;
    int pct = g[0];
    if (pct < 0 || pct > 100) return -1;
    return pct;
}
