#include "AudioPlayer.h"
#include "Sidecar.h"
#include "config.h"

#ifdef HARDWARE_V2
#include "Audio_ES8311.h"
#else
#include "Audio_PCM5101.h"
#endif

#include "SD_Card.h"
#include "WiFiManager.h"
#include "Positions.h"
#include "Sessions.h"
#include <time.h>
#include <ArduinoJson.h>
#include "PsramJson.h"
#include <Preferences.h>

// Player state
static bool isPlaying = false;
static uint8_t currentVolume = DEFAULT_VOLUME;
static TaskHandle_t audioTaskHandle = NULL;
static TaskHandle_t cacheTaskHandle = NULL;
static uint32_t lastStateSave = 0;

static Book current = {};          // the book the player holds; id[0] == 0 until the menu opens one
static int selectedChapter = 0;
static uint32_t resumeSec = 0;   // where the book was left off, inside its chapter
static uint32_t seekSec = 0;     // where the chapter being played started
// A card file is opened at a byte offset, and the audio library counts its clock from the file's start, so it
// already includes seekSec; a stream starts at from_ms and the library counts from 0.
static bool playFromCard = false;

static uint32_t chapterStart[MAX_CHAPTERS];   // ms from the start of the book
static uint32_t chapterDur[MAX_CHAPTERS];
// PSRAM (AudioPlayer_Init): 21 KB that internal RAM needs more - TLS hands hardware AES bounce buffers from it.
static char (*chapterLabel)[32];
static char (*chapterAsset)[41];   // asset ids are exactly 40 chars, +NUL
static int chapterCount = 0;
// Offline, a book is played from what the card holds: the chapter list saved with it (chapters.json) and the
// chapters it has. The ones it lacks are marked in the roller and stop playback when reached.
static bool chapterOnCard[MAX_CHAPTERS];
#define MISSING_MARK "\xEF\x80\x8D "   // LV_SYMBOL_CLOSE: in the font, and this file needs no LVGL header
static int32_t currentRev = -1;          // BookOrbit's revision of the open book's position, -1 not known
static const char* failReason = NULL;    // a short reason the last play failed, for the player screen
static char openError[48] = "";

// Card cache, filed the way the library menu shows it: /cache/<author>/<series or Books>/<title>/<startMs>.mp3,
// a book.txt in each book folder (id, title, author, series) so "On this card" can open it, and
// /cache/index.txt in insert order for the size cap.
#define CACHE_PATH 160  // three folder names of at most NAME_CHARS, plus "/cache/" and "<startMs>.mp3"
#define NAME_CHARS 40
#define NO_SERIES "Books"   // the menu's heading for an author's books outside a series
static char (*cachedPath)[CACHE_PATH] = NULL;   // PSRAM: MAX_CACHED entries would not fit internal RAM
static long* cachedBytes = NULL;
static int cachedCount = 0;
static int64_t cacheTotal = 0;   // a big card holds more than a 32-bit long counts
static int64_t cacheCap = 0;     // set from the card at boot, see sizeCache()
static char bookDir[CACHE_PATH] = "";   // the open book's folder on the card
static Book wantBook = {};
static char wantDir[CACHE_PATH] = "";
static int wantChapter = -1;
static uint32_t wantStart = 0;
static uint32_t wantDur = 0;
static int playRequest = -1;   // the UI task is fed by the watchdog, so it only queues the play: a cold
                               // chapter blocks 20-30 s, which would trip the watchdog and reboot
static bool playFailed = false;
// Card writes starve card reads, and the audio library gives a chapter 2.5 s to produce its first bytes. So a
// prefetch download never overlaps the start of a chapter: a play cancels it, and a new one only begins
// once the decoder is well into a chapter (its 180 KB buffer rides out the writes) or nothing is playing.
static volatile bool prefetchCancel = false;
static volatile bool cacheBusy = false;      // the cache task is fetching or writing a chapter
static volatile bool sleeping = false;       // going to deep sleep: the cache task starts nothing new
static volatile bool inPlayChapter = false;   // the audio task is starting a chapter
static volatile bool playIntent = false;      // a play was asked for and not stopped, failed or finished
static volatile uint32_t chapterStartedAt = 0; // millis() when the playing chapter got going
static long saveRequestMs = -1;   // a pause asks the audio task to PUT the position: HTTP off the UI task
// End of the book: the audio task tells the sidecar (marks it read, asks for the next in the series) and
// hands the answer to the UI, which shows the Finished screen.
static volatile bool finishedReady = false;
static Book finishedNext = {};
static bool finishedHasNext = false;
static SemaphoreHandle_t cacheLock = NULL;   // one card download at a time: the play path and the prefetch
                                             // can ask for the same chapter, and a half-written file looks cached
static SemaphoreHandle_t bookLock = NULL;    // the chapter tables: playChapter reads them while OpenBook rewrites
static SemaphoreHandle_t dlStartLock = NULL; // starting a whole-book download: the worker and the audio task both can

// The audio library reports what it is doing only through this hook.
// The stream URL carries the API key (?token=, see Sidecar_StreamUrl): it is masked before it reaches the log.
void audio_info(const char* info) {
    const char* t = strstr(info, "token=");
    if (!t) {
        Serial.printf("audio: %s\n", info);
        return;
    }
    const char* end = t + 6;
    while (*end && *end != '&' && *end != '"' && *end != ' ') end++;
    Serial.printf("audio: %.*stoken=***%s\n", (int)(t - info), info, end);
}

// Named by where the chapter starts in the book, not its number: the sidecar renumbers chapters when it
// splits a long one, and a file named by number would then play a different stretch of the book.
static void cardPath(char* out, const char* dir, uint32_t startMs) {
    snprintf(out, CACHE_PATH, "%s/%lu.mp3", dir, (unsigned long)startMs);
}

// A folder name FAT accepts and the ASCII font can draw: none of \ / : * ? " < > |, no trailing dot or space.
static void cardName(char* out, const char* s) {
    int j = 0;
    for (const unsigned char* p = (const unsigned char*)(s ? s : ""); *p && j < NAME_CHARS; p++) {
        out[j++] = (*p < 32 || *p > 126 || strchr("\\/:*?\"<>|", *p)) ? '-' : (char)*p;
    }
    while (j && (out[j - 1] == ' ' || out[j - 1] == '.')) j--;
    out[j] = 0;
    if (!j) strcpy(out, "Unknown");
}

static String bookInfo(const char* dir) {
    return String(dir) + "/book.txt";
}

static String chapterList(const char* dir) {
    return String(dir) + "/chapters.json";
}

// The id in a folder's book.txt, or "" when there is none.
static String folderBookId(const char* dir) {
    File f = SD_MMC.open(bookInfo(dir).c_str());
    if (!f) return "";
    String id = f.readStringUntil('\n');
    f.close();
    id.trim();
    return id;
}

// /cache/<author>/<series>/<title>; a second book with the same names gets " (<id>)" so they stay apart.
static void makeBookDir(const Book& b, char* out) {
    char a[NAME_CHARS + 1], s[NAME_CHARS + 1], t[NAME_CHARS + 1];
    cardName(a, b.author);
    cardName(s, b.series[0] ? b.series : NO_SERIES);
    cardName(t, b.title);
    snprintf(out, CACHE_PATH, "%s/%s/%s/%s", CACHE_ROOT, a, s, t);
    if (SD_IsAvailable()) {
        String owner = folderBookId(out);
        if (owner.length() && owner != b.id) snprintf(out, CACHE_PATH, "%s/%s/%s/%s (%s)", CACHE_ROOT, a, s, t, b.id);
    }
}

static void mkdirs(const char* dir) {   // FAT mkdir does not create parents
    char p[CACHE_PATH];
    snprintf(p, sizeof(p), "%s", dir);
    for (char* c = p + 1; ; c++) {
        if (*c == '/' || *c == 0) {
            char was = *c;
            *c = 0;
            if (!SD_MMC.exists(p) && !SD_MMC.mkdir(p)) Serial.printf("card: mkdir %s failed\n", p);
            *c = was;
            if (!was) break;
        }
    }
}

// Everything under a folder, then the folder. Names are collected before deleting: removing entries while
// reading a FAT directory can skip some.
static void removeTree(const String& dir) {
    File d = SD_MMC.open(dir.c_str());
    if (!d) return;
    String names[32];
    bool dirs[32];
    for (int pass = 0; pass < 64; pass++) {   // bounded: an entry that will not delete comes back every pass
        int n = 0;
        File f = d.openNextFile();
        while (f && n < 32) {
            names[n] = f.path();
            dirs[n++] = f.isDirectory();
            f.close();
            if (n < 32) f = d.openNextFile();
        }
        for (int i = 0; i < n; i++) {
            if (dirs[i]) removeTree(names[i]);
            else SD_MMC.remove(names[i].c_str());
        }
        if (n < 32) break;
        d.rewindDirectory();   // more than 32 entries: read again from the top, the first batch is gone
    }
    d.close();
    SD_MMC.rmdir(dir.c_str());
}

// Chapters cached under the old layout (/cache/<bookId>/...) cannot be listed by author: they go, once.
static bool oldLayout(const char* path) {
    int slashes = 0;
    for (const char* p = path + strlen(CACHE_ROOT) + 1; *p; p++) slashes += (*p == '/');
    return slashes != 3;   // <author>/<series>/<title>/<file>
}

static void dropOldLayout() {
    File root = SD_MMC.open(CACHE_ROOT);
    if (!root) return;
    String old[32];
    int n = 0;
    for (File f = root.openNextFile(); f && n < 32; f = root.openNextFile()) {
        if (f.isDirectory() && SD_MMC.exists(bookInfo(f.path()).c_str())) old[n++] = f.path();   // /cache/<id>/book.txt
        f.close();
    }
    root.close();
    for (int i = 0; i < n; i++) {
        Serial.printf("card: removing old-layout folder %s\n", old[i].c_str());
        removeTree(old[i]);
    }
}

