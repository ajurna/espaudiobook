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
#include <ArduinoJson.h>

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

static uint32_t chapterStart[MAX_CHAPTERS];   // ms from the start of the book
static uint32_t chapterDur[MAX_CHAPTERS];
static char chapterLabel[MAX_CHAPTERS][32];
static char chapterAsset[MAX_CHAPTERS][41];   // asset ids are exactly 40 chars, +NUL
static int chapterCount = 0;

// Card cache: /cache/<bookId>/<chapter>.mp3, and cache/index.txt in insert order for the size cap.
static char cachedPath[MAX_CACHED][64];
static long cachedBytes[MAX_CACHED];
static int cachedCount = 0;
static long cacheTotal = 0;
static char wantBook[16] = "";
static int wantChapter = -1;
static uint32_t wantStart = 0;
static int playRequest = -1;   // the UI task is fed by the watchdog, so it only queues the play: a cold
                               // chapter blocks 20-30 s, which would trip the watchdog and reboot
static bool playFailed = false;
static long saveRequestMs = -1;   // a pause asks the audio task to PUT the position: HTTP off the UI task
static SemaphoreHandle_t cacheLock = NULL;   // one card download at a time: the play path and the prefetch
                                             // can ask for the same chapter, and a half-written file looks cached
static SemaphoreHandle_t bookLock = NULL;    // the chapter tables: playChapter reads them while OpenBook rewrites

// The audio library reports what it is doing only through this hook.
void audio_info(const char* info) {
    Serial.printf("audio: %s\n", info);
}

// Named by where the chapter starts in the book, not its number: the sidecar renumbers chapters when it
// splits a long one, and a file named by number would then play a different stretch of the book.
static void cardPath(char* out, const char* bookId, uint32_t startMs) {
    snprintf(out, 64, "%s/%s/%lu.mp3", CACHE_ROOT, bookId, (unsigned long)startMs);
}

