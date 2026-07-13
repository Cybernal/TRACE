// SPDX-License-Identifier: GPL-3.0-only
#include "storage.h"
#include "session.h"
#include "config.h"
#include <LittleFS.h>
#include <Preferences.h>

namespace storage {

static Preferences s_prefs;
static SemaphoreHandle_t s_mutex;

void begin() {
    s_mutex = xSemaphoreCreateMutex();
    if (!LittleFS.begin(true)) {
        Serial.println("[storage] LittleFS mount FAILED");
    }
    s_prefs.begin("shottimer", false);
}

uint32_t nextStringId() {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    uint32_t id = s_prefs.getUInt("strid", 0) + 1;
    s_prefs.putUInt("strid", id);
    xSemaphoreGive(s_mutex);
    return id;
}

// One JSON line per string:
// {"id":12,"par":0,"preset":0,"shooter":"nick","stage":"Stage 1",
//  "hits":[4,1,0,0,1],"shots":[[1,872],[2,1103],...]}   (hits = A,B,C,D,M)
// Names are sanitized at input (net.cpp) so raw embedding is safe.
static void serializeString(const session::StringResult& r, String& out) {
    out.reserve(128 + r.shotCount * 12);
    out  = "{\"id\":";  out += r.id;
    out += ",\"par\":"; out += r.par_ms;
    out += ",\"preset\":"; out += r.preset;
    out += ",\"shooter\":\""; out += r.shooter;
    out += "\",\"stage\":\""; out += r.stage;
    out += "\",\"drill\":\""; out += r.drill;
    out += "\",\"gun\":\"";   out += r.gun;
    out += "\",\"ts\":";      out += r.ts;
    out += ",\"dur\":";        out += r.dur_ms;
    out += ",\"hits\":[";
    for (int i = 0; i < HITS_N; i++) { if (i) out += ','; out += r.hits[i]; }
    out += "],\"shots\":[";
    for (int i = 0; i < r.shotCount; i++) {
        if (i) out += ',';
        out += '['; out += r.shots[i].seq; out += ',';
        out += r.shots[i].t_ms; out += ']';
    }
    out += "]}";
}

static void rotateIfNeeded() {
    File f = LittleFS.open(LOG_PATH, "r");
    if (!f) return;
    size_t sz = f.size();
    f.close();
    if (sz < LOG_MAX_BYTES) return;
    // Simple rotation: keep the newer half by line count.
    LittleFS.rename(LOG_PATH, "/strings.old");
    File in  = LittleFS.open("/strings.old", "r");
    File out = LittleFS.open(LOG_PATH, "w");
    size_t skip = sz / 2;
    in.seek(skip);
    in.readStringUntil('\n');  // align to next full line
    while (in.available()) out.write(in.read());
    in.close(); out.close();
    LittleFS.remove("/strings.old");
}

void appendString(const session::StringResult& r) {
    String line;
    serializeString(r, line);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    rotateIfNeeded();
    File f = LittleFS.open(LOG_PATH, "a");
    if (f) { f.println(line); f.close(); }
    xSemaphoreGive(s_mutex);
}

void appendRaw(const String& line) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    rotateIfNeeded();
    File f = LittleFS.open(LOG_PATH, "a");
    if (f) { f.println(line); f.close(); }
    xSemaphoreGive(s_mutex);
}

bool hasSubstr(const char* needle) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    File f = LittleFS.open(LOG_PATH, "r");
    bool found = false;
    if (f) {
        while (f.available()) {
            String line = f.readStringUntil('\n');
            if (line.indexOf(needle) >= 0) { found = true; break; }
        }
        f.close();
    }
    xSemaphoreGive(s_mutex);
    return found;
}

void replay(uint32_t afterId, int maxStrings,
            void (*emit)(const char*, void*), void* ctx) {
    replayFile(LOG_PATH, afterId, maxStrings, emit, ctx);
}

