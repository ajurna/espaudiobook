#pragma once
#include <Arduino.h>

// The battery from its voltage (the board has no fuel gauge and no USB-power detection): averaged and smoothed,
// then mapped through a single-cell LiPo discharge curve instead of a straight line from 3.0 to 4.2 V.

// Driver task, every loop: samples twice a second, logs once a minute.
void Battery_Update();

// 0-100, or -1 before the first reading. Falls with the battery and only rises by 3 points or more at once
// (charging), so it does not flicker between two values.
int Battery_Percent();
float Battery_Volts();   // smoothed
bool Battery_Low();      // 10 % or less: the player shows it in red
// Under 3.45 V for 30 s: the board is about to brown out. The screen code then saves and goes to deep sleep,
// so the card is not being written when the power goes. Stays true until a reboot.
bool Battery_Critical();
// No battery behind the reading (switched off or unplugged, running from USB): Percent() is -1 then, and
// nothing is low or critical.
bool Battery_Absent();
