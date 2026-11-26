#pragma once
#include "Arduino.h"

// The device's own copy of where each book was left, in NVS, so a book opens at the right place offline and
// a place reached offline reaches BookOrbit later. One small record per book, keyed by book id.
//
// rev is BookOrbit's revision of the position this one replaces: when the record is synced, a server revision
// that moved on since means the book was listened to somewhere else meanwhile (see AudioPlayer's sync).

struct SavedPos {
    uint32_t ms;        // book time
    int32_t rev;        // BookOrbit's revision this position follows; -1 not known
    uint32_t seq;       // last use, for dropping the least recently used record when NVS fills
    uint8_t pending;    // the position has not reached BookOrbit yet
    uint8_t finished;   // the book was finished offline: mark it read once online
    uint8_t pad[2];
};

void Pos_Init();
bool Pos_Get(const char* bookId, SavedPos* out);
// Stores ms for the book. pending: not sent yet; otherwise rev is the revision BookOrbit just gave it.
void Pos_Save(const char* bookId, uint32_t ms, int32_t rev, bool pending);
void Pos_SetFinished(const char* bookId);
// After a sync: clears pending (only if the position is still the one sent: one saved since stays pending),
// clears finished, and records the server's revision.
void Pos_Synced(const char* bookId, uint32_t sentMs, int32_t rev);
// The next book with something to send, or false. Copies its id into out (16 bytes).
bool Pos_NextPending(char* out);
int Pos_PendingCount();
