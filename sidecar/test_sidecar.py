"""Run: python test_sidecar.py  (needs ffmpeg; no BookOrbit server)"""

import json
import os
import subprocess
import tempfile

import sidecar


def probe(path):
    out = subprocess.check_output(["ffprobe", "-v", "error", "-show_entries", "stream=sample_rate,channels",
                                   "-of", "json", path])
    s = json.loads(out)["streams"][0]
    return int(s["sample_rate"]), int(s["channels"])


def make_fixture(dirpath):
    src = os.path.join(dirpath, "chapter.opus")
    subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "lavfi",
                    "-i", "sine=frequency=440:duration=6", "-ac", "2", "-c:a", "libopus", "-y", src],
                   check=True)
    return src


def main():
    tmp = tempfile.mkdtemp()
    sidecar.CACHE_DIR = tmp
    src = make_fixture(tmp)

    dst = sidecar.transcode(src, sidecar.cache_path("7", {"assetId": "aud_test", "etag": "x"}, "all"))
    assert probe(dst) == (44100, 1), f"expected 48 kHz mono, got {probe(dst)}"
    assert sidecar.transcode(src, dst) == dst, "second call should hit the cache, not re-run ffmpeg"
    assert not os.path.exists(dst + ".part"), "partial file must not survive a completed transcode"

    # resume: the byte offset must land on an MP3 sync word, otherwise the ESP32 decodes garbage
    with open(dst, "rb") as f:
        data = f.read()
        pos = int(2000 * sidecar.BYTES_PER_MS)
        assert data[sidecar.find_sync(data, pos)] == 0xFF, "seek did not land on a frame start"
    print("ok: transcode 44.1kHz mono, cache hit, frame-aligned seek")


def test_forwarding():
    # the sidecar must own no session - it forwards whatever the device sends
    assert not hasattr(sidecar, "access_token"), "the sidecar must not hold a credential"
    sent = []

    class Resp:
        def __enter__(self): return self
        def __exit__(self, *a): return False
        def read(self): return b'{"ok": true}'

    def fake(req, data=None, timeout=30):
        sent.append(req.get_header("Authorization"))   # add_header capitalizes it
        return Resp()

    sidecar.urlopen = fake
    sidecar.api("books/query", "POST", {}, bearer="Bearer tok1")
    assert sent == ["Bearer tok1"], "the device's token must be forwarded as given"
    sidecar.api("books/query", "POST", {})
    assert sent[1] is None, "there is no sidecar credential to fall back on"
    print("ok: bearer passed through, nothing stored on the sidecar")


def test_first_pass():
    # the whole chapter has to be finished before the first byte goes out - the device only keeps a
    # card copy when it can match what it received against content-length
    tmp = tempfile.mkdtemp()
    sidecar.CACHE_DIR = tmp
    src = make_fixture(tmp)

    class FakeResp:
        def __enter__(self):
            self.f = open(src, "rb")
            return self
        def __exit__(self, *a):
            self.f.close()
            return False
        def read(self, n=-1): return self.f.read(n)

    sidecar.open_asset = lambda b, a, bearer: FakeResp()
    asset = {"assetId": "aud_test", "format": "opus", "etag": "x"}
    manifest = {"book": {"id": "7", "title": "Mock", "authors": ["Ann"]}, "assets": [asset], "chapters": []}
    real_api = sidecar.api                      # so a later test does not inherit this fake
    sidecar.api = lambda path, method="GET", body=None, timeout=30, bearer="": manifest
    sidecar.chapter_entry = lambda b, a, idx, bearer: (asset, {"sequence": idx, "assetId": a,
                                                                "assetOffsetMs": 0, "startMs": 0, "endMs": 6000})

    dst = sidecar.ensure_track("7", "aud_test", 0, "Bearer tok1")
    assert probe(dst) == (44100, 1), f"expected 48 kHz mono, got {probe(dst)}"
    # a chapter is sliced out of its asset, so the file is chapter-sized, not the whole book
    assert abs(os.path.getsize(dst) - 6000 * sidecar.BYTES_PER_MS) < 4096, f"chapter file {os.path.getsize(dst)} B"
    assert os.path.exists(f"{sidecar.stem('7', asset)}.opus"), "the source stays cached so the next chapter does not re-download"
    with open(dst, "rb") as f:
        assert f.read(3) != b"ID3", "no ID3v2 tag: the device's tag parser stalls on an M4B chapter table"
    # a chapter cached before tags were stripped is transcoded again, not served as it is
    with open(dst, "r+b") as f:
        f.write(b"ID3")
    dst = sidecar.ensure_track("7", "aud_test", 0, "Bearer tok1")
    with open(dst, "rb") as f:
        assert f.read(3) != b"ID3", "a tagged cache hit is replaced"
    sidecar.api = real_api
    print("ok: chapter sliced from the cached source, chapter-sized file")


