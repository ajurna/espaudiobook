#include "Sidecar.h"
#include "config.h"
#include "WiFiManager.h"
#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <ArduinoJson.h>
#include <SD_Card.h>
#include <optional>
#include <mbedtls/platform.h>

static String token = BOOKORBIT_API_KEY;   // bookorbit 3.8: the key is the whole credential, no login, no refresh

// Where the sidecar is: SIDECAR_URL ("https://host" or "http://host:port"), or the older SIDECAR_HOST /
// SIDECAR_PORT pair, which is plain http.
#define STR_(x) #x
#define STR(x) STR_(x)
#ifdef SIDECAR_URL
static const char BASE[] = SIDECAR_URL;
#else
static const char BASE[] = "http://" SIDECAR_HOST ":" STR(SIDECAR_PORT);
#endif
static const bool TLS = strncmp(BASE, "https://", 8) == 0;

// The server certificate is checked against Mozilla's root CA list, which the core's prebuilt mbedTLS already
// carries (IDF's default "full" bundle, ~69 KB of flash): any public CA works, and the host name is checked too.
extern const uint8_t crtBundleStart[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t crtBundleEnd[] asm("_binary_x509_crt_bundle_end");

bool Sidecar_IsSecure() { return TLS; }

// The core's stop() zeroes the whole TLS context, the bundle hook and the handshake timeout with it, so a client
// set up once checks nothing the next time it connects ("No CA Chain is set"). This one sets both again on
// every connect. It adds no members, so it has the same size and layout as the class it extends.
class TrustingClient : public NetworkClientSecure {
public:
    int connect(const char* host, uint16_t port, int32_t timeout) override {
        setCACert(NULL);   // clears an earlier setInsecure(), which would otherwise win over the bundle
        setCACertBundle(crtBundleStart, crtBundleEnd - crtBundleStart);
        setHandshakeTimeout(10);   // s: a few round trips and some ECC, longer on a weak signal
        return NetworkClientSecure::connect(host, port, timeout);
    }
};
static_assert(sizeof(TrustingClient) == sizeof(NetworkClientSecure), "TrustingClient must add no members");

void Sidecar_Trust(NetworkClientSecure& client) {
    // Rebuilt in place as a TrustingClient: the audio library connects through a WiFiClient*, so the virtual
    // connect() above is the one it calls. Done once at init, before the library has used the client.
    client.~NetworkClientSecure();
    new (&client) TrustingClient();
}

// mbedTLS takes ~16 KB for a connection's receive buffer plus handshake scratch, from internal RAM by default -
// where ~30 KB is free while playing, so a second connection (a position save during a TLS stream) could not
// open. PSRAM instead; internal RAM only if PSRAM is out. Decrypting a 48 kbps stream from PSRAM costs nothing.
static void* tlsCalloc(size_t n, size_t size) {
    return heap_caps_calloc_prefer(n, size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

void Sidecar_Init() {
    mbedtls_platform_set_calloc_free(tlsCalloc, heap_caps_free);
    Serial.printf("sidecar: %s\n", BASE);
}

static String url(const char* path) {
    String u(BASE);
    if (u.endsWith("/") && path[0] == '/') path++;
    return u + path;
}

// A TLS handshake is a few round trips and some ECC on top of the TCP connect, longer on a weak signal.
#define CONNECT_MS (TLS ? 10000 : 3000)

// The lowest free stack each task has had after a request, printed when it drops: the handshake runs on the
// calling task's stack, so this is how to tell a stack size is too tight before it overflows.
static void noteStack() {
    static TaskHandle_t tasks[8];
    static UBaseType_t lows[8];
    TaskHandle_t me = xTaskGetCurrentTaskHandle();
    UBaseType_t left = uxTaskGetStackHighWaterMark(NULL);
    for (int i = 0; i < 8; i++) {
        if (tasks[i] == me || !tasks[i]) {
            if (!tasks[i] || left < lows[i]) Serial.printf("sidecar: %s stack low point %u bytes free\n",
                                                           pcTaskGetName(NULL), (unsigned)left);
            tasks[i] = me;
            if (!lows[i] || left < lows[i]) lows[i] = left;
            return;
        }
    }
}

// One request's connection. The client is declared before the HTTPClient so it outlives it: HTTPClient's
// destructor still calls stop() on it.
struct Conn {
    NetworkClient plain;
    std::optional<TrustingClient> tls;
    HTTPClient http;
    Conn(const char* path, uint32_t connectMs, uint16_t readMs, bool auth = true) {
        if (TLS) {
            tls.emplace();
            http.begin(*tls, url(path));
        } else {
            http.begin(plain, url(path));
        }
        http.setConnectTimeout(connectMs);   // a sidecar that is there connects at once; one that is not should fail fast
        http.setTimeout(readMs);
        if (auth && token.length()) http.addHeader("Authorization", "Bearer " + token);
    }
    ~Conn() {
        http.end();
        if (TLS) noteStack();
    }
};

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
        Conn c("/healthz", TLS ? 8000 : 2000, 3000, false);
        int code = c.http.GET();
        if (code != 200) Serial.printf("sidecar: /healthz %d (%s)\n", code, HTTPClient::errorToString(code).c_str());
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
    Conn c(path, CONNECT_MS, 30000);   // /prepare can sit through a cold transcode
    HTTPClient& http = c.http;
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
    Conn c(path, CONNECT_MS, 30000);   // /prepare can sit through a cold transcode
    HTTPClient& http = c.http;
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
    Conn c(path, CONNECT_MS, 30000);   // /prepare can sit through a cold transcode
    HTTPClient& http = c.http;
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

// Up to n bytes, as soon as any are there; 0 when none came within ms, the connection closed, or cancel turned
// true. Not readBytes(): a TLS client's read() returns -1 whenever no decrypted data is ready yet - between two
// 16 KB records - and readBytes() takes that as the end, so every download stopped after its first record.
static int readSome(WiFiClient* s, uint8_t* buf, int n, uint32_t ms, const volatile bool* cancel) {
    uint32_t t0 = millis();
    while (!(cancel && *cancel)) {
        int a = s->available();
        if (a > 0) {
            int r = s->read(buf, a < n ? a : n);
            return r > 0 ? r : 0;
        }
        if (!s->connected() || millis() - t0 >= ms) return 0;
        delay(5);
    }
    return 0;
}

static bool readAll(WiFiClient* s, uint8_t* buf, int n, uint32_t ms, const volatile bool* cancel) {
    for (int got = 0; got < n;) {
        int r = readSome(s, buf + got, n - got, ms, cancel);
        if (r <= 0) return false;
        got += r;
    }
    return true;
}

#define READ_MS 60000   // a cold chapter is a full transcode before the first byte

long Sidecar_Download(const char* path, const char* saveTo, const volatile bool* cancel, volatile long* progress) {
    if (!token.length() || !SD_IsAvailable() || !Sidecar_Online()) return 0;
    File f = SD_MMC.open(saveTo, FILE_WRITE);
    if (!f) {
        Serial.printf("card: cannot create %s\n", saveTo);
        return 0;
    }

    Conn c(path, CONNECT_MS, 30000);   // /prepare can sit through a cold transcode
    HTTPClient& http = c.http;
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
        if (!readAll(s, hdr, 10, READ_MS, cancel)) ok = false;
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
            int r = readSome(s, block + fill, want, READ_MS, cancel);   // a skipped tag lands here too and is not kept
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
    char path[160];
    snprintf(path, sizeof(path), "/track?book=%s&chapter=%d&from_ms=%d&token=%s", bookId, chapter, fromMs,
             token.c_str());
    snprintf(out, n, "%s", url(path).c_str());
}

// The core's hostByName() clears lwIP's DNS cache, without the TCP/IP core lock, the first time it runs after
// the network changes (every new Wi-Fi join). Clearing fires the callbacks of lookups still pending, and when one
// is SNTP's (pool.ntp.org, right after a join) it starts its next lookup from there, unlocked: lwIP asserts and
// the board reboots. Linked in with -Wl,--wrap=dns_clear_cache (platformio.ini): the clear runs under the lock.
#include <lwip/tcpip.h>
#include <lwip/dns.h>
extern "C" void __real_dns_clear_cache(void);
extern "C" void __wrap_dns_clear_cache(void) {
    LOCK_TCPIP_CORE();
    __real_dns_clear_cache();
    UNLOCK_TCPIP_CORE();
}
