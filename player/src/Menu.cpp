#include "Menu.h"
#include "AudioPlayer.h"
#include "Sidecar.h"
#include "UIController.h"
#include "WiFiManager.h"
#include "config.h"
#include <ArduinoJson.h>

// What a list row does when tapped (long press: options, for the rows that have any).
//   h header (inert)  b book  A author  S series  N Authors  C On this card  P Now playing
//   M next page  V previous page  R retry  L Library (back to home)
//   c card author folder  d card series folder  k book on the card  X delete (on an options list)
//   T Settings  G Storage  I info (inert)  Z Format SD card (asks)  F format, confirmed  Q cancel (back)
struct MenuItem {
    char k;
    char id[16];
    char t[64];        // label
    char a[64];        // author name (A, S, b, k); author folder (c, d)
    char s[96];        // series name (S); series folder (d)
    char title[64];    // b, k: the plain title (a label can carry more, like "5. " or "Next: ")
    char ser[64];      // b, k: the book's series, for its folder on the card
    char path[160];    // c, d, k, X: the card folder the row stands for
};

enum ReqKind : uint8_t {
    R_HOME, R_AUTHORS, R_AUTHOR, R_SERIES,          // from the sidecar
    R_CARD, R_CARD_AUTHOR, R_CARD_SERIES,          // from the card's index
    R_OPEN, R_FINISHED, R_OPTIONS, R_DELETE,
    R_SETTINGS, R_STORAGE, R_CONFIRM_FORMAT, R_FORMAT
};

struct MenuReq {
    ReqKind kind;
    int offset;
    char title[48];
    char a[64];
    char s[96];
    char path[160];    // R_OPTIONS, R_DELETE: the card folder
    Book book;         // R_OPEN; R_FINISHED: the next book in the series
    bool hasBook;      // R_FINISHED: there is a next book
    uint32_t gen;
};

#define PAGE_ROWS 30
#define MAX_ITEMS (PAGE_ROWS + 8)   // + device rows (Now playing, Browse, More, Previous, headers)
#define MAX_DEPTH 8

// Worker -> UI hand-off. The worker builds a list in `work` (its own, no lock: a fetch can take seconds),
// then publishes it into `pending` under the lock, which is only ever held for a copy. The UI task only
// try-locks: it is fed by the watchdog and must never wait on the worker.
static MenuItem* work = NULL;
static int workCount = 0;
static char workTitle[48];
static char workStatus[64];
static MenuItem* pending = NULL;
static MenuItem* shown = NULL;
static int pendingCount = 0, shownCount = 0;
static char pendingTitle[48];
static char pendingStatus[64];
static bool pendingOpened = false;
static ReqKind pendingKind = R_HOME;   // R_OPEN and R_DELETE answer with no list: the screen keeps its own
static uint32_t pendingGen = 0;
static volatile bool pendingReady = false;
static SemaphoreHandle_t lock = NULL;
static QueueHandle_t queue = NULL;

// UI side
static MenuReq stack[MAX_DEPTH];
static int depth = 0;
static uint32_t gen = 0;
static lv_obj_t* screen = NULL;
static lv_obj_t* list = NULL;
static lv_obj_t* titleLabel = NULL;
static lv_obj_t* statusLabel = NULL;
static lv_style_t rowStyle, rowPressed, headStyle, infoStyle;
static char lastFormat[64] = "";   // the worker's last format result, shown once on the Storage page

static const uint32_t ACCENT = 0x2bddce;   // the player's teal

// ---------------------------------------------------------------- worker

static MenuItem* addItem(char k, const char* t, const char* id = "", const char* a = "", const char* s = "") {
    if (workCount >= MAX_ITEMS) return NULL;
    MenuItem& it = work[workCount++];
    memset(&it, 0, sizeof(it));
    it.k = k;
    snprintf(it.t, sizeof(it.t), "%s", t ? t : "");
    snprintf(it.id, sizeof(it.id), "%s", id ? id : "");
    snprintf(it.a, sizeof(it.a), "%s", a ? a : "");
    snprintf(it.s, sizeof(it.s), "%s", s ? s : "");
    return &it;
}

static void addBook(char k, const char* label, const Book& b, const char* path = "") {
    MenuItem* it = addItem(k, label, b.id, b.author);
    if (!it) return;
    snprintf(it->title, sizeof(it->title), "%s", b.title);
    snprintf(it->ser, sizeof(it->ser), "%s", b.series);
    snprintf(it->path, sizeof(it->path), "%s", path);
}