static void loadCacheIndex() {
    File f = SD_MMC.open(CACHE_INDEX);
    if (!f) return;
    while (f.available() && cachedCount < MAX_CACHED) {
        String line = f.readStringUntil('\n');
        int sp = line.indexOf(' ');
        if (sp <= 0) continue;
        snprintf(cachedPath[cachedCount], 64, "%.*s", sp, line.c_str());   // the path only, not "<path> <bytes>"
        cachedBytes[cachedCount] = atol(line.c_str() + sp + 1);
        cacheTotal += cachedBytes[cachedCount];
        cachedCount++;
    }
    f.close();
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
static bool hasId3(const char* path) {
    File f = SD_MMC.open(path);
    if (!f) return false;
    uint8_t h[3] = {0};
    f.read(h, 3);
    f.close();
    return h[0] == 'I' && h[1] == 'D' && h[2] == '3';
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

// Oldest first: the card is a rolling window, not a library.
static void cacheEvict() {
    while (cachedCount > 0 && cacheTotal > CACHE_MAX_KB * 1024L) cacheDropOldest();
}

static void cacheChapterLocked(const char* bookId, int chapter, uint32_t startMs);

static void cacheChapter(const char* bookId, int chapter, uint32_t startMs) {
    if (!bookId[0] || chapter < 0) return;
    xSemaphoreTake(cacheLock, portMAX_DELAY);
    cacheChapterLocked(bookId, chapter, startMs);
    xSemaphoreGive(cacheLock);
}

static void cacheChapterLocked(const char* bookId, int chapter, uint32_t startMs) {
    char path[64];
    cardPath(path, bookId, startMs);
    if (SD_MMC.exists(path)) {
        if (!hasId3(path)) return;
        Serial.printf("card: %s has an ID3 tag, fetching it again\n", path);
        cacheForget(path);
    }

    // FAT mkdir does not create parents: without CACHE_ROOT the book folder and every chapter write fail
    if (!SD_MMC.exists(CACHE_ROOT)) SD_MMC.mkdir(CACHE_ROOT);
    char dir[64];
    snprintf(dir, sizeof(dir), "%s/%s", CACHE_ROOT, bookId);
    if (!SD_MMC.exists(dir) && !SD_MMC.mkdir(dir)) Serial.printf("card: mkdir %s failed\n", dir);

    // The "On this card" menu lists books from the index; this is where their names come from.
    char info[72];
    snprintf(info, sizeof(info), "%s/book.txt", dir);
    if (!strcmp(bookId, current.id) && !SD_MMC.exists(info)) {
        File f = SD_MMC.open(info, FILE_WRITE);
        if (f) {
            f.printf("%s\n%s\n", current.title, current.author);
            f.close();
        }
    }

    char api[128];
    snprintf(api, sizeof(api), "/track?book=%s&chapter=%d", bookId, chapter);
    long bytes = Sidecar_Download(api, path);
    if (bytes <= 0) return;
    // A full index must still record the file, or it sits on the card untracked and is never evicted.
    while (cachedCount >= MAX_CACHED) cacheDropOldest();

    snprintf(cachedPath[cachedCount], 64, "%s", path);
    cachedBytes[cachedCount] = bytes;
    cacheTotal += bytes;
    cachedCount++;
    cacheEvict();
    writeCacheIndex();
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
    return (long)chapterStart[selectedChapter] + 1000L * AudioPlayer_GetElapsedTime();
}

static void putPosition(long ms) {
    if (ms < 0 || !current.id[0] || selectedChapter >= chapterCount) return;
    char body[128];
    snprintf(body, sizeof(body), "{\"book\":\"%s\",\"assetId\":\"%s\",\"positionMs\":%ld}",
             current.id, chapterAsset[selectedChapter], ms);
    Sidecar_Put("/state", body);
}

static void SavePosition() {
    putPosition(positionMs());
}

static bool playChapter(int chapter, uint32_t offsetSec) {
    if (!current.id[0] || chapter < 0 || chapter >= chapterCount) return false;

    audio.stopSong();
    selectedChapter = chapter;
    seekSec = offsetSec;

    char path[64];
    cardPath(path, current.id, chapterStart[chapter]);
    if (SD_IsAvailable()) {
        cacheChapter(current.id, chapter, chapterStart[chapter]);   // blocking: a cold chapter is a source download + transcode
    }
    if (SD_IsAvailable() && SD_MMC.exists(path)) {
        if (!audio.connecttoFS(SD_MMC, path, framePos(path, (long)offsetSec * 1000 * BYTES_PER_MS))) return false;
    } else {
        // Streaming (no card, or the card copy failed): the audio library only waits 2.5 s for the response
        // header, so a cold chapter has to be transcoded server-side first. After that the stream is instant.
        char api[128];
        snprintf(api, sizeof(api), "/prepare?book=%s&chapter=%d", current.id, chapter);
        Sidecar_Get(api);
        char stream[256];
        Sidecar_StreamUrl(stream, sizeof(stream), current.id, chapter, offsetSec * 1000);
        Serial.printf("play book %s chapter %d\n", current.id, chapter);
        if (!audio.connecttohost(stream)) { Serial.println("connecttohost failed"); return false; }
    }

    isPlaying = true;
    lastStateSave = millis();
    if (chapter + 1 < chapterCount) {   // fill the card with what comes next once nothing is decoding
        snprintf(wantBook, sizeof(wantBook), "%s", current.id);
        wantStart = chapterStart[chapter + 1];
        wantChapter = chapter + 1;
    }
    return true;
}

// Book detail plus the state the sidecar keeps on BookOrbit, so a book reopens where it was left.
static bool loadBook(const Book& book) {
    char path[64];
    snprintf(path, sizeof(path), "/books/%s", book.id);
    String body = Sidecar_Get(path);
    if (!body.length()) return false;

    JsonDocument doc;
    if (deserializeJson(doc, body)) return false;
    if (doc["chapters"].as<JsonArray>().size() == 0) return false;

    current = book;
    chapterCount = 0;
    for (JsonVariant c : doc["chapters"].as<JsonArray>()) {
        if (chapterCount >= MAX_CHAPTERS) break;
        chapterStart[chapterCount] = c["startMs"].as<uint32_t>();
        chapterDur[chapterCount] = c["durationMs"].as<uint32_t>();
        snprintf(chapterAsset[chapterCount], 41, "%s", c["assetId"].as<const char*>());
        snprintf(chapterLabel[chapterCount], 32, "%d %s", chapterCount + 1, c["title"].as<const char*>());
        chapterCount++;
    }

    selectedChapter = 0;
    resumeSec = 0;
    snprintf(path, sizeof(path), "/books/%s/state", book.id);
    String state = Sidecar_Get(path);
    if (state.length()) {
        JsonDocument sdoc;
        if (!deserializeJson(sdoc, state)) {
            uint32_t posMs = sdoc["positionMs"].as<uint32_t>();
            for (int i = 0; i < chapterCount; i++) {
                if (posMs >= chapterStart[i] && posMs < chapterStart[i] + chapterDur[i]) {
                    selectedChapter = i;
                    resumeSec = (posMs - chapterStart[i]) / 1000;
                    break;
                }
            }
        }
    }
    Serial.printf("book %s: %d chapters, resume chapter %d at %us\n", current.id, chapterCount,
                  selectedChapter, (unsigned)resumeSec);
    return true;
}

// Initialize the audio player
bool AudioPlayer_Init() {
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
    cacheLock = xSemaphoreCreateMutex();
    bookLock = xSemaphoreCreateMutex();

    if (SD_IsAvailable()) {
        loadCacheIndex();
    }

    // Dedicated audio task on Core 1
    BaseType_t taskCreated = xTaskCreatePinnedToCore(
        AudioPlayer_Task,
        "AudioTask",
        8192,
        NULL,
        3,
        &audioTaskHandle,
        1
    );

    if (taskCreated != pdPASS) {
        return false;
    }

    xTaskCreatePinnedToCore(Cache_Task, "CacheTask", 8192, NULL, 2, &cacheTaskHandle, 1);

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
                }
            }
        } else if (!isPlaying) {
            wasPlaying = false;   // paused: a later play must not look like a chapter that ended
        }

        vTaskDelay(5); // Fast loop for smooth audio
    }
}

