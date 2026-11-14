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
    http.setTimeout(5000);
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
long Sidecar_Download(const char* path, const char* saveTo) {
    if (!WiFi_IsConnected() || !token.length() || !SD_IsAvailable()) return 0;
    File f = SD_MMC.open(saveTo, FILE_WRITE);
    if (!f) return 0;

    HTTPClient http;
    begin(http, path);
    http.setTimeout(10000);
    int code = http.GET();
    long written = (code == 200) ? http.writeToStream(&f) : 0;
    http.end();
    f.close();

    if (written <= 0) {
        SD_MMC.remove(saveTo);
        Serial.printf("sidecar download %s: %d\n", path, code);
        return 0;
    }
    Serial.printf("cached %s (%ld bytes)\n", saveTo, written);
    return written;
}

// ?token= because the audio library cannot add a header; the sidecar puts the key back into a header
// before it reaches BookOrbit, which ignores a key in its own query string.
void Sidecar_StreamUrl(char* out, int n, const char* bookId, int chapter, int fromMs) {
    snprintf(out, n, "http://%s:%d/track?book=%s&chapter=%d&from_ms=%d&token=%s",
             SIDECAR_HOST, SIDECAR_PORT, bookId, chapter, fromMs, token.c_str());
}