void replayFile(const char* path, uint32_t afterId, int maxStrings,
                void (*emit)(const char*, void*), void* ctx) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    File f = LittleFS.open(path, "r");
    if (!f) { xSemaphoreGive(s_mutex); return; }

    // Pass 1: count qualifying lines so we can skip to the last maxStrings.
    int qualifying = 0;
    while (f.available()) {
        String line = f.readStringUntil('\n');
        int idPos = line.indexOf("\"id\":");
        if (idPos < 0) continue;
        uint32_t id = strtoul(line.c_str() + idPos + 5, nullptr, 10);
        if (id > afterId) qualifying++;
    }
    int skip = qualifying > maxStrings ? qualifying - maxStrings : 0;

    // Pass 2: emit.
    f.seek(0);
    while (f.available()) {
        String line = f.readStringUntil('\n');
        int idPos = line.indexOf("\"id\":");
        if (idPos < 0) continue;
        uint32_t id = strtoul(line.c_str() + idPos + 5, nullptr, 10);
        if (id <= afterId) continue;
        if (skip > 0) { skip--; continue; }
        line.trim();
        if (line.length()) emit(line.c_str(), ctx);
    }
    f.close();
    xSemaphoreGive(s_mutex);
}

// Rewrite the log, transforming (or dropping) the line whose id matches.
// transform(): return true to keep the (possibly modified) line.
static bool rewriteFile(const char* path, uint32_t id,
                        bool (*transform)(String& line, void* ctx), void* ctx) {
    bool found = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    File in = LittleFS.open(path, "r");
    if (!in) { xSemaphoreGive(s_mutex); return false; }
    File out = LittleFS.open("/strings.tmp", "w");
    while (in.available()) {
        String line = in.readStringUntil('\n');
        line.trim();
        if (!line.length()) continue;
        int idPos = line.indexOf("\"id\":");
        uint32_t lineId = idPos >= 0
            ? strtoul(line.c_str() + idPos + 5, nullptr, 10) : 0;
        if (lineId == id) {
            found = true;
            if (!transform(line, ctx)) continue;  // dropped
        }
        out.println(line);
    }
    in.close(); out.close();
    LittleFS.remove(path);
    LittleFS.rename("/strings.tmp", path);
    xSemaphoreGive(s_mutex);
    return found;
}

struct HitsCtx { const uint8_t* hits; const String* tloc; const String* tgt;
                 bool authorized; bool blocked; String* out; };

static bool applyHits(String& line, void* vctx) {
    auto* c = (HitsCtx*)vctx;
    // RO integrity: a run that already carries a score is locked against
    // rescoring unless the caller authorized (diary password).
    if (!c->authorized) {
        bool scored = line.indexOf("\"tloc\":[[") >= 0;
        if (!scored) {
            int hs = line.indexOf("\"hits\":[");
            if (hs >= 0) {
                int he = line.indexOf(']', hs);
                for (int i = hs; i < he; i++)
                    if (line[i] >= '1' && line[i] <= '9') { scored = true; break; }
            }
        }
        if (scored) { c->blocked = true; *c->out = ""; return true; }
    }
    // Replace the "hits":[...] segment in place.
    int start = line.indexOf("\"hits\":[");
    if (start >= 0) {
        int end = line.indexOf(']', start);
        String repl = "\"hits\":[";
        for (int i = 0; i < HITS_N; i++) { if (i) repl += ','; repl += c->hits[i]; }
        line = line.substring(0, start) + repl + line.substring(end);
    }
    // Remove any previous tap-location segment, then append the new one
    int ts = line.indexOf(",\"tloc\":[[");
    if (ts < 0) ts = line.indexOf(",\"tloc\":[]");
    if (ts >= 0) {
        int depth = 0; int i = line.indexOf('[', ts);
        int j = i;
        for (; j < (int)line.length(); j++) {
            if (line[j] == '[') depth++;
            else if (line[j] == ']' && --depth == 0) break;
        }
        line = line.substring(0, ts) + line.substring(j + 1);
    }
    // Remove any previous target-type tag
    int tg = line.indexOf(",\"tgt\":\"");
    if (tg >= 0) {
        int q2 = line.indexOf('"', tg + 9);
        if (q2 > 0) line = line.substring(0, tg) + line.substring(q2 + 1);
    }
    if (c->tloc && c->tloc->length()) {
        int brace = line.lastIndexOf('}');
        if (brace >= 0) {
            String add = ",\"tloc\":" + *c->tloc;
            if (c->tgt && c->tgt->length())
                add += ",\"tgt\":\"" + *c->tgt + "\"";
            line = line.substring(0, brace) + add + "}";
        }
    }
    *c->out = line;
    return true;
}

