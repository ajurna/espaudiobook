#include "Sidecar.h"
#include "config.h"
#include "WiFiManager.h"
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <SD_Card.h>

static String token = BOOKORBIT_API_KEY;   // bookorbit 3.8: the key is the whole credential, no login, no refresh

static String url(const char* path) {
    return String("http://") + String(SIDECAR_HOST) + ":" + String(SIDECAR_PORT) + path;
}

static void begin(HTTPClient& http, const char* path) {
    http.begin(url(path));
    http.setConnectTimeout(3000);   // a sidecar that is there connects at once; one that is not should fail fast
    http.setTimeout(30000);   // /prepare can sit through a cold transcode
    if (token.length()) http.addHeader("Authorization", "Bearer " + token);
}

// Reachability. Any answer at all (even a 404) means the sidecar is there; a connection that cannot be made
// means it is not. A failure is believed for RETRY_MS, an answer for FRESH_MS; after that /healthz is asked.
#define FRESH_MS 60000
#define RETRY_MS 15000
static volatile int8_t reach = -1;   // -1 not known, 0 unreachable, 1 answered
static volatile uint32_t reachAt = 0;
static SemaphoreHandle_t probeLock = xSemaphoreCreateMutex();

static void setReach(int8_t r) {
    if (r != reach) Serial.printf("sidecar: %s\n", r == 1 ? "reachable (online)" : "unreachable (offline)");
    reach = r;
    reachAt = millis();
}

