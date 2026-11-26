#include "Power.h"
#include "config.h"
#include "AudioPlayer.h"
#include "Display_ST77916.h"
#include "I2C_Driver.h"
#include "SD_Card.h"
#include <WiFi.h>
#include "esp_sleep.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_task_wdt.h"

#define WAKE_PIN GPIO_NUM_4   // CST816 INT: pulses low on a touch, pulled up otherwise

extern esp_lcd_panel_handle_t panel_handle;   // Display_ST77916.cpp

static volatile bool sleepRequested = false;

// Held low through deep sleep so the amp and the backlight stay off; a held pin keeps its level after the
// wake-up boot too, so they are released before anything drives them.
static const gpio_num_t HELD[] = {(gpio_num_t)AMP_ENABLE_PIN, (gpio_num_t)LCD_Backlight_PIN};

void Power_Init() {
    for (gpio_num_t p : HELD) gpio_hold_dis(p);
    gpio_deep_sleep_hold_dis();
    if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0) Serial.println("sleep: woken by a touch");
}

void Power_DisplayOff() {
    Set_Backlight(0);
    if (panel_handle) {
        esp_lcd_panel_disp_on_off(panel_handle, false);
        esp_lcd_panel_disp_sleep(panel_handle, true);   // sleep-in: the controller's own low-power state
    }
}

void Power_RequestSleep() {
    sleepRequested = true;
}

bool Power_SleepRequested() {
    return sleepRequested;
}

#ifdef HARDWARE_V2
// ES8311 power-down (Espressif's own suspend sequence): DAC, ADC and their analog parts off, clocks stopped.
// The boot after waking re-runs the codec's full init, so nothing here has to be undone.
static void codecSuspend() {
    static const uint8_t seq[][2] = {
        {0x32, 0x00}, {0x17, 0x00}, {0x0E, 0xFF}, {0x12, 0x02}, {0x14, 0x00}, {0x0D, 0xFA}, {0x15, 0x00},
        {0x02, 0x10}, {0x00, 0x00}, {0x00, 0x1F}, {0x01, 0x30}, {0x01, 0x00}, {0x45, 0x00}, {0x0D, 0xFC},
        {0x02, 0x00},
    };
    for (auto& r : seq) I2C_Write(ES8311_I2C_ADDR, r[0], &r[1], 1);
}
#endif

void Power_Sleep() {
    Serial.println("sleep: paused and untouched, going to deep sleep (a touch wakes it)");
    esp_task_wdt_delete(NULL);    // the waits below can pass the 15 s watchdog; this task only sleeps now
    AudioPlayer_PrepareSleep();   // nothing playing or writing the card from here on

#ifdef HARDWARE_V2
    codecSuspend();
#endif
    for (gpio_num_t p : HELD) {
        if (p == (gpio_num_t)LCD_Backlight_PIN) ledcDetach(LCD_Backlight_PIN);
        pinMode(p, OUTPUT);
        digitalWrite(p, LOW);
        gpio_hold_en(p);
    }
    gpio_deep_sleep_hold_en();

    if (SD_IsAvailable()) SD_MMC.end();
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);

    // A finger still on the glass holds the line low and would wake it straight away: wait for it to lift.
    uint32_t t = millis();
    while (digitalRead(WAKE_PIN) == LOW && millis() - t < 10000) delay(20);

    rtc_gpio_pullup_en(WAKE_PIN);
    rtc_gpio_pulldown_dis(WAKE_PIN);
    esp_sleep_enable_ext0_wakeup(WAKE_PIN, 0);
    Serial.flush();
    esp_deep_sleep_start();
}