bool updateHits(uint32_t id, const uint8_t hits[HITS_N], const String& tlocJson,
                const String& tgt, bool authorized, String& out) {
    out = "";
    HitsCtx ctx{ hits, &tlocJson, &tgt, authorized, false, &out };
    rewriteFile(LOG_PATH, id, applyHits, &ctx);
    return !ctx.blocked;
}

static bool dropLine(String&, void*) { return false; }

bool deleteString(uint32_t id) {
    return rewriteFile(LOG_PATH, id, dropLine, nullptr);
}

bool deleteDiaryEntry(uint32_t id) {
    return rewriteFile(DIARY_PATH, id, dropLine, nullptr);
}

static void stripTlocFrom(String& line) {
    int ts = line.indexOf(",\"tloc\":[");
    if (ts < 0) return;
    int depth = 0, i = line.indexOf('[', ts), j = i;
    for (; j < (int)line.length(); j++) {
        if (line[j] == '[') depth++;
        else if (line[j] == ']' && --depth == 0) break;
    }
    line = line.substring(0, ts) + line.substring(j + 1);
}

void stripAllTloc() {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    File in = LittleFS.open(LOG_PATH, "r");
    if (!in) { xSemaphoreGive(s_mutex); return; }
    File out = LittleFS.open("/strings.tmp", "w");
    while (in.available()) {
        String line = in.readStringUntil('\n');
        line.trim();
        if (!line.length()) continue;
        stripTlocFrom(line);
        out.println(line);
    }
    in.close(); out.close();
    LittleFS.remove(LOG_PATH);
    LittleFS.rename("/strings.tmp", LOG_PATH);
    xSemaphoreGive(s_mutex);
}

void archiveOwner(const char* owner) {
    // New match with an owner set: everyone else's runs are erased, the
    // owner's are kept but marked "arc":1 — hidden from boards/history,
    // still feeding the long-term progress charts.
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    File in = LittleFS.open(LOG_PATH, "r");
    if (!in) { xSemaphoreGive(s_mutex); return; }
    File out = LittleFS.open("/strings.tmp", "w");
    String needle = String("\"shooter\":\"") + owner + "\"";
    while (in.available()) {
        String line = in.readStringUntil('\n'); line.trim();
        if (!line.length()) continue;
        if (line.indexOf(needle) < 0) continue;        // not the owner's — gone
        if (line.indexOf("\"arc\":1") < 0 && line.endsWith("}"))
            line = line.substring(0, line.length() - 1) + ",\"arc\":1}";
        out.println(line);
    }
    in.close(); out.close();
    LittleFS.remove(LOG_PATH);
    LittleFS.rename("/strings.tmp", LOG_PATH);
    xSemaphoreGive(s_mutex);
}

void clearAll() {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    LittleFS.remove(LOG_PATH);
    xSemaphoreGive(s_mutex);
}

uint32_t nextDiaryId() {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    uint32_t id = s_prefs.getUInt("diaryid", 0) + 1;
    s_prefs.putUInt("diaryid", id);
    xSemaphoreGive(s_mutex);
    return id;
}

size_t appendDiaryLine(const String& line) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    File f = LittleFS.open(DIARY_PATH, "a");
    size_t sz = 0;
    if (f) { f.println(line); sz = f.size(); f.close(); }
    xSemaphoreGive(s_mutex);
    return sz;
}

void clearDiary() {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    LittleFS.remove(DIARY_PATH);
    xSemaphoreGive(s_mutex);
}

} // namespace storage
