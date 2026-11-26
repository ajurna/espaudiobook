#pragma once
#include "Arduino.h"

// Listening sessions waiting to reach BookOrbit's Reading log (through the sidecar's POST /books/{id}/sessions).
// Kept in NVS so a session closed offline, or just before deep sleep, is sent later. Written only when a
// session closes or is sent: a few times an hour at most.

struct ListenSession {
    char book[16];
    uint32_t key;        // random: with the book, the session's identity (a resend is the same session)
    uint32_t startedAt;  // epoch seconds; 0 when the clock was not set
    uint32_t endedAt;    // epoch seconds; 0 when the clock was not set (the sidecar then ends it on arrival)
    uint32_t seconds;    // time actually listened
    uint32_t startMs;    // book time where it started and ended
    uint32_t endMs;
};

void Sess_Init();
void Sess_Add(const ListenSession& s);   // drops the oldest when full
bool Sess_Peek(ListenSession* out);      // the oldest waiting, if any
void Sess_Drop(uint32_t key);            // sent (or refused for good)
int Sess_Count();
