#pragma once
#include "Arduino.h"

#define MAX_CHAPTERS 300
#define MAX_CACHED 200

struct Book {
    char id[16];
    char title[64];
    char author[48];
};

bool AudioPlayer_Init();

// Audio task (Core 1) and the cache task that fills the card while nothing is playing.
void AudioPlayer_Task(void *parameter);
void Cache_Task(void *parameter);

// The book the player holds, picked in the library menu. Both block on HTTP or the card: call them from the
// menu's worker task, never from the UI task (it is fed by the watchdog).
bool AudioPlayer_OpenBook(const Book& book);   // stops playback, loads chapters and the saved position
int AudioPlayer_CardBooks(Book* out, int max);  // books with chapters on the card; -1 while a download holds it
bool AudioPlayer_HasBook();

bool AudioPlayer_Play();
void AudioPlayer_Stop();
bool AudioPlayer_TogglePlayPause();
bool AudioPlayer_PlayFailed();
bool AudioPlayer_Next();
bool AudioPlayer_Previous();

// Roller list: the chapters of the open book.
int AudioPlayer_GetListCount();
const char* AudioPlayer_GetListLabel(int index);
int AudioPlayer_GetSelectedIndex();
bool AudioPlayer_SetSelected(int index);

bool AudioPlayer_IsPlaying();
uint32_t AudioPlayer_GetTotalDuration();   // seconds of the chapter being played
uint32_t AudioPlayer_GetElapsedTime();
uint32_t AudioPlayer_GetPosition();        // seconds into the chapter, also while paused (for the display)
float AudioPlayer_GetProgress();
const char* AudioPlayer_GetCurrentName();    // book title
const char* AudioPlayer_GetCurrentAuthor();

void AudioPlayer_SetVolume(uint8_t volume);
uint8_t AudioPlayer_GetVolume();