// Fills the card with the next chapter, in the background
void Cache_Task(void *parameter) {
    while (true) {
        // Only while nothing is decoding: a download writing the card starves the decoder's reads, and the
        // audio library gives a local file 2.5 s to produce its header.
        if (wantChapter >= 0 && SD_IsAvailable() && !audio.isRunning() && playRequest < 0) {
            char book[16];
            snprintf(book, sizeof(book), "%s", wantBook);
            uint32_t start = wantStart;
            int chapter = wantChapter;
            wantChapter = -1;
            cacheChapter(book, chapter, start);
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

bool AudioPlayer_OpenBook(const Book& book) {
    long ms = isPlaying ? positionMs() : -1;
    audio.stopSong();
    isPlaying = false;
    playRequest = -1;
    wantChapter = -1;
    putPosition(ms);   // the book being left keeps its place

    xSemaphoreTake(bookLock, portMAX_DELAY);
    bool ok = loadBook(book);
    xSemaphoreGive(bookLock);
    playFailed = false;
    return ok;
}

bool AudioPlayer_HasBook() {
    return current.id[0] && chapterCount > 0;
}

int AudioPlayer_CardBooks(Book* out, int max) {
    if (!SD_IsAvailable() || !cacheLock) return 0;
    int n = 0;
    // a chapter download holds the lock for up to a minute; the menu says so instead of waiting
    if (xSemaphoreTake(cacheLock, pdMS_TO_TICKS(3000)) != pdTRUE) return -1;
    for (int i = 0; i < cachedCount && n < max; i++) {
        // "/cache/<id>/<chapter>.mp3"
        const char* p = cachedPath[i] + strlen(CACHE_ROOT) + 1;
        const char* slash = strchr(p, '/');
        if (!slash || slash - p >= (int)sizeof(out[0].id)) continue;
        char id[16];
        snprintf(id, sizeof(id), "%.*s", (int)(slash - p), p);
        bool seen = false;
        for (int j = 0; j < n && !seen; j++) seen = !strcmp(out[j].id, id);
        if (seen) continue;

        Book& b = out[n++];
        snprintf(b.id, sizeof(b.id), "%s", id);
        snprintf(b.title, sizeof(b.title), "Book %s", id);
        b.author[0] = 0;
        char info[72];
        snprintf(info, sizeof(info), "%s/%s/book.txt", CACHE_ROOT, id);
        File f = SD_MMC.open(info);
        if (f) {
            String t = f.readStringUntil('\n');
            String a = f.readStringUntil('\n');
            f.close();
            if (t.length()) snprintf(b.title, sizeof(b.title), "%s", t.c_str());
            snprintf(b.author, sizeof(b.author), "%s", a.c_str());
        }
    }
    xSemaphoreGive(cacheLock);
    return n;
}

// Play the open book at the saved position, or the selected chapter
bool AudioPlayer_Play() {
    isPlaying = false;
    if (!AudioPlayer_HasBook() || selectedChapter >= chapterCount) return false;
    playRequest = selectedChapter;   // the audio task runs playChapter
    playFailed = false;
    return true;
}

bool AudioPlayer_PlayFailed() {
    return playFailed;
}

void AudioPlayer_Stop() {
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
    return seekSec + audio.getAudioCurrentTime();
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