static void writeCacheIndex();

static void loadCacheIndex() {
    File f = SD_MMC.open(CACHE_INDEX);
    if (!f) return;
    int dropped = 0;
    while (f.available() && cachedCount < MAX_CACHED) {
        String line = f.readStringUntil('\n');
        int sp = line.lastIndexOf(' ');   // folder names have spaces in them; the size is the last field
        if (sp <= 0) continue;
        String path = line.substring(0, sp);
        if (oldLayout(path.c_str())) {
            SD_MMC.remove(path.c_str());
            dropped++;
            continue;
        }
        snprintf(cachedPath[cachedCount], CACHE_PATH, "%s", path.c_str());   // the path only, not "<path> <bytes>"
        cachedBytes[cachedCount] = atol(line.c_str() + sp + 1);
        cacheTotal += cachedBytes[cachedCount];
        cachedCount++;
    }
    f.close();
    if (dropped) {
        Serial.printf("card: dropped %d chapters cached in the old layout\n", dropped);
        writeCacheIndex();
    }
}

static void writeCacheIndex() {
    File f = SD_MMC.open(CACHE_INDEX, FILE_WRITE);
    if (!f) return;
    for (int i = 0; i < cachedCount; i++) f.printf("%s %ld\n", cachedPath[i], cachedBytes[i]);
    f.close();
}

static void cacheDropAt(int at) {
    SD_MMC.remove(cachedPath[at]);
    cacheTotal -= cachedBytes[at];
    for (int i = at; i + 1 < cachedCount; i++) {
        strcpy(cachedPath[i], cachedPath[i + 1]);
        cachedBytes[i] = cachedBytes[i + 1];
    }
    cachedCount--;
}

static void cacheDropOldest() {
    cacheDropAt(0);
}

// Copies saved before the sidecar stopped writing tags start with ID3v2 (a whole M4B chapter table), and the
// audio library's tag parser stalls on it until its 2.5 s header timeout.
// A card copy the decoder can start: it opens, it is not tiny, and it starts on an MP3 frame. The download
// drops any ID3 tag, so a good copy never starts with one; a tagged copy is from before that (the tag
// parser stalls on an M4B chapter table) and anything else is damaged.
// A chapter far smaller than its length says (CBR: BYTES_PER_MS) was cut past the end of the sidecar's source:
// a few hundred bytes for a three-minute chapter. The decoder times out on it, so it is not a copy.
static bool tooShort(size_t bytes, uint32_t durMs) {
    return durMs && bytes < (size_t)durMs * BYTES_PER_MS / 2;
}

static bool cardCopyOk(const char* path, uint32_t durMs) {
    File f = SD_MMC.open(path);
    if (!f) return false;
    size_t size = f.size();
    uint8_t h[4] = {0};
    int n = f.read(h, sizeof(h));
    f.close();
    bool ok = size >= 4096 && !tooShort(size, durMs) && n == 4 && h[0] == 0xFF && (h[1] & 0xE0) == 0xE0;
    if (!ok) Serial.printf("card: bad copy %s (%u bytes, starts %02x %02x %02x %02x), fetching it again\n",
                           path, (unsigned)size, h[0], h[1], h[2], h[3]);
    return ok;
}

static void cacheForget(const char* path) {
    for (int i = 0; i < cachedCount; i++) {
        if (!strcmp(cachedPath[i], path)) {
            cacheDropAt(i);
            writeCacheIndex();
            return;
        }
    }
    SD_MMC.remove(path);   // on the card but not in the index
}

// CACHE_CARD_PERCENT of the card, but never more than the room the card has besides other files (a card
// reused from something else keeps its own files): free space plus what the cache already holds.
static void sizeCache() {
    int64_t total = SD_MMC.totalBytes();
    int64_t room = total - (int64_t)SD_MMC.usedBytes() + cacheTotal;
    cacheCap = total * CACHE_CARD_PERCENT / 100;
    if (room * 95 / 100 < cacheCap) cacheCap = room * 95 / 100;
    Serial.printf("card cache: %d chapters, %lld MB of %lld MB allowed (card %lld MB)\n", cachedCount,
                  (long long)(cacheTotal >> 20), (long long)(cacheCap >> 20), (long long)(total >> 20));
}

// Oldest first: the card is a rolling window, not a library.
static void cacheEvict() {
    while (cachedCount > 0 && cacheTotal > cacheCap) cacheDropOldest();
}

static bool cacheChapterLocked(const char* dir, const Book& book, int chapter, uint32_t startMs, uint32_t durMs,
                               const volatile bool* cancel, volatile long* progress);

// True when the chapter is on the card afterwards (already there, or downloaded now). durMs: its length, for
// telling a real chapter from a stub the sidecar cut past the end of its source.
static bool cacheChapter(const char* dir, const Book& book, int chapter, uint32_t startMs, uint32_t durMs,
                         const volatile bool* cancel = NULL, volatile long* progress = NULL) {
    if (!dir[0] || !book.id[0] || chapter < 0 || !cacheCap) return false;   // no card, or no PSRAM for the index: stream
    xSemaphoreTake(cacheLock, portMAX_DELAY);
    bool ok = cacheChapterLocked(dir, book, chapter, startMs, durMs, cancel, progress);
    xSemaphoreGive(cacheLock);
    return ok;
}

static bool cacheChapterLocked(const char* dir, const Book& book, int chapter, uint32_t startMs, uint32_t durMs,
                               const volatile bool* cancel, volatile long* progress) {
    char path[CACHE_PATH];
    cardPath(path, dir, startMs);
    if (SD_MMC.exists(path)) {
        if (cardCopyOk(path, durMs)) return true;
        cacheForget(path);
    }

    mkdirs(dir);
    // "On this card" opens a book from this; written once, with the book's first cached chapter
    String info = bookInfo(dir);
    if (!SD_MMC.exists(info.c_str())) {
        File f = SD_MMC.open(info.c_str(), FILE_WRITE);
        if (f) {
            f.printf("%s\n%s\n%s\n%s\n", book.id, book.title, book.author, book.series);
            f.close();
        }
    }

    char api[128];
    snprintf(api, sizeof(api), "/track?book=%s&chapter=%d", book.id, chapter);
    long bytes = Sidecar_Download(api, path, cancel, progress);
    if (bytes <= 0) return false;
    if (tooShort(bytes, durMs)) {
        // the sidecar's content-length matched, so the download itself was fine: fetching it again gets the
        // same stub. Leave it off the card; a fixed sidecar (0.1.19) answers an error instead.
        SD_MMC.remove(path);
        Serial.printf("card: %s is %ld bytes for %u s, not a chapter - not kept\n", path, bytes,
                      (unsigned)(durMs / 1000));
        return false;
    }
    // A full index must still record the file, or it sits on the card untracked and is never evicted.
    while (cachedCount >= MAX_CACHED) cacheDropOldest();

    snprintf(cachedPath[cachedCount], CACHE_PATH, "%s", path);
    cachedBytes[cachedCount] = bytes;
    cacheTotal += bytes;
    cachedCount++;
    cacheEvict();
    writeCacheIndex();
    return true;
}

// A proportional byte offset can land mid-frame, so re-anchor to a sync word, as the sidecar does.
static long framePos(const char* path, long approx) {
    if (approx <= 0) return -1;
    File f = SD_MMC.open(path);
    if (!f) return -1;
    f.seek((uint32_t)approx);
    uint8_t buf[4096];
    int n = f.read(buf, sizeof(buf));
    f.close();
    for (int i = 0; i + 1 < n; i++) {
        if (buf[i] == 0xFF && (buf[i + 1] & 0xE0) == 0xE0) return approx + i;
    }
    return approx;
}

static long positionMs() {
    if (!current.id[0] || selectedChapter >= chapterCount) return -1;
    uint32_t sec = AudioPlayer_GetElapsedTime();
    uint32_t durSec = chapterDur[selectedChapter] / 1000;
    // The library's clock can go wild (an unsigned subtraction in it wraps when a card read fails), and a
    // position past the end is saved as the book finished. Inside the chapter or not at all.
    if (sec > durSec + 5) {
        Serial.printf("position: decoder says %u s into a %u s chapter, not saving it\n", (unsigned)sec, (unsigned)durSec);
        return -1;
    }
    if (sec > durSec) sec = durSec;
    return (long)chapterStart[selectedChapter] + 1000L * (long)sec;
}

static int32_t replyRevision(const String& reply) {
    JsonDocument d(PsramJson());
    if (!reply.length() || deserializeJson(d, reply)) return -1;
    return d["revision"] | -1;
}

// Sent to BookOrbit when the sidecar answers; kept on the device either way, as pending when nothing answered,
// for the sync to send later. A refusal (4xx: a position the sidecar will not take) is not retried.
static void putPosition(long ms) {
    if (ms < 0 || !current.id[0] || selectedChapter >= chapterCount) return;
    char body[128];
    snprintf(body, sizeof(body), "{\"book\":\"%s\",\"assetId\":\"%s\",\"positionMs\":%ld}",
             current.id, chapterAsset[selectedChapter], ms);
    int status = 0;
    String reply = Sidecar_Put("/state", body, &status);
    if (status == 200) {
        int32_t rev = replyRevision(reply);
        if (rev >= 0) currentRev = rev;
        Pos_Save(current.id, (uint32_t)ms, currentRev, false);
    } else {
        Pos_Save(current.id, (uint32_t)ms, currentRev, status == 0);
        if (status == 0) Serial.printf("position: book %s at %ld ms kept on the device (offline)\n", current.id, ms);
    }
}

