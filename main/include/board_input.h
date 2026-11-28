#pragma once

typedef enum {
    INPUT_NONE = 0,
    INPUT_BOOT_LONG,      /* PTT begins */
    INPUT_BOOT_RELEASE,   /* PTT ends */
    INPUT_PWR_CLICK,      /* toggle FREQ / VOL */
    INPUT_PWR_HOLD,       /* held 2 s: clean shutdown */
} input_event_t;

void board_input_init(void);
input_event_t board_input_get_event(void);
