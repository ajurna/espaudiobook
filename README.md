# espaudiobook — ESP32-S3 audiobook player for BookOrbit

Two parts, one narrow seam between them:

| part | what it is |
|---|---|
| `sidecar/` | Python (FastAPI + ffmpeg). The **only** code that knows BookOrbit routes: a proxy that turns any BookOrbit audiobook into chapter-sized MP3s, plus the library menus the device shows. |
| `player/` | PlatformIO firmware: LVGL 8 touch UI on the 1.85" round screen, MP3 playback from the TF card (it does not stream), the whole book cached to the card while you listen, progress saved back to BookOrbit. |

Board: Waveshare **ESP32-S3-Touch-LCD-1.85C V2** (ST77916 360×360, CST816 touch, ES8311 codec + NS4150B amp),
with or without the 3.7 V LiPo.

## 1. Sidecar

Needs `ffmpeg` on PATH (`uv sync` for the Python side). It holds no credential: every request carries the
device's BookOrbit API key, and the sidecar forwards it.

```sh
export BOOKORBIT_URL=http://127.0.0.1:3000 CACHE_DIR=cache PORT=8090
python sidecar/sidecar.py
python sidecar/test_sidecar.py   # transcode, seek, chapter mapping, menus, cache, routes (ffmpeg; uv sync adds the test client)
```

No ffmpeg locally? The image has it; the tests run inside it with the dev dependencies added:

```sh
docker build -t espaudiobook-sidecar:test sidecar
docker run --rm --user root --entrypoint sh espaudiobook-sidecar:test -c "uv sync --frozen -q && python test_sidecar.py"
```

Against a deployed sidecar, with the key in your shell (never in `.env`):

```sh
BOOKORBIT_API=bok_…
SIDECAR_URL=http://192.168.1.10:8090
curl -H "Authorization: Bearer $BOOKORBIT_API" https://<bookorbit>/api/v1/auth/me   # what the key may do
curl -H "Authorization: Bearer $BOOKORBIT_API" "$SIDECAR_URL/books/1429"             # chapters as the device sees them
curl -H "Authorization: Bearer $BOOKORBIT_API" -o ch0.mp3 "$SIDECAR_URL/track?book=1429&chapter=0"   # a chapter, as the player downloads it
curl -X PUT -H "Authorization: Bearer $BOOKORBIT_API" -H "Content-Type: application/json" \
  -d '{"book":"1429","assetId":"aud_…","positionMs":30000}' "$SIDECAR_URL/state"     # writes playback state
```

`/track` transcodes the chapter first if it is not cached, so the first byte can take a while; a failure is
a 500 with `{"error": …}`.

### Deploy

```sh
cp .env.example .env      # BOOKORBIT_URL, port, cache cap; no credentials - the device brings its own
docker compose up -d
```

Inside BookOrbit's compose project, so `http://app:3000` resolves:

```sh
docker compose -f docker-compose.yml -f /path/to/bookorbit/docker-compose.yml up -d
```

The image is read-only apart from `/cache` and `/tmp`, runs as uid 1000 (`PUID`/`PGID` if the bind mount is
owned by someone else), and `/healthz` reports the version. The version lives only in `sidecar/pyproject.toml`
(locked with `uv lock`); `docker-compose.yml` pins the image to it. To publish:

```sh
V=$(python -c "import tomllib;print(tomllib.load(open('sidecar/pyproject.toml','rb'))['project']['version'])")
docker build -t ajurna/espaudiobook-sidecar:$V sidecar
docker push ajurna/espaudiobook-sidecar:$V
docker tag ajurna/espaudiobook-sidecar:$V ajurna/espaudiobook-sidecar:latest
docker push ajurna/espaudiobook-sidecar:latest
```

Built on an x86 PC this is a linux/amd64 image; an ARM server needs `docker buildx build --platform …`.

### What it does with a book

Every format BookOrbit serves (M4B/M4A/MP3/OPUS/OGG/FLAC) becomes **44.1 kHz mono 48 kbps CBR MP3** with no
ID3 tag. 44.1 kHz because the ES8311 only takes 8/16/32/44.1/48 kHz and the firmware runs it at 44.1; CBR
because it makes a chapter's size and every seek exact (6 bytes/ms); no tag because the audio library's tag
parser stalls on an M4B chapter table.