static void SavePosition() {
    putPosition(positionMs());
}

static void autoDownload(int chapter);   // with the whole-book download, below

// Listening sessions for BookOrbit's Reading log, the way its own player counts them: one opens when playback
// starts, counts only the time actually played, survives a pause of up to 5 minutes, and closes after that,
// when another book is opened, at the end of the book or before deep sleep. Under 10 s it is dropped. A closed
// one is queued (Sessions, NVS) and the cache task sends it once the sidecar answers.
#define SESSION_IDLE_MS (5UL * 60 * 1000)
#define MIN_SESSION_MS 10000
static struct {
    bool open;
    ListenSession s;
    uint32_t listenedMs;
    uint32_t lastTickAt;   // millis() of the last loop with the decoder running
    uint32_t lastPosAt;
} sess = {};
static SemaphoreHandle_t sessLock = NULL;

static uint32_t epochNow() {   // 0 until the clock has been set (NTP)
    time_t t = time(NULL);
    return t > 1700000000 ? (uint32_t)t : 0;
}

static void sessionCloseLocked(const char* why) {
    if (!sess.open) return;
    sess.open = false;
    sess.s.seconds = sess.listenedMs / 1000;
    if (sess.listenedMs < MIN_SESSION_MS) return;
    Sess_Add(sess.s);
    Serial.printf("session: book %s, %u s listened, %u -> %u ms, closed (%s)\n", sess.s.book,
                  (unsigned)sess.s.seconds, (unsigned)sess.s.startMs, (unsigned)sess.s.endMs, why);
}

static void sessionClose(const char* why) {
    if (!sessLock) return;
    xSemaphoreTake(sessLock, portMAX_DELAY);
    sessionCloseLocked(why);
    xSemaphoreGive(sessLock);
}

// Audio task, every loop while the decoder runs.
static void sessionTick() {
    uint32_t now = millis();
    xSemaphoreTake(sessLock, portMAX_DELAY);
    if (sess.open && strcmp(sess.s.book, current.id)) sessionCloseLocked("another book");
    if (sess.open && now - sess.lastTickAt > SESSION_IDLE_MS) sessionCloseLocked("paused over 5 min");
    if (!sess.open) {
        memset(&sess, 0, sizeof(sess));
        sess.open = true;
        snprintf(sess.s.book, sizeof(sess.s.book), "%s", current.id);
        sess.s.key = esp_random();
        sess.s.startedAt = epochNow();
        long p = positionMs();
        sess.s.startMs = sess.s.endMs = p > 0 ? (uint32_t)p : 0;
    } else {
        uint32_t d = now - sess.lastTickAt;
        if (d < 1000) sess.listenedMs += d;   // a longer gap was a pause, not listening
    }
    sess.lastTickAt = now;
    if (now - sess.lastPosAt >= 1000) {
        sess.lastPosAt = now;
        long p = positionMs();
        if (p >= 0) sess.s.endMs = (uint32_t)p;
        uint32_t e = epochNow();
        if (e) {
            sess.s.endedAt = e;
            if (!sess.s.startedAt) sess.s.startedAt = e - sess.listenedMs / 1000;   // the clock came on mid-way
        }
    }
    xSemaphoreGive(sessLock);
}

// Audio task while nothing plays: a session paused for 5 minutes ends at its last moment of play.
static void sessionIdle() {
    if (sess.open && millis() - sess.lastTickAt > SESSION_IDLE_MS) sessionClose("paused 5 min");
}

static bool playChapterOn(int chapter, uint32_t offsetSec) {
    if (!current.id[0] || chapter < 0 || chapter >= chapterCount) return false;

    audio.stopSong();
    selectedChapter = chapter;
    seekSec = offsetSec;

    char path[CACHE_PATH];
    cardPath(path, bookDir, chapterStart[chapter]);
    if (SD_IsAvailable()) {
        cacheChapter(bookDir, current, chapter, chapterStart[chapter], chapterDur[chapter]);   // blocking: a cold chapter is a source download + transcode
    }
    if (SD_IsAvailable() && SD_MMC.exists(path)) {
        {   // what the decoder is about to get: size, first bytes, and how long the card takes to hand over 16 KB
            File f = SD_MMC.open(path);
            uint8_t* probe = (uint8_t*)malloc(16384);
            uint32_t t0 = millis();
            int n = (f && probe) ? f.read(probe, 16384) : -1;
            Serial.printf("card: %s, %u bytes, first read %d bytes in %u ms, starts %02x %02x\n", path,
                          f ? (unsigned)f.size() : 0, n, (unsigned)(millis() - t0),
                          n > 1 ? probe[0] : 0, n > 1 ? probe[1] : 0);
            free(probe);
            if (f) f.close();
        }
        playFromCard = true;
        if (!audio.connecttoFS(SD_MMC, path, framePos(path, (long)offsetSec * 1000 * BYTES_PER_MS))) return false;
    } else if (!Sidecar_Online()) {
        Serial.printf("play: chapter %d is not on the card and the sidecar is offline\n", chapter + 1);
        failReason = "Offline";
        return false;
    } else {
        // Streaming (no card, or the card copy failed): the audio library only waits 2.5 s for the response
        // header, so a cold chapter has to be transcoded server-side first. After that the stream is instant.
        char api[128];
        playFromCard = false;
        snprintf(api, sizeof(api), "/prepare?book=%s&chapter=%d", current.id, chapter);
        Sidecar_Get(api);
        char stream[256];
        Sidecar_StreamUrl(stream, sizeof(stream), current.id, chapter, offsetSec * 1000);
        Serial.printf("play book %s chapter %d\n", current.id, chapter);
        if (!audio.connecttohost(stream)) { Serial.println("connecttohost failed"); return false; }
    }

    isPlaying = true;
    lastStateSave = millis();
    autoDownload(chapter);
    if (chapter + 1 < chapterCount) {   // fill the card with what comes next once nothing is decoding
        wantBook = current;
        snprintf(wantDir, sizeof(wantDir), "%s", bookDir);
        wantStart = chapterStart[chapter + 1];
        wantDur = chapterDur[chapter + 1];
        wantChapter = chapter + 1;
    }
    return true;
}

static bool playChapter(int chapter, uint32_t offsetSec) {
    inPlayChapter = true;
    prefetchCancel = true;   // a prefetch still writing the card would starve this chapter's first read
    bool ok = playChapterOn(chapter, offsetSec);
    chapterStartedAt = millis();
    inPlayChapter = false;
    if (!ok) playIntent = false;
    return ok;
}

static bool prefetchAllowed() {
    if (playRequest >= 0 || inPlayChapter) return false;
    // 8 s in: past the header and the input buffer is full. Wall time, not the decoder's clock, which
    // jumps to the resume point when a chapter starts mid-way.
    if (audio.isRunning()) return millis() - chapterStartedAt > 8000;
    return !playIntent;   // paused or idle; a play that is starting has intent but no decoder yet
}

static void finishBook() {
    playIntent = false;
    sessionClose("end of the book");
    char path[48];
    snprintf(path, sizeof(path), "/books/%s/finished", current.id);
    int status = 0;
    String reply = Sidecar_Put(path, "{}", &status);
    if (status == 0) {   // nothing answered: marked read once the sidecar is back (see syncStep)
        Pos_SetFinished(current.id);
        Serial.printf("book %s finished offline: marked read when online\n", current.id);
    }
    finishedHasNext = false;
    if (reply.length()) {
        JsonDocument d(PsramJson());
        if (!deserializeJson(d, reply) && d["next"].is<JsonObject>()) {
            snprintf(finishedNext.id, sizeof(finishedNext.id), "%s", d["next"]["id"] | "");
            snprintf(finishedNext.title, sizeof(finishedNext.title), "%s", d["next"]["title"] | "");
            snprintf(finishedNext.author, sizeof(finishedNext.author), "%s", d["next"]["author"] | "");
            snprintf(finishedNext.series, sizeof(finishedNext.series), "%s", d["next"]["series"] | "");
            finishedHasNext = finishedNext.id[0] != 0;
        }
        Serial.printf("book %s finished, marked read: %s\n", current.id, (d["marked"] | false) ? "yes" : "no");
    }
    // Play from here is a re-listen: chapter 1 at 0:00. BookOrbit keeps the end position until it plays.
    selectedChapter = 0;
    resumeSec = 0;
    finishedReady = true;
}

// The book's folder with what opening it offline needs: book.txt (also what "On this card" lists by) and the
// sidecar's chapter list as it came. Written whenever the book is opened or downloaded online, so the list on
// the card is the one its chapter files were named from. Not under cacheLock: a chapter download holds that for
// up to a minute, and these are files of their own (FatFs serialises the card itself).
static void saveBookFiles(const char* dir, const Book& book, const String& body) {
    if (!dir[0] || !SD_IsAvailable() || !cacheCap) return;
    mkdirs(dir);
    String info = bookInfo(dir);
    if (!SD_MMC.exists(info.c_str())) {
        File f = SD_MMC.open(info.c_str(), FILE_WRITE);
        if (f) {
            f.printf("%s\n%s\n%s\n%s\n", book.id, book.title, book.author, book.series);
            f.close();
        }
    }
    File f = SD_MMC.open(chapterList(dir).c_str(), FILE_WRITE);
    if (f) {
        f.print(body);
        f.close();
    } else {
        Serial.printf("card: cannot write %s\n", chapterList(dir).c_str());
    }
}

