#pragma once
#include "Arduino.h"

// Backlight power: dims after a while untouched, then switches off; any touch brings it back. The touch that
// wakes the screen is swallowed (never reaches a button), and while the backlight is off LVGL stops
// redrawing. Playback is not touched. Everything here runs on the UI task.

// After Lvgl_Init (it wraps the touch read callback). brightness: the user's level, 0-100.
void Screen_Init(int brightness);

// The user's level (the brightness arc). Applied at once when awake, and what a wake returns to.
void Screen_SetBrightness(int brightness);

// Timeouts in seconds, 0 = never. Set saves to NVS: call it off the UI task (the menu's worker).
int Screen_DimAfter();
int Screen_OffAfter();
void Screen_SetTimeouts(int dimSec, int offSec);

// The choices Settings > Display and power cycles through, and a label for one ("30 s", "2 min", "Never").
int Screen_NextDim(int dimSec);
int Screen_NextOff(int offSec);
// Deep sleep after this long paused (or idle) and untouched; 0 = never. Kept in NVS.
int Screen_SleepAfter();
void Screen_SetSleepAfter(int sec);
int Screen_NextSleep(int sec);

void Screen_FormatDelay(char* out, int n, int sec);
