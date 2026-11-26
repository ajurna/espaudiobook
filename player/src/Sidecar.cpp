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
    http.setTimeout(30000);   // /prepare can sit through a cold transcode
    if (token.length()) http.addHeader("Authorization", "Bearer " + token);
}


String Sidecar_Get(const char* path) {
    if (!WiFi_IsConnected() || !token.length()) return "";
    HTTPClient http;
    begin(http, path);
    int code = http.GET();
    if (code != 200) {
        Serial.printf("sidecar GET %s: %d\n", path, code);
        http.end();
        return "";
    }
    String body = http.getString();
    http.end();
    return body;
}

String Sidecar_Put(const char* path, const char* body) {
    if (!WiFi_IsConnected() || !token.length()) return "";
    HTTPClient http;
    begin(http, path);
    int code = http.PUT(String(body));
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
long Sidecar_Download(const char* path, const char* saveTo, const volatile bool* cancel, volatile long* progress) {
    if (!WiFi_IsConnected() || !token.length() || !SD_IsAvailable()) return 0;
    File f = SD_MMC.open(saveTo, FILE_WRITE);
    if (!f) {
        Serial.printf("card: cannot create %s\n", saveTo);
        return 0;
    }

    HTTPClient http;
    begin(http, path);
    http.setTimeout(60000);   // a cold chapter is a full transcode before the first byte
    int code = http.GET();
    long expected = (code == 200) ? http.getSize() : 0;   // -1 if the server sent no Content-Length
    long received = 0, written = 0;
    bool ok = (code == 200);

    // Copied by hand instead of writeToStream so an ID3v2 tag at the start is dropped: the audio library's
    // tag parser stalls on the chapter table an M4B source leaves in it. Heap, not stack: the audio task
    // calls this with ~3 KB of stack left.
    uint8_t* buf = ok ? (uint8_t*)malloc(2048) : NULL;
    if (ok && !buf) ok = false;
    if (ok) {
        WiFiClient* s = http.getStreamPtr();
        long skip = 0;
        uint8_t hdr[10];
        if (s->readBytes(hdr, 10) != 10) ok = false;
        else {
            received = 10;
            if (hdr[0] == 'I' && hdr[1] == 'D' && hdr[2] == '3') {
                skip = ((long)(hdr[6] & 0x7f) << 21) | ((long)(hdr[7] & 0x7f) << 14) |
                       ((long)(hdr[8] & 0x7f) << 7) | (hdr[9] & 0x7f);
                if (hdr[5] & 0x10) skip += 10;   // footer
            } else if (f.write(hdr, 10) != 10) {
                ok = false;
            } else {
                written = 10;
            }
        }
        while (ok && (expected < 0 || received < expected)) {
            if (cancel && *cancel) {
                Serial.printf("sidecar download %s cancelled\n", path);
                ok = false;
                break;
            }
            long want = 2048;
            if (expected >= 0 && expected - received < want) want = expected - received;
            if (skip > 0 && skip < want) want = skip;
            int r = s->readBytes(buf, want);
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
            if (f.write(buf, r) != (size_t)r) ok = false;
            else written += r;
        }
    }
    free(buf);
    http.end();
    f.close();

    if (!ok || written <= 0) {
        SD_MMC.remove(saveTo);
        Serial.printf("sidecar download %s: %d (%ld of %ld bytes)\n", path, code, received, expected);
        return 0;
    }
    Serial.printf("cached %s (%ld bytes%s)\n", saveTo, written, received > written ? ", ID3 tag dropped" : "");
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
