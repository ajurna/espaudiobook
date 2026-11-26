#include "Positions.h"
#include <Preferences.h>
#include <nvs.h>

// One NVS blob per book ("b<id>", 16 bytes) in its own namespace, mirrored in RAM so the sync can look for
// pending records every second without touching flash. A save rewrites one record: at one every 30 s of
// listening, NVS's wear levelling spreads that over its pages for decades.
#define MAX_POSITIONS 48
#define NS "positions"

struct Entry {
    char id[16];
    SavedPos p;
};

static Entry* table = NULL;
static int count = 0;
static uint32_t nextSeq = 1;
static Preferences prefs;
static SemaphoreHandle_t lock = NULL;

static bool keyFor(const char* id, char* key) {   // NVS keys are at most 15 characters
    if (!id || !id[0] || strlen(id) > 14) return false;
    snprintf(key, 16, "b%s", id);
    return true;
}

static int find(const char* id) {
    for (int i = 0; i < count; i++) {
        if (!strcmp(table[i].id, id)) return i;
    }
    return -1;
}

static void store(int i) {
    char key[16];
    if (keyFor(table[i].id, key)) prefs.putBytes(key, &table[i].p, sizeof(SavedPos));
}

// The record for id, made (dropping the least recently used one that has nothing to send) when missing.
static int slot(const char* id) {
    int i = find(id);
    if (i >= 0) return i;
    if (count >= MAX_POSITIONS) {
        int victim = -1;
        for (int pass = 0; pass < 2 && victim < 0; pass++) {   // pass 1 spares records still to send
            for (int j = 0; j < count; j++) {
                bool busy = table[j].p.pending || table[j].p.finished;
                if ((pass || !busy) && (victim < 0 || table[j].p.seq < table[victim].p.seq)) victim = j;
            }
        }
        char key[16];
        if (keyFor(table[victim].id, key)) prefs.remove(key);
        table[victim] = table[--count];
    }
    i = count++;
    memset(&table[i], 0, sizeof(Entry));
    snprintf(table[i].id, sizeof(table[i].id), "%s", id);
    table[i].p.rev = -1;
    return i;
}

void Pos_Init() {
    lock = xSemaphoreCreateMutex();
    table = (Entry*)calloc(MAX_POSITIONS, sizeof(Entry));
    prefs.begin(NS, false);
    nvs_iterator_t it = NULL;
    esp_err_t err = nvs_entry_find(NVS_DEFAULT_PART_NAME, NS, NVS_TYPE_BLOB, &it);
    while (err == ESP_OK && table) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        if (info.key[0] == 'b' && count < MAX_POSITIONS &&
            prefs.getBytesLength(info.key) == sizeof(SavedPos)) {
            Entry& e = table[count];
            snprintf(e.id, sizeof(e.id), "%s", info.key + 1);
            prefs.getBytes(info.key, &e.p, sizeof(SavedPos));
            if (e.p.seq >= nextSeq) nextSeq = e.p.seq + 1;
            count++;
        }
        err = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
    Serial.printf("positions: %d books, %d to send\n", count, Pos_PendingCount());
}

bool Pos_Get(const char* bookId, SavedPos* out) {
    if (!table) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    int i = find(bookId);
    if (i >= 0) *out = table[i].p;
    xSemaphoreGive(lock);
    return i >= 0;
}

void Pos_Save(const char* bookId, uint32_t ms, int32_t rev, bool pending) {
    char key[16];
    if (!table || !keyFor(bookId, key)) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    int i = slot(bookId);
    SavedPos& p = table[i].p;
    p.ms = ms;
    p.rev = rev;
    p.pending = pending;
    p.seq = nextSeq++;
    store(i);
    xSemaphoreGive(lock);
}

void Pos_SetFinished(const char* bookId) {
    char key[16];
    if (!table || !keyFor(bookId, key)) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    int i = slot(bookId);
    table[i].p.finished = 1;
    table[i].p.seq = nextSeq++;
    store(i);
    xSemaphoreGive(lock);
}

void Pos_Synced(const char* bookId, uint32_t sentMs, int32_t rev) {
    if (!table) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    int i = find(bookId);
    if (i >= 0) {
        SavedPos& p = table[i].p;
        if (p.ms == sentMs) p.pending = 0;
        p.finished = 0;
        p.rev = rev;
        store(i);
    }
    xSemaphoreGive(lock);
}

bool Pos_NextPending(char* out) {
    if (!table) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    bool found = false;
    for (int i = 0; i < count && !found; i++) {
        if (table[i].p.pending || table[i].p.finished) {
            snprintf(out, 16, "%s", table[i].id);
            found = true;
        }
    }
    xSemaphoreGive(lock);
    return found;
}

int Pos_PendingCount() {
    int n = 0;
    for (int i = 0; i < count; i++) n += (table[i].p.pending || table[i].p.finished);
    return n;
}
