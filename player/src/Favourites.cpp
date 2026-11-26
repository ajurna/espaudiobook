#include "Favourites.h"
#include <Preferences.h>

// Stored as one NVS blob of text lines, "<kind>\t<id>\t<author>\t<series>\t<title>\n": about 100 bytes each,
// so a full list stays around 5 KB of the 20 KB NVS partition that Wi-Fi also uses.
static Favourite* favs = NULL;   // PSRAM
static int count = 0;
static Preferences prefs;

static void field(char* out, size_t n, const char*& p) {
    size_t i = 0;
    while (*p && *p != '\t' && *p != '\n') {
        if (i + 1 < n) out[i++] = *p;
        p++;
    }
    out[i] = 0;
    if (*p == '\t') p++;
}

static void clean(char* s) {   // the separators cannot appear inside a field
    for (; *s; s++) if (*s == '\t' || *s == '\n' || *s == '\r') *s = ' ';
}

static void save() {
    String blob;
    for (int i = 0; i < count; i++) {
        const Favourite& f = favs[i];
        blob += f.kind; blob += '\t'; blob += f.id; blob += '\t'; blob += f.author; blob += '\t';
        blob += f.series; blob += '\t'; blob += f.title; blob += '\n';
    }
    if (!blob.length()) prefs.remove("list");
    else if (prefs.putBytes("list", blob.c_str(), blob.length()) != blob.length()) {
        Serial.printf("favourites: could not save %d bytes to NVS\n", blob.length());
    }
}

void Fav_Init() {
    favs = (Favourite*)ps_calloc(MAX_FAVOURITES, sizeof(Favourite));
    prefs.begin("favourites", false);
    size_t len = prefs.getBytesLength("list");
    if (!favs || !len) return;
    char* buf = (char*)ps_malloc(len + 1);
    if (!buf) return;
    prefs.getBytes("list", buf, len);
    buf[len] = 0;
    for (const char* p = buf; *p && count < MAX_FAVOURITES; ) {
        Favourite& f = favs[count];
        f.kind = *p++;
        if (*p == '\t') p++;
        field(f.id, sizeof(f.id), p);
        field(f.author, sizeof(f.author), p);
        field(f.series, sizeof(f.series), p);
        field(f.title, sizeof(f.title), p);
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
        if (f.kind == 'A' || f.kind == 'S' || f.kind == 'b') count++;
    }
    free(buf);
    Serial.printf("favourites: %d\n", count);
}

int Fav_Count() {
    return count;
}

const Favourite* Fav_Get(int i) {
    return (i >= 0 && i < count) ? &favs[i] : NULL;
}

static int find(char kind, const char* id, const char* author, const char* series) {
    for (int i = 0; i < count; i++) {
        const Favourite& f = favs[i];
        if (f.kind != kind) continue;
        if (kind == 'b' && !strcmp(f.id, id)) return i;
        if (kind == 'A' && !strcmp(f.author, author)) return i;
        if (kind == 'S' && !strcmp(f.author, author) && !strcmp(f.series, series)) return i;
    }
    return -1;
}

bool Fav_Has(char kind, const char* id, const char* author, const char* series) {
    return favs && find(kind, id ? id : "", author ? author : "", series ? series : "") >= 0;
}

bool Fav_Toggle(const Favourite& f) {
    if (!favs) return false;
    int at = find(f.kind, f.id, f.author, f.series);
    if (at >= 0) {
        memmove(&favs[at], &favs[at + 1], sizeof(Favourite) * (count - at - 1));
        count--;
        save();
        return false;
    }
    if (count >= MAX_FAVOURITES) return false;
    favs[count] = f;
    clean(favs[count].id); clean(favs[count].author); clean(favs[count].series); clean(favs[count].title);
    count++;
    save();
    return true;
}
