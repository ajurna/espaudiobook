# Third-party code

Project code (`sidecar/`, `player/src/`) is GPL-3.0, see `LICENSE`. `player/lib/` holds vendored code that
keeps its own license; the libraries in the last group are not committed (they are linked in from Waveshare's
demo package, see README).

| Files | License | Source |
|---|---|---|
| `player/lib/esp_lcd_st77916/*` | Apache-2.0, Espressif (SPDX headers preserved in the files) | Espressif's `esp_lcd_st77916` component (modified: panel sleep added, see README), via https://github.com/nishad2m8/WS-1.85C |
| `player/lib/Display_ST77916/*`, `I2C_Driver/*`, `TCA9554PWR/*`, `Touch_CST816/*`, `LVGL_Driver/*`, `SD_Card/*`, `BAT_Driver/*`, `Wireless/*`, `Audio_PCM5101/*` | **no license notice in the source** - Waveshare example code, left as unknown, not relicensed. `SD_Card` and `Display_ST77916` are modified (see README) | https://github.com/waveshareteam/ESP32-S3-Touch-LCD-1.85C, via https://github.com/nishad2m8/WS-1.85C |
| `player/lib/ui/*` (player screen, generated with EEZ Studio, fonts and images) | **no license notice in the source** - from nishad2m8's player project, left as unknown | https://github.com/nishad2m8/WS-1.85C |
| Montserrat fonts (`lv_font_montserrat_14/16/18`, built into LVGL, used by the menu) | SIL OFL 1.1 | https://fonts.google.com/specimen/Montserrat |
| LVGL 8.3.10 (not committed) | MIT | https://github.com/lvgl/lvgl |
| ESP32-audioI2S 2.0.0 (not committed) | GPL-3.0 | https://github.com/schreibfaul1/ESP32-audioI2S |
| `es8311` (not committed) | Apache-2.0, Espressif (SPDX headers) | Espressif's ES8311 codec driver, via https://github.com/nishad2m8/WS-1.85C |
| `Audio_ES8311` (not committed) | **no license notice in the source** - Waveshare example code | https://github.com/nishad2m8/WS-1.85C |
| ArduinoJson 7 (PlatformIO dependency) | MIT | https://github.com/bblanchon/ArduinoJson |
| Arduino core / ESP-IDF (toolchain, not committed) | LGPL-2.1, Apache-2.0 and mixed | https://github.com/pioarduino/platform-espressif32 |

The compiled firmware is GPL-3.0 covered because it links ESP32-audioI2S. A permissive build would mean
swapping that library; the player only uses `Audio.h`'s public API from `src/AudioPlayer.cpp` and
`src/UIController.cpp`, so the swap is contained there.