// The sidecar's {"title","items":[{"k","t","id","a","s","author","title","series"}],"more"} into work rows.
static bool fetchList(const String& path, const MenuReq& r) {
    String body = Sidecar_Get(path.c_str());
    if (!body.length()) return false;
    JsonDocument doc;
    if (deserializeJson(doc, body)) return false;
    if (r.offset > 0) addItem('V', LV_SYMBOL_UP "  Previous");
    for (JsonVariant it : doc["items"].as<JsonArray>()) {
        const char* k = it["k"] | "h";
        // a book row carries its author in "author"; author and series rows carry theirs in "a"
        MenuItem* m = addItem(k[0], it["t"] | "", it["id"] | "", it["author"] | (it["a"] | ""), it["s"] | "");
        if (m) {
            snprintf(m->title, sizeof(m->title), "%s", it["title"] | (it["t"] | ""));
            snprintf(m->ser, sizeof(m->ser), "%s", it["series"] | "");
        }
    }
    if (doc["more"] | false) addItem('M', "More  " LV_SYMBOL_DOWN);
    if (!r.title[0]) snprintf(workTitle, sizeof(workTitle), "%s", doc["title"] | "");
    return true;
}

static void fmtBytes(char* out, size_t n, uint64_t b) {
    if (b >= (1ULL << 30)) snprintf(out, n, "%.1f GB", b / 1073741824.0);
    else snprintf(out, n, "%llu MB", (unsigned long long)(b >> 20));
}

// Settings > Storage: what the card holds and what the cache may use, then Format.
static void storagePage() {
    CardStats st;
    if (!AudioPlayer_CardStats(&st)) {
        snprintf(workStatus, sizeof(workStatus), "Card busy downloading");
        addItem('R', LV_SYMBOL_REFRESH "  Retry");
        return;
    }
    if (!st.present) {
        addItem('I', "No SD card");
        snprintf(workStatus, sizeof(workStatus), "Chapters stream instead");
        return;
    }
    char line[64], a[24], b[24];
    addItem('h', "Card");
    fmtBytes(a, sizeof(a), st.total);
    snprintf(line, sizeof(line), "Size  %s", a);
    addItem('I', line);
    fmtBytes(a, sizeof(a), st.total > st.used ? st.total - st.used : 0);
    snprintf(line, sizeof(line), "Free  %s", a);
    addItem('I', line);
    fmtBytes(a, sizeof(a), st.used > st.cache ? st.used - st.cache : 0);
    snprintf(line, sizeof(line), "Other files  %s", a);
    addItem('I', line);
    addItem('h', "Audio cache");
    fmtBytes(a, sizeof(a), st.cache);
    fmtBytes(b, sizeof(b), st.cap);
    snprintf(line, sizeof(line), "%s of %s", a, b);
    addItem('I', line);
    snprintf(line, sizeof(line), "%d chapters, %d books", st.chapters, st.books);
    addItem('I', line);
    addItem('h', "Actions");
    addItem('Z', LV_SYMBOL_WARNING "  Format SD card");
    if (lastFormat[0]) {
        snprintf(workStatus, sizeof(workStatus), "%s", lastFormat);
        lastFormat[0] = 0;
    }
}

// "On this card", built from the card's index the same way the library builds author -> series -> book.
static void cardList(const MenuReq& r) {
    CardEntry* e = (CardEntry*)ps_malloc(sizeof(CardEntry) * PAGE_ROWS);
    int n = e ? AudioPlayer_CardList(r.a, r.s, e, PAGE_ROWS) : 0;
    if (n < 0) {
        snprintf(workStatus, sizeof(workStatus), "Card busy downloading");
        addItem('R', LV_SYMBOL_REFRESH "  Retry");
    } else if (!n) {
        snprintf(workStatus, sizeof(workStatus), "Nothing on the card yet");
    }
    bool folders = false, books = false;
    for (int i = 0; i < n; i++) (e[i].kind == 'k' ? books : folders) = true;
    char label[64];
    for (int i = 0; i < n; i++) {
        if (r.kind == R_CARD_AUTHOR && folders && books && (i == 0 || e[i].kind != e[i - 1].kind)) {
            addItem('h', e[i].kind == 'k' ? "Books" : "Series");
        }
        if (e[i].kind == 'k') {
            addBook('k', e[i].book.title, e[i].book, e[i].path);
        } else {
            snprintf(label, sizeof(label), "%s (%d)", e[i].name, e[i].count);
            MenuItem* m = addItem(e[i].kind, label, "", e[i].kind == 'c' ? e[i].name : r.a,
                                  e[i].kind == 'd' ? e[i].name : "");
            if (m) snprintf(m->path, sizeof(m->path), "%s", e[i].path);
        }
    }
    free(e);
    if (n > 0) snprintf(workStatus, sizeof(workStatus), "Hold a row for options");
}