static String readChapterList(const char* dir) {
    if (!dir[0] || !SD_IsAvailable()) return "";
    File f = SD_MMC.open(chapterList(dir).c_str());
    if (!f) return "";
    // in one read into PSRAM: Stream::readString goes a character at a time, growing as it goes
    size_t size = f.size();
    char* buf = (char*)ps_malloc(size + 1);
    String body;
    if (buf) {
        size_t got = f.read((uint8_t*)buf, size);
        buf[got] = 0;
        body = buf;
        free(buf);
    }
    f.close();
    return body;
}

// Which chapters of the open book have a copy on the card, from the index (no card access).
static void markCardChapters() {
    size_t n = strlen(bookDir);
    int* mine = (int*)ps_malloc(sizeof(int) * MAX_CHAPTERS);
    int found = 0;
    if (mine && xSemaphoreTake(cacheLock, pdMS_TO_TICKS(2000)) == pdTRUE) {
        for (int i = 0; i < cachedCount && found < MAX_CHAPTERS; i++) {
            if (!strncmp(cachedPath[i], bookDir, n) && cachedPath[i][n] == '/') mine[found++] = i;
        }
        char path[CACHE_PATH];
        for (int c = 0; c < chapterCount; c++) {
            cardPath(path, bookDir, chapterStart[c]);
            chapterOnCard[c] = false;
            for (int k = 0; k < found && !chapterOnCard[c]; k++) chapterOnCard[c] = !strcmp(cachedPath[mine[k]], path);
        }
        xSemaphoreGive(cacheLock);
    } else {
        for (int c = 0; c < chapterCount; c++) chapterOnCard[c] = true;   // cannot tell: try them
    }
    free(mine);
}

// The chapter and the offset in it for a book-time position. A position past every chapter stays at 0.
static void seekTo(uint32_t posMs) {
    selectedChapter = 0;
    resumeSec = 0;
    for (int i = 0; i < chapterCount; i++) {
        if (posMs >= chapterStart[i] && posMs < chapterStart[i] + chapterDur[i]) {
            selectedChapter = i;
            resumeSec = (posMs - chapterStart[i]) / 1000;
            return;
        }
    }
}

// Book detail and where it was left: from the sidecar when it answers (its chapter list is then saved on the
// card), otherwise from the card and the device's own copy of the position.
static bool loadBook(const Book& book) {
    char path[64];
    snprintf(path, sizeof(path), "/books/%s", book.id);
    int status = 0;
    String body = Sidecar_Get(path, &status);
    char dir[CACHE_PATH] = "";
    bool card = SD_IsAvailable() && cacheCap > 0;
    if (card) makeBookDir(book, dir);
    bool offline = !body.length() && status == 0;   // no answer, as opposed to the sidecar saying no
    if (offline && card) body = readChapterList(dir);
    if (!body.length()) {
        // a folder with no chapter list: downloaded before the list was kept with it
        bool onCard = offline && card && SD_MMC.exists(bookInfo(dir).c_str());
        snprintf(openError, sizeof(openError), "%s", !offline ? "Could not open that book"
                                                     : onCard ? "Offline: open it once online first"
                                                              : "Offline, and not on the card");
        return false;
    }

    {   // the parsed list is gone before the card is written: the SD driver needs internal RAM for that
        JsonDocument doc(PsramJson());
        if (deserializeJson(doc, body) || doc["chapters"].as<JsonArray>().size() == 0) {
            snprintf(openError, sizeof(openError), "Could not open that book");
            return false;
        }
        current = book;
        snprintf(bookDir, sizeof(bookDir), "%s", dir);
        chapterCount = 0;
        for (JsonVariant c : doc["chapters"].as<JsonArray>()) {
            if (chapterCount >= MAX_CHAPTERS) break;
            chapterStart[chapterCount] = c["startMs"].as<uint32_t>();
            chapterDur[chapterCount] = c["durationMs"].as<uint32_t>();
            snprintf(chapterAsset[chapterCount], 41, "%s", c["assetId"].as<const char*>());
            snprintf(chapterLabel[chapterCount], 32, "%d %s", chapterCount + 1, c["title"].as<const char*>());
            chapterOnCard[chapterCount] = true;
            chapterCount++;
        }
    }
    if (!offline && card) saveBookFiles(dir, book, body);
    body = String();   // its 10-50 KB, before the next request

    // Where it was left. Online, BookOrbit's position, unless the device holds a newer one it has not sent: that
    // stands if BookOrbit has not moved since (same revision) or it is further along; the sync sends it.
    uint32_t posMs = 0;
    bool haveServer = false;
    currentRev = -1;
    SavedPos local;
    bool hasLocal = Pos_Get(book.id, &local);
    if (!offline) {
        snprintf(path, sizeof(path), "/books/%s/state", book.id);
        String state = Sidecar_Get(path, &status);
        JsonDocument sdoc(PsramJson());
        if (status == 200 && !deserializeJson(sdoc, state)) {   // "null" for a book never played
            haveServer = true;
            posMs = sdoc["positionMs"] | 0;
            currentRev = sdoc["revision"] | -1;
        }
    }
    if (haveServer && hasLocal && local.pending) {
        if (local.rev == currentRev || local.ms >= posMs) {
            Serial.printf("book %s: the device's %u ms stands over BookOrbit's %u ms (sent by the sync)\n", book.id,
                          (unsigned)local.ms, (unsigned)posMs);
            posMs = local.ms;
        } else {
            Serial.printf("book %s: listened to elsewhere since (BookOrbit %u ms, here %u ms): BookOrbit's kept\n",
                          book.id, (unsigned)posMs, (unsigned)local.ms);
            Pos_Save(book.id, posMs, currentRev, false);
        }
    } else if (!haveServer && hasLocal) {
        posMs = local.ms;
        currentRev = local.rev;
    }
    seekTo(posMs);

    if (offline) {   // only what the card holds can play
        markCardChapters();
        int have = 0;
        for (int i = 0; i < chapterCount; i++) {
            if (chapterOnCard[i]) {
                have++;
                continue;
            }
            char label[32];
            snprintf(label, sizeof(label), "%s", chapterLabel[i]);
            snprintf(chapterLabel[i], 32, MISSING_MARK "%s", label);
        }
        if (!chapterOnCard[selectedChapter]) {   // the place it was left is not here: the nearest that is
            int to = -1;
            for (int i = selectedChapter + 1; i < chapterCount && to < 0; i++) if (chapterOnCard[i]) to = i;
            for (int i = selectedChapter - 1; i >= 0 && to < 0; i--) if (chapterOnCard[i]) to = i;
            Serial.printf("book %s: chapter %d is not on the card, starting at chapter %d\n", book.id,
                          selectedChapter + 1, to + 1);
            if (to >= 0) {
                selectedChapter = to;
                resumeSec = 0;
            }
        }
        Serial.printf("book %s: offline, %d of %d chapters on the card\n", book.id, have, chapterCount);
    }
    Serial.printf("book %s: %d chapters, resume chapter %d at %us (internal RAM %u free, largest %u)\n", current.id,
                  chapterCount, selectedChapter, (unsigned)resumeSec,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return true;
}

// The audio library keeps its TLS client private and calls setInsecure() on it. An explicit template
// instantiation may name a private member (the standard exempts it from access checks), the one way to reach it
// without patching the library: the stream then checks the certificate like every other request.
WiFiClientSecure& audioTls(Audio& a);
template <WiFiClientSecure Audio::*M> struct AudioTlsClient {
    friend WiFiClientSecure& audioTls(Audio& a) { return a.*M; }
};
template struct AudioTlsClient<&Audio::clientsecure>;

// Initialize the audio player
bool AudioPlayer_Init() {
    chapterLabel = (char (*)[32])ps_calloc(MAX_CHAPTERS, 32);
    chapterAsset = (char (*)[41])ps_calloc(MAX_CHAPTERS, 41);
    if (!chapterLabel || !chapterAsset) return false;
#ifdef HARDWARE_V2
    // Audio_Init() set the codec from the 0-21 volume (10 -> register 119, about -36 dB) and nothing ever moved
    // it, on top of the slider's own software volume. The codec sits at 0 dB (register 0xBF, 0.5 dB steps) and
    // the slider alone sets loudness; above 0 dB is digital gain and clips.
    ES8311_SetVolume(75);   // 75 * 256 / 100 - 1 = 191 = 0xBF
    // Audio_Init() already set the pins; leaving MCLK out here would unset it, and the ES8311 has no clock without it.
    if (!audio.setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT, I2S_MCLK)) {
#else
    if (!audio.setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT)) {
#endif
        return false;
    }

    audio.setVolume(currentVolume);
    if (Sidecar_IsSecure()) {
        Sidecar_Trust(audioTls(audio));
        audio.setConnectionTimeout(3000, 10000);   // 2.7 s was for a handshake on a good signal
    }
    Pos_Init();
    Sess_Init();
    sessLock = xSemaphoreCreateMutex();
    cacheLock = xSemaphoreCreateMutex();
    bookLock = xSemaphoreCreateMutex();
    dlStartLock = xSemaphoreCreateMutex();

    cachedPath = (char (*)[CACHE_PATH])ps_malloc((size_t)MAX_CACHED * CACHE_PATH);
    cachedBytes = (long*)ps_malloc(sizeof(long) * MAX_CACHED);
    if (SD_IsAvailable() && cachedPath && cachedBytes) {
        loadCacheIndex();
        dropOldLayout();
        sizeCache();
    }

    // Dedicated audio task on Core 1
    BaseType_t taskCreated = xTaskCreatePinnedToCore(
        AudioPlayer_Task,
        "AudioTask",
        16384,   // 8 KB left ~1.6 KB free once card paths grew to 160 bytes; TLS handshakes run here too
        NULL,
        3,
        &audioTaskHandle,
        1
    );

    if (taskCreated != pdPASS) {
        return false;
    }

    xTaskCreatePinnedToCore(Cache_Task, "CacheTask", 12288, NULL, 2, &cacheTaskHandle, 1);

    return true;
}

