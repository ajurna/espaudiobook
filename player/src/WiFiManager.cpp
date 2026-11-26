#include "WiFiManager.h"

// Several networks: the device scans and joins the strongest one in WIFI_NETWORKS it can see, and scans again
// when it loses it - home, a phone hotspot, somewhere else. Driven from the driver task (WiFi_Update every
// 250 ms) and never blocking: the scan is asynchronous and a join gets a deadline. The sidecar address is the
// same on every network; where it cannot be reached the player is simply offline (Sidecar_Online).
//
// config.h lists the networks as WIFI_NETWORKS ({"ssid", "password"}, ...). An older config.h with only
// WIFI_SSID / WIFI_PASSWORD still works: that one network.

struct KnownNet {
    const char* ssid;
    const char* password;
};

static const KnownNet nets[] = {
#ifdef WIFI_NETWORKS
    WIFI_NETWORKS
#else
    {WIFI_SSID, WIFI_PASSWORD},
#endif
};
static const int netCount = sizeof(nets) / sizeof(nets[0]);

enum WiFiState { W_IDLE, W_SCANNING, W_JOINING, W_UP, W_WAIT };
static WiFiState state = W_IDLE;
static uint32_t stateAt = 0;
static bool started = false;

#define SCAN_LIMIT_MS 15000   // a scan that has not finished by then is abandoned
#define JOIN_LIMIT_MS 12000   // a join that has not connected by then moves on to the next network seen
#define RESCAN_MS 30000       // nothing known in range: look again after this (each scan costs power)

// The known networks the last scan saw, strongest first: a join that fails moves on to the next.
static int candidates[16];
static int candidateCount = 0;
static int candidateAt = 0;
static const char* joining = "";   // the network being joined (WiFi.SSID() is empty until it connects)

static void setState(WiFiState s) {
    state = s;
    stateAt = millis();
}

static void startScan() {
    WiFi.scanDelete();
    if (WiFi.scanNetworks(true, false) == WIFI_SCAN_FAILED) {   // async; hidden networks are not listed
        Serial.println("wifi: scan could not start");
        setState(W_WAIT);
        return;
    }
    setState(W_SCANNING);
}

static void joinNext() {
    while (candidateAt < candidateCount) {
        const KnownNet& n = nets[candidates[candidateAt++]];
        joining = n.ssid;
        Serial.printf("wifi: joining %s\n", n.ssid);
        WiFi.begin(n.ssid, n.password);
        setState(W_JOINING);
        return;
    }
    setState(W_WAIT);
}

// Which known networks the scan found, strongest first (a network seen on several access points counts at its
// strongest).
static void pickFromScan(int found) {
    int best[sizeof(nets) / sizeof(nets[0])];
    for (int k = 0; k < netCount; k++) best[k] = -1000;
    for (int i = 0; i < found; i++) {
        String ssid = WiFi.SSID(i);
        for (int k = 0; k < netCount; k++) {
            if (ssid == nets[k].ssid && WiFi.RSSI(i) > best[k]) best[k] = WiFi.RSSI(i);
        }
    }
    WiFi.scanDelete();
    candidateCount = candidateAt = 0;
    while (candidateCount < (int)(sizeof(candidates) / sizeof(candidates[0]))) {
        int pick = -1;
        for (int k = 0; k < netCount; k++) {
            bool taken = false;
            for (int c = 0; c < candidateCount; c++) taken |= candidates[c] == k;
            if (!taken && best[k] > -1000 && (pick < 0 || best[k] > best[pick])) pick = k;
        }
        if (pick < 0) break;
        candidates[candidateCount++] = pick;
    }
    if (candidateCount) {
        Serial.printf("wifi: %d of %d known networks in range, best %s (%d dBm)\n", candidateCount, netCount,
                      nets[candidates[0]].ssid, best[candidates[0]]);
    } else if (netCount == 1) {
        // one network, not seen: it may be hidden (hidden networks are left out of scans), so try it anyway
        candidates[candidateCount++] = 0;
    } else {
        Serial.printf("wifi: none of the %d known networks in range (%d seen)\n", netCount, found);
    }
    joinNext();
}

bool WiFi_Init() {
    Serial.printf("wifi: %d known network%s\n", netCount, netCount == 1 ? "" : "s");
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(false);   // a lost network may be gone for good (we moved): scan instead
    started = true;
    startScan();
    return false;   // connects in the background; WiFi_IsConnected says when
}

void WiFi_Update() {
    if (!started) return;
    uint32_t age = millis() - stateAt;
    if (WiFi.status() == WL_CONNECTED) {
        if (state != W_UP) {
            Serial.printf("wifi: connected to %s, IP %s, %d dBm\n", WiFi.SSID().c_str(),
                          WiFi.localIP().toString().c_str(), WiFi.RSSI());
            setState(W_UP);
        }
        return;
    }
    switch (state) {
        case W_UP:
            Serial.println("wifi: connection lost, scanning");
            WiFi.disconnect(false);
            startScan();
            break;
        case W_IDLE:
            startScan();
            break;
        case W_SCANNING: {
            int found = WiFi.scanComplete();
            if (found == WIFI_SCAN_RUNNING) {
                if (age > SCAN_LIMIT_MS) {
                    Serial.println("wifi: scan took too long");
                    WiFi.scanDelete();
                    setState(W_WAIT);
                }
            } else if (found < 0) {
                setState(W_WAIT);
            } else {
                pickFromScan(found);
            }
            break;
        }
        case W_JOINING:
            if (age > JOIN_LIMIT_MS) {
                Serial.printf("wifi: could not join %s (wrong password, or it went out of range)\n", joining);
                WiFi.disconnect(false);
                joinNext();
            }
            break;
        case W_WAIT:
            if (age > RESCAN_MS) startScan();
            break;
    }
}

bool WiFi_IsConnected() {
    return WiFi.status() == WL_CONNECTED;
}

// Kept for the driver task's once-a-minute check: WiFi_Update already scans and joins on its own.
void WiFi_Reconnect() {
}

void WiFi_PrintStatus() {
    if (WiFi.status() == WL_CONNECTED) {
        Serial.printf("wifi: %s, IP %s, %d dBm\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(),
                      WiFi.RSSI());
    } else {
        Serial.printf("wifi: not connected (status %d)\n", (int)WiFi.status());
    }
}

int WiFi_GetRSSI() {
    return WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : -100;
}
