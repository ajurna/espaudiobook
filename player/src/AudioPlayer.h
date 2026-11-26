#pragma once
#include "Arduino.h"

#define MAX_CHAPTERS 300
#define MAX_CACHED 4000   // chapters the card index tracks (in PSRAM); ~20 GB at 5 MB each

struct Book {
    char id[16];
    char title[64];
    char author[48];
    char series[64];   // "" outside a series; the card files the book under <author>/<series>/<title>
};

// A row of "On this card": an author folder (c), a series folder (d) or a book (k), as the menu shows them.
struct CardEntry {
    char kind;
    char name[48];     // folder name
    char path[160];    // /cache/<author>[/<series>[/<title>]]
    int count;         // books under an author or series folder
    Book book;         // k: from its book.txt
};

bool AudioPlayer_Init();

// Audio task (Core 1) and the cache task that fills the card while nothing is playing.
void AudioPlayer_Task(void *parameter);
void Cache_Task(void *parameter);

// The book the player holds, picked in the library menu. Both block on HTTP or the card: call them from the
// menu's worker task, never from the UI task (it is fed by the watchdog).
bool AudioPlayer_OpenBook(const Book& book);   // stops playback, loads chapters and the saved position
// "On this card": author folders (author ""), an author's series folders and books outside a series
// (series ""), or the books of one series. -1 while a download holds the card.
int AudioPlayer_CardList(const char* author, const char* series, CardEntry* out, int max);
// Deletes a folder from the card (CACHE_ROOT itself = every cached chapter); stops playback when the open
// book is inside it. Returns the chapters removed.
int AudioPlayer_CardDelete(const char* folder);

// Settings > Storage.
struct CardStats {
    bool present;
    uint64_t total, used;      // the whole FAT volume
    uint64_t cache, cap;       // what the chapter cache holds, and what it may grow to
    int chapters, books;
};
bool AudioPlayer_CardStats(CardStats* out);   // false while a download holds the card
// Erases and repartitions the whole card (SD_Format), then starts an empty cache sized to it. Stops
// playback and waits out a running download first. Blocks for as long as the format takes.
bool AudioPlayer_FormatCard();
// Whole-book download to the card. The menu's worker asks (it fetches the chapter list, so it blocks on
// HTTP); the cache task then fetches chapter after chapter, skipping what is already there and stepping
// aside while a chapter starts playing. One book at a time. False, with why in err, when it cannot start.
// The book being played is also downloaded on its own (from the next chapter, then round to the start, and
// waiting out lost Wi-Fi); a download asked for here takes over from that one.
bool AudioPlayer_DownloadBook(const Book& book, char* err, int errLen);
void AudioPlayer_CancelDownload();   // safe from the UI task: it only raises flags
// Before deep sleep (driver task): stops play, prefetch and any download, and waits for the card to go quiet.
void AudioPlayer_PrepareSleep();
struct DownloadStatus {
    bool active;          // chapters still to fetch
    bool done;            // the last download finished: the whole book is on the card
    bool failed;          // the last download stopped on an error (message says which)
    char title[64];
    char message[64];
    int chaptersDone, chapters;
    float fraction;       // 0..1, by bytes (the sidecar's CBR makes a chapter's size known up front)
    int inFlight;         // the chapter (0-based) coming in right now, -1 between chapters
    long chapterBytes;    // of it, received so far (0: the sidecar is still preparing it)
    long chapterExpected; // its size, from its length
    bool automatic;       // started on its own for the book playing, not asked for by hand
};
void AudioPlayer_GetDownload(DownloadStatus* out);
// Driver task: prints the download's state to the serial log now and then (see AudioPlayer.cpp).
void AudioPlayer_DownloadHeartbeat();

bool AudioPlayer_HasBook();
// The book last opened, kept across reboots (NVS), so the offline home can offer to carry on with it: online,
// BookOrbit's Continue listening does that. False when no book has been opened yet.
bool AudioPlayer_LastBook(Book* out);
// The book was marked unread upstream (its position moved to the start): if it is the one loaded and not
// playing, play starts from the beginning too, instead of from where it was left and saving that back.
void AudioPlayer_RestartIfLoaded(const char* bookId);
// Once, after the last chapter ends and the sidecar has marked the book read: true, with the next book in
// the series in *next when *hasNext. The play position is back at chapter 1, so play is a re-listen.
bool AudioPlayer_TakeFinished(Book* next, bool* hasNext);

bool AudioPlayer_Play();
void AudioPlayer_Stop();
bool AudioPlayer_TogglePlayPause();
bool AudioPlayer_PlayFailed();
// Why the last play failed, when there is a short reason to show ("Offline": that chapter is not on the card
// and the sidecar cannot be reached), or NULL.
const char* AudioPlayer_FailReason();
// Why the last OpenBook failed, for the menu's status line.
const char* AudioPlayer_OpenError();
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