static void publish(const MenuReq& r, bool opened) {
    xSemaphoreTake(lock, portMAX_DELAY);   // the UI holds it only for a copy, never across anything slow
    memcpy(pending, work, sizeof(MenuItem) * workCount);
    pendingCount = workCount;
    snprintf(pendingTitle, sizeof(pendingTitle), "%s", workTitle);
    snprintf(pendingStatus, sizeof(pendingStatus), "%s", workStatus);
    pendingOpened = opened;
    pendingKind = r.kind;
    pendingGen = r.gen;
    pendingReady = true;
    xSemaphoreGive(lock);
}

static void run(const MenuReq& r) {
    workCount = 0;
    workStatus[0] = 0;
    snprintf(workTitle, sizeof(workTitle), "%s", r.title);
    bool opened = false;

    if (r.kind == R_OPEN) {
        opened = AudioPlayer_OpenBook(r.book);
        if (!opened) snprintf(workStatus, sizeof(workStatus), "Could not open that book");
    } else if (r.kind == R_FINISHED) {
        addItem('h', r.a);   // the book that just ended
        if (r.hasBook) {
            char label[96];
            snprintf(label, sizeof(label), LV_SYMBOL_PLAY "  Next: %s", r.book.title);
            addBook('b', label, r.book);
        } else {
            snprintf(workStatus, sizeof(workStatus), "No next book in this series");
        }
        addItem('L', LV_SYMBOL_LIST "  Library");
    } else if (r.kind == R_OPTIONS) {
        addItem('h', r.a);   // what the options are for
        bool all = !strcmp(r.path, CACHE_ROOT);
        MenuItem* x = addItem('X', all ? LV_SYMBOL_TRASH "  Delete everything" : LV_SYMBOL_TRASH "  Delete from card");
        if (x) snprintf(x->path, sizeof(x->path), "%s", r.path);
        snprintf(workStatus, sizeof(workStatus), "Chapters download again when played");
    } else if (r.kind == R_DELETE) {
        int n = AudioPlayer_CardDelete(r.path);
        snprintf(workStatus, sizeof(workStatus), "Deleted %d chapters", n);
    } else if (r.kind == R_SETTINGS) {
        addItem('G', LV_SYMBOL_SD_CARD "  Storage");
    } else if (r.kind == R_STORAGE) {
        storagePage();
    } else if (r.kind == R_CONFIRM_FORMAT) {
        addItem('h', "Erase the whole card?");
        addItem('I', "Every file and partition goes,");
        addItem('I', "then one FAT32 partition fills it");
        addItem('F', LV_SYMBOL_TRASH "  Yes, format the card");
        addItem('Q', LV_SYMBOL_CLOSE "  Cancel");
    } else if (r.kind == R_FORMAT) {
        bool ok = AudioPlayer_FormatCard();
        snprintf(lastFormat, sizeof(lastFormat), ok ? "Card formatted" : "Format failed - see the serial log");
    } else if (r.kind == R_CARD || r.kind == R_CARD_AUTHOR || r.kind == R_CARD_SERIES) {
        cardList(r);
    } else {
        String path;
        String page = "offset=" + String(r.offset) + "&limit=" + String(PAGE_ROWS);
        switch (r.kind) {
            case R_HOME:    path = "/menu/home?" + page; break;
            case R_AUTHORS: path = "/menu/authors?" + page; break;
            case R_AUTHOR:  path = "/menu/author?name=" + Sidecar_UrlEncode(r.a) + "&" + page; break;
            default:        path = "/menu/series?author=" + Sidecar_UrlEncode(r.a) + "&name=" +
                                   Sidecar_UrlEncode(r.s) + "&" + page; break;
        }
        if (r.kind == R_HOME && AudioPlayer_HasBook()) {
            char now[80];
            snprintf(now, sizeof(now), LV_SYMBOL_PLAY "  %s", AudioPlayer_GetCurrentName());
            addItem('P', now);
        }
        bool ok = WiFi_IsConnected() && fetchList(path, r);
        if (!ok) {
            snprintf(workStatus, sizeof(workStatus), WiFi_IsConnected() ? "Sidecar not reachable"
                                                                        : "Waiting for Wi-Fi");
            addItem('R', LV_SYMBOL_REFRESH "  Retry");
        }
        if (r.kind == R_HOME) {
            addItem('h', "Browse");
            addItem('N', LV_SYMBOL_LIST "  Authors");
            addItem('C', LV_SYMBOL_SD_CARD "  On this card");
            addItem('T', LV_SYMBOL_SETTINGS "  Settings");
        }
    }
    publish(r, opened);
}

