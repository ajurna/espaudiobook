#include "Screen.h"
#include "Display_ST77916.h"
#include "Menu.h"
#include "AudioPlayer.h"
#include "Power.h"
#include <lvgl.h>
#include <Preferences.h>
#include "Battery.h"

enum ScreenState { AWAKE, DIMMED, OFF };

static const int DIM_CHOICES[] = {0, 15, 30, 60, 120};          // seconds; 0 = never
static const int OFF_CHOICES[] = {0, 60, 120, 300, 600};
static const int SLEEP_CHOICES[] = {0, 120, 300, 600, 1800};
#define DEFAULT_DIM 30
#define DEFAULT_OFF 120
#define DEFAULT_SLEEP 300
#define DIM_LEVEL 5          // percent while dimmed (never above the user's own level)
#define FADE_STEP 3          // percent per tick when fading down; waking is instant

static Preferences prefs;    // same "player" namespace as volume and brightness
static volatile int dimAfter = DEFAULT_DIM;
static volatile int offAfter = DEFAULT_OFF;
static volatile int sleepAfter = DEFAULT_SLEEP;
static uint32_t busyAt = 0;      // last time something was going on that sleep must not cut off
static bool sleepStarted = false;
static int userLevel = 40;
static int shownLevel = 40;  // what the backlight is at right now
static ScreenState state = AWAKE;
static bool swallowing = false;   // the waking touch: reported released until the finger lifts
static bool lightPending = false; // woken from dark: light up on the next tick, once a redraw has run

static void (*driverRead)(lv_indev_drv_t*, lv_indev_data_t*) = NULL;

static void setLevel(int level) {
    if (level == shownLevel) return;
    shownLevel = level;
    Set_Backlight(level);
}

static void pauseRedraw(bool pause) {
    lv_disp_t* disp = lv_disp_get_default();
    if (!disp || !disp->refr_timer) return;
    if (pause) {
        lv_timer_pause(disp->refr_timer);
    } else {
        // Not lv_refr_now: wake() runs inside LVGL's input read, and a redraw from there would re-enter it.
        lv_timer_resume(disp->refr_timer);
        lv_obj_invalidate(lv_scr_act());   // what changed while dark is redrawn before the light comes on
    }
}

static void wake() {
    if (state == OFF) {
        pauseRedraw(false);
        lightPending = true;       // the refresh timer (30 ms) runs before tick (50 ms) gets here
    } else {
        setLevel(userLevel);
    }
    state = AWAKE;
    lv_disp_trig_activity(NULL);   // the swallowed touch never reaches LVGL, so restart its idle clock here
}

// Wraps the driver's read: a press on a dimmed or dark screen wakes it and is hidden from LVGL, so a tap
// meant to find the screen cannot also hit play/pause or a row nobody could see.
static void readTouch(lv_indev_drv_t* drv, lv_indev_data_t* data) {
    driverRead(drv, data);
    if (data->state == LV_INDEV_STATE_PR) {
        if (state != AWAKE) {
            wake();
            swallowing = true;
        }
        if (swallowing) data->state = LV_INDEV_STATE_REL;
    } else {
        swallowing = false;
    }
}