static void noteResult(int code) {
    if (code > 0) {
        setReach(1);
    } else if (code == HTTPC_ERROR_CONNECTION_REFUSED || code == HTTPC_ERROR_NOT_CONNECTED) {
        // One failed connection is not proof: with internal RAM short the board cannot open a socket at all, and
        // calling the sidecar gone for 15 s then stops playback as "Offline". The next call asks /healthz
        // again; only that check failing counts as offline.
        Serial.printf("sidecar: a request could not connect (%d), free internal RAM %u (largest %u): checking again\n",
                      code, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        reach = -1;
    }
    // anything else (a read timeout on a slow transcode, a dropped stream) says nothing about reachability
}

bool Sidecar_Online() {
    if (!WiFi_IsConnected()) {
        if (reach != -1) Serial.println("sidecar: no Wi-Fi (offline)");
        reach = -1;   // a new network gets a fresh check
        return false;
    }
    uint32_t age = millis() - reachAt;
    if (reach == 1 && age < FRESH_MS) return true;
    if (reach == 0 && age < RETRY_MS) return false;
    if (xSemaphoreTake(probeLock, pdMS_TO_TICKS(3000)) != pdTRUE) return reach == 1;
    age = millis() - reachAt;   // another task may have just asked
    if (!(reach == 1 && age < FRESH_MS) && !(reach == 0 && age < RETRY_MS)) {
        HTTPClient http;
        http.begin(url("/healthz"));
        http.setConnectTimeout(2000);
        http.setTimeout(2000);
        int code = http.GET();
        http.end();
        setReach(code == 200 ? 1 : 0);
    }
    bool up = reach == 1;
    xSemaphoreGive(probeLock);
    return up;
}

bool Sidecar_KnownOnline() {
    return WiFi_IsConnected() && reach == 1;
}


String Sidecar_Get(const char* path, int* status) {
    if (status) *status = 0;
    if (!token.length() || !Sidecar_Online()) return "";
    HTTPClient http;
    begin(http, path);
    int code = http.GET();
    noteResult(code);
    if (status) *status = code > 0 ? code : 0;
    if (code != 200) {
        Serial.printf("sidecar GET %s: %d\n", path, code);
        http.end();
        return "";
    }
    String body = http.getString();
    http.end();
    return body;
}

String Sidecar_Post(const char* path, const char* body, int* status) {
    if (status) *status = 0;
    if (!token.length() || !Sidecar_Online()) return "";
    HTTPClient http;
    begin(http, path);
    http.addHeader("Content-Type", "application/json");
    int code = http.POST(String(body));
    noteResult(code);
    if (status) *status = code > 0 ? code : 0;
    String reply = code == 200 ? http.getString() : String();
    if (code != 200) Serial.printf("sidecar POST %s: %d\n", path, code);
    http.end();
    return reply;
}

String Sidecar_Put(const char* path, const char* body, int* status) {
    if (status) *status = 0;
    if (!token.length() || !Sidecar_Online()) return "";
    HTTPClient http;
    begin(http, path);
    int code = http.PUT(String(body));
    noteResult(code);
    if (status) *status = code > 0 ? code : 0;
    if (code != 200) {
        Serial.printf("sidecar PUT %s: %d\n", path, code);
        http.end();
        return "";
    }
    String reply = http.getString();
    http.end();
    return reply;
}

// Save a whole chapter to the card. Returns the bytes written, 0 on failure.
static volatile uint32_t netMs = 0, cardMs = 0;   // the download in flight: time waiting on each

void Sidecar_DownloadTimes(uint32_t* net, uint32_t* card) {
    *net = netMs;
    *card = cardMs;
}

// The card is written in whole blocks at block-aligned offsets: FatFs then hands full sectors straight to the
// SD driver in one multi-sector DMA write, where 2 KB chunks 10 bytes off a sector boundary (the old way) cost
// a read-modify-write of a sector at both ends of every chunk. The block has to be internal DMA-capable RAM:
// from PSRAM the SD driver bounces it through a one-sector buffer, one command per 512 bytes.
// It must also leave internal DMA RAM to spare: the audio library reads the card into PSRAM, which the SD driver
// bounces through internal RAM too, and with 8 KB taken here mid-chapter those reads failed ("sdmmc_read_sectors:
// not enough mem"), as did this download's own writes. Smaller blocks unless a good margin is left.
#define DMA_RESERVE 24576
static uint8_t* allocBlock(int* size) {
    size_t avail = heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    for (int s = 8192; s >= 2048; s /= 2) {
        if (s > 2048 && avail < (size_t)s + DMA_RESERVE) continue;
        uint8_t* b = (uint8_t*)heap_caps_malloc(s, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (b) {
            *size = s;
            return b;
        }
    }
    return NULL;
}

long Sidecar_Download(const char* path, const char* saveTo, const volatile bool* cancel, volatile long* progress) {
    if (!token.length() || !SD_IsAvailable() || !Sidecar_Online()) return 0;
    File f = SD_MMC.open(saveTo, FILE_WRITE);
    if (!f) {
        Serial.printf("card: cannot create %s\n", saveTo);
        return 0;
    }

    HTTPClient http;
    begin(http, path);
    http.setTimeout(60000);   // a cold chapter is a full transcode before the first byte
    int code = http.GET();
    noteResult(code);
    long expected = (code == 200) ? http.getSize() : 0;   // -1 if the server sent no Content-Length
    long received = 0, written = 0;
    bool ok = (code == 200);
    netMs = cardMs = 0;

    // Copied by hand instead of writeToStream so an ID3v2 tag at the start is dropped: the audio library's
    // tag parser stalls on the chapter table an M4B source leaves in it. Heap, not stack: the audio task
    // calls this with ~3 KB of stack left.
    int blockSize = 0;
    uint8_t* block = ok ? allocBlock(&blockSize) : NULL;
    if (ok && !block) ok = false;
    int fill = 0;   // bytes waiting in block
    if (ok) {
        WiFiClient* s = http.getStreamPtr();
        long skip = 0;
        uint8_t hdr[10];
        uint32_t t = millis();
        if (s->readBytes(hdr, 10) != 10) ok = false;
        netMs += millis() - t;
        if (ok) {
            received = 10;
            if (hdr[0] == 'I' && hdr[1] == 'D' && hdr[2] == '3') {
                skip = ((long)(hdr[6] & 0x7f) << 21) | ((long)(hdr[7] & 0x7f) << 14) |
                       ((long)(hdr[8] & 0x7f) << 7) | (hdr[9] & 0x7f);
                if (hdr[5] & 0x10) skip += 10;   // footer
            } else {
                memcpy(block, hdr, 10);   // into the block, so every card write stays aligned
                fill = 10;
            }
        }
        while (ok && (expected < 0 || received < expected)) {
            if (cancel && *cancel) {
                Serial.printf("sidecar download %s cancelled\n", path);
                ok = false;
                break;
            }
            long want = blockSize - fill;
            if (want > 2048) want = 2048;   // in steps: progress and cancel stay live on a slow link
            if (expected >= 0 && expected - received < want) want = expected - received;
            if (skip > 0 && skip < want) want = skip;
            t = millis();
            int r = s->readBytes(block + fill, want);   // a skipped tag lands here too and is not kept
            netMs += millis() - t;
            if (r <= 0) {
                if (expected >= 0) ok = false;   // stalled or closed early: a short file is not a chapter
                break;
            }
            received += r;
            if (progress) *progress = received;
            if (skip > 0) {
                skip -= r;
                continue;
            }
            fill += r;
            if (fill == blockSize) {
                t = millis();
                if (f.write(block, fill) != (size_t)fill) ok = false;
                else written += fill;
                cardMs += millis() - t;
                fill = 0;
            }
        }
        if (ok && fill) {   // the tail
            t = millis();
            if (f.write(block, fill) != (size_t)fill) ok = false;
            else written += fill;
            cardMs += millis() - t;
        }
    }
    free(block);
    http.end();
    f.close();

    if (!ok || written <= 0) {
        SD_MMC.remove(saveTo);
        Serial.printf("sidecar download %s: %d (%ld of %ld bytes)\n", path, code, received, expected);
        return 0;
    }
    Serial.printf("cached %s (%ld bytes%s; network %u s, card %u s, %d KB blocks)\n", saveTo, written,
                  received > written ? ", ID3 tag dropped" : "", (unsigned)(netMs / 1000), (unsigned)(cardMs / 1000),
                  blockSize / 1024);
    return written;
}

String Sidecar_UrlEncode(const char* s) {
    static const char hex[] = "0123456789ABCDEF";
    String out;
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            out += (char)*p;
        } else {
            out += '%';
            out += hex[*p >> 4];
            out += hex[*p & 15];
        }
    }
    return out;
}

// ?token= because the audio library cannot add a header; the sidecar puts the key back into a header
// before it reaches BookOrbit, which ignores a key in its own query string.
void Sidecar_StreamUrl(char* out, int n, const char* bookId, int chapter, int fromMs) {
    snprintf(out, n, "http://%s:%d/track?book=%s&chapter=%d&from_ms=%d&token=%s",
             SIDECAR_HOST, SIDECAR_PORT, bookId, chapter, fromMs, token.c_str());
}