- **Chapters.** BookOrbit's chapters, with three fixes. A chapter over 30 min is cut into equal parts of at
  most 15 min, titled with their start time. In a book of several files each chapter is placed in the file it
  overlaps most and snapped to that file's edges: BookOrbit rounds file durations to the second and places
  chapters with them, which put some at the very end of the previous file (book 1317: 182 bytes for a 174 s
  chapter). Chapters that start at the end of the book or have no length are dropped (1317 lists its parts
  twice). A book with no chapters is cut into 15-minute parts.
- **Cache.** Each source file is downloaded once (to a `.part`, checked against its content-length) and kept;
  each chapter is transcoded from it and kept as its own file, named by the slice it holds. A chapter is
  finished before its first byte goes out, so it is served with a content-length the device can verify. A
  chapter under half its expected size is never served or cached: the source is fetched again once, then the
  request fails with the reason. Opening a book drops cache entries no live asset points at (re-processed or
  deleted upstream), and `CACHE_MAX_BYTES` evicts oldest-first. The sqlite index holds only what the cache
  holds; playback state stays on BookOrbit.
- **Playback state.** BookOrbit keeps a position as a file and an offset into that file (it answers 400
  "positionMs exceeds the asset duration" for anything else); the device keeps book time. The sidecar converts
  through the same chapter map the device gets: a save goes to the file the position falls in, and a read comes
  back as book time (BookOrbit's own offset as `assetPositionMs`). For a one-file book the two are the same.

Routes the device uses (BookOrbit's own API is not a public integration surface - issue #650 was declined -
so all coupling stays in `sidecar.py`):

```
GET  /menu/home|authors|author|series   library pages: {title, items:[{k,t,id,a,s,...}], more}
GET  /books/{id}                        book + chapters [{assetId,title,startMs,endMs,durationMs}]
GET  /books/{id}/state                  {assetId,positionMs,...} | null     positionMs in book time
PUT  /state                             {"book","assetId","positionMs"}   book time; sidecar picks the file
PUT  /books/{id}/finished               marks it read, answers the next book in the series
PUT  /books/{id}/read-status            {"status":"read"|"unread"}; /series/read-status?author=&name= too
POST /books/{id}/sessions               a listening session for BookOrbit's Reading log (see below)
GET  /track?book=&chapter=&from_ms=     audio/mpeg, a whole chapter (or from from_ms, frame-aligned)
GET  /healthz
```

(`/books`, `/library`, `/authors`, `/track/{book}/{asset}` and `/books/{id}/state` PUT are there too.)

### Authentication

The device owns the credential: a BookOrbit API key (`bok_…`, Settings → You → API keys, BookOrbit 3.8+).
Give the device its own key, Access **Read and write**, permissions not narrowed - a key with none cannot
read chapter files or write state, and a read-only key answers 403 `API_KEY_READ_ONLY`. Keys expire, and
`GET /api/v1/auth/me` says what one can do.

The player sends it as `Authorization: Bearer` on every request, chapter downloads included. The sidecar
takes it only in a header (`Authorization` or `X-Api-Key`), never as `?token=`, so a key cannot end up in a
proxy's access log. Things to know:

- The player talks to `SIDECAR_URL`. With `https://` (a TLS proxy such as nginx in front of the sidecar, with a
  certificate from any public CA) the key is encrypted on the wire and the player checks the certificate and
  host name against Mozilla's root CA list (built into the Arduino core). That is also what makes it work away
  from home. With `http://` the key crosses the network in the clear. On the proxy, use
  `proxy_buffering off` with a long `proxy_read_timeout` (a cold chapter is a transcode before the first
  byte).
- `BOOKORBIT_API_KEY` is compiled into the firmware as text: anyone holding the device can use it. Revoke it
  in BookOrbit if the device goes missing - another reason for a key per device.
- The sidecar cannot tell the device from any other holder of the key, and with no credential it answers 401
  and forwards nothing.

## 2. Player

PlatformIO, pioarduino platform 55.03.34 (Arduino core 3 on ESP-IDF 5.5). Libraries: **LVGL 8.3**,
**ESP32-audioI2S 2.0**, Waveshare's `Audio_ES8311` + `es8311`, and **ArduinoJson 7** (the only `lib_deps`).

The first four are not in this repo. They come from Waveshare's demo package
[nishad2m8/WS-1.85C](https://github.com/nishad2m8/WS-1.85C), cloned into `WS-1.85C/` at the repo root (git
ignores it) and linked into `player/lib/` - PlatformIO cannot read a path with the `❗` in `00-❗libraries`:

```powershell
git clone --depth 1 https://github.com/nishad2m8/WS-1.85C.git WS-1.85C
$libs = (Get-ChildItem .\WS-1.85C -Directory | Where-Object Name -like '00-*libraries').FullName
foreach ($n in 'lvgl','ESP32-audioI2S-master','Audio_ES8311','es8311') { New-Item -ItemType Junction -Path ".\player\lib\$n" -Target "$libs\$n" }
```

LVGL's `lv_conf.h` is the one in that tree (`lvgl/src/lv_conf.h`: 48 KB pool, 16-bit colour). Then copy
`player/src/config.example.h` to `player/src/config.h` (git ignores it: Wi-Fi password and key) and fill in
`WIFI_NETWORKS` (one `{"ssid", "password"},` per network: it joins the strongest one in range, and scans again
when it loses it), `SIDECAR_URL` (`https://…` through a proxy, or `http://host:port`), `BOOKORBIT_API_KEY`
and `TIMEZONE_POSIX`.

```sh
cd player
pio run -e V2 -t upload        # -e V1 is the PCM5101 board
pio device monitor             # 115200
```

On Windows PlatformIO lives in `%USERPROFILE%\.platformio\penv\Scripts\pio.exe`, and the upload fails with
"port is busy" while a serial monitor holds the port. If pioarduino's first run says "Failed to install
Python dependencies", install them into that penv with its `uv` while `pio` is not running (Windows locks
`pio.exe` while it runs).