def test_short_source():
    # A source cut short by an earlier download used to stay under its real name for good, and every chapter
    # past its end came out a few hundred bytes (seen on the device: 182 B for a 174 s chapter).
    tmp = tempfile.mkdtemp()
    sidecar.CACHE_DIR = tmp
    full = make_fixture(tmp)
    fetched = []

    class FakeResp:
        headers = {"content-length": str(os.path.getsize(full))}
        def __enter__(self):
            fetched.append(1)
            self.f = open(full, "rb")
            return self
        def __exit__(self, *a):
            self.f.close()
            return False
        def read(self, n=-1): return self.f.read(n)

    asset = {"assetId": "aud_short", "format": "opus", "etag": "y"}
    sidecar.open_asset = lambda b, a, bearer: FakeResp()
    sidecar.chapter_entry = lambda b, a, idx, bearer: (asset, {"sequence": idx, "assetId": a,
                                                                "assetOffsetMs": 3000, "startMs": 3000,
                                                                "endMs": 5500})
    real_add, sidecar.add_entry = sidecar.add_entry, lambda *a, **k: None
    # the truncated source: 1 s of a book whose chapter starts at 3 s
    src = f"{sidecar.stem('7', asset)}.opus"
    os.makedirs(os.path.dirname(src), exist_ok=True)
    subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "lavfi",
                    "-i", "sine=frequency=440:duration=1", "-ac", "2", "-c:a", "libopus", "-y", src], check=True)

    dst = sidecar.ensure_track("7", "aud_short", 1, "Bearer tok1")
    assert fetched == [1], "a chapter cut past the end of the source fetches the source again"
    assert not sidecar.short_track(dst, 2500), f"chapter file {os.path.getsize(dst)} B for 2.5 s"
    assert not os.path.exists(src + ".part"), "no partial source left behind"

    # a short file already in the cache (from before this fix) is not served
    open(dst, "wb").write(bytes([0xFF, 0xFB]) + bytes(180))
    dst = sidecar.ensure_track("7", "aud_short", 1, "Bearer tok1")
    assert not sidecar.short_track(dst, 2500), "a short cache hit is rebuilt"

    # a download that stops early never becomes the source
    os.remove(src)
    FakeResp.headers = {"content-length": str(os.path.getsize(full) + 1000)}
    try:
        sidecar.fetch_source("7", "aud_short", src, "Bearer tok1")
        raise AssertionError("a source shorter than its content-length must be refused")
    except RuntimeError:
        pass
    assert not os.path.exists(src) and not os.path.exists(src + ".part"), "nothing kept from a short download"
    sidecar.add_entry = real_add
    print("ok: short source fetched again, short cache hit rebuilt, cut-off download refused")