// Audio task to process audio data - runs on Core 1
void AudioPlayer_Task(void *parameter) {
    static bool wasPlaying = false;
    static uint32_t reachedSec = 0;   // furthest point heard in this chapter

    while (true) {
        if (saveRequestMs >= 0) {
            long ms = saveRequestMs;
            saveRequestMs = -1;
            putPosition(ms);
        }
        if (playRequest >= 0) {
            int ch = playRequest;
            playRequest = -1;
            uint32_t offset = resumeSec;
            resumeSec = 0;   // from now on the device is at the position it is playing from
            xSemaphoreTake(bookLock, portMAX_DELAY);
            isPlaying = playChapter(ch, offset);
            xSemaphoreGive(bookLock);
            playFailed = !isPlaying;
            reachedSec = offset;
        }
        if (audio.isRunning()) {
            audio.loop();
            sessionTick();
            wasPlaying = true;
            uint32_t at = AudioPlayer_GetElapsedTime();
            if (at > reachedSec) reachedSec = at;
            if (millis() - lastStateSave > SAVE_EVERY_SECONDS * 1000) {
                lastStateSave = millis();
                SavePosition();
            }
        } else if (wasPlaying && isPlaying) {
            wasPlaying = false;
            // Only a chapter heard to its end moves on. A stream that dies (header timeout, sidecar error)
            // also stops the decoder, and advancing then skips through the book and saves each skip upstream.
            if (reachedSec + 5 < AudioPlayer_GetTotalDuration()) {
                Serial.printf("chapter %d stopped at %us of %us, not advancing\n", selectedChapter,
                              (unsigned)reachedSec, (unsigned)AudioPlayer_GetTotalDuration());
                isPlaying = false;
                playFailed = true;
                playIntent = false;
            } else {
                SavePosition();
                if (selectedChapter + 1 < chapterCount) {
                    // Auto-advance to the next chapter
                    reachedSec = 0;
                    xSemaphoreTake(bookLock, portMAX_DELAY);
                    isPlaying = playChapter(selectedChapter + 1, 0);
                    xSemaphoreGive(bookLock);
                    playFailed = !isPlaying;
                } else {
                    isPlaying = false;
                    finishBook();
                }
            }
        } else if (!isPlaying) {
            wasPlaying = false;   // paused: a later play must not look like a chapter that ended
            sessionIdle();
        }

        vTaskDelay(5); // Fast loop for smooth audio
    }
}

// Whole-book download: asked for by hand (AudioPlayer_DownloadBook, the menu's worker) or started on its own
// for the book being played (autoDownload, the audio task). startDownload fills the tables while no download
// is active; the cache task reads them only while one is, and copies what it needs before each chapter, so a
// cancel followed by a new download never changes a table under a chapter in flight (dlGen tells them apart).
static Book dlBook = {};
static char dlDir[CACHE_PATH] = "";
static uint32_t dlStart[MAX_CHAPTERS];
static uint32_t dlDur[MAX_CHAPTERS];
static int dlCount = 0;
static int dlFirst = 0;                      // the chapter it starts from; it wraps round to the ones before
static volatile int dlNext = 0;              // chapters done so far: the next is (dlFirst + dlNext) % dlCount
static volatile bool dlAuto = false;         // started for the book being played, not asked for
static char autoSkip[16] = "";               // a book whose automatic download was cancelled: not again
static volatile bool dlActive = false, dlDone = false, dlFailed = false;
static volatile uint32_t dlGen = 0;
static volatile int64_t dlTotalBytes = 0;    // estimated from the durations: CBR, BYTES_PER_MS
static volatile int64_t dlDoneBytes = 0;     // the chapters finished so far, same estimate
static volatile long dlChapterBytes = 0;     // received of the chapter in flight
static char dlMessage[64] = "";
static int dlTries = 0;
static uint32_t dlStartedAt = 0;   // millis() when it started, for the "complete in" line
static volatile int dlInFlight = -1;           // the chapter being fetched right now, -1 between chapters
static volatile uint32_t dlInFlightAt = 0;     // millis() when it was asked for
static volatile uint32_t dlInFlightDur = 0;    // its length, for the expected size

// One chapter of the download, when prefetching has nothing to do and a download would not starve playback.
static void downloadStep() {
    // an automatic download waits out a lost network (or a sidecar out of reach) instead of failing: it carries
    // on when the sidecar answers again
    if (dlAuto && !Sidecar_Online()) return;
    uint32_t gen = dlGen;
    int done = dlNext;
    if (done >= dlCount) return;
    int ch = (dlFirst + done) % dlCount;
    Book b = dlBook;
    char dir[CACHE_PATH];
    snprintf(dir, sizeof(dir), "%s", dlDir);
    uint32_t start = dlStart[ch], dur = dlDur[ch];
    prefetchCancel = false;
    if (!dlActive || gen != dlGen) return;   // cancelled while we copied
    dlChapterBytes = 0;
    uint32_t t0 = millis();
    dlInFlightAt = t0;
    dlInFlightDur = dur;
    dlInFlight = ch;
    bool ok = cacheChapter(dir, b, ch, start, dur, &prefetchCancel, &dlChapterBytes);
    dlInFlight = -1;
    if (!dlActive || gen != dlGen) return;   // cancelled (or replaced) while it ran: nothing to record
    if (ok) {
        long got = dlChapterBytes;   // 0: it was on the card already
        dlDoneBytes += (int64_t)dur * BYTES_PER_MS;
        dlChapterBytes = 0;
        dlTries = 0;
        dlNext = done + 1;
        int pct = dlTotalBytes > 0 ? (int)(dlDoneBytes * 100 / dlTotalBytes) : 0;
        if (got) {
            Serial.printf("download: %s chapter %d (%d of %d) on the card, %ld KB in %u s - %d%% of the book\n",
                          b.title, ch + 1, dlNext, dlCount, got / 1024, (unsigned)((millis() - t0) / 1000), pct);
        } else {
            Serial.printf("download: %s chapter %d (%d of %d) already on the card - %d%%\n", b.title, ch + 1,
                          dlNext, dlCount, pct);
        }
        if (dlNext >= dlCount) {
            dlActive = false;
            dlDone = true;
            Serial.printf("download: %s complete, %d chapters, in %u min\n", b.title, dlCount,
                          (unsigned)((millis() - dlStartedAt) / 60000));
        }
    } else if (prefetchCancel) {
        // a chapter started playing: it gets the card, this one is fetched again afterwards
        Serial.printf("download: %s chapter %d paused for playback, fetched again later\n", b.title, ch + 1);
    } else if (++dlTries >= 3) {
        dlActive = false;
        dlFailed = true;
        snprintf(dlMessage, sizeof(dlMessage), WiFi_IsConnected() ? "Chapter %d failed" : "Wi-Fi lost at chapter %d",
                 ch + 1);
        Serial.printf("download: %s stopped, chapter %d failed 3 times\n", b.title, ch + 1);
    } else {
        Serial.printf("download: %s chapter %d failed (try %d of 3)\n", b.title, ch + 1, dlTries);
    }
}

// What the download is doing: every 15 s while a chapter is coming in (bytes so far, speed), every minute
// otherwise, and whenever it changes between running and waiting. Driver task: the cache task is busy inside
// the chapter it is fetching.
void AudioPlayer_DownloadHeartbeat() {
    static uint32_t lastAt = 0;
    static const char* lastState = NULL;
    static long lastBytes = 0;
    static uint32_t lastNet = 0, lastCard = 0;   // Sidecar_DownloadTimes at the last line of this chapter
    static int lastCh = -1;
    if (!dlActive) {
        lastState = NULL;
        return;
    }
    int ch = dlInFlight;
    if (ch != lastCh) {   // a new chapter: its timers started again at 0
        lastCh = ch;
        lastNet = lastCard = 0;
        lastBytes = 0;
    }
    const char* state = ch >= 0                          ? "downloading"
                      : (dlAuto && !Sidecar_KnownOnline()) ? "waiting for the sidecar (offline)"
                      : !SD_IsAvailable()               ? "waiting for the card"
                      : !prefetchAllowed()              ? "waiting for playback (a chapter is starting or <8 s in)"
                                                        : "between chapters";
    uint32_t every = ch >= 0 ? 15000 : 60000;
    if (state == lastState && millis() - lastAt < every) return;
    uint32_t since = millis() - lastAt;
    lastState = state;
    lastAt = millis();
    long got = dlChapterBytes;
    int pct = dlTotalBytes > 0 ? (int)((dlDoneBytes + got) * 100 / dlTotalBytes) : 0;
    if (ch < 0) {
        Serial.printf("download: %s%s, %d of %d chapters, %d%% - %s\n", dlBook.title,
                      dlAuto ? " (while playing)" : "", dlNext, dlCount, pct, state);
        lastBytes = 0;
        return;
    }
    long want = (long)dlInFlightDur * BYTES_PER_MS;
    unsigned secs = (unsigned)((millis() - dlInFlightAt) / 1000);
    if (!got) {
        Serial.printf("download: %s chapter %d: waiting for the sidecar (%u s) - %d of %d chapters, %d%%\n",
                      dlBook.title, ch + 1, secs, dlNext, dlCount, pct);
    } else {
        long rate = (got > lastBytes && since) ? (got - lastBytes) / (long)since : 0;   // bytes/ms = KB/s
        // Where the time since the last line went: waiting for bytes from the network, or writing them to the
        // card (the rest is the loop itself). A slow patch that is all network is Wi-Fi or the sidecar; one that
        // is all card is the SD card, and then the network wait shrinks because nobody is reading the socket.
        uint32_t net, card;
        Sidecar_DownloadTimes(&net, &card);
        uint32_t dNet = net - lastNet, dCard = card - lastCard;
        lastNet = net;
        lastCard = card;
        Serial.printf("download: %s chapter %d: %ld of ~%ld KB (%ld KB/s, %u s) - network %u.%u s, card %u.%u s "
                      "of %u s, RSSI %d dBm%s - %d of %d chapters, %d%%\n",
                      dlBook.title, ch + 1, got / 1024, want / 1024, rate, secs,
                      (unsigned)(dNet / 1000), (unsigned)(dNet % 1000 / 100),
                      (unsigned)(dCard / 1000), (unsigned)(dCard % 1000 / 100), (unsigned)((since + 500) / 1000),
                      (int)WiFi.RSSI(), audio.isRunning() ? ", playing" : "", dlNext, dlCount, pct);
    }
    lastBytes = got;
}