Pins (V2): I2S MCK=2 BCK=48 LRCK=38 DOUT=47, codec at I2C `0x18` (SDA 11 / SCL 10), amp enable GPIO15,
backlight GPIO5 (PWM), SDMMC CLK=14 CMD=17 D0=16, touch INT GPIO4, battery ADC GPIO8, LCD/touch reset through
the TCA9554 expander. Board-specific defines are in `src/config.h`.

Code: `src/` is the app - `main.cpp` (tasks), `AudioPlayer` (chapters, playback, card cache, downloads),
`Sidecar` (HTTP), `Menu` (library browser), `UIController` (player screen), `Screen` (backlight, sleep timer),
`Power` (deep sleep), `Favourites` (NVS), `WiFiManager`. `lib/` holds Waveshare's drivers and the EEZ-generated
player screen (`lib/ui`), copied unmodified except `SD_Card` (formats an unreadable card with 32 KB clusters) and `Display_ST77916` (deletes its
5 MHz ID-probe panel device before adding the 80 MHz one, and puts the SPI ISR on core 0 with the UI task - on
core 1 the UI task could hang for good in `spi_device_acquire_bus`) and `esp_lcd_st77916` (adds panel sleep,
SLPIN/SLPOUT, which the stock driver lacks).

### Using it

- **Library** (home): Now playing, Continue listening and Up next in series from BookOrbit, then Favourites,
  Authors, On this card and Settings. Authors → series → books, 30 rows a page. A book opens on the chapter
  holding its saved position.
- **Long press** a row for its options: favourite on/off (authors, series, books), Download to card (books),
  Mark read / Mark unread (a book, or every book of a series), Delete from card (anything under On this card,
  or the whole cache). Mark unread also moves the BookOrbit position back to the start, so the book plays from
  the beginning instead of resuming at its end; Mark read keeps the position.
- **Player**: the roller lists the chapters; prev/next chapter, play/pause, volume and brightness arcs. The
  top button goes back to the library. At the end of a book BookOrbit marks it read and the Finished screen
  offers the next one in the series.
- **Settings**: Display and power (dim after / screen off after / sleep after) and Storage (card and cache use,
  format the card).
- **Screen**: dims to 5 % after 30 s untouched and switches off after 2 min (both in Settings > Display and
  power, kept in NVS). A touch wakes it and is not passed on, so it cannot hit a button nobody could see; LVGL
  stops redrawing while it is dark. Playback carries on. The download progress page keeps it on.
