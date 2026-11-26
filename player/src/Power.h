#pragma once
#include "Arduino.h"

// Deep sleep after a while paused and untouched (Settings > Display and power > Sleep after). A touch on the
// screen wakes it: the touch controller's interrupt line (GPIO4) is an RTC pin, so it can wake the chip from
// deep sleep. Waking is a fresh boot back to the menu; the position was saved upstream when play paused.

void Power_Init();              // first thing in setup(): releases the pins held through sleep, logs the wake
void Power_DisplayOff();        // UI task only (the LCD's SPI bus belongs to it): backlight and panel off
void Power_RequestSleep();      // UI task: asks the driver task to finish the job
bool Power_SleepRequested();
void Power_Sleep();             // driver task: stops audio, downloads, codec, amp, card and Wi-Fi, then sleeps