// Fills the card with the next chapter, in the background, then with any book asked for in full
// Sends what the device kept while offline: one book per call, from the cache task, once the sidecar answers.
// A position stands if BookOrbit has not moved since it was taken (same revision) or it is further along;
// otherwise the book was listened to elsewhere meanwhile and BookOrbit's is kept. Then a book finished offline
// is marked read.
static void syncStep() {
    static uint32_t lastTry = 0;
    char id[16];
    if (millis() - lastTry < 5000 || !Pos_NextPending(id)) return;
    lastTry = millis();
    if (!Sidecar_Online()) return;
    bool loaded = !strcmp(id, current.id);
    if (loaded && isPlaying) return;   // the playing book sends its own position every 30 s
    SavedPos p;
    if (!Pos_Get(id, &p)) return;

    char path[48];
    snprintf(path, sizeof(path), "/books/%s/state", id);
    int status = 0;
    String state = Sidecar_Get(path, &status);
    if (status == 0) return;   // no answer: next time
    JsonDocument sdoc(PsramJson());
    uint32_t serverMs = 0;
    int32_t serverRev = -1;
    if (status == 200 && !deserializeJson(sdoc, state)) {
        serverMs = sdoc["positionMs"] | 0;
        serverRev = sdoc["revision"] | -1;
    }
    int32_t rev = serverRev;
    bool keepServer = false;   // listened to elsewhere since: BookOrbit's position wins
    if (p.pending && status == 200) {
        if (p.rev == serverRev || serverRev < 0 || p.ms >= serverMs) {
            char body[96];
            snprintf(body, sizeof(body), "{\"book\":\"%s\",\"assetId\":\"\",\"positionMs\":%lu}", id, (unsigned long)p.ms);
            int put = 0;
            String reply = Sidecar_Put("/state", body, &put);
            if (put == 0) return;   // no answer: next time
            if (put == 200) rev = replyRevision(reply);
            Serial.printf("sync: book %s position %u ms %s\n", id, (unsigned)p.ms, put == 200 ? "sent" : "refused");
        } else {
            keepServer = true;
            Serial.printf("sync: book %s was listened to elsewhere (BookOrbit %u ms, here %u ms): BookOrbit's kept\n",
                          id, (unsigned)serverMs, (unsigned)p.ms);
        }
    }   // the state could not be read (the book is gone, say): nothing to compare with, the position is dropped
    if (p.finished) {
        snprintf(path, sizeof(path), "/books/%s/finished", id);
        int put = 0;
        Sidecar_Put(path, "{}", &put);
        if (put == 0) return;
        Serial.printf("sync: book %s marked read (%d)\n", id, put);
    }
    if (keepServer) {   // the device takes BookOrbit's position, and the open book moves there if idle
        Pos_Save(id, serverMs, serverRev, false);
        Pos_Synced(id, serverMs, serverRev);
        if (loaded && !isPlaying && !playIntent) {
            xSemaphoreTake(bookLock, portMAX_DELAY);
            seekTo(serverMs);
            xSemaphoreGive(bookLock);
        }
    } else {
        Pos_Synced(id, p.ms, rev);   // a position saved since this one stays pending
    }
    if (loaded) currentRev = rev;
}

// Sends the oldest queued listening session, one every 5 s, once the sidecar answers. A 4xx is a session the
// sidecar will not take (too short, a book with no audio file): dropped. A 5xx is BookOrbit having a bad
// moment: tried again, five times.
static void sessionSyncStep() {
    static uint32_t lastTry = 0;
    static uint32_t failedKey = 0;
    static int failures = 0;
    ListenSession s;
    if (millis() - lastTry < 5000 || !Sess_Peek(&s)) return;
    lastTry = millis();
    if (!Sidecar_Online()) return;
    char path[48], body[200];
    snprintf(path, sizeof(path), "/books/%s/sessions", s.book);
    snprintf(body, sizeof(body),
             "{\"key\":\"%08lx\",\"startedAt\":%lu,\"endedAt\":%lu,\"durationSeconds\":%lu,\"startMs\":%lu,\"endMs\":%lu}",
             (unsigned long)s.key, (unsigned long)s.startedAt, (unsigned long)s.endedAt, (unsigned long)s.seconds,
             (unsigned long)s.startMs, (unsigned long)s.endMs);
    int status = 0;
    Sidecar_Post(path, body, &status);
    if (status == 0) return;   // no answer: next time
    if (status >= 500 && !(s.key == failedKey && ++failures >= 5)) {
        if (s.key != failedKey) {
            failedKey = s.key;
            failures = 1;
        }
        return;
    }
    Sess_Drop(s.key);
    Serial.printf("sync: session of book %s (%u s) %s (%d), %d left\n", s.book, (unsigned)s.seconds,
                  status == 200 ? "sent" : "dropped", status, Sess_Count());
}

void Cache_Task(void *parameter) {
    while (true) {
        if (sleeping) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        cacheBusy = true;
        syncStep();
        sessionSyncStep();
        // Only while nothing is decoding: a download writing the card starves the decoder's reads, and the
        // audio library gives a local file 2.5 s to produce its header.
        if (wantChapter >= 0 && SD_IsAvailable() && prefetchAllowed()) {
            Book book = wantBook;
            char dir[CACHE_PATH];
            snprintf(dir, sizeof(dir), "%s", wantDir);
            uint32_t start = wantStart, dur = wantDur;
            int chapter = wantChapter;
            wantChapter = -1;
            prefetchCancel = false;
            if (!prefetchAllowed()) {   // a play started in between: leave it for later
                wantChapter = chapter;
            } else {
                bool ok = cacheChapter(dir, book, chapter, start, dur, &prefetchCancel);
                Serial.printf("prefetch: %s chapter %d %s\n", book.title, chapter + 1,
                              ok ? "on the card" : prefetchCancel ? "paused for playback" : "failed");
            }
        } else if (dlActive && SD_IsAvailable() && prefetchAllowed()) {
            downloadStep();
        }
        cacheBusy = false;
        // a download walks straight on (chapters already on the card take no time); prefetch, and a download
        // waiting for Wi-Fi, are lazier
        bool walking = dlActive && !(dlAuto && !Sidecar_KnownOnline());
        vTaskDelay(pdMS_TO_TICKS(walking ? 50 : 1000));
    }
}

static int64_t bookBytes(const uint32_t* durs, int n) {
    int64_t total = 0;
    for (int i = 0; i < n; i++) total += (int64_t)durs[i] * BYTES_PER_MS;
    return total;
}

static void stopDownload(const char* why) {
    if (!dlActive) return;
    dlActive = false;
    prefetchCancel = true;   // the chapter in flight stops and its partial file goes
    snprintf(dlMessage, sizeof(dlMessage), "%s", why);
    Serial.printf("download: %s %s at chapter %d of %d\n", dlBook.title, why, dlNext + 1, dlCount);
}

// Fills the tables and sets it going; call with dlStartLock held and no download active. first: the chapter
// to start from (it wraps round). The caller has checked the book fits the cache: it is a rolling window, so
// a book bigger than it would evict its own first chapters to fit the last.
static void startDownload(const Book& book, const uint32_t* starts, const uint32_t* durs, int n, int first,
                          bool automatic) {
    dlBook = book;
    makeBookDir(dlBook, dlDir);
    memcpy(dlStart, starts, sizeof(uint32_t) * n);
    memcpy(dlDur, durs, sizeof(uint32_t) * n);
    dlCount = n;
    dlFirst = (first >= 0 && first < n) ? first : 0;
    dlNext = 0;
    dlTries = 0;
    dlTotalBytes = bookBytes(durs, n);
    dlDoneBytes = 0;
    dlChapterBytes = 0;
    dlMessage[0] = 0;
    dlDone = false;
    dlFailed = false;
    dlAuto = automatic;
    dlStartedAt = millis();
    dlGen = dlGen + 1;
    dlActive = true;   // last: the cache task reads the tables only once this is set
    Serial.printf("download%s: %s, %d chapters from %d, ~%lld MB\n", automatic ? " (while playing)" : "",
                  dlBook.title, n, dlFirst + 1, (long long)(dlTotalBytes >> 20));
}