static bool needsNetwork(ReqKind k) {
    return k == R_HOME || k == R_AUTHORS || k == R_AUTHOR || k == R_SERIES;
}

static void Menu_Task(void* parameter) {
    MenuReq r;
    while (true) {
        if (xQueueReceive(queue, &r, portMAX_DELAY) != pdTRUE) continue;
        // Wi-Fi comes up a few seconds after boot: hold the first list until it does, then fetch.
        for (int i = 0; i < 40 && !WiFi_IsConnected() && needsNetwork(r.kind); i++) {
            vTaskDelay(pdMS_TO_TICKS(250));
            MenuReq newer;
            if (xQueuePeek(queue, &newer, 0) == pdTRUE) break;   // the user already moved on
        }
        run(r);
    }
}

// ---------------------------------------------------------------- UI

static void request(MenuReq r) {
    r.gen = ++gen;
    lv_label_set_text(statusLabel, r.kind == R_OPEN ? "Opening..." : r.kind == R_DELETE ? "Deleting..."
                                   : r.kind == R_FORMAT ? "Formatting, up to a minute..." : "Loading...");
    xQueueOverwrite(queue, &r);
}

static void requestTop() {
    if (depth > 0) request(stack[depth - 1]);
}

static void push(const MenuReq& r) {
    if (depth == MAX_DEPTH) {   // deep enough: keep home and drop the oldest level below it
        memmove(&stack[1], &stack[2], sizeof(MenuReq) * (MAX_DEPTH - 2));
        depth--;
    }
    stack[depth++] = r;
    requestTop();
}

static MenuReq make(ReqKind kind, const char* title, const char* a = "", const char* s = "") {
    MenuReq r = {};
    r.kind = kind;
    snprintf(r.title, sizeof(r.title), "%s", title);
    snprintf(r.a, sizeof(r.a), "%s", a);
    snprintf(r.s, sizeof(r.s), "%s", s);
    return r;
}

static void goBack() {
    if (depth > 1) {
        depth--;
        requestTop();
    } else if (AudioPlayer_HasBook()) {
        UIController_ShowPlayer(false);
    }
}

static void backCallback(lv_event_t* e) {
    goBack();
}

static void openBook(const MenuItem& it) {
    MenuReq r = make(R_OPEN, "");
    snprintf(r.book.id, sizeof(r.book.id), "%s", it.id);
    snprintf(r.book.title, sizeof(r.book.title), "%s", it.title[0] ? it.title : it.t);
    snprintf(r.book.author, sizeof(r.book.author), "%s", it.a);
    snprintf(r.book.series, sizeof(r.book.series), "%s", it.ser);
    request(r);   // not pushed: opening a book is not a place to come back to
}