def test_parts():
    # BookOrbit has no chapters for some books (1416: one 37 h M4B); the device still needs chapter-sized tracks
    total = 133920000
    m = {"chapters": [], "totalDurationMs": total,
         "assets": [{"assetId": "aud_one", "durationMs": None, "format": "m4b"}]}
    parts = sidecar.chapters_of(m)
    assert len(parts) == -(-total // sidecar.PART_MS), f"{len(parts)} parts"
    assert [p["sequence"] for p in parts] == list(range(len(parts))), "sequence is the index the device asks for"
    assert all(a["endMs"] == b["startMs"] for a, b in zip(parts, parts[1:])), "parts are contiguous"
    assert parts[0]["startMs"] == 0 and parts[-1]["endMs"] == total, "parts cover the whole book"
    assert all(0 < p["endMs"] - p["startMs"] <= sidecar.PART_MS for p in parts)
    assert parts[4]["assetOffsetMs"] == 4 * sidecar.PART_MS and parts[4]["title"] == "1:00:00"
    # 6674: a 20 s intro, then one 11 h chapter - BookOrbit's chapters stay, the long one is cut up
    long_book = {"chapters": [
        {"id": "c0", "title": "001", "assetId": "aud_one", "sequence": 0, "assetOffsetMs": 0,
         "startMs": 0, "endMs": 19690},
        {"id": "c1", "title": "The Land: Alliances", "assetId": "aud_one", "sequence": 1, "assetOffsetMs": 19690,
         "startMs": 19690, "endMs": 39801000},
        {"id": "c2", "title": "Afterword", "assetId": "aud_one", "sequence": 2, "assetOffsetMs": 39801000,
         "startMs": 39801000, "endMs": 39801000 + sidecar.LONG_CHAPTER_MS}]}
    ch = sidecar.chapters_of(long_book)
    assert ch[0]["title"] == "001" and ch[-1]["title"] == "Afterword", "short chapters are kept as they are"
    assert len(ch) == 2 + 45, f"{len(ch)} chapters"
    assert [c["sequence"] for c in ch] == list(range(len(ch))), "renumbered: the device asks by index"
    assert all(a["endMs"] == b["startMs"] for a, b in zip(ch, ch[1:])), "parts are contiguous"
    assert all(c["endMs"] - c["startMs"] <= sidecar.PART_MS for c in ch[1:-1]), "every part fits PART_MS"
    assert ch[1]["assetOffsetMs"] == 19690 and ch[2]["assetOffsetMs"] == ch[2]["startMs"], "offsets follow"
    assert ch[1]["title"] == "0:00 The Land: Alliances" and ch[5]["title"].startswith("0:59 "), ch[5]["title"]
    print(f"ok: a book with no chapters is split into {len(parts)} parts, an 11 h chapter into {len(ch) - 2}")


def test_remap():
    # 1317, one MP3 per part, as BookOrbit's manifest has it: asset durations rounded to the second, and each
    # chapter placed by them - Part 02 at offset 19513 of the 20 s Part 01 file (182 bytes on the device)
    durs = [20000, 174000, 447000, 831000, 3444000, 1757000]
    assets = [{"assetId": f"a{i}", "sequence": i, "durationMs": d, "format": "mp3"} for i, d in enumerate(durs)]
    starts = [0, 19513, 193567, 640470, 1471791, 4916244, 6673188]
    placed = [("a0", 0), ("a0", 19513), ("a1", 173567), ("a2", 446470), ("a3", 830791), ("a5", 244)]
    m = {"assets": assets, "chapters": [
        {"id": f"c{i}", "title": f"Part {i + 1:02d}", "assetId": a, "sequence": i, "assetOffsetMs": off,
         "startMs": starts[i], "endMs": starts[i + 1]} for i, (a, off) in enumerate(placed)]}
    ch = sidecar.remap_chapters(m)
    assert [c["assetId"] for c in ch] == ["a0", "a1", "a2", "a3", "a4", "a5"], [c["assetId"] for c in ch]
    assert all(c["assetOffsetMs"] == 0 for c in ch), "a chapter on a file boundary starts at the file's start"
    assert all(c["toEnd"] for c in ch), "and runs to the file's real end, not a rounded length"
    # Part 05 (57 min) is still cut into parts, and only the last of them runs to the end of the file
    parts = [c for c in sidecar.chapters_of(m) if c["assetId"] == "a4"]
    assert len(parts) == 4 and [p["toEnd"] for p in parts] == [False, False, False, True], parts
    assert parts[1]["assetOffsetMs"] == parts[1]["startMs"] - 1471791, "parts offset from the file start"

    # chapters inside one file keep their offsets; a single-file book is left exactly as BookOrbit has it
    two = {"assets": [{"assetId": "x", "sequence": 0, "durationMs": 600000},
                      {"assetId": "y", "sequence": 1, "durationMs": 600000}],
           "chapters": [{"id": "c0", "title": "A", "assetId": "x", "sequence": 0, "assetOffsetMs": 0,
                         "startMs": 0, "endMs": 300000},
                        {"id": "c1", "title": "B", "assetId": "x", "sequence": 1, "assetOffsetMs": 300000,
                         "startMs": 300000, "endMs": 600000}]}
    ch = sidecar.remap_chapters(two)
    assert [(c["assetId"], c["assetOffsetMs"], c["toEnd"]) for c in ch] == [("x", 0, False), ("x", 300000, True)], ch
    one = {"assets": [{"assetId": "x", "sequence": 0, "durationMs": 600000}], "chapters": two["chapters"]}
    assert sidecar.remap_chapters(one) == one["chapters"], "one file: offsets are BookOrbit's own"

    # 1317 lists its parts twice: the copy that starts at the book's end (and the zero-length last one) goes
    dup = {**m, "totalDurationMs": sum(durs), "chapters": m["chapters"] + [
        {"id": "d0", "title": "Part 01", "assetId": "a5", "sequence": 6, "assetOffsetMs": 1756996,
         "startMs": sum(durs) - 4, "endMs": sum(durs) + 19509},
        {"id": "d1", "title": "Part 02", "assetId": "a5", "sequence": 7, "assetOffsetMs": 1776509,
         "startMs": sum(durs) + 19509, "endMs": sum(durs) + 19509}]}
    ch = sidecar.remap_chapters(dup)
    assert len(ch) == 6 and ch[-1]["title"] == "Part 06", [c["title"] for c in ch]
    assert sidecar.chapters_of({**dup, "chapters": dup["chapters"][-2:]})[0]["id"] == "part_0", \
        "nothing usable left: fixed-length parts, as for a book with no chapters"
    print("ok: chapters re-placed by overlap and snapped to file edges (BookOrbit rounds asset durations)")


def test_state():
    # BookOrbit keeps (file, offset into it); the device keeps book time. 1317: one MP3 per part.
    durs = [20000, 174000, 447000]
    assets = [{"assetId": f"a{i}", "sequence": i, "durationMs": d} for i, d in enumerate(durs)]
    starts = [0, 19513, 193567, 640470]
    m = {"assets": assets, "chapters": [
        {"id": f"c{i}", "title": f"Part {i + 1}", "assetId": "a0", "sequence": i, "assetOffsetMs": 0,
         "startMs": starts[i], "endMs": starts[i + 1]} for i in range(3)]}
    ch = sidecar.chapters_of(m)
    # 60 s into Part 03 (book time 253567) is 60 s into the a2 file
    assert sidecar.to_asset_position(ch, assets, 253567) == ("a2", 60000)
    assert sidecar.to_book_position(ch, "a2", 60000) == 253567, "and back"
    assert sidecar.to_asset_position(ch, assets, 640469) == ("a2", 446902), "the last ms of Part 03"
    # a file whose rounded length is shorter than its chapter: clamped under BookOrbit's length (it says 400)
    short = [{"id": "z0", "title": "Z", "assetId": "z", "assetOffsetMs": 0, "startMs": 0, "endMs": 10500}]
    assert sidecar.to_asset_position(short, [{"assetId": "z", "durationMs": 10000}], 10400) == ("z", 9999)
    # an offset past a chapter's span (BookOrbit's player at the file's real end) stays in that chapter
    assert sidecar.to_book_position(ch, "a0", 19900) == 19512
    assert sidecar.to_book_position(ch, "nope", 5) is None, "a file the chapters do not know: left alone"

    # one file (an M4B): offsets are book time already, nothing moves
    one = {"assets": [{"assetId": "x", "sequence": 0, "durationMs": 3600000}], "chapters": [
        {"id": "c0", "title": "A", "assetId": "x", "sequence": 0, "assetOffsetMs": 0, "startMs": 0, "endMs": 1800000},
        {"id": "c1", "title": "B", "assetId": "x", "sequence": 1, "assetOffsetMs": 1800000,
         "startMs": 1800000, "endMs": 3600000}]}
    och = sidecar.chapters_of(one)
    assert sidecar.to_asset_position(och, one["assets"], 2000000) == ("x", 2000000)
    assert sidecar.to_book_position(och, "x", 2000000) == 2000000

    # the routes: GET answers book time, PUT sends BookOrbit the file and the offset
    put = []
    def fake(path, method="GET", body=None, timeout=30, bearer=""):
        if path.endswith("/manifest"):
            return {**m, "revision": "r1"}
        if method == "PUT":
            put.append(body)
            return {"ok": True}
        return {"assetId": "a2", "positionMs": 60000, "revision": 5, "manifestRevision": "r1"}
    real_api, sidecar.api = sidecar.api, fake
    st = sidecar.book_state("1317", "Bearer t")
    assert st["positionMs"] == 253567 and st["assetPositionMs"] == 60000, st
    sidecar.save_state("1317", "a0", 253567, "Bearer t")   # the device's own asset id is only a fallback
    assert put[-1]["assetId"] == "a2" and put[-1]["positionMs"] == 60000 and put[-1]["baseRevision"] == 5, put[-1]
    # a position past the end (book 6841 got 1.4e9 ms from a broken decoder clock) or before the start is
    # refused, not pinned to the last millisecond, which BookOrbit takes as finished
    n = len(put)
    book_end = sidecar.chapters_of(m)[-1]["endMs"]
    for bad in (book_end + 60000, 1431655704, -1000):
        r = sidecar.save_state("1317", "a0", bad, "Bearer t")
        assert getattr(r, "status_code", 200) == 400 and len(put) == n, (bad, r)
    sidecar.save_state("1317", "a0", book_end, "Bearer t")   # the very end itself is still a place
    assert len(put) == n + 1
    sidecar.api = real_api
    print("ok: playback state converted between book time and (file, offset)")


def test_menu():
    # the device's menus: whole library paged out of books/query, grouped author -> series -> books
    def book(i, title, author, series=None, idx=None, fmt="m4b"):
        return {"id": i, "title": title, "authors": [author], "seriesName": series, "seriesIndex": idx,
                "files": [{"format": fmt}]}
    lib = [book(1, "Words of Radiance", "Brandon Sanderson", "Stormlight", "2"),
           book(2, "The Way of Kings", "Brandon Sanderson", "Stormlight", "1"),
           book(3, "Warbreaker", "Brandon Sanderson"),
           book(4, "An ebook", "Brandon Sanderson", fmt="epub"),
           book(5, "Ryuu’s Café", "Zoë")]
    calls = []

    def fake_api(path, method="GET", body=None, timeout=30, bearer=""):
        calls.append(path)
        if path == "books/query":
            p, n = body["pagination"]["page"], body["pagination"]["size"]
            return {"items": lib[p * n:(p + 1) * n], "total": len(lib)}
        if path.endswith("/status"):
            assert method == "PATCH" and body == {"status": "read"}, (method, body)
            return {"status": "read"}
        if path == "dashboard/scrollers/batch":
            return {"items": [{"id": "continue-listening", "books": [lib[0], lib[3]]},
                              {"id": "up-next-in-series", "books": []}]}
        raise AssertionError(path)

    real_api, real_page = sidecar.api, sidecar.INDEX_PAGE
    sidecar.api, sidecar.INDEX_PAGE = fake_api, 2     # force paging
    sidecar._INDEX.clear()
    try:
        home = sidecar.menu_home("Bearer m")
        assert [i["t"] for i in home] == ["Continue listening", "Words of Radiance"], home
        assert home[1]["id"] == "1", "ids go to the device as strings"
        authors = sidecar.menu_authors("Bearer m")
        assert [i["t"] for i in authors] == ["Brandon Sanderson (3)", "Zoe (1)"], authors
        assert calls.count("books/query") == 3, "paged until the last short page"
        sidecar.menu_authors("Bearer m")
        assert calls.count("books/query") == 3, "the index is reused, not rebuilt per request"
        bs = sidecar.menu_author("Brandon Sanderson", "Bearer m")
        assert [i["t"] for i in bs] == ["Series", "Stormlight (2)", "Books", "Warbreaker"], bs
        st = sidecar.menu_series("Brandon Sanderson", "Stormlight", "Bearer m")
        assert [i["t"] for i in st] == ["1. The Way of Kings", "2. Words of Radiance"], st
        assert sidecar.menu_author("Zoë", "Bearer m")[1]["t"] == "Ryuu's Cafe", "ASCII for the device font"
        page = sidecar.menu_page("x", list(range(5)), 2, 2)
        assert page["items"] == [2, 3] and page["more"], page
        # the end of a book: marked read, and the next one in the series by number
        done = sidecar.finish_book("2", "Bearer m")
        assert "books/2/status" in calls and done["marked"], done
        assert done["next"] == {"id": "1", "title": "Words of Radiance", "author": "Brandon Sanderson",
                                "series": "Stormlight"}, done
        assert st[0]["title"] == "The Way of Kings" and st[0]["series"] == "Stormlight", st[0]
        assert sidecar.finish_book("1", "Bearer m")["next"] is None, "last in its series"
        assert sidecar.finish_book("3", "Bearer m")["next"] is None, "not in a series"
    finally:
        sidecar.api, sidecar.INDEX_PAGE = real_api, real_page
        sidecar._INDEX.clear()
    print("ok: menus page the library, group author -> series -> book, ASCII labels")


def test_clean():
    tmp = tempfile.mkdtemp()
    sidecar.CACHE_DIR = tmp
    fresh = os.path.join(tmp, "fresh")   # connect() must create the cache dir, not 500 on a cold start
    sidecar.CACHE_DIR = fresh
    sidecar.connect()
    assert os.path.isdir(fresh), "connect() must create a missing cache dir"
    sidecar.CACHE_DIR = tmp
    os.makedirs(os.path.join(tmp, "7"))
    live = {"assetId": "aud_1", "etag": "abc"}
    stale = {"assetId": "aud_1", "etag": "old"}
    open(sidecar.cache_path("7", live, 0), "wb").write(b"x" * 100)
    open(sidecar.cache_path("7", stale, 0), "wb").write(b"y" * 100)
    open(os.path.join(tmp, "7", "aud_gone_xyz_0.mp3"), "wb").write(b"z" * 100)
    c = sidecar.connect()
    c.execute("insert or replace into books values('7','Mock','Ann')")   # what add_entry writes when it caches a chapter
    c.execute("insert or replace into tracks values('7','aud_1',0,?,100,0)", (sidecar.cache_path("7", live, 0),))
    c.commit()
    sidecar.sweep("7", [live])
    assert os.path.exists(sidecar.cache_path("7", live, 0)), "live entry must survive"
    assert not os.path.exists(sidecar.cache_path("7", stale, 0)), "stale etag must be dropped"
    assert not os.path.exists(os.path.join(tmp, "7", "aud_gone_xyz.mp3")), "orphan must be dropped"
    assert c.execute("select 1 from books where id = '7'").fetchone(), "a cached book keeps its row"

    # a book row must not outlive its cached audio
    p = sidecar.cache_path("8", {"assetId": "aud_2", "etag": "e"}, 0)
    os.makedirs(os.path.join(tmp, "8"), exist_ok=True)
    open(p, "wb").write(b"w" * 100)
    c.execute("insert or replace into books values('8','Mock','Ann')")
    c.execute("insert or replace into tracks values('8','aud_2',0,?,100,0)", (p,))
    c.commit()
    sidecar.sweep("8", [])
    assert not c.execute("select 1 from books where id = '8'").fetchone(), \
        "no book row without a cached file"

    sidecar.CACHE_MAX_BYTES = 150
    sidecar.evict()
    d = os.path.join(tmp, "7")
    assert sum(os.path.getsize(os.path.join(d, n)) for n in os.listdir(d)) <= 150, "cap not enforced"
    sidecar.CACHE_MAX_BYTES = 0
    print("ok: stale/orphan entries dropped, cap enforced oldest-first")


def test_http():
    # routing, the token, and the {"error": ...} shape the firmware reads
    from fastapi.testclient import TestClient
    from urllib.error import HTTPError

    tmp = tempfile.mkdtemp()
    sidecar.CACHE_DIR = tmp
    real_api = sidecar.api
    sent = []

    def fake(path, method="GET", body=None, timeout=30, bearer=""):
        sent.append((path, bearer))
        return {"ok": True, "revision": 1, "manifestRevision": "m", "chapters": [], "assets": []}

    sidecar.api = fake
    c = TestClient(sidecar.app)

    assert c.get("/healthz").json()["ok"], "healthz works without a token"
    assert c.get("/books").status_code == 401, "no token, no data"
    assert not sent, "no token, nothing forwarded"
    c.get("/books/7/state", headers={"authorization": "Bearer tok1"})
    assert sent[-1][1] == "Bearer tok1", "header token is forwarded as given"
    c.get("/books/7/state?token=tok2")
    assert sent[-1][1] == "Bearer tok2", "the stream request passes the token as ?token="
    c.get("/books/7/state", headers={"x-api-key": "bok_test"})
    assert sent[-1][1] == "Bearer bok_test", "an API key is accepted as X-Api-Key too"
    assert c.get("/books/7/state").status_code == 401, "the sidecar has no credential of its own to act with"
    assert c.get("/state", headers={"authorization": "Bearer tok1"}).status_code == 400, "the sidecar stores no state of its own"
    c.get("/state?book=7", headers={"authorization": "Bearer tok1"})
    assert sent[-1] == ("audiobooks/7/playback-state", "Bearer tok1"), "GET /state is a pass-through"
    c.put("/state", json={"book": "7", "assetId": "a", "positionMs": 1}, headers={"authorization": "Bearer tok1"})
    assert sent[-1][0] == "audiobooks/7/playback-state", "PUT /state forwards to BookOrbit"
    assert c.get("/books", headers={"authorization": "Bearer tok1"}).json() == [], "no book row without a cached file"

    # GET /track?book=&chapter= takes a chapter number, so the player never needs asset ids
    calls = []
    real_ensure = sidecar.ensure_track
    def fake_ensure(book_id, asset_id, ch_idx, b):
        calls.append((book_id, asset_id, ch_idx))
        p = os.path.join(sidecar.CACHE_DIR, "chapter.bin")
        with open(p, "wb") as f:      # a real frame start so find_start has something to land on
            f.write(b"\x00" * 10 + b"\xff\xb2" + b"x" * 8000)
        return p
    sidecar.ensure_track = fake_ensure
    def manifest(path, method="GET", body=None, timeout=30, bearer=""):
        sent.append((path, bearer))
        return {"book": {"id": 7, "title": "t", "authors": ["a"], "narrators": []},
                "totalDurationMs": 0, "revision": 1, "manifestRevision": "m", "assets": [],
                "chapters": [{"id": "c1", "title": "one", "assetId": "asset-1", "startMs": 0, "endMs": 1000},
                             {"id": "c2", "title": "two", "assetId": "asset-2", "startMs": 1000, "endMs": 3000}]}
    sidecar.api = manifest
    r = c.get("/track?book=7&chapter=1", headers={"authorization": "Bearer tok1"})
    assert calls[-1] == ("7", "asset-2", 1), "the chapter number resolves through the manifest"
    assert r.headers.get("content-type", "").startswith("audio/mpeg"), "the player gets audio, not json"
    # /prepare is what a stream-only player calls first: it answers only once the file is on disk
    assert c.get("/prepare?book=7&chapter=1", headers={"authorization": "Bearer tok1"}).json()["bytes"] == 8012, \
        "/prepare returns after the transcode, so the stream that follows is instant"
    sidecar.ensure_track = real_ensure

    def boom(*a, **k):
        raise HTTPError("u", 403, "Forbidden", {}, None)
    sidecar.api = boom
    r = c.get("/books/7/state", headers={"authorization": "Bearer tok1"})
    assert r.status_code == 403 and r.json() == {"error": "bookorbit 403"}, "BookOrbit status passes through"

    # content-length is the whole file even when the stream starts mid-file
    path = os.path.join(tmp, "t.mp3")
    open(path, "wb").write(bytes(6000) + bytes([0xFF, 0xE1]) + b"x" * 100)
    sidecar.ensure_track = lambda b, a, ch, bearer: path
    r = c.get("/track/7/aud_test?token=tok2&from_ms=1000")
    sent = os.path.getsize(path) - 6000
    assert r.content[0] == 0xFF and len(r.content) == sent, "resume lands on a frame start"
    assert int(r.headers.get("content-length")) == sent, "content-length must match what is actually sent"
    sidecar.api = real_api
    print("ok: routes, token, error shape, content-length on a resumed stream")


def test_read_status():
    # long press > Mark read / Mark unread, for a book or a whole series
    lib = [{"id": i, "title": t, "authors": [a], "seriesName": ser, "seriesIndex": idx, "files": [{"format": "m4b"}]}
           for i, t, a, ser, idx in ((1, "One", "Ann", "Saga", "1"), (2, "Two", "Ann", "Saga", "2"),
                                     (3, "Other", "Bob", "Saga", "1"), (4, "Solo", "Ann", None, None))]
    states = {"1": {"assetId": "x1", "positionMs": 5000, "completed": False, "revision": 3, "manifestRevision": "r"},
              "2": None}
    calls = []

    def fake(path, method="GET", body=None, timeout=30, bearer=""):
        calls.append((method, path, body))
        if path == "books/query":
            return {"items": lib, "total": len(lib)}
        if path.endswith("/manifest"):
            return {"revision": "r", "assets": [{"assetId": "x1", "sequence": 0, "durationMs": 60000}],
                    "chapters": [{"id": "c", "title": "C", "assetId": "x1", "sequence": 0, "assetOffsetMs": 0,
                                  "startMs": 0, "endMs": 60000}]}
        if path.endswith("/playback-state") and method == "GET":
            return states.get(path.split("/")[1])
        return {"ok": True}

    real_api, sidecar.api = sidecar.api, fake
    sidecar._INDEX.clear()
    assert sidecar.mark_books(["1"], "read", "Bearer t") == {"marked": 1, "of": 1, "ids": ["1"]}
    assert [c for c in calls if c[0] != "GET"] == [("PATCH", "books/1/status", {"status": "read"})],         "read keeps the position"

    calls.clear()
    sidecar.mark_books(["1"], "unread", "Bearer t")
    writes = [c for c in calls if c[0] != "GET"]
    assert writes[0][:2] == ("PUT", "audiobooks/1/playback-state") and writes[0][2]["positionMs"] == 0, writes
    assert writes[1] == ("PATCH", "books/1/status", {"status": "unread"}), "position first, then the status"

    calls.clear()
    sidecar.mark_books(["2"], "unread", "Bearer t")
    assert [c for c in calls if c[0] != "GET"] == [("PATCH", "books/2/status", {"status": "unread"})],         "never played: nothing to move back"

    assert sidecar.series_books("Ann", "Saga", "Bearer t") == ["1", "2"], "the author's series, not Bob's"
    from fastapi.testclient import TestClient
    c = TestClient(sidecar.app)
    h = {"authorization": "Bearer t"}
    calls.clear()
    r = c.put("/series/read-status?author=Ann&name=Saga", json={"status": "read"}, headers=h)
    assert r.json() == {"marked": 2, "of": 2, "ids": ["1", "2"]}, r.text
    assert sorted(c[1] for c in calls if c[0] == "PATCH") == ["books/1/status", "books/2/status"]
    assert c.put("/books/1/read-status", json={"status": "finished"}, headers=h).status_code == 400
    assert c.put("/series/read-status?author=Ann&name=Nope", json={"status": "read"}, headers=h).status_code == 404
    sidecar.api = real_api
    sidecar._INDEX.clear()
    print("ok: mark read / unread for a book and a series (unread moves the position back first)")


def test_sessions():
    # a listening session from the device, posted the way BookOrbit's own player posts one
    posts = []
    manifest = {"totalDurationMs": 1000000, "assets": [{"assetId": "b", "fileId": 72, "sequence": 1, "durationMs": 400000},
                                                        {"assetId": "a", "fileId": 71, "sequence": 0, "durationMs": 600000}]}

    def fake(path, method="GET", body=None, timeout=30, bearer=""):
        if path.endswith("/manifest"):
            return manifest
        if method == "POST":
            posts.append((path, body))
            return None   # BookOrbit answers a session with an empty body
        raise AssertionError(path)

    real_api, sidecar.api = sidecar.api, fake
    s = {"key": "1a2b3c4d", "startedAt": 1764180000, "endedAt": 1764180900, "durationSeconds": 840,
         "startMs": 100000, "endMs": 250000}
    r = sidecar.post_session("9", s, "Bearer t")
    assert r["posted"], r
    path, body = posts[-1]
    assert path == "books/files/71/sessions", "the first file by sequence, the one BookOrbit's player opens"
    assert body["startedAt"] == "2025-11-26T18:00:00.000Z" and body["endedAt"] == "2025-11-26T18:15:00.000Z", body
    assert body["durationSeconds"] == 840 and body["sessionType"] == "listen"
    assert body["endProgress"] == 25.0 and body["progressDelta"] == 15.0, "percent of the book, 0-100"
    sidecar.post_session("9", s, "Bearer t")
    assert posts[-1][1]["sessionId"] == body["sessionId"], "a resend is the same session (BookOrbit keeps one)"
    sidecar.post_session("9", {**s, "key": "ffff0000"}, "Bearer t")
    assert posts[-1][1]["sessionId"] != body["sessionId"]

    n = len(posts)
    assert not sidecar.post_session("9", {**s, "durationSeconds": 9}, "Bearer t")["posted"] and len(posts) == n, \
        "under 10 s is not a session"

    sidecar.post_session("9", {**s, "startedAt": 0, "endedAt": 0}, "Bearer t")   # the device had no clock
    b = posts[-1][1]
    from datetime import datetime
    ended = datetime.strptime(b["endedAt"], "%Y-%m-%dT%H:%M:%S.%fZ")
    started = datetime.strptime(b["startedAt"], "%Y-%m-%dT%H:%M:%S.%fZ")
    assert abs((datetime.utcnow() - ended).total_seconds()) < 5 and (ended - started).total_seconds() == 840

    from fastapi.testclient import TestClient
    c = TestClient(sidecar.app)
    r = c.post("/books/9/sessions", json=s, headers={"authorization": "Bearer t"})
    assert r.status_code == 200 and r.json()["posted"], r.text
    manifest["assets"] = []
    assert c.post("/books/9/sessions", json=s, headers={"authorization": "Bearer t"}).status_code == 404
    sidecar.api = real_api
    print("ok: listening sessions posted like BookOrbit's player (first file, percent, same id on resend)")


if __name__ == "__main__":
    main()
    test_forwarding()
    test_first_pass()
    test_short_source()
    test_parts()
    test_remap()
    test_state()
    test_menu()
    test_read_status()
    test_sessions()
    test_clean()
    test_http()