bool AudioPlayer_DownloadBook(const Book& book, char* err, int errLen) {
    if (!SD_IsAvailable() || !cacheCap) {
        snprintf(err, errLen, "No SD card");
        return false;
    }
    if (dlActive && !strcmp(dlBook.id, book.id)) {
        dlAuto = false;   // already on it (perhaps on its own, while playing): now it was asked for
        return true;      // the progress screen shows it
    }
    if (dlActive && !dlAuto) {
        snprintf(err, errLen, "Already downloading another book");
        return false;
    }
    char path[64];
    snprintf(path, sizeof(path), "/books/%s", book.id);
    String body = WiFi_IsConnected() ? Sidecar_Get(path) : String();
    JsonDocument doc(PsramJson());
    if (!body.length() || deserializeJson(doc, body) || doc["chapters"].as<JsonArray>().size() == 0) {
        snprintf(err, errLen, WiFi_IsConnected() ? "Sidecar not reachable" : "Waiting for Wi-Fi");
        return false;
    }
    static uint32_t starts[MAX_CHAPTERS], durs[MAX_CHAPTERS];   // only the menu's worker comes here
    int n = 0;
    for (JsonVariant c : doc["chapters"].as<JsonArray>()) {
        if (n >= MAX_CHAPTERS) break;
        starts[n] = c["startMs"].as<uint32_t>();
        durs[n] = c["durationMs"].as<uint32_t>();
        n++;
    }
    if (bookBytes(durs, n) > cacheCap) {
        snprintf(err, errLen, "Too big for the card cache");
        return false;
    }
    char dir[CACHE_PATH];
    makeBookDir(book, dir);
    saveBookFiles(dir, book, body);   // so it opens offline
    xSemaphoreTake(dlStartLock, portMAX_DELAY);
    if (dlActive && dlAuto) stopDownload("set aside");   // asked for by hand: the automatic one makes way
    if (dlActive) {   // another book was asked for in the meantime
        xSemaphoreGive(dlStartLock);
        snprintf(err, errLen, "Already downloading another book");
        return false;
    }
    startDownload(book, starts, durs, n, 0, false);
    xSemaphoreGive(dlStartLock);
    return true;
}

// While a book plays and the network is there, the rest of it comes down to the card: from the chapter after
// this one to the end, then round to the start. Left alone: a download already running (this book's, or one
// asked for by hand), a book already all on the card, one bigger than the cache (it keeps the next-chapter
// prefetch), and a book whose automatic download was cancelled. Audio task, with bookLock held.
// Why the book being played is not coming down, once per book and reason (it is asked at every chapter).
static void autoNotStarting(const char* why) {
    static char lastId[16] = "";
    static const char* lastWhy = NULL;
    if (!strcmp(lastId, current.id) && lastWhy == why) return;
    snprintf(lastId, sizeof(lastId), "%s", current.id);
    lastWhy = why;
    Serial.printf("download: not downloading %s while it plays: %s\n", current.title, why);
}

static void autoDownload(int chapter) {
    if (!current.id[0] || chapterCount < 2) return;
    if (!SD_IsAvailable() || !cacheCap) return autoNotStarting("no card");
    if (dlActive) {
        if (strcmp(dlBook.id, current.id)) return autoNotStarting("another book is downloading");
        return;   // already on it
    }
    if (!strcmp(autoSkip, current.id)) return autoNotStarting("its download was cancelled (until a reboot)");
    if (dlDone && !strcmp(dlBook.id, current.id) && dlCount == chapterCount) return;   // all on the card
    if (bookBytes(chapterDur, chapterCount) > cacheCap) {
        return autoNotStarting("bigger than the card cache (next chapter only)");
    }
    if (xSemaphoreTake(dlStartLock, 0) != pdTRUE) return;   // the worker is starting one: it wins
    if (!dlActive) startDownload(current, chapterStart, chapterDur, chapterCount, chapter + 1, true);
    xSemaphoreGive(dlStartLock);
}

void AudioPlayer_CancelDownload() {
    if (!dlActive) return;
    if (dlAuto) snprintf(autoSkip, sizeof(autoSkip), "%s", dlBook.id);   // and it does not start again
    stopDownload("Cancelled");
}

void AudioPlayer_PrepareSleep() {
    sleeping = true;
    AudioPlayer_Stop();
    sessionClose("going to sleep");
    wantChapter = -1;
    stopDownload("stopped for sleep");   // its partial chapter is dropped; playing the book starts it again
    prefetchCancel = true;
    uint32_t t = millis();
    while (cacheBusy && millis() - t < 8000) vTaskDelay(pdMS_TO_TICKS(20));
    if (cacheBusy) Serial.println("sleep: the card was still busy after 8 s");
}

void AudioPlayer_GetDownload(DownloadStatus* out) {
    memset(out, 0, sizeof(*out));
    out->active = dlActive;
    out->done = dlDone;
    out->failed = dlFailed;
    out->automatic = dlAuto;
    snprintf(out->title, sizeof(out->title), "%s", dlBook.title);
    snprintf(out->message, sizeof(out->message), "%s", dlMessage);
    out->chaptersDone = dlNext;
    out->chapters = dlCount;
    int64_t total = dlTotalBytes;
    int64_t got = dlDoneBytes + (dlActive ? dlChapterBytes : 0);
    out->fraction = dlDone ? 1.0f : total > 0 ? (float)((double)got / (double)total) : 0.0f;
    if (out->fraction > 1.0f) out->fraction = 1.0f;
    out->inFlight = dlActive ? dlInFlight : -1;
    out->chapterBytes = out->inFlight >= 0 ? dlChapterBytes : 0;
    out->chapterExpected = out->inFlight >= 0 ? (long)dlInFlightDur * BYTES_PER_MS : 0;
}

bool AudioPlayer_OpenBook(const Book& book) {
    long ms = isPlaying ? positionMs() : -1;
    if (strcmp(book.id, current.id)) sessionClose("another book opened");
    audio.stopSong();
    isPlaying = false;
    playIntent = false;
    playRequest = -1;
    wantChapter = -1;
    putPosition(ms);   // the book being left keeps its place
    // the book being left was only coming down because it was playing; one asked for by hand carries on
    if (dlActive && dlAuto && strcmp(dlBook.id, book.id)) stopDownload("set aside");

    xSemaphoreTake(bookLock, portMAX_DELAY);
    bool ok = loadBook(book);
    xSemaphoreGive(bookLock);
    playFailed = false;
    if (ok) {   // written only when it changes: opening the same book again costs no flash write
        Book last;
        if (!AudioPlayer_LastBook(&last) || memcmp(&last, &book, sizeof(Book))) {
            Preferences p;
            p.begin("player", false);
            p.putBytes("lastBook", &book, sizeof(Book));
            p.end();
        }
    }
    return ok;
}

bool AudioPlayer_LastBook(Book* out) {
    Preferences p;
    p.begin("player", true);
    bool ok = p.getBytesLength("lastBook") == sizeof(Book) && p.getBytes("lastBook", out, sizeof(Book)) == sizeof(Book);
    p.end();
    return ok && out->id[0];
}

bool AudioPlayer_TakeFinished(Book* next, bool* hasNext) {
    if (!finishedReady) return false;
    finishedReady = false;
    *hasNext = finishedHasNext;
    if (finishedHasNext) *next = finishedNext;
    return true;
}

bool AudioPlayer_HasBook() {
    return current.id[0] && chapterCount > 0;
}

void AudioPlayer_RestartIfLoaded(const char* bookId) {
    if (!bookId || strcmp(current.id, bookId) || isPlaying || playIntent) return;
    xSemaphoreTake(bookLock, portMAX_DELAY);
    selectedChapter = 0;
    resumeSec = 0;
    xSemaphoreGive(bookLock);
}

// The book folders in the index, deduplicated: <author>/<series>/<title> of every cached chapter.
struct CardBookDir {
    char a[NAME_CHARS + 1], s[NAME_CHARS + 1], t[NAME_CHARS + 8];
};

static int cardBookDirs(CardBookDir* out, int max) {
    int n = 0;
    for (int i = 0; i < cachedCount; i++) {
        const char* p = cachedPath[i] + strlen(CACHE_ROOT) + 1;
        const char* s1 = strchr(p, '/');
        const char* s2 = s1 ? strchr(s1 + 1, '/') : NULL;
        const char* s3 = s2 ? strchr(s2 + 1, '/') : NULL;
        if (!s3) continue;
        CardBookDir d;
        snprintf(d.a, sizeof(d.a), "%.*s", (int)(s1 - p), p);
        snprintf(d.s, sizeof(d.s), "%.*s", (int)(s2 - s1 - 1), s1 + 1);
        snprintf(d.t, sizeof(d.t), "%.*s", (int)(s3 - s2 - 1), s2 + 1);
        bool seen = false;
        for (int j = n - 1; j >= 0 && !seen; j--) {
            seen = !strcmp(out[j].a, d.a) && !strcmp(out[j].s, d.s) && !strcmp(out[j].t, d.t);
        }
        if (!seen && n < max) out[n++] = d;
    }
    return n;
}

static void addEntry(CardEntry* out, int& n, int max, char kind, const char* name, const char* path) {
    for (int i = 0; i < n; i++) {
        if (out[i].kind == kind && !strcmp(out[i].name, name)) {
            out[i].count++;
            return;
        }
    }
    if (n >= max) return;
    CardEntry& e = out[n++];
    memset(&e, 0, sizeof(e));
    e.kind = kind;
    e.count = 1;
    snprintf(e.name, sizeof(e.name), "%s", name);
    snprintf(e.path, sizeof(e.path), "%s", path);
}

static void readBookInfo(CardEntry& e) {
    File f = SD_MMC.open(bookInfo(e.path).c_str());
    snprintf(e.book.title, sizeof(e.book.title), "%s", e.name);   // the folder name until book.txt says
    if (!f) return;
    String id = f.readStringUntil('\n'), t = f.readStringUntil('\n');
    String a = f.readStringUntil('\n'), s = f.readStringUntil('\n');
    f.close();
    id.trim(); t.trim(); a.trim(); s.trim();
    snprintf(e.book.id, sizeof(e.book.id), "%s", id.c_str());
    if (t.length()) snprintf(e.book.title, sizeof(e.book.title), "%s", t.c_str());
    snprintf(e.book.author, sizeof(e.book.author), "%s", a.c_str());
    snprintf(e.book.series, sizeof(e.book.series), "%s", s.c_str());
}