static void rowCallback(lv_event_t* e) {
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= shownCount) return;
    const MenuItem& it = shown[i];
    switch (it.k) {
        case 'b':
        case 'k':
            if (it.id[0]) openBook(it);
            break;
        case 'A': push(make(R_AUTHOR, it.a, it.a)); break;
        case 'S': push(make(R_SERIES, it.s, it.a, it.s)); break;
        case 'N': push(make(R_AUTHORS, "Authors")); break;
        case 'C': push(make(R_CARD, "On this card")); break;
        case 'c': push(make(R_CARD_AUTHOR, it.a, it.a)); break;
        case 'd': push(make(R_CARD_SERIES, it.s, it.a, it.s)); break;
        case 'X': {
            MenuReq r = make(R_DELETE, "");
            snprintf(r.path, sizeof(r.path), "%s", it.path);
            request(r);   // answered by popping the options and refreshing the list under them
            break;
        }
        case 'T': push(make(R_SETTINGS, "Settings")); break;
        case 'G': push(make(R_STORAGE, "Storage")); break;
        case 'Z': push(make(R_CONFIRM_FORMAT, "Format SD card")); break;
        case 'F': request(make(R_FORMAT, "")); break;   // answered by popping back to Storage
        case 'Q': goBack(); break;
        case 'P': UIController_ShowPlayer(false); break;
        case 'L': depth = 1; requestTop(); break;
        case 'M': stack[depth - 1].offset += PAGE_ROWS; requestTop(); break;
        case 'V': stack[depth - 1].offset = max(0, stack[depth - 1].offset - PAGE_ROWS); requestTop(); break;
        case 'R': requestTop(); break;
        default: break;
    }
}

// Long press: options for what the row stands for. Card rows (and On this card itself) can be deleted.
static void rowLongCallback(lv_event_t* e) {
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= shownCount) return;
    const MenuItem& it = shown[i];
    MenuReq r;
    switch (it.k) {
        case 'c':
        case 'd':
        case 'k':
            r = make(R_OPTIONS, "Options", it.k == 'k' ? (it.title[0] ? it.title : it.t) : it.t);
            snprintf(r.path, sizeof(r.path), "%s", it.path);
            break;
        case 'C':
            r = make(R_OPTIONS, "Options", "Everything on the card");
            snprintf(r.path, sizeof(r.path), "%s", CACHE_ROOT);
            break;
        default:
            return;
    }
    push(r);
}

static void rebuild() {
    lv_obj_clean(list);
    for (int i = 0; i < shownCount; i++) {
        lv_obj_t* row = lv_label_create(list);
        lv_label_set_text(row, shown[i].t);
        lv_label_set_long_mode(row, LV_LABEL_LONG_DOT);
        lv_obj_set_size(row, lv_pct(100), shown[i].k == 'h' ? 30 : shown[i].k == 'I' ? 26 : 38);
        if (shown[i].k == 'h') {
            lv_obj_add_style(row, &headStyle, 0);
        } else if (shown[i].k == 'I') {
            lv_obj_add_style(row, &infoStyle, 0);
        } else {
            lv_obj_add_style(row, &rowStyle, 0);
            lv_obj_add_style(row, &rowPressed, LV_STATE_PRESSED);
            lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
            // SHORT_CLICKED, not CLICKED: LVGL also sends CLICKED on the release that ends a long press
            lv_obj_add_event_cb(row, rowCallback, LV_EVENT_SHORT_CLICKED, (void*)(intptr_t)i);
            lv_obj_add_event_cb(row, rowLongCallback, LV_EVENT_LONG_PRESSED, (void*)(intptr_t)i);
        }
    }
    lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF);
}

static void poll(lv_timer_t* t) {
    if (!pendingReady) return;
    if (xSemaphoreTake(lock, 0) != pdTRUE) return;   // the worker is mid-copy: next tick (100 ms)
    pendingReady = false;
    bool current = (pendingGen == gen);   // an older answer: the user has already asked for something else
    ReqKind kind = pendingKind;
    bool opened = pendingOpened;
    bool hasList = kind != R_OPEN && kind != R_DELETE && kind != R_FORMAT;
    if (current && hasList) {
        memcpy(shown, pending, sizeof(MenuItem) * pendingCount);
        shownCount = pendingCount;
        lv_label_set_text(titleLabel, pendingTitle);
    }
    if (current) lv_label_set_text(statusLabel, pendingStatus);
    xSemaphoreGive(lock);

    if (!current) return;
    if (opened) {
        if (depth > 1 && stack[depth - 1].kind == R_FINISHED) depth--;   // done with it: back is home again
        UIController_ShowPlayer(true);
    } else if (kind == R_DELETE) {
        if (depth > 1 && stack[depth - 1].kind == R_OPTIONS) depth--;   // back to the list it was deleted from
        requestTop();
    } else if (kind == R_FORMAT) {
        if (depth > 1 && stack[depth - 1].kind == R_CONFIRM_FORMAT) depth--;   // Storage, with the new numbers
        requestTop();
    } else if (hasList) {
        rebuild();
    }
}