- **Sleep**: after 5 min paused (or idle) and untouched - Settings > Display and power, Never/2/5/10/30 min -
  the board goes into deep sleep: play and any automatic download stopped (it starts again with play), codec
  powered down, amp and backlight held off, panel in sleep-in, card and Wi-Fi off. A touch wakes it (the touch
  controller's interrupt, GPIO4, is an RTC pin), as a fresh boot into the menu. A download asked for by hand, or
  its progress page, keeps it awake.

## 3. Playback and the card

- **Picking a track.** The chapter on the card is played with `connecttoFS`, seeking by bytes (6/ms) and
  re-anchoring on an MP3 frame. Not on the card: it is downloaded in full first (the sidecar's content-length
  is checked, and a file under half the chapter's size is not kept), then played from the card. There is no
  streaming: with no card nothing plays ("No card"), and offline only chapters already on the card play. A
  stream held a second TLS connection open for a whole chapter on a board with ~25 KB of internal RAM, and
  dropped out with the signal.
- **The whole book comes down while you listen.** Playing a book starts a download of the rest of it, from the
  next chapter to the end and then round to the start, chapter by chapter in the cache task. It waits out a
  lost network and carries on when Wi-Fi is back. It never overlaps the start of a chapter: card writes starve
  card reads, so a download only runs once the decoder is 8 s into a chapter (its buffer then rides out the
  writes) or nothing is playing, and a chapter starting cancels the one in flight (it is fetched again
  later). Opening another book sets it aside; cancelling it (the ⬇ row on home → Cancel) stops it for that book
  until a reboot. A book bigger than the card cache only gets the next chapter, one at a time.
- **Download to card** (long press) does the same for any book, from its first chapter, with a progress page
  (ring, chapter N of M, Cancel). One book at a time; it takes over from the automatic one.
- **The card cache** lives in `/cache/<author>/<series or Books>/<title>/<startMs>.mp3`, with a `book.txt` per
  book (so On this card can open it) and `/cache/index.txt` in insert order. It may use `CACHE_CARD_PERCENT`
  (80) of the card, less if other files are there, and the oldest chapter goes first when it is full.
  Chapters are named by where they start in the book, because the sidecar renumbers chapters when it splits
  a long one.
- **Progress** goes to BookOrbit through the sidecar every `SAVE_EVERY_SECONDS` (30) while playing, on pause,
  at the end of each chapter and when another book is opened: `chapter.startMs + elapsed`. The device keeps
  its own copy too (NVS, one record per book, with BookOrbit's revision of the position it replaced).

- **Listening sessions** go to BookOrbit's Reading log the way its own player records them: one starts with
  playback, counts only time actually played, carries on through a pause of up to 5 minutes, and closes after
  that, when another book is opened, at the end of the book or before deep sleep (under 10 s is dropped). The
  device queues it (NVS, 24 at most) and sends it when the sidecar answers, so sessions listened offline arrive
  later with their own times. The sidecar posts it to the book's first file with a UUID derived from the
  device's key (a resend is the same session), progress in percent of the book, `sessionType: "listen"`.
  BookOrbit lists them under the book's Reading log with source "web" (it takes no other source from a
  device like this one).

### Offline

Offline is no Wi-Fi, or Wi-Fi with no sidecar behind it (a phone hotspot): a 2 s `/healthz` check decides, and
every request checks it first, so nothing waits out a timeout.

- **Opening a book** online also saves the sidecar's chapter list in the book's folder (`chapters.json`, next
  to `book.txt`); so does Download to card. Offline the book opens from that list and resumes from the
  device's own copy of the position. A book downloaded before this has no list yet: open it once online.
- **Only what is on the card plays.** Chapters not on the card are marked ✕ in the roller; reaching one stops
  playback with "Offline" instead of skipping on. If the place a book was left is not on the card, it opens
  at the nearest chapter that is.
- **Positions reached offline** are kept as pending and sent once the sidecar answers (the cache task, one book
  every 5 s). If BookOrbit's position moved in the meantime (the book was played elsewhere), the further one
  is kept. A book finished offline is marked read then too; the Finished screen shows no next book offline.
- **Menus**: home becomes the book last played (remembered across reboots, so it is there after deep sleep),
  On this card, Favourites, Retry and Settings; Authors, Continue listening and Mark
  read/unread need the sidecar. The clock shows the time it was last set to (it survives deep sleep), or
  "Offline" if it was never set since power-up.

## Known limits

- Offline, only chapters on the card play, and a book downloaded before the chapter list was kept with it
  needs one online open first.
- No USB-power detection: the ADC only reads battery voltage. The percentage comes from a generic LiPo
  discharge curve (3.4 V empty, 4.2 V full), smoothed over ~20 s, and reads high while charging. At 10 % it
  turns red; under 3.45 V for 30 s the player saves and goes to deep sleep.
- BookOrbit's API is unofficial; if a route moves, only `sidecar.py` has to change.
- License: GPL-3.0 for project code (`LICENSE`); the vendored drivers keep their own licenses
  (`THIRD-PARTY-NOTICES.md`). Several carry no license notice at all, so they cannot be relicensed, and the
  firmware binary is GPL-3.0 covered because it links ESP32-audioI2S.
