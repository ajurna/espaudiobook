#!/usr/bin/env python3
"""BookOrbit proxy for the ESP32 player: one stable flat API + an ffmpeg transcode cache.

BookOrbit's API is not a stable public integration surface, so every BookOrbit-specific call
lives in this file. The firmware only ever talks to the endpoints below.

  GET  /books                     -> [{id, title, authors}]                    (audiobooks only)
  GET  /books/{id}                -> {id, title, authors, narrators, totalDurationMs, revision,
                                     chapters: [{id, title, assetId, startMs, endMs, durationMs}]}
  GET  /books/{id}/state          -> {assetId, positionMs, percentage} | null   (positionMs: book time, both ways)
  PUT  /books/{id}/state          <- {"assetId": "...", "positionMs": 1234}
  GET  /state?book={id}           -> same as /books/{id}/state, nothing is stored here
  PUT  /state                     <- {"book": "...", "assetId": "...", "positionMs": 1234}
  GET  /track/{bookId}/{assetId}  -> audio/mpeg, optional ?from_ms=N (frame-aligned)
  GET  /track?book={id}&chapter=N -> the same stream addressed by chapter number, which is what the
                                      player caches on the card
  GET  /healthz

Menu routes for the device's library browser. Each answers {"title", "items": [...], "more": bool}; an item
is {"k": kind, "t": label, ...}: "h" header, "b" book (+id, author), "A" author (+a), "S" series (+a author,
+s series). Lists page with ?offset=&limit= because the device builds at most ~30 rows at a time.
  GET  /menu/home                       -> Continue listening, Up next in series (BookOrbit's own shelves)
                                           (book rows also carry "title" and "series" for the card folders)
  GET  /menu/authors                    -> authors with audiobooks, A-Z, "Name (n)"
  GET  /menu/author?name=               -> that author's series, then books outside a series
  GET  /menu/series?author=&name=       -> the books of one series in reading order
  PUT  /books/{id}/finished             -> marks the book read in BookOrbit; {"marked", "next": book|null}
  PUT  /books/{id}/read-status          <- {"status": "read"|"unread"} -> {"marked", "of", "ids"}; unread
                                           moves the position back to the start
  PUT  /series/read-status?author=&name= <- the same for every book of that series (as /menu/series lists it)
  POST /books/{id}/sessions             <- {key, startedAt, endedAt, durationSeconds, startMs, endMs}: a listening
                                           session for BookOrbit's Reading log -> {"posted", "sessionId"}

Run: BOOKORBIT_URL=http://127.0.0.1:3000 python3 sidecar.py

The sidecar holds no credential and stores nothing. Every route needs the caller to bring its own key, so
an unauthenticated request gets 401 before anything is forwarded - only /healthz answers without one. The
key rides in the Authorization header, or as ?token= for the audio stream: the ESP32 audio library builds
its own request line and cannot add a header, and BookOrbit ignores a key in its own query string, so the
sidecar puts it back into a header before forwarding.

TLS is not handled here - nginx (or your reverse proxy) terminates it in front of the sidecar, which
serves plain http on the compose network. Put the proxy in front anyway: the token rides in the URL
for the audio stream, so plain http on the LAN would leak it.

Why transcode: the ES8311 codec on the board only accepts 8/16/32/44.1/48 kHz, so 24 kHz output
is not an option. Every BookOrbit format (M4B/M4A/MP3/OPUS/OGG/FLAC) becomes 48 kHz mono 48 kbps
CBR MP3 - one decoder path on the device and exact seek math (6 bytes/ms).
"""

import hashlib
import json
import os
import shutil
import sqlite3
import subprocess
import threading
import time
import tomllib
import unicodedata
import uuid
from datetime import datetime, timedelta, timezone
from urllib.error import HTTPError
from urllib.parse import quote
from urllib.request import Request as UrlRequest, urlopen

import uvicorn
from fastapi import Depends, FastAPI, HTTPException, Request
from fastapi.responses import JSONResponse, StreamingResponse
from starlette.exceptions import HTTPException as StarletteHTTPException

BASE = os.environ.get("BOOKORBIT_URL", "http://127.0.0.1:3000").rstrip("/")
CACHE_DIR = os.environ.get("CACHE_DIR", "cache")
PORT = int(os.environ.get("PORT", "8090"))


def version():
    # pyproject.toml is the single source of the version (uv reads it for the lockfile)
    p = os.path.join(os.path.dirname(os.path.abspath(__file__)), "pyproject.toml")
    return tomllib.load(open(p, "rb"))["project"]["version"] if os.path.exists(p) else ""

SAMPLE_RATE = 44100          # matches the firmware ES8311_SAMPLE_RATE
BITRATE_K = 48
BYTES_PER_MS = BITRATE_K * 1000 // 8000      # 6 bytes/ms - only true for our CBR output
AUDIO_FORMATS = {"m4b", "m4a", "mp3", "opus", "ogg", "flac"}
_LOCKS = {}
_GUARD = threading.Lock()


def lock_for(path):
    with _GUARD:
        return _LOCKS.setdefault(path, threading.Lock())
CACHE_MAX_BYTES = int(os.environ.get("CACHE_MAX_BYTES", "0"))   # 0 = no cap, manual rm is the policy


def api(path, method="GET", body=None, timeout=30, bearer=""):
    req = UrlRequest(f"{BASE}/api/v1/{path}", method=method)
    if bearer:
        req.add_header("authorization", bearer)
    data = json.dumps(body).encode() if body is not None else None
    if data:
        # BookOrbit's body parser only reads JSON when content-type says so; without this every POST
        # and PUT comes back 400.
        req.add_header("content-type", "application/json")
    with urlopen(req, data, timeout=timeout) as r:
        raw = r.read()
        return json.loads(raw) if raw.strip() else None   # 204 / empty body (a session POST, a DELETE)