void Menu_Init() {
    lock = xSemaphoreCreateMutex();
    queue = xQueueCreate(1, sizeof(MenuReq));
    work = (MenuItem*)ps_malloc(sizeof(MenuItem) * MAX_ITEMS);
    pending = (MenuItem*)ps_malloc(sizeof(MenuItem) * MAX_ITEMS);
    shown = (MenuItem*)ps_malloc(sizeof(MenuItem) * MAX_ITEMS);

    lv_style_init(&rowStyle);
    lv_style_set_text_font(&rowStyle, &lv_font_montserrat_16);
    lv_style_set_text_color(&rowStyle, lv_color_white());
    lv_style_set_pad_hor(&rowStyle, 12);
    lv_style_set_pad_ver(&rowStyle, 9);
    lv_style_set_radius(&rowStyle, 10);
    lv_style_set_bg_color(&rowStyle, lv_color_hex(0x202020));
    lv_style_set_bg_opa(&rowStyle, LV_OPA_COVER);

    lv_style_init(&rowPressed);
    lv_style_set_bg_color(&rowPressed, lv_color_hex(ACCENT));
    lv_style_set_text_color(&rowPressed, lv_color_black());

    lv_style_init(&infoStyle);
    lv_style_set_text_font(&infoStyle, &lv_font_montserrat_14);
    lv_style_set_text_color(&infoStyle, lv_color_hex(0xd0d0d0));
    lv_style_set_pad_hor(&infoStyle, 12);
    lv_style_set_pad_top(&infoStyle, 4);

    lv_style_init(&headStyle);
    lv_style_set_text_font(&headStyle, &lv_font_montserrat_14);
    lv_style_set_text_color(&headStyle, lv_color_hex(ACCENT));
    lv_style_set_pad_hor(&headStyle, 12);
    lv_style_set_pad_top(&headStyle, 10);

    // 360x360 round panel: everything stays inside the circle. Rows live at y 64..300, where the circle is
    // still ~270 px wide; the header row is narrower, so the back arrow and title sit close to the middle.
    screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* back = lv_label_create(screen);
    lv_label_set_text(back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(back, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(back, lv_color_hex(ACCENT), 0);
    lv_obj_set_style_pad_all(back, 12, 0);
    lv_obj_set_pos(back, 62, 14);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(back, 10);
    lv_obj_add_event_cb(back, backCallback, LV_EVENT_CLICKED, NULL);

    titleLabel = lv_label_create(screen);
    lv_label_set_text(titleLabel, "Library");
    lv_label_set_long_mode(titleLabel, LV_LABEL_LONG_DOT);
    lv_obj_set_size(titleLabel, 186, 24);
    lv_obj_set_style_text_font(titleLabel, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(titleLabel, lv_color_white(), 0);
    lv_obj_set_pos(titleLabel, 104, 28);

    list = lv_obj_create(screen);
    lv_obj_set_pos(list, 45, 64);
    lv_obj_set_size(list, 270, 238);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_all(list, 0, 0);
    lv_obj_set_style_pad_row(list, 4, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);

    statusLabel = lv_label_create(screen);
    lv_label_set_text(statusLabel, "");
    lv_obj_set_width(statusLabel, 200);
    lv_obj_set_style_text_align(statusLabel, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(statusLabel, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(statusLabel, lv_color_hex(0x9a9a9a), 0);
    lv_obj_set_pos(statusLabel, 80, 312);

    lv_timer_create(poll, 100, NULL);
    xTaskCreatePinnedToCore(Menu_Task, "MenuTask", 8192, NULL, 1, NULL, 0);

    push(make(R_HOME, "Library"));
}

void Menu_Show() {
    if (depth > 0 && stack[depth - 1].kind == R_HOME) requestTop();   // Now playing may have changed
    lv_scr_load_anim(screen, LV_SCR_LOAD_ANIM_FADE_IN, 150, 0, false);
}

void Menu_ShowFinished(const char* title, const Book* next) {
    depth = 1;   // over home, so back (or Library) lands on a refreshed home with Up next in series
    MenuReq r = make(R_FINISHED, "Finished", title);
    if (next) {
        r.book = *next;
        r.hasBook = true;
    }
    push(r);
    lv_scr_load_anim(screen, LV_SCR_LOAD_ANIM_FADE_IN, 150, 0, false);
}
