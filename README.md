# MRRC Watch — Waveshare ESP32-S3-Touch-AMOLED-2.06 terminal

Board bring-up for the **Waveshare ESP32-S3-Touch-AMOLED-2.06** (watch-shaped
dev board). This is the base layer the MRRC handheld terminal would sit on: it
brings up every peripheral and proves each one on screen, without LVGL.

## Board facts (measured on this unit)

| item | value |
|---|---|
| SoC | ESP32-S3 QFN56 v0.2, 240 MHz, 8 MB **octal** PSRAM (R8) |
| flash | **32 MB** (GigaDevice, id `c8 4019`) |
| display | 2.06" AMOLED **410 × 502**, SH8601/CO5300-class controller, **QSPI** |
| touch | FT3168 (FT5x06-compatible) at I2C `0x38`; some units ship CST820B at `0x15` |
| audio | ES8311 (DAC → NS4150B → speaker) + ES7210 (ADC ← mic), one shared I2S |
| PMIC | AXP2101 at `0x34` (fuel gauge + rail control) |
| IMU / RTC | QMI8658C `0x6A` / PCF85063ATL `0x51` (not driven yet) |
| MAC | `44:bd:8d:77:8b:94` |

## Status

| subsystem | state | measured |
|---|---|---|
| display 410×502 | ✅ | 45 fps with dirty-rect flush (7 fps full-frame) |
| touch FT3168 | ✅ | reports coordinates, INT-gated (no I2C traffic when idle) |
| speaker ES8311 + PA | ✅ | 440/880 Hz boot chirp |
| microphone ES7210 | ✅ | −25 … −54 dBFS for speech, **both** channels live |
| PMIC AXP2101 | ✅ | all rails on (`0x90=0xff`), battery %, VBUS |
| IMU QMI8658C | ✅ | **at 0x6B**, not 0x6A (SA0 strapped low on this unit) |
| RTC PCF85063ATL | ✅ | ticks (verified 2 s/2 s), survives reboots |
| SD card | ⬜ | not driven yet |

### Transmit chain: three levels that were all wrong

Measured while transmitting, in this order:

1. **The radio's USB audio playback mixer was at −20 dB** (`amixer -c 0 sget
   Speaker`: `17 [46%] [-20.00 dB]`).  The server writes TX audio to that
   device, so the modulator saw 20 dB less than intended: unmodulated carrier
   0.3-0.5 W.  `amixer -c 0 sset Speaker 37` (0 dB) and the same speech reached
   12-16 W peak.  This is a *box* setting, not a firmware one: it is persisted
   with `sudo alsactl store` (previous state backed up alongside), and both
   restore paths then cover it — `sound.target` pulls `alsa-restore.service` at
   boot, and udev `90-alsa-restore.rules` runs `alsactl restore` when the card
   is re-added.
2. **The uplink had a 20-30 dB crest factor**, so the FT-710's ALC only spiked at
   the start of each word (31 %) and stayed at 0 % in between: normalising peaks
   cannot raise average power.  Fixed in firmware with a single-band TX AGC
   (3 ms attack / 250 ms release, up to +18 dB makeup) plus a soft limiter.
   Target −11 dBFS: at −6 dBFS the ALC pegged at 30-38 % and splattered.
3. **The ES7210 sat at 24 dB**, which put the uplink peak at −12 dBFS before the
   server's own +5 dB TX gain — i.e. clipping.  18 dB leaves 13 dB of headroom
   (`CONFIG_MRRC_MIC_GAIN_DB`).

The TX panel shows POWER and SWR as 64 px / 22 px numerals with ID, VD, ALC and
the seconds keyed; the scope and waterfall are cleared while keyed because there
is no live data for them.

### The panel is round-cornered — R = 111 px

From Waveshare's own `examples/esp-idf/04_Immersive_block/main/main.c`:
`SCREEN_WIDTH_MM 33.09`, `SCREEN_HEIGHT_MM 41.51`, `CORNER_RADIUS_MM 9.2`.
For 410 × 502 px that is 12.09 px/mm and **a 111 px corner radius — 27 % of the
screen width**. Measured visible span per row:

| y | visible x | usable for text |
|---|---|---|
| 0 | 111 … 298 | nothing left of x=111 |
| 24 | 42 … 367 | from x=44 |
| 50 | 18 … 391 | from x=20 |
| 111 … 390 | 0 … 409 | full width |
| 478 | 44 … 365 | up to x=365 |
| 490 | 63 … 346 | up to x=346 |

Consequences baked into `ui.c`:

* the top bar starts at **y = 24** and the bottom bar ends at **y = 476** —
  a full-width bar at y = 0 would lose its text entirely (`inset = 111`);
* bars are filled row by row with `corner_inset(y)`, so they follow the curve
  instead of being clipped by it;
* side text inside those bars sits at `MX = 44` px, and the scale labels use
  `corner_inset(Y_SCALE) + 8`;
* `mask_corners()` blacks out everything outside the rounded rect, so no
  framebuffer content bleeds into the bezel;
* waterfall rows near the bottom curve are drawn between the insets.

### Things this board does differently

* The I2S bus must run at **16 kHz with the mic in 2-channel mode** — that is
  what Waveshare's own examples do (`CODEC_DEFAULT_SAMPLE_RATE/_CHANNEL`).
  Asking the ES7210 for audio at 48 kHz returned silence.
* The microphone level is genuinely low: speech peaks around 60–800 counts of
  32768, i.e. −54…−33 dBFS. A full-scale meter reads 0 %, so the UI scales to
  1000 counts and the log prints dBFS.
* `ES7210` needs `mic_selected` set, otherwise the ADC streams silence without
  complaining (`Enable ES7210_INPUT_MIC1/2` in the log is the tell).
* QMI8658 answers on **0x6B** here, although the datasheet default is 0x6A —
  both are probed.
* Boot diagnostics are replayed at 6 s: a console attached after the USB-CDC
  re-enumeration otherwise misses them entirely.

## Pin map

From the Waveshare GPIO table and their BSP (v2.0.1) — the two agree.

```text
Display (QSPI)   SCLK 11   D0 4  D1 5  D2 6  D3 7   CS 12   RST 8   TE 13
Touch            SCL 14    SDA 15   RST 9    INT 38
Audio            MCLK 16   BCLK 41  WS 45    DOUT 40 (→ES8311)   DIN 42 (←ES7210)   PA 46
Buttons          BOOT 0 (low = pressed)      PWR 10 (high = pressed)
Micro SD         CMD 1     CLK 2    D0 3     CS 17
USB              D- 19     D+ 20
```

The panel's RAM is 432 × 502 and the 410 px window starts at x = 22, which is
why the driver calls `esp_lcd_panel_set_gap(0x16, 0)` after init.

## Build

```bash
export https_proxy=http://192.168.1.6:8888 http_proxy=$https_proxy   # this network
source ~/esp-idf/export.sh
idf.py set-target esp32s3
idf.py build                        # app ≈ 360 KB (the 64 px font is 145 KB of it)
```

Managed components (pulled on first build): `waveshare/esp_lcd_sh8601`,
`espressif/esp_lcd_touch{,_ft5x06,_cst816s}`, `espressif/esp_codec_dev`.

## Flash

```bash
esptool.py -p /dev/ttyACM0 -b 921600 write_flash \
  --flash_mode dout --flash_size 16MB --flash_freq 80m \
  0x0     build/bootloader/bootloader.bin \
  0x8000  build/partition_table/partition-table.bin \
  0x10000 build/mrrc_watch.bin
```

**`--flash_mode dout` is not a typo.** Flashing the same images with
`--flash_mode qio` produced a boot loop:

```text
rst:0x7 (TG0WDT_SYS_RST), boot:0x2b (SPI_FAST_FLASH_BOOT)
load:0x3fce2820,len:0x16d0
ets_loader.c 78
```

The factory bootloader header is `e9 03 02 4f` — **DOUT, 16 MB** — and the ROM
only brings the flash up correctly with that mode on this board. Mirror it.

## Restore the factory firmware

`~/amoled206-backup-20261127/amoled206_flash_32MB.bin` (kept under its original name) is a full 32 MB dump
(SHA256 in `sha256.txt`), including the factory app, wake-word models and NVS:

```bash
esptool.py -p /dev/ttyACM0 -b 921600 write_flash 0x0 amoled206_flash_32MB.bin
```

## Layout

```
main/
├── app_main.c        boot order + 10 Hz demo loop (touch, mic, PMIC, UI)
├── board_display.c   SH8601 QSPI, PSRAM framebuffer, 32-line DMA bands
├── board_touch.c     FT3168 / CST820B probe, INT-gated reads
├── board_audio.c     ES8311 + ES7210, 48 kHz duplex, 3:1 mic decimation
├── board_power.c     AXP2101 status + fuel gauge
├── ui.c              410×502 hand-drawn screen (no LVGL)
├── ui_font.c/.h      baked bold fonts (64 / 22 / 15 px)
├── ui_fonts.c        generated by tools/gen_font.py
└── include/board*.h  pin map + driver API
```

## Next

* Draw the MRRC terminal UI on this panel (frequency, spectrum, waterfall).
* QMI8658 for tilt/step, PCF85063 for the clock.
* Drive the SD card and use it for waterfall history.
* Raise the QSPI clock above 40 MHz (the current cap) once the panel is known
  to be happy with it — that is the only remaining limiter on frame rate.