def library(bearer):
    # BookOrbit has no GET /books list route; POST /books/query accepts an empty query.
    page = api("books/query", "POST", {}, bearer=bearer)
    items = page.get("items", page) if isinstance(page, dict) else page
    return [{"id": b["id"], "title": b.get("title") or f"book {b['id']}", "authors": b.get("authors") or [],
            "seriesName": b.get("seriesName")}  # the client groups books by this
            for b in items
            if any((f.get("format") or "").lower() in AUDIO_FORMATS for f in b.get("files", []))]


# --- library index for the device's menus ----------------------------------------------------------------

INDEX_TTL = 300          # seconds; the whole library is ~4 requests, so a few minutes stale is cheap
INDEX_PAGE = 200         # books/query rejects larger pages (500 -> 400)
_INDEX = {}              # sha256(bearer) -> (built_at, [book]); a key only ever sees its own library
_INDEX_LOCK = threading.Lock()

# Montserrat on the device has ASCII only: anything else draws as a box.
_PUNCT = str.maketrans({"‘": "'", "’": "'", "“": '"', "”": '"', "–": "-",
                        "—": "-", "…": "...", " ": " "})


def ascii_text(s):
    s = (s or "").translate(_PUNCT)
    return unicodedata.normalize("NFKD", s).encode("ascii", "ignore").decode()


def series_key(b):
    try:
        return (0, float(b["index"]), b["title"].lower())
    except (TypeError, ValueError):
        return (1, 0.0, b["title"].lower())   # unnumbered after the numbered ones


def audio_only(b):
    return any((f.get("format") or "").lower() in AUDIO_FORMATS for f in b.get("files", []))


def slim(b):
    return {"id": b["id"], "title": b.get("title") or f"book {b['id']}",
            "author": (b.get("authors") or ["Unknown"])[0], "series": b.get("seriesName") or None,
            "index": b.get("seriesIndex")}


def library_index(bearer):
    """Every audiobook the key can see, paged out of books/query and kept briefly in memory."""
    k = hashlib.sha256(bearer.encode()).hexdigest()
    with _INDEX_LOCK:
        hit = _INDEX.get(k)
        if hit and time.time() - hit[0] < INDEX_TTL:
            return hit[1]
    books, page = [], 0
    while True:
        r = api("books/query", "POST", {"sort": [{"field": "title", "dir": "asc"}],
                                        "pagination": {"page": page, "size": INDEX_PAGE}}, bearer=bearer)
        items = r.get("items") or []
        books += [slim(b) for b in items if audio_only(b)]
        page += 1
        if len(items) < INDEX_PAGE or page * INDEX_PAGE >= (r.get("total") or 0):
            break
    with _INDEX_LOCK:
        _INDEX[k] = (time.time(), books)
    return books


def shelves(bearer, types, limit=20):
    """BookOrbit's dashboard shelves (continue-listening, up-next-in-series), audiobooks only."""
    r = api("dashboard/scrollers/batch", "POST",
            {"items": [{"id": t, "type": t, "limit": limit} for t in types]}, bearer=bearer)
    out = {t: [] for t in types}
    for it in r.get("items") or []:
        if it.get("id") in out and not it.get("failed"):
            out[it["id"]] = [slim(b) for b in it.get("books") or [] if audio_only(b)]
    return out


def book_item(b, label=None):
    # title and series too: the device files a book on its card as <author>/<series>/<title>
    return {"k": "b", "id": str(b["id"]), "t": ascii_text(label or b["title"]), "title": ascii_text(b["title"]),
            "author": ascii_text(b["author"]), "series": ascii_text(b["series"] or "")}


def menu_page(title, items, offset, limit):
    limit = max(1, min(limit, 50))
    return {"title": ascii_text(title), "items": items[offset:offset + limit], "more": offset + limit < len(items)}


def menu_home(bearer):
    s = shelves(bearer, ["continue-listening", "up-next-in-series"])
    items = []
    for key, head in (("continue-listening", "Continue listening"), ("up-next-in-series", "Up next in series")):
        if s[key]:
            items.append({"k": "h", "t": head})
            items += [book_item(b) for b in s[key]]
    return items


def menu_authors(bearer):
    counts = {}
    for b in library_index(bearer):
        counts[b["author"]] = counts.get(b["author"], 0) + 1
    return [{"k": "A", "t": ascii_text(f"{a} ({n})"), "a": a}
            for a, n in sorted(counts.items(), key=lambda x: ascii_text(x[0]).lower())]


def menu_author(name, bearer):
    mine = [b for b in library_index(bearer) if b["author"] == name]
    series = {}
    for b in mine:
        if b["series"]:
            series[b["series"]] = series.get(b["series"], 0) + 1
    items = []
    if series:
        items.append({"k": "h", "t": "Series"})
        items += [{"k": "S", "t": ascii_text(f"{s} ({n})"), "a": name, "s": s}
                  for s, n in sorted(series.items(), key=lambda x: ascii_text(x[0]).lower())]
    solo = sorted((b for b in mine if not b["series"]), key=lambda b: b["title"].lower())
    if solo:
        items.append({"k": "h", "t": "Books"})
        items += [book_item(b) for b in solo]
    return items


def menu_series(author, name, bearer):
    books = sorted((b for b in library_index(bearer) if b["author"] == author and b["series"] == name),
                   key=series_key)
    return [book_item(b, f"{b['index']}. {b['title']}" if b["index"] not in (None, "") else b["title"])
            for b in books]


