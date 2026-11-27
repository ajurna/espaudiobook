// Template: copy to config.h (git ignores it - it holds your Wi-Fi password and BookOrbit key) and fill in
// the Wi-Fi, sidecar and key lines.
#pragma once

// Wi-Fi: every network the player may use, {"ssid", "password"}, one per line. It scans and joins the strongest
// one in range, and scans again when it loses it. Hidden networks are not seen by the scan (with a single
// network listed it is tried anyway). The sidecar address below is the same on all of them: on a network that
// cannot reach it the player is offline and plays from the card.
#define WIFI_NETWORKS \
    {"YOUR_HOME_SSID", "YOUR_HOME_PASSWORD"}, \
    {"YOUR_PHONE_HOTSPOT", "ITS_PASSWORD"},
// (An older config.h with WIFI_SSID / WIFI_PASSWORD instead still works: that one network.)

// Timezone
#define TIMEZONE_POSIX "TM-Zone"
#define NTP_SERVER1 "pool.ntp.org"
#define NTP_SERVER2 "time.nist.gov"

// Audio
#define DEFAULT_VOLUME 10
#define MAX_VOLUME 21

// Display
#define DEFAULT_BRIGHTNESS 40
#define MIN_BRIGHTNESS 10
#define MAX_BRIGHTNESS 100

// Sidecar (BookOrbit). The player only ever talks to the sidecar, not to BookOrbit.
// https (a reverse proxy in front of the sidecar, with a certificate from any public CA) is what works away
// from home; the certificate and host name are checked. Plain http ("http://192.168.1.10:8090") also works,
// but sends the key in the clear. No trailing path. (An older SIDECAR_HOST / SIDECAR_PORT pair is plain http.)
#define SIDECAR_URL "https://sidecar.example.org"
#define BOOKORBIT_API_KEY "bok_your_key"   // BookOrbit 3.8: Settings > You > API keys, read and write, not narrowed - a key with no permissions cannot fetch chapter files or write state

// Cached chapters: /cache/<bookId>/<chapter>.mp3 plus an insert-order manifest
// at /cache/index.txt, which is what gets pruned oldest-first.
#define CACHE_ROOT "/cache"
#define CACHE_INDEX "/cache/index.txt"
#define CACHE_CARD_PERCENT 80   // share of the card the chapter cache may fill (less if other files use it)

// Playback position is saved to BookOrbit through the sidecar while playing.
#define SAVE_EVERY_SECONDS 30

// The sidecar delivers CBR 48 kbps mono, so 6 bytes per millisecond.
#define BYTES_PER_MS 6

// V2 Hardware
#ifdef HARDWARE_V2
    #define ES8311_I2C_ADDR     0x18
    #define ES8311_SAMPLE_RATE  44100
    #define ES8311_MCLK_MULTI   256
    #define ES7210_I2C_ADDR     0x40

    #define I2S_DOUT_PIN        47
    #define I2S_DIN_PIN         39
    #define I2S_BCLK_PIN        48
    #define I2S_LRC_PIN         38
    #define I2S_MCLK_PIN        2
    #define AMP_ENABLE_PIN      15
#endif
