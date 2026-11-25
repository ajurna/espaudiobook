# player

Audiobook player for the Waveshare ESP32-S3-Touch-LCD-1.85C. Copied from
`WS-1.85C/01-Music & Internet Radio Player/Player-PIO` and cut down to one job: browse
BookOrbit books through the sidecar, play a chapter, cache chapters on the card.

## What changed vs the original

- `WebRadio.*` / `RadioStations.h` gone — the mode button now switches **book list ↔ chapter list**.
- `AudioPlayer.*` rewritten around book/chapter state instead of a flat MP3 list.
- New `Sidecar.*`: login, GET, PUT, download-to-card, and the stream URL.
- Progress is not stored on the device — every `SAVE_EVERY_SECONDS` it PUTs to the sidecar, which
  passes it to BookOrbit. Reopen a book and it resumes where you left off.

## Flow

1. The credential is `BOOKORBIT_API_KEY` in `config.h` — a BookOrbit 3.8 API key (`bok_…`). No login, no
   refresh, nothing in NVS: every request carries it as `Authorization: Bearer`.
2. Roller shows `GET /library`. Tap a book → `GET /books/{id}` + `GET /books/{id}/state` → the
   chapter holding `positionMs` is selected.
3. Play: the file on the card if it is cached, otherwise the stream
   (`GET /track?book=&chapter=&from_ms=&token=` — the audio library cannot send a header, so the
   key rides in the URL and the sidecar turns it back into a Bearer header for BookOrbit).
4. The cache task downloads the **next** chapter while you listen. Cache lives in `/cache/<bookId>/`
   with `cache/index.txt` (`<path> <bytes>`, insert order); over `CACHE_CARD_PERCENT` of the card the oldest
   entry is dropped, matching the sidecar's rule.
5. Resuming mid-chapter seeks by bytes (`BYTES_PER_MS`), re-anchored to an MP3 sync word like the
   sidecar's `find_start`.

## Config (`src/config.h`)

Copy `src/config.example.h` to `src/config.h` and fill it in. Git ignores `config.h`: it holds the Wi-Fi
password and the BookOrbit key.

`SIDECAR_HOST`, `SIDECAR_PORT`, `BOOKORBIT_API_KEY`, `CACHE_ROOT`, `CACHE_INDEX`,
`CACHE_CARD_PERCENT`, `SAVE_EVERY_SECONDS`, `BYTES_PER_MS`. Wi-Fi and the original display/volume defines
are unchanged.

## Build

```
pio run -e V2        # ES8311 (this board); -e V1 is the PCM5101 build
```

`lib/lvgl`, `lib/ESP32-audioI2S-master`, `lib/Audio_ES8311` and `lib/es8311` are junctions to `WS-1.85C/00-❗libraries/` — PlatformIO
can't read a `file://` dep path containing `❗`, so the links are the workaround. Recreate them with
`New-Item -ItemType Junction` if you clone without them.

## On hardware, check these

- Token lifetime: the device logs in once and never refreshes.
- The cache task writes the card while the decoder reads it — SD bus contention is the likely first
  glitch (dropouts while prefetching).
- Chapter list is capped at `MAX_CHAPTERS` (300), books at `MAX_BOOKS` (40), roller shows 20.