def next_in_series(book_id, bearer):
    """The next audiobook in the same series by series number, or None (no series, unnumbered, last one)."""
    lib = library_index(bearer)
    me = next((b for b in lib if str(b["id"]) == str(book_id)), None)
    if not me or not me["series"] or series_key(me)[0]:
        return None
    later = [b for b in lib if b["series"] == me["series"] and b["author"] == me["author"]
             and not series_key(b)[0] and series_key(b)[1] > series_key(me)[1]]
    return min(later, key=series_key) if later else None


# Listening sessions, the way BookOrbit's own player records them (its Reading log): POST
# books/files/{fileId}/sessions with a UUID, start and end, seconds listened, the book's progress at the end and
# how far it moved (percent, 0-100), sessionType "listen". The device knows book times and its own session key;
# the rest is filled in here.
SESSION_NS = uuid.UUID("6f1c3c84-2c55-4a51-9a52-6e2f3f0b7c11")
MIN_SESSION_SECONDS = 10   # BookOrbit's player drops anything shorter too


def iso(dt):
    return dt.astimezone(timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.") + f"{dt.microsecond // 1000:03d}Z"


def post_session(book_id, s, bearer):
    """s from the device: key (its own id for the session, so a resend is the same session), durationSeconds,
    startMs / endMs (book time), startedAt / endedAt (epoch seconds; 0 when the device's clock was not set, then
    it ends now). The session goes to the book's first file, which is the one BookOrbit's player opens."""
    duration = int(s.get("durationSeconds") or 0)
    if duration < MIN_SESSION_SECONDS:
        return {"posted": False, "reason": f"shorter than {MIN_SESSION_SECONDS} s"}
    m = api(f"audiobooks/{book_id}/manifest", bearer=bearer)
    assets = sorted(m.get("assets") or [], key=lambda a: a.get("sequence") or 0)
    if not assets or not assets[0].get("fileId"):
        return fail(f"book {book_id} has no audio file to log a session against", 404)
    total = m.get("totalDurationMs") or sum(a.get("durationMs") or 0 for a in assets)

    def pct(ms):
        return round(min(max(int(ms or 0), 0) / total * 100, 100), 4) if total else 0

    ended = (datetime.fromtimestamp(int(s["endedAt"]), timezone.utc) if s.get("endedAt")
             else datetime.now(timezone.utc))
    started = (datetime.fromtimestamp(int(s["startedAt"]), timezone.utc) if s.get("startedAt")
               else ended - timedelta(seconds=duration))
    sid = str(uuid.uuid5(SESSION_NS, f"{book_id}:{s.get('key') or iso(started)}"))
    api(f"books/files/{assets[0]['fileId']}/sessions", "POST", {
        "sessionId": sid,
        "startedAt": iso(started),
        "endedAt": iso(ended),
        "durationSeconds": duration,
        "progressDelta": round(pct(s.get("endMs")) - pct(s.get("startMs")), 4),
        "endProgress": pct(s.get("endMs")),
        "sessionType": "listen",
    }, bearer=bearer)
    return {"posted": True, "sessionId": sid}


def finish_book(book_id, bearer):
    # BookOrbit's web app marks a book finished with this PATCH; a position at 100% alone does not move it
    # off Continue listening or onto Up next in series.
    try:
        api(f"books/{book_id}/status", "PATCH", {"status": "read"}, bearer=bearer)
        marked = True
    except HTTPError:
        marked = False          # e.g. a read-only key: the device still shows Finished and the next book
    nxt = next_in_series(book_id, bearer)
    return {"marked": marked, "next": {"id": str(nxt["id"]), "title": ascii_text(nxt["title"]),
                                       "author": ascii_text(nxt["author"]),
                                       "series": ascii_text(nxt["series"] or "")} if nxt else None}


READ_STATUSES = ("read", "unread")


def set_read(book_id, status, bearer):
    """read: BookOrbit's finished flag; the position stays. unread: not started - the position goes back to the
    start as well, or opening the book would resume at its end and finish it again. The position first:
    BookOrbit moves a book to "reading" on its own when its progress changes."""
    if status == "unread":
        st = api(f"audiobooks/{book_id}/playback-state", bearer=bearer) or {}
        if st.get("positionMs") or st.get("completed"):
            save_state(book_id, st.get("assetId") or "", 0, bearer)
    api(f"books/{book_id}/status", "PATCH", {"status": status}, bearer=bearer)


def mark_books(ids, status, bearer):
    done = []
    for i in ids:
        try:
            set_read(i, status, bearer)
            done.append(str(i))
        except HTTPError as e:
            print(f"read status: book {i} -> {status} failed: {e}")
    # ids: the device resets its own resume point if the book it has loaded was marked unread
    return {"marked": len(done), "of": len(ids), "ids": done}


def series_books(author, name, bearer):
    return [str(b["id"]) for b in library_index(bearer) if b["author"] == author and b["series"] == name]


def author_id(name, bearer):
    hits = api(f"authors?q={quote(str(name))}&size=5", bearer=bearer).get("items", [])
    return next((a["id"] for a in hits if (a.get("name") or "").lower() == str(name).lower()),
                hits[0]["id"] if hits else None)


def by_author(name, bearer, size=100):
    # mirrors BookOrbit's own GET /authors/{id}/books; size is capped at 100 per page server-side
    aid = author_id(name, bearer)
    if aid is None:
        return []
    ids = {str(r[0]) for r in connect().execute("select distinct book_id from tracks")}
    out, page = [], 0
    while True:
        items = api(f"authors/{aid}/books?page={page}&size={size}", bearer=bearer).get("items", []) or []
        out += [{"id": b["id"], "title": b.get("title") or f"book {b['id']}",
                 "authors": b.get("authors") or [], "seriesName": b.get("seriesName"),
                 "cached": str(b["id"]) in ids}
                for b in items if any((f.get("format") or "").lower() in AUDIO_FORMATS for f in b.get("files", []))]
        if len(items) < size:
            return out
        page += 1


PART_MS = 15 * 60 * 1000          # part length for books without usable chapter markers
LONG_CHAPTER_MS = 2 * PART_MS     # longer chapters are split: 30 min is ~11 MB, about what the device fetches
                                  # inside its 60 s download timeout


def clock(ms):
    h, mins = divmod(ms // 60000, 60)
    return f"{h}:{mins:02d}"


SNAP_MS = 5000   # how far from a file's start or end a chapter edge is taken to be that edge (see remap_chapters)


def remap_chapters(m):
    """BookOrbit's chapters, each placed in the asset it overlaps most and snapped to that file's edges.

    BookOrbit places a chapter in its asset with the assets' durations, which it rounds to whole seconds
    (book 1317, one MP3 per part: "Part 01" is 19.513 s and its asset says 20000 ms). The rounding adds up
    over a book's files, and a chapter that starts on a file boundary lands either at the very end of the
    previous file (Part 02 at offset 19513 of the 20 s Part 01 file: 182 bytes of audio) or a little way into
    the right one (Part 06 at offset 244). Its start and end are near-exact, the asset bounds are not, so the
    asset is chosen by overlap and an edge within SNAP_MS of a file edge is that edge. toEnd: the chapter
    runs to the end of its file, so it is cut without -t (a rounded length would clip or overrun it).

    Chapters that start at the end of the book or later, or have no length, are dropped: 1317 lists its 32
    parts twice, the second copy starting at the book's last millisecond and running on to twice its length -
    audio that does not exist."""
    assets = sorted(m.get("assets") or [], key=lambda a: a.get("sequence") or 0)
    total = m.get("totalDurationMs") or sum(a.get("durationMs") or 0 for a in assets)
    chapters = [{**c, "endMs": min(c["endMs"], total) if total else c["endMs"]} for c in m["chapters"]
                if c["endMs"] > c["startMs"] and (not total or c["startMs"] < total - SNAP_MS)]
    if len(assets) < 2 or not all(a.get("durationMs") for a in assets):
        return chapters   # one file (an M4B): offsets are exact, there is nothing to re-place
    bounds, t = [], 0
    for a in assets:
        bounds.append((a, t, t + a["durationMs"]))
        t += a["durationMs"]
    out = []
    for c in chapters:
        a, a0, a1 = max(bounds, key=lambda b: min(c["endMs"], b[2]) - max(c["startMs"], b[1]))
        off = c["startMs"] - a0
        out.append({**c, "assetId": a["assetId"], "assetOffsetMs": 0 if off <= SNAP_MS else off,
                    "toEnd": a1 - c["endMs"] <= SNAP_MS})
    return out


def split_long(chapters):
    """BookOrbit's chapters, with any chapter over LONG_CHAPTER_MS cut into equal parts of at most PART_MS
    (book 6674: a 20 s "001" then one 11 h chapter, which would be a 239 MB file). A part's title leads
    with its start time so the device's 20-character roller rows stay distinct. Renumbered: sequence is
    the index the device asks for."""
    out = []
    for c in chapters:
        span = c["endMs"] - c["startMs"]
        if span <= LONG_CHAPTER_MS:
            out.append({**c, "sequence": len(out)})
            continue
        n = -(-span // PART_MS)
        step = -(-span // n)
        for off in range(0, span, step):
            start = c["startMs"] + off
            out.append({**c, "id": f"{c['id']}_{off // 1000}", "title": f"{clock(start)} {c['title']}",
                        "sequence": len(out), "assetOffsetMs": (c.get("assetOffsetMs") or 0) + off,
                        "startMs": start, "endMs": start + min(step, span - off),
                        "toEnd": bool(c.get("toEnd")) and off + step >= span})   # only the last part
    return out


def chapters_of(m):
    """BookOrbit's chapters (long ones split, see split_long), or fixed-length parts when it has none (book
    1416: one 37 h M4B, chapters []). Without parts the device gets no chapter list, and a track request
    finds no chapter and transcodes the whole asset as one file. Same shape as BookOrbit's: sequence is the
    index the device asks for."""
    chapters = remap_chapters(m) if m["chapters"] else []
    if chapters:
        return split_long(chapters)
    parts, book_ms = [], 0
    for a in m["assets"]:
        # one asset: its length is the book's. Several with no durations: one part each, length unknown.
        dur = a.get("durationMs") or (m.get("totalDurationMs") if len(m["assets"]) == 1 else 0) or 0
        offset = 0
        while True:
            span = min(PART_MS, dur - offset) if dur else 0
            n = len(parts)
            parts.append({"id": f"part_{n}", "title": f"{clock(book_ms + offset)}:00", "assetId": a["assetId"],
                          "sequence": n, "assetOffsetMs": offset,
                          "startMs": book_ms + offset, "endMs": book_ms + offset + span})
            offset += span
            if not dur or offset >= dur:
                break
        book_ms += dur
    return parts


def book_detail(book_id, bearer):
    m = api(f"audiobooks/{book_id}/manifest", bearer=bearer)
    sweep(book_id, m["assets"])   # viewing a book is not a cached file, so no book row here
    return {"id": m["book"]["id"], "title": m["book"]["title"], "authors": m["book"]["authors"],
            "narrators": m["book"]["narrators"], "totalDurationMs": m["totalDurationMs"],
            "revision": m["revision"],
            "chapters": [{"id": c["id"], "title": c["title"], "assetId": c["assetId"],
                          "startMs": c["startMs"], "endMs": c["endMs"],
                          # BookOrbit chapters have no durationMs field (packages/types/src/audiobook.ts:237)
                          "durationMs": c["endMs"] - c["startMs"]}
                         for c in chapters_of(m)]}


# BookOrbit's playback state is a file and an offset into that file (assetId + positionMs; it answers 400
# "positionMs exceeds the asset duration" otherwise, and reports 1 s into 1317's Part 06 file as 11.17%). The
# device thinks in book time - chapter.startMs + elapsed - like every chapter list it gets. For one file the two
# are the same; for a book of many files they are converted here, through the same chapter map the device has.

POSITION_SLACK_MS = 5000   # a save at the very end of the last chapter may land a little past it


def to_asset_position(chapters, assets, position_ms):
    """Book time -> (assetId, offset into that file), or (None, position_ms) for a book with no chapters."""
    if not chapters:
        return None, position_ms
    c = next((c for c in chapters if c["startMs"] <= position_ms < c["endMs"]), chapters[-1])
    off = (c.get("assetOffsetMs") or 0) + max(0, min(position_ms, c["endMs"]) - c["startMs"])
    dur = next((a.get("durationMs") for a in assets if a["assetId"] == c["assetId"]), None)
    if dur:
        off = min(off, dur - 1)   # BookOrbit checks against its own (rounded) length of the file
    return c["assetId"], off


def to_book_position(chapters, asset_id, offset_ms):
    """(assetId, offset into that file) -> book time, or None when no chapter is in that file."""
    mine = [c for c in chapters if c["assetId"] == asset_id]
    if not mine:
        return None
    start = lambda c: c.get("assetOffsetMs") or 0
    # the chapter of that file the offset falls in; past the last one's span (a rounded end), the last one
    c = max((c for c in mine if start(c) <= offset_ms), key=start, default=mine[0])
    return max(c["startMs"], min(c["startMs"] + offset_ms - start(c), c["endMs"] - 1))


def book_state(book_id, bearer):
    """BookOrbit's state with positionMs in book time (its own offset into the file kept as assetPositionMs)."""
    st = api(f"audiobooks/{book_id}/playback-state", bearer=bearer)
    if not st or not st.get("assetId"):
        return st
    m = api(f"audiobooks/{book_id}/manifest", bearer=bearer)
    pos = to_book_position(chapters_of(m), st["assetId"], st.get("positionMs") or 0)
    return {**st, "positionMs": pos, "assetPositionMs": st.get("positionMs")} if pos is not None else st


def save_state(book_id, asset_id, position_ms, bearer):
    """position_ms is book time (the device's); BookOrbit is sent the file it falls in and the offset into it.
    The device's own assetId is only the fallback: the position says which file it is in."""
    m = api(f"audiobooks/{book_id}/manifest", bearer=bearer)
    chapters = chapters_of(m)
    end = chapters[-1]["endMs"] if chapters else 0
    # A position outside the book is a device bug (a decoder clock gone wrong), not a place to keep: saved as
    # it was, to_asset_position would pin it to the last millisecond and BookOrbit would call the book done.
    if position_ms < 0 or (end and position_ms > end + POSITION_SLACK_MS):
        print(f"state: refused position {position_ms} ms for book {book_id} (book is {end} ms)")
        return fail(f"positionMs {position_ms} is outside the book (0..{end})", 400)
    asset, offset = to_asset_position(chapters, m["assets"], position_ms)
    current = api(f"audiobooks/{book_id}/playback-state", bearer=bearer) or {}
    # revision/operation fields are BookOrbit's, so fill them here
    return api(f"audiobooks/{book_id}/playback-state", "PUT", {
        "assetId": asset or asset_id,
        "positionMs": offset,
        "capturedAt": datetime.now(timezone.utc).isoformat(),
        "operationId": str(uuid.uuid4()),
        "baseRevision": current.get("revision", 0),
        "manifestRevision": current.get("manifestRevision") or m["revision"],
    }, bearer=bearer)


def connect():
    # path read here, not at import, so a test or a changed CACHE_DIR still lands in the right place
    os.makedirs(CACHE_DIR, exist_ok=True)   # a fresh CACHE_DIR 500s every route that reads the db
    c = sqlite3.connect(os.path.join(CACHE_DIR, "sidecar.db"))
    c.execute("create table if not exists books(id text primary key, title text, author text)")
    c.execute("create table if not exists tracks(book_id text, asset_id text, ch integer, path text, "
              "size integer, mtime real, primary key(book_id, asset_id, ch))")
    return c


def add_book(book_id, title, author):
    c = connect()
    c.execute("insert or replace into books values(?,?,?)", (str(book_id), title, author))
    c.commit()


def add_entry(book_id, asset, ch, path, bearer=""):
    c = connect()
    b = str(book_id)
    if not c.execute("select 1 from books where id = ?", (b,)).fetchone():
        m = api(f"audiobooks/{book_id}/manifest", bearer=bearer)
        add_book(b, m["book"].get("title"), (m["book"].get("authors") or [""])[0])
    c.execute("insert or replace into tracks values(?,?,?,?,?,?)",
              (b, asset["assetId"], ch, path, os.path.getsize(path), time.time()))
    c.commit()
    prune(c)


def cached_books():
    # books rows only exist while they have a cached track, so the index is the cache
    return [{"id": r[0], "title": r[1], "authors": [r[2]]} for r in connect().execute(
        "select id, title, author from books order by author, title")]


def cached_authors(bearer):
    # every author that has books, not only the ones this sidecar cached
    cached = {r[0]: r[1] for r in connect().execute("select author, count(*) from books group by author")}
    out, page = [], 0
    while True:
        items = api(f"authors?size=100&page={page}&minBookCount=1", bearer=bearer).get("items", []) or []
        out += [{"author": a.get("name"), "books": a.get("bookCount") or 0, "cached": cached.get(a.get("name"), 0)}
                for a in items]
        if len(items) < 100:
            return out
        page += 1


def drop_book(c, book_id):
    # a book row only exists while it has cached audio - the index mirrors what is on disk
    if not c.execute("select 1 from tracks where book_id = ?", (str(book_id),)).fetchone():
        c.execute("delete from books where id = ?", (str(book_id),))


def prune(c):
    """Keep the newest book per author, oldest first, until CACHE_MAX_BYTES."""
    if not CACHE_MAX_BYTES:
        return
    rows = c.execute("select t.book_id, b.author, t.size, t.path from tracks t join books b on b.id = t.book_id "
                     "order by t.mtime").fetchall()
    newest = {}
    for r in sorted(c.execute("select t.book_id, b.author, t.mtime from tracks t join books b on b.id = t.book_id"),
                    key=lambda r: r[2], reverse=True):
        newest.setdefault(r[1], r[0])
    keep = set(newest.values())
    total = sum(r[2] for r in rows)
    for b, a, s, p in rows:
        if total <= CACHE_MAX_BYTES:
            break
        if b in keep:
            continue
        if os.path.exists(p):
            os.remove(p)
        c.execute("delete from tracks where path = ?", (p,))
        drop_book(c, b)
        total -= s
    c.execute("delete from books where id not in (select distinct book_id from tracks)")
    c.commit()


def key(s):
    return "".join(c for c in (s or "") if c.isalnum() or c in "-_") or "x"


def stem(book_id, asset):
    # etag in the name so a source file re-processed by BookOrbit cannot serve stale audio
    return os.path.join(CACHE_DIR, str(book_id), f"{asset['assetId']}_{key(asset.get('etag'))}")


def cache_path(book_id, asset, suffix):
    return f"{stem(book_id, asset)}_{suffix}.mp3"


def sweep(book_id, assets):
    """Drop entries no live asset points at: stale etag, or a book/chapter deleted in BookOrbit.
    A cached source and its chapter files share the same asset_etag prefix."""
    d = os.path.join(CACHE_DIR, str(book_id))
    if not os.path.isdir(d):
        return
    live = {f"{a['assetId']}_{key(a.get('etag'))}" for a in assets}
    for name in os.listdir(d):
        if not any(name.startswith(p) for p in live):
            os.remove(os.path.join(d, name))
    if not os.listdir(d):
        os.rmdir(d)
    c = connect()
    for (p,) in c.execute("select path from tracks where book_id = ?", (str(book_id),)).fetchall():
        if not os.path.exists(p):
            c.execute("delete from tracks where path = ?", (p,))
    drop_book(c, book_id)
    c.commit()


def evict(keep=None):
    """Oldest cached file first, until the cache fits CACHE_MAX_BYTES."""
    if not CACHE_MAX_BYTES:
        return
    items, total = [], 0
    for root, _, names in os.walk(CACHE_DIR):
        for n in names:
            if n.endswith(".db"):                       # the index itself is not cache to evict
                continue
            p = os.path.join(root, n)
            s = os.path.getsize(p)
            total += s
            items.append((os.path.getmtime(p), s, p))
    for _, s, p in sorted(items):
        if total <= CACHE_MAX_BYTES:
            break
        if p == keep:
            continue
        os.remove(p)
        total -= s


def find_sync(data, start=0):
    """A proportional byte offset can land mid-frame; MP3 needs a sync word to start decoding."""
    for i in range(start, min(start + 4096, len(data))):
        if data[i] == 0xFF and data[i + 1] & 0xE0 == 0xE0:
            return i
    return start


def ffmpeg_cmd(src, dst, from_ms=0, span_ms=0):
    cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error"]
    if from_ms:
        cmd += ["-ss", f"{from_ms / 1000:.3f}"]
    if span_ms:
        cmd += ["-t", f"{span_ms / 1000:.3f}"]
    return cmd + ["-i", src, "-vn", "-map", "0:a:0", "-af", "aformat=channel_layouts=mono",
                  "-c:a", "libmp3lame", "-ar", str(SAMPLE_RATE), "-b:a", f"{BITRATE_K}k",
                  # No ID3v2: the audio library can only skip metadata if the stream starts on a frame, and a
                  # resumed stream already starts mid-file.
                  # -map_chapters too: an M4B's chapter table becomes ID3 CTOC/CHAP frames, which the audio
                  # library's tag parser stalls on until its 2.5 s header timeout.
                  "-map_metadata", "-1", "-map_chapters", "-1", "-id3v2_version", "0",
                  "-f", "mp3", "-y", dst]


def transcode(src, dst, from_ms=0, span_ms=0):
    """Any BookOrbit audio format -> 48 kHz mono CBR MP3. Reuses the cached file."""
    if os.path.exists(dst):
        return dst
    os.makedirs(os.path.dirname(dst) or ".", exist_ok=True)
    part = dst + ".part"
    subprocess.run(ffmpeg_cmd(src, part, from_ms, span_ms), check=True)
    os.replace(part, dst)
    return dst


def open_asset(book_id, asset_id, bearer):
    req = UrlRequest(asset_url(book_id, asset_id))
    if bearer:
        req.add_header("authorization", bearer)
    return urlopen(req, timeout=120)


def asset_url(book_id, asset_id):
    return f"{BASE}/api/v1/audiobooks/{book_id}/assets/{asset_id}/content"


def asset_entry(book_id, asset_id, bearer):
    for a in api(f"audiobooks/{book_id}/manifest", bearer=bearer)["assets"]:
        if a["assetId"] == asset_id:
            return a
    raise LookupError(f"asset {asset_id} is not in book {book_id}")


def chapter_entry(book_id, asset_id, ch_idx, bearer):
    m = api(f"audiobooks/{book_id}/manifest", bearer=bearer)
    asset = next((a for a in m["assets"] if a["assetId"] == asset_id), None)
    if not asset:
        raise LookupError(f"asset {asset_id} is not in book {book_id}")
    ch = next((c for c in chapters_of(m) if c["assetId"] == asset_id and ch_idx is not None
               and c["sequence"] == ch_idx), None)
    return asset, ch


def short_track(path, span_ms):
    """A chapter file far smaller than its length says (CBR: BYTES_PER_MS). That is a slice cut past the end
    of its source - ffmpeg seeks beyond the end and writes a header and a frame or two, a few hundred bytes
    for a three-minute chapter - and the device can do nothing with it."""
    return span_ms > 0 and os.path.getsize(path) < span_ms * BYTES_PER_MS // 2


def fetch_source(book_id, asset_id, src, bearer):
    """The asset, to a .part first: the source is reused for every chapter of the book, so a download cut
    short (a timeout, BookOrbit restarting) must not be left under the real name."""
    os.makedirs(os.path.dirname(src) or ".", exist_ok=True)
    part = src + ".part"
    # MP4 needs a seekable input, so the source is a file, not a pipe
    with open_asset(book_id, asset_id, bearer) as r, open(part, "wb") as f:
        shutil.copyfileobj(r, f)
        want = int((getattr(r, "headers", None) or {}).get("content-length") or 0)
    got = os.path.getsize(part)
    if want and got != want:
        os.remove(part)
        raise RuntimeError(f"source {asset_id} of book {book_id}: {got} of {want} bytes")
    os.replace(part, src)


def ensure_track(book_id, asset_id, ch_idx, bearer):
    """One chapter as a cached CBR MP3. For an M4B the asset is the whole book - the live run pulled
    35 MB for a 2-minute chapter - so the cache is per chapter, sliced from a source that is kept on
    disk and downloaded once. The device can only cache what it can verify against a content-length,
    so the file is complete before the first byte is sent."""
    asset, ch = chapter_entry(book_id, asset_id, ch_idx, bearer)
    # named by the slice it holds, not by chapter number: numbers move when chapters are split, and a file
    # named "_1" from before would be served for a different stretch of the book
    span = (ch["endMs"] - ch["startMs"]) if ch else 0
    offset = (ch or {}).get("assetOffsetMs") or 0
    to_end = bool((ch or {}).get("toEnd"))
    cut = 0 if to_end else span   # a chapter that ends with its file is cut to the file's real end
    dst = cache_path(book_id, asset, f"{offset}+{span}{'e' if to_end else ''}" if ch else "all")
    if os.path.exists(dst):
        # The device only waits 2.5 s for the first byte, so a hit must not cost a cache walk or a DB write.
        with open(dst, "rb") as f:
            tagged = f.read(3) == b"ID3"
        if not tagged and not short_track(dst, span):
            return dst
        # transcoded before tags were stripped, or cut from a short source: the file name has not changed,
        # so it would be served forever
        os.remove(dst)
    ext = (asset["format"] or "bin").lower()
    src = f"{stem(book_id, asset)}.{ext}"
    got = 0
    for attempt in range(2):
        with lock_for(src):
            if not os.path.exists(src):
                fetch_source(book_id, asset_id, src, bearer)
        with lock_for(dst):
            transcode(src, dst, offset, cut)
            if not short_track(dst, span):
                evict(dst)
                add_entry(book_id, asset, ch["sequence"] if ch else 0, dst, bearer)
                return dst
            got = os.path.getsize(dst)
            os.remove(dst)
        # the source ends before this chapter does: most likely an old download cut short (sources were
        # written in place before fetch_source), so fetch it once more
        print(f"track {book_id}/{asset_id} chapter {ch_idx}: {got} bytes for {span // 1000} s, "
              f"fetching the source again")
        with lock_for(src):
            if os.path.exists(src):
                os.remove(src)
    raise RuntimeError(f"chapter {ch_idx} of book {book_id} came out {got} bytes for {span // 1000} s: "
                       f"its source ends before the chapter does")


def find_start(path, from_ms):
    """Byte offset to serve from. A proportional offset can land mid-frame, so re-anchor to a sync word."""
    if not from_ms:
        return 0
    pos = int(from_ms * BYTES_PER_MS)
    # shortcut: assumes CBR and ignores the tag/info header, so a resume can be a few ms late.
    with open(path, "rb") as f:
        return min(find_sync(f.read(pos + 4096), pos), os.path.getsize(path))


def send_file(path, start=0):
    with open(path, "rb") as f:
        f.seek(start)
        while (chunk := f.read(8192)):
            yield chunk


# --- HTTP layer ---------------------------------------------------------------

app = FastAPI()


def fail(message, code):
    return JSONResponse({"error": message}, status_code=code)


@app.exception_handler(HTTPError)
def bookorbit_error(request, e):
    return fail(f"bookorbit {e.code}", e.code)


@app.exception_handler(StarletteHTTPException)
def http_error(request, e):
    return fail(e.detail, e.status_code)


@app.exception_handler(Exception)
def other_error(request, e):
    return fail(str(e), 500)     # noqa: BLE001 - the device needs the reason


async def read_body(request):
    return json.loads(await request.body() or b"{}")


def raw_token(request: Request) -> str:
    """The caller brings the credential, we only carry it - the sidecar has none of its own. The audio
    library builds its own request line and cannot add a header, so the stream request passes it as ?token=."""
    if h := request.headers.get("authorization"):
        return h
    if h := request.headers.get("x-api-key"):
        return f"Bearer {h}"      # BookOrbit takes a key in either header; api() sends one
    tok = request.query_params.get("token")
    return f"Bearer {tok}" if tok else ""


def bearer(request: Request) -> str:
    b = raw_token(request)
    if not b:
        raise HTTPException(401, "no token")
    return b


@app.middleware("http")
async def access_log(request, call_next):
    response = await call_next(request)
    print(f"{request.method} {request.url.path} {response.status_code}")   # path only: no token logged
    return response


@app.get("/healthz")
def healthz():
    return {"ok": True, "ffmpeg": bool(shutil.which("ffmpeg")), "version": version()}


@app.get("/books")
def books(b: str = Depends(bearer)):
    return cached_books()


@app.get("/library")
def library_route(b: str = Depends(bearer)):
    return library(b)


@app.get("/menu/home")
def menu_home_route(offset: int = 0, limit: int = 30, b: str = Depends(bearer)):
    return menu_page("Library", menu_home(b), offset, limit)


@app.get("/menu/authors")
def menu_authors_route(offset: int = 0, limit: int = 30, b: str = Depends(bearer)):
    return menu_page("Authors", menu_authors(b), offset, limit)


@app.get("/menu/author")
def menu_author_route(name: str, offset: int = 0, limit: int = 30, b: str = Depends(bearer)):
    return menu_page(name, menu_author(name, b), offset, limit)


@app.get("/menu/series")
def menu_series_route(author: str, name: str, offset: int = 0, limit: int = 30, b: str = Depends(bearer)):
    return menu_page(name, menu_series(author, name, b), offset, limit)


@app.get("/authors")
def authors(b: str = Depends(bearer)):
    return cached_authors(b)


@app.get("/authors/{name}/books")
def author_books(name: str, b: str = Depends(bearer)):
    return by_author(name, b)


@app.get("/state")
def state_route(book: str = "", b: str = Depends(bearer)):
    # nothing is stored here - BookOrbit owns playback state, the sidecar only forwards
    if not book:
        return fail("state needs ?book=", 400)
    return book_state(book, b)


@app.put("/state")
async def put_state(request: Request, b: str = Depends(bearer)):
    body = await read_body(request)
    if not body.get("book"):
        return fail("state needs a book", 400)
    return save_state(body["book"], body["assetId"], int(body["positionMs"]), b)


@app.get("/books/{book_id}")
def get_book(book_id: str, b: str = Depends(bearer)):
    return book_detail(book_id, b)


@app.get("/books/{book_id}/state")
def get_book_state(book_id: str, b: str = Depends(bearer)):
    return book_state(book_id, b)


@app.put("/books/{book_id}/state")
async def put_book_state(book_id: str, request: Request, b: str = Depends(bearer)):
    body = await read_body(request)
    return save_state(book_id, body["assetId"], int(body["positionMs"]), b)



@app.put("/books/{book_id}/finished")
def put_book_finished(book_id: str, b: str = Depends(bearer)):
    return finish_book(book_id, b)


@app.put("/books/{book_id}/read-status")
async def put_read_status(book_id: str, request: Request, b: str = Depends(bearer)):
    status = (await read_body(request)).get("status")
    if status not in READ_STATUSES:
        return fail(f"status must be one of {', '.join(READ_STATUSES)}", 400)
    return mark_books([book_id], status, b)


@app.post("/books/{book_id}/sessions")
async def post_session_route(book_id: str, request: Request, b: str = Depends(bearer)):
    return post_session(book_id, await read_body(request), b)


@app.put("/series/read-status")
async def put_series_read_status(author: str, name: str, request: Request, b: str = Depends(bearer)):
    # every audiobook the menu lists under this author's series, as /menu/series groups them
    status = (await read_body(request)).get("status")
    if status not in READ_STATUSES:
        return fail(f"status must be one of {', '.join(READ_STATUSES)}", 400)
    ids = series_books(author, name, b)
    if not ids:
        return fail(f"no audiobooks in series {name!r} by {author!r}", 404)
    return mark_books(ids, status, b)


@app.get("/track/{book_id}/{asset_id}")
def track(book_id: str, asset_id: str, from_ms: int = 0, chapter: int | None = None, b: str = Depends(bearer)):
    path = ensure_track(book_id, asset_id, chapter, b)
    start = find_start(path, from_ms)
    # content-length is what we actually send: the device only stores a track when this matches the
    # bytes it received, and h11 raises "Too little data for declared Content-Length" if we promise more.
    return StreamingResponse(send_file(path, start), media_type="audio/mpeg",
                             headers={"content-length": str(os.path.getsize(path) - start)})


@app.get("/track")
def track_by_chapter(book: str, chapter: int, from_ms: int = 0, b: str = Depends(bearer)):
    # the player knows chapter numbers, not asset ids, so resolve here instead of making it fetch the manifest
    ch = book_detail(book, b)["chapters"][chapter]
    return track(book, ch["assetId"], from_ms, chapter, b)


@app.get("/prepare")
def prepare(book: str, chapter: int, b: str = Depends(bearer)):
    # A stream-only player has no card to fill, so the transcode has to be finished before it asks for
    # the track - the audio library only waits 2.5 s for the response header and gives up on a cold
    # chapter (first byte here is a whole source download, 20 s+).
    ch = book_detail(book, b)["chapters"][chapter]
    return {"bytes": os.path.getsize(ensure_track(book, ch["assetId"], chapter, b))}


def main():
    print(f"sidecar on :{PORT} -> {BASE}, cache {CACHE_DIR}")   # plain http, TLS ends at the proxy
    # shortcut: sync routes share uvicorn's default 40-worker pool (the old server took one thread per
    # request); pass workers=4 if a prefetch burst can ever run more than 40 transcodes at once.
    uvicorn.run(app, host="0.0.0.0", port=PORT, access_log=False)


if __name__ == "__main__":
    main()
