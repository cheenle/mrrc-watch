/*
 * Buttons — BOOT (GPIO0, active low) and PWR (GPIO10, active high).
 *
 * Gestures, matching the Passport's control model:
 *   BOOT long press (>= 600 ms)   PTT, from the moment the threshold is crossed
 *   BOOT release                  unkey
 *   PWR short click               toggle FREQ <-> VOL
 *
 * BOOT is also the download strap, so it is only ever read here; nothing else
 * in the firmware touches GPIO0.
 *
 * PWR is not used as a power button on purpose: holding it ~6 s is wired to the
 * AXP2101's own power-off, which no firmware action can intercept.
 */
#include "board.h"
#include "board_pins.h"
#include "board_input.h"

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "btn";

#define LONG_MS      600
#define TICK_MS      10

static QueueHandle_t s_q;

static void push(input_event_t ev)
{
    if (s_q) xQueueSend(s_q, &ev, 0);
}

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

static void input_task(void *arg)
{
    /* One pull direction per pin.  Configuring both pulls on a single pad is
     * what made the transmitter key itself: BOOT (active low) wants a pull-up,
     * PWR (active high) wants a pull-down, and enabling both on the same pin
     * left it reading "pressed" often enough to fire PTT on its own (measured:
     * PTT ON/OFF pairs with nobody touching the board). */
    gpio_config_t boot_io = {
        .pin_bit_mask = 1ULL << PIN_BTN_BOOT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&boot_io);

    gpio_config_t pwr_io = {
        .pin_bit_mask = 1ULL << PIN_BTN_PWR,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&pwr_io);

    bool boot_down = false, boot_fired = false;
    bool pwr_down = false, pwr_fired = false;
    int64_t boot_at = 0, pwr_at = 0;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(TICK_MS));
        const int64_t t = now_ms();

        const bool b = (gpio_get_level(PIN_BTN_BOOT) == 0);
        if (b && !boot_down) { boot_down = true; boot_fired = false; boot_at = t; }
        else if (!b && boot_down) {
            boot_down = false;
            if (boot_fired) push(INPUT_BOOT_RELEASE);
            boot_fired = false;
        }
        if (boot_down && !boot_fired && t - boot_at >= LONG_MS) {
            boot_fired = true;
            push(INPUT_BOOT_LONG);
        }

        const bool p = (gpio_get_level(PIN_BTN_PWR) != 0);
        if (p && !pwr_down) { pwr_down = true; pwr_fired = false; pwr_at = t; }
        else if (!p && pwr_down) {
            pwr_down = false;
            if (!pwr_fired && t - pwr_at < 1500) push(INPUT_PWR_CLICK);
        }
        /* Two thresholds on PWR:
         *   2 s  -> INPUT_PWR_HOLD, a clean software shutdown through the PMIC
         *   6 s  -> the AXP2101's own hardware power-off, which firmware cannot
         *           intercept; nothing to do here but not treat it as a click.
         */
        if (pwr_down && !pwr_fired && t - pwr_at >= 2000) {
            pwr_fired = true;
            push(INPUT_PWR_HOLD);
        }
    }
}

void board_input_init(void)
{
    s_q = xQueueCreate(16, sizeof(input_event_t));
    xTaskCreatePinnedToCore(input_task, "btn", 3072, NULL, 6, NULL, 0);
    ESP_LOGI(TAG, "buttons: BOOT gpio%d=%d (long = PTT), PWR gpio%d=%d (click = mode)",
             PIN_BTN_BOOT, gpio_get_level(PIN_BTN_BOOT),
             PIN_BTN_PWR, gpio_get_level(PIN_BTN_PWR));
}

input_event_t board_input_get_event(void)
{
    input_event_t ev = INPUT_NONE;
    if (s_q) xQueueReceive(s_q, &ev, 0);
    return ev;
}
