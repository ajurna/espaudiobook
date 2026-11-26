#include "Sessions.h"
#include <Preferences.h>

// One NVS blob, the queue oldest first, mirrored in RAM.
#define MAX_SESSIONS 24

static ListenSession queue[MAX_SESSIONS];
static int count = 0;
static Preferences prefs;
static SemaphoreHandle_t lock = NULL;

static void save() {
    if (count) prefs.putBytes("queue", queue, sizeof(ListenSession) * count);
    else prefs.remove("queue");
}

void Sess_Init() {
    lock = xSemaphoreCreateMutex();
    prefs.begin("sessions", false);
    size_t len = prefs.getBytesLength("queue");
    if (len && len % sizeof(ListenSession) == 0 && len <= sizeof(queue)) {
        prefs.getBytes("queue", queue, len);
        count = len / sizeof(ListenSession);
    }
    if (count) Serial.printf("sessions: %d waiting to be sent\n", count);
}

void Sess_Add(const ListenSession& s) {
    xSemaphoreTake(lock, portMAX_DELAY);
    if (count >= MAX_SESSIONS) {   // a long time offline: the oldest goes
        memmove(queue, queue + 1, sizeof(ListenSession) * (count - 1));
        count--;
    }
    queue[count++] = s;
    save();
    xSemaphoreGive(lock);
}

bool Sess_Peek(ListenSession* out) {
    xSemaphoreTake(lock, portMAX_DELAY);
    bool any = count > 0;
    if (any) *out = queue[0];
    xSemaphoreGive(lock);
    return any;
}

void Sess_Drop(uint32_t key) {
    xSemaphoreTake(lock, portMAX_DELAY);
    for (int i = 0; i < count; i++) {
        if (queue[i].key == key) {
            memmove(queue + i, queue + i + 1, sizeof(ListenSession) * (count - i - 1));
            count--;
            save();
            break;
        }
    }
    xSemaphoreGive(lock);
}

int Sess_Count() {
    return count;
}
