#include "Battery.h"
#include "AudioPlayer.h"

#define BAT_ADC_PIN 8
#define DIVIDER 3.0f            // the board's resistor divider
#define CALIBRATION 0.990476f   // Waveshare's measured correction (BAT_Driver)

#define SAMPLE_MS 500
#define TAU_MS 20000.0f         // smoothing time constant: Wi-Fi bursts and the amp pull the voltage around
#define LOW_PCT 10
#define CRITICAL_MV 3450        // the 3.3 V regulator stops regulating not far below this
#define CRITICAL_FOR_MS 30000
// Below this there is no battery behind the reading: the board cannot run from a cell this flat, so it is on
// USB with the battery switched off or unplugged (the ADC then reads ~0 V).
#define ABSENT_MV 2500

// Percent at each voltage for one LiPo cell under a light load (this board draws ~100-200 mA). The voltage
// sits on a long plateau around 3.7-3.9 V for most of the charge and falls steeply at both ends, which the
// old straight line read as "drops fast, then stuck around 50 %".
static const struct { uint16_t mv; uint8_t pct; } CURVE[] = {
    {4200, 100}, {4150, 95}, {4110, 90}, {4080, 85}, {4020, 80}, {3980, 75}, {3950, 70},
    {3910, 65}, {3870, 60}, {3850, 55}, {3840, 50}, {3820, 45}, {3800, 40}, {3790, 35},
    {3770, 30}, {3750, 25}, {3730, 20}, {3710, 15}, {3690, 10}, {3610, 5}, {3400, 0},
};
#define CURVE_N (sizeof(CURVE) / sizeof(CURVE[0]))

static float smoothMv = 0;
static volatile int shown = -1;
static volatile float volts = 0;
static volatile bool critical = false;
static volatile bool absent = false;
static uint32_t lastSample = 0, lastLog = 0, lowSince = 0;

static float percentAt(float mv) {
    if (mv >= CURVE[0].mv) return 100;
    for (size_t i = 1; i < CURVE_N; i++) {
        if (mv >= CURVE[i].mv) {
            float f = (mv - CURVE[i].mv) / (float)(CURVE[i - 1].mv - CURVE[i].mv);
            return CURVE[i].pct + f * (CURVE[i - 1].pct - CURVE[i].pct);
        }
    }
    return 0;
}

static float readMv() {
    uint32_t sum = 0;
    for (int i = 0; i < 8; i++) sum += analogReadMilliVolts(BAT_ADC_PIN);   // the ADC alone is ~±10 mV of noise
    return sum / 8.0f * DIVIDER / CALIBRATION;
}

void Battery_Update() {
    uint32_t now = millis();
    if (lastSample && now - lastSample < SAMPLE_MS) return;
    uint32_t dt = lastSample ? now - lastSample : 0;
    lastSample = now;

    float mv = readMv();
    if (mv < ABSENT_MV) {
        if (!absent) Serial.printf("battery: none (%.2f V), running from USB\n", mv / 1000.0f);
        absent = true;
        smoothMv = 0;   // a battery switched on later starts a fresh average
        shown = -1;
        volts = 0;
        lowSince = 0;
        return;
    }
    if (absent) Serial.printf("battery: connected (%.2f V)\n", mv / 1000.0f);
    absent = false;
    smoothMv = smoothMv == 0 ? mv : smoothMv + (mv - smoothMv) * (dt / (TAU_MS + dt));
    volts = smoothMv / 1000.0f;

    int pct = (int)(percentAt(smoothMv) + 0.5f);
    if (shown < 0 || pct < shown || pct >= shown + 3) shown = pct;

    if (smoothMv < CRITICAL_MV) {
        if (!lowSince) lowSince = now;
        if (!critical && now - lowSince >= CRITICAL_FOR_MS) {
            critical = true;
            Serial.printf("battery: critical (%.2f V for %u s), saving and going to sleep\n", volts,
                          (unsigned)(CRITICAL_FOR_MS / 1000));
        }
    } else {
        lowSince = 0;
    }

    if (!lastLog || now - lastLog >= 60000) {
        lastLog = now;
        Serial.printf("battery: %.2f V (now %.2f V), %d%%%s\n", volts, mv / 1000.0f, shown,
                      AudioPlayer_IsPlaying() ? ", playing" : "");
    }
}

int Battery_Percent() { return shown; }
float Battery_Volts() { return volts; }
bool Battery_Low() { return shown >= 0 && shown <= LOW_PCT; }
bool Battery_Critical() { return critical; }
bool Battery_Absent() { return absent; }