static void tick(lv_timer_t* t) {
    if (lightPending) {
        lightPending = false;
        setLevel(userLevel);
        return;
    }
    if (sleepStarted) return;   // the driver task is shutting down
    uint32_t idle = lv_disp_get_inactive_time(NULL);

    // Sleep: nothing playing, no download asked for by hand (the automatic one starts again with play), not
    // on the download page, and no touch, all for sleepAfter.
    DownloadStatus dl;
    AudioPlayer_GetDownload(&dl);
    if (AudioPlayer_IsPlaying() || (dl.active && !dl.automatic) || Menu_KeepsScreenOn()) busyAt = millis();
    uint32_t sleepMs = (uint32_t)sleepAfter * 1000;
    // A battery about to brown out sleeps whatever is going on: the position is saved, and the card is not
    // being written when the power goes. Waking it on a nearly empty battery sleeps again after 30 s.
    if (Battery_Critical() || (sleepAfter && idle >= sleepMs && millis() - busyAt >= sleepMs)) {
        sleepStarted = true;
        pauseRedraw(true);
        shownLevel = 0;
        state = OFF;
        Power_DisplayOff();
        Power_RequestSleep();
        return;
    }

    ScreenState want = AWAKE;
    if (!Menu_KeepsScreenOn()) {
        if (offAfter && idle >= (uint32_t)offAfter * 1000) want = OFF;
        else if (dimAfter && idle >= (uint32_t)dimAfter * 1000) want = DIMMED;
    }
    if (want == AWAKE) {
        if (state != AWAKE) wake();
        return;
    }
    int target = want == OFF ? 0 : min(DIM_LEVEL, userLevel);
    if (shownLevel > target) setLevel(max(target, shownLevel - FADE_STEP));   // fade down over ~0.5-1 s
    else setLevel(target);
    if (want == OFF && state != OFF && shownLevel == 0) pauseRedraw(true);    // dark: nothing to draw for
    state = (want == OFF && shownLevel == 0) ? OFF : (want == OFF ? DIMMED : want);
}

void Screen_Init(int brightness) {
    prefs.begin("player", false);
    dimAfter = prefs.getUShort("dimSec", DEFAULT_DIM);
    offAfter = prefs.getUShort("offSec", DEFAULT_OFF);
    sleepAfter = prefs.getUShort("sleepSec", DEFAULT_SLEEP);
    userLevel = shownLevel = brightness;

    lv_indev_t* indev = lv_indev_get_next(NULL);   // the touch panel, the only input device
    if (indev && indev->driver->read_cb) {
        driverRead = indev->driver->read_cb;
        indev->driver->read_cb = readTouch;
    }
    lv_timer_create(tick, 50, NULL);
}

void Screen_SetBrightness(int brightness) {
    userLevel = brightness;
    if (state == AWAKE) setLevel(brightness);
}

int Screen_DimAfter() { return dimAfter; }
int Screen_OffAfter() { return offAfter; }

void Screen_SetTimeouts(int dimSec, int offSec) {
    dimAfter = dimSec;
    offAfter = offSec;
    if (prefs.getUShort("dimSec", 0xFFFF) != dimSec) prefs.putUShort("dimSec", dimSec);
    if (prefs.getUShort("offSec", 0xFFFF) != offSec) prefs.putUShort("offSec", offSec);
}

static int nextChoice(const int* choices, int n, int now) {
    for (int i = 0; i < n; i++) {
        if (choices[i] == now) return choices[(i + 1) % n];
    }
    return choices[0];
}

int Screen_NextDim(int dimSec) {
    return nextChoice(DIM_CHOICES, sizeof(DIM_CHOICES) / sizeof(int), dimSec);
}

int Screen_SleepAfter() { return sleepAfter; }

void Screen_SetSleepAfter(int sec) {
    sleepAfter = sec;
    busyAt = millis();   // a new setting counts from now, not from the last touch
    if (prefs.getUShort("sleepSec", 0xFFFF) != sec) prefs.putUShort("sleepSec", sec);
}

int Screen_NextSleep(int sec) {
    return nextChoice(SLEEP_CHOICES, sizeof(SLEEP_CHOICES) / sizeof(int), sec);
}

int Screen_NextOff(int offSec) {
    return nextChoice(OFF_CHOICES, sizeof(OFF_CHOICES) / sizeof(int), offSec);
}

void Screen_FormatDelay(char* out, int n, int sec) {
    if (!sec) snprintf(out, n, "Never");
    else if (sec < 60) snprintf(out, n, "%d s", sec);
    else snprintf(out, n, "%d min", sec / 60);
}