int AudioPlayer_CardList(const char* author, const char* series, CardEntry* out, int max) {
    if (!SD_IsAvailable() || !cacheLock || !cacheCap) return 0;
    CardBookDir* dirs = (CardBookDir*)ps_malloc(sizeof(CardBookDir) * 1000);
    if (!dirs) return 0;
    // a chapter download holds the lock for up to a minute; the menu says so instead of waiting
    if (xSemaphoreTake(cacheLock, pdMS_TO_TICKS(3000)) != pdTRUE) {
        free(dirs);
        return -1;
    }
    int books = cardBookDirs(dirs, 1000);
    xSemaphoreGive(cacheLock);

    int n = 0;
    char path[CACHE_PATH];
    for (int i = 0; i < books; i++) {
        const CardBookDir& d = dirs[i];
        if (!author[0]) {                                          // authors
            snprintf(path, sizeof(path), "%s/%s", CACHE_ROOT, d.a);
            addEntry(out, n, max, 'c', d.a, path);
        } else if (strcmp(d.a, author)) {
            continue;
        } else if (!series[0] && strcmp(d.s, NO_SERIES)) {          // an author's series
            snprintf(path, sizeof(path), "%s/%s/%s", CACHE_ROOT, d.a, d.s);
            addEntry(out, n, max, 'd', d.s, path);
        } else if ((!series[0] && !strcmp(d.s, NO_SERIES)) || !strcmp(d.s, series)) {   // books
            snprintf(path, sizeof(path), "%s/%s/%s/%s", CACHE_ROOT, d.a, d.s, d.t);
            addEntry(out, n, max, 'k', d.t, path);
        }
    }
    free(dirs);
    for (int i = 0; i < n; i++) {
        if (out[i].kind == 'k') readBookInfo(out[i]);
    }
    // folders first, then books, each A-Z
    for (int i = 1; i < n; i++) {
        CardEntry e = out[i];
        int j = i - 1;
        while (j >= 0 && (out[j].kind == 'k' && e.kind != 'k' ||
                          (out[j].kind == 'k') == (e.kind == 'k') && strcasecmp(out[j].name, e.name) > 0)) {
            out[j + 1] = out[j];
            j--;
        }
        out[j + 1] = e;
    }
    return n;
}

int AudioPlayer_CardDelete(const char* folder) {
    if (!SD_IsAvailable() || !cacheLock || !cacheCap) return 0;
    size_t len = strlen(folder);
    bool all = !strcmp(folder, CACHE_ROOT);
    // the open book lives under it: stop first, the decoder may be reading one of those files
    if (all || (!strncmp(bookDir, folder, len) && (bookDir[len] == '/' || !bookDir[len]))) AudioPlayer_Stop();
    // and a download filling it would only put it back
    if (dlActive && (all || (!strncmp(dlDir, folder, len) && (dlDir[len] == '/' || !dlDir[len])))) {
        AudioPlayer_CancelDownload();
    }

    xSemaphoreTake(cacheLock, portMAX_DELAY);   // a download finishes first; this runs on the menu's worker
    int n = 0;
    for (int i = cachedCount - 1; i >= 0; i--) {
        if (all || (!strncmp(cachedPath[i], folder, len) && cachedPath[i][len] == '/')) {
            cacheDropAt(i);
            n++;
        }
    }
    writeCacheIndex();
    if (all) {
        File root = SD_MMC.open(CACHE_ROOT);
        String kids[32];
        int k = 0;
        for (File f = root.openNextFile(); f && k < 32; f = root.openNextFile()) {
            if (f.isDirectory()) kids[k++] = f.path();
            f.close();
        }
        root.close();
        for (int i = 0; i < k; i++) removeTree(kids[i]);
    } else {
        removeTree(folder);
        // the series and author folders above it go too once they are empty (rmdir refuses otherwise)
        String up = folder;
        for (int i = 0; i < 2; i++) {
            up = up.substring(0, up.lastIndexOf('/'));
            if (up == CACHE_ROOT || !up.length()) break;
            SD_MMC.rmdir(up.c_str());
        }
    }
    xSemaphoreGive(cacheLock);
    Serial.printf("card: deleted %s (%d chapters)\n", folder, n);
    return n;
}

bool AudioPlayer_CardStats(CardStats* out) {
    memset(out, 0, sizeof(*out));
    if (!SD_IsAvailable()) return true;   // present = false
    if (!cacheLock || xSemaphoreTake(cacheLock, pdMS_TO_TICKS(3000)) != pdTRUE) return false;
    out->present = true;
    out->total = SD_MMC.totalBytes();
    out->used = SD_MMC.usedBytes();
    out->cache = cacheTotal;
    out->cap = cacheCap;
    out->chapters = cachedCount;
    CardBookDir* dirs = (CardBookDir*)ps_malloc(sizeof(CardBookDir) * 1000);
    out->books = dirs ? cardBookDirs(dirs, 1000) : 0;
    free(dirs);
    xSemaphoreGive(cacheLock);
    return true;
}

bool AudioPlayer_FormatCard() {
    AudioPlayer_Stop();
    AudioPlayer_CancelDownload();
    wantChapter = -1;
    prefetchCancel = true;                       // a running prefetch gives the lock back sooner
    xSemaphoreTake(cacheLock, portMAX_DELAY);    // and nothing new touches the card until the format is done
    bool ok = SD_Format() == ESP_OK;
    cachedCount = 0;                             // every chapter went with the card
    cacheTotal = 0;
    cacheCap = 0;
    if (SD_IsAvailable() && cachedPath && cachedBytes) {
        mkdirs(CACHE_ROOT);
        writeCacheIndex();
        sizeCache();
    }
    xSemaphoreGive(cacheLock);
    return ok;
}

// Play the open book at the saved position, or the selected chapter
bool AudioPlayer_Play() {
    isPlaying = false;
    if (!AudioPlayer_HasBook() || selectedChapter >= chapterCount) return false;
    failReason = NULL;
    playIntent = true;
    playRequest = selectedChapter;   // the audio task runs playChapter
    playFailed = false;
    return true;
}

bool AudioPlayer_PlayFailed() {
    return playFailed;
}

const char* AudioPlayer_FailReason() {
    return playFailed ? failReason : NULL;
}

const char* AudioPlayer_OpenError() {
    return openError;
}

void AudioPlayer_Stop() {
    playIntent = false;
    if (isPlaying) {
        long ms = positionMs();   // read before stopSong resets the decoder's clock
        resumeSec = (ms >= 0) ? (ms - chapterStart[selectedChapter]) / 1000 : 0;   // play continues from here
        saveRequestMs = ms;
    }
    audio.stopSong();
    isPlaying = false;
}

bool AudioPlayer_TogglePlayPause() {
    if (isPlaying) {
        AudioPlayer_Stop();
    } else {
        isPlaying = AudioPlayer_Play();
    }
    return isPlaying;
}

bool AudioPlayer_Next() {
    return AudioPlayer_SetSelected(AudioPlayer_GetSelectedIndex() + 1);
}

bool AudioPlayer_Previous() {
    return AudioPlayer_SetSelected(AudioPlayer_GetSelectedIndex() - 1);
}

int AudioPlayer_GetListCount() {
    return chapterCount;
}

const char* AudioPlayer_GetListLabel(int index) {
    return (index >= 0 && index < chapterCount) ? chapterLabel[index] : "";
}

int AudioPlayer_GetSelectedIndex() {
    return selectedChapter;
}

bool AudioPlayer_SetSelected(int index) {
    if (index < 0 || index >= chapterCount) return false;
    if (index != selectedChapter) resumeSec = 0;   // another chapter starts at its beginning
    selectedChapter = index;
    return true;
}

bool AudioPlayer_IsPlaying() {
    return isPlaying;
}

// Chapter seconds, not book seconds: the progress bar tracks one chapter at a time.
uint32_t AudioPlayer_GetTotalDuration() {
    if (selectedChapter >= chapterCount) return 0;
    return chapterDur[selectedChapter] / 1000;
}

uint32_t AudioPlayer_GetElapsedTime() {
    uint32_t lib = audio.getAudioCurrentTime();
    if (!playFromCard) return seekSec + lib;
    // from the card the clock reads 0 until the first frames are decoded, then the file position (which
    // includes the resume offset): adding seekSec counted the offset twice
    return lib > seekSec ? lib : seekSec;
}

// For the display: the decoder's clock while playing; paused (its clock is reset by stopSong), where play
// will pick up - the paused point, the saved position of a freshly opened book, or 0 for a picked chapter.
uint32_t AudioPlayer_GetPosition() {
    return isPlaying ? AudioPlayer_GetElapsedTime() : resumeSec;
}

float AudioPlayer_GetProgress() {
    uint32_t total = AudioPlayer_GetTotalDuration();
    uint32_t elapsed = AudioPlayer_GetPosition();
    return (total > 0 && elapsed <= total) ? (float)elapsed / (float)total : 0.0f;
}

const char* AudioPlayer_GetCurrentName() {
    return current.title;
}

const char* AudioPlayer_GetCurrentAuthor() {
    return current.author;
}

void AudioPlayer_SetVolume(uint8_t volume) {
    if (volume > MAX_VOLUME) volume = MAX_VOLUME;
    currentVolume = volume;
    audio.setVolume(currentVolume);
}

uint8_t AudioPlayer_GetVolume() {
    return currentVolume;
}
