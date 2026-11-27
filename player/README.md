# player

Audiobook player for the Waveshare ESP32-S3-Touch-LCD-1.85C (V2: ES8311 codec). Started as a copy of
nishad2m8's `WS-1.85C/01-Music & Internet Radio Player/Player-PIO` with the radio dropped; it now browses
BookOrbit through the sidecar, plays chapters from the card (downloading each first; it does not stream), and keeps the book on the card.
Setup, libraries and the build are in the [top-level README](../README.md#2-player); this file is the map of
the code.

## Build

```
pio run -e V2 -t upload        # -e V1 is the PCM5101 board
```

`lib/lvgl`, `lib/ESP32-audioI2S-master`, `lib/Audio_ES8311` and `lib/es8311` are junctions into
`../WS-1.85C/00-❗libraries/` (PlatformIO cannot read a `file://` path containing `❗`). Git ignores both the
clone and the junctions; the top-level README has the two commands that recreate them.

## Config (`src/config.h`)

Copy `src/config.example.h` to `src/config.h` (git ignores it: Wi-Fi password and key). `WIFI_NETWORKS`
(`{"ssid", "password"},` per network; an older `WIFI_SSID`/`WIFI_PASSWORD` pair still works), `SIDECAR_URL` (`https://host` - certificate and host name checked against Mozilla's root CAs - or
`http://host:port`; an older `SIDECAR_HOST`/`SIDECAR_PORT` pair is plain http), `BOOKORBIT_API_KEY` (a BookOrbit 3.8 `bok_…`
key, read and write), `TIMEZONE_POSIX` (for the clock; e.g. `GMT0IST,M3.5.0/1,M10.5.0`), and the cache and
save settings: `CACHE_ROOT`, `CACHE_INDEX`, `CACHE_CARD_PERCENT`, `SAVE_EVERY_SECONDS`, `BYTES_PER_MS`.

## Tasks

| task | core | what it does |
|---|---|---|
| `UITask` | 0 | `lv_timer_handler()` every 10 ms: every LVGL call happens here, and the UI is built before it starts (LVGL 8 is not thread-safe). Fed by the watchdog, so it never waits on the network or the card. |
| `MenuTask` | 0 | The library's worker: fetches menu pages, opens books, starts downloads, deletes and formats. Hands results to the UI under a lock that is only held for a copy. |
| `AudioTask` | 1 | `audio.loop()`, starting chapters (a cold one blocks while it downloads), auto-advance, the 30 s position saves. |
| `CacheTask` | 1 | Card downloads: the next chapter, then the whole-book download, one chapter at a time, only while that does not starve the decoder. |
| `DriverTask` | 1 | Wi-Fi upkeep, and the UI-stall report: after 3 s without a UI heartbeat it prints every task's backtrace (the watchdog reboots at 15 s). |

## Files

- `main.cpp` - init order (display, codec, card, Wi-Fi, UI) and the tasks.
- `AudioPlayer.*` - the open book's chapters and position, playback, the card cache
  (`/cache/<author>/<series or Books>/<title>/<startMs>.mp3`, `book.txt`, `index.txt`), "On this card", Storage
  stats, format, and the whole-book download (asked for, or automatic while playing).
- `Sidecar.*` - HTTP or HTTPS to the sidecar: GET/PUT with the key as a Bearer header, and download-to-card with an ID3
  tag dropped and progress reported. `Sidecar_Online()` says whether
  the sidecar can be reached (a 2 s `/healthz` check, remembered for a minute), and every request checks it.
- `Menu.*` - the library screen: pages (home, authors, series, books, On this card, Favourites, Settings),
  long-press options, the download progress page, the Finished screen.
- `UIController.*` - the player screen from `lib/ui` (EEZ Studio): roller, buttons, arcs, clock, Wi-Fi and
  battery.
- `Screen.*` - backlight: dim, off, wake on touch (the waking touch is swallowed), redraws paused while dark;
  and the sleep timer.
- `Battery.*` - the battery from its voltage: averaged, smoothed, a LiPo curve, low (red) and critical
  (sleep) levels, a log line a minute.
- `Power.*` - deep sleep: shuts down audio, downloads, codec, amp, backlight, panel, card and Wi-Fi, wakes on a
  touch (GPIO4); releases the held pins at boot.
- `Favourites.*` - favourite authors, series and books, in NVS.
- `Positions.*` - the device's copy of each book's position, in NVS: what a book resumes from offline, and
  what the cache task sends to BookOrbit once the sidecar answers again.
- `Sessions.*` - listening sessions waiting to go to BookOrbit's Reading log, in NVS (the player opens, times
  and closes them; the cache task sends them).
- `WiFiManager.*`, `MenuIcons.c` - Wi-Fi: scans, joins the strongest known network in range, scans again when it
  is lost (driver task, never blocking); the menu's row icons.

## On hardware, check these

- SD contention: the decoder reads the card while a download writes it. Downloads wait until a chapter is 8 s
  in and stop when one starts; dropouts during a download would mean that is not enough.
- Limits: `MAX_CHAPTERS` (300) per book, 30 rows a menu page, `MAX_CACHED` (4000) chapters in the card index.
- Internal heap is tight (~25 KB free while playing). The card index, menu lists, roller text, the open
  book's chapter labels and asset ids, and mbedTLS's buffers are in PSRAM. Hardware AES still needs small
  internal bounce buffers for each TLS record, and fails ("esp-aes: Failed to allocate memory") when internal
  RAM runs out.
- TLS: the handshake runs on the calling task's stack. Each task's lowest point is logged
  (`sidecar: MenuTask stack low point …`); about 6 KB was left of 12-16 KB.
- Two core workarounds in `Sidecar.cpp`: `TrustingClient` sets the CA bundle again on every connect (the core's
  `stop()` wipes it), and `-Wl,--wrap=dns_clear_cache` makes the core's DNS cache clear take the lwIP lock
  (without it, joining a network while SNTP was resolving crashed the board).
