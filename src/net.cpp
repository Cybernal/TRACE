// SPDX-License-Identifier: GPL-3.0-only
#include "net.h"
#include <esp_mac.h>
#include "config.h"
#include "audio.h"
#include "storage.h"
#include <WiFi.h>
#include <DNSServer.h>
#include <ESPAsyncWebServer.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <Update.h>
#include <esp_netif.h>
#include <esp_random.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <memory>
#include <time.h>
#include "mbedtls/sha256.h"
// NAPT (NAT) support: the header can exist while the prebuilt lwIP lacks the
// feature, so test the actual compile flag. Arduino core 2.x (espressif32
// platform <= 6.x): NOT available. Arduino core 3.x (pioarduino platform):
// available. See platformio.ini for the env that enables repeater mode.
#if __has_include("lwip/lwip_napt.h")
  #include "lwip/lwip_napt.h"
#endif
#if defined(IP_NAPT) && IP_NAPT
  #define HAS_NAPT 1
#else
  #define HAS_NAPT 0
#endif

namespace net {

static AsyncWebServer s_server(80);
static AsyncWebSocket s_ws(WS_PATH);
static DNSServer      s_dns;
static volatile bool  s_rebootPending = false;
static bool           s_calMon = false;
static uint32_t       s_calLastMs = 0;
static bool           s_compMode = false;
static String         s_roPass = "";
// Open-mode locks: owner-set switches guarding edits even outside comp mode
static bool s_lkDrill=false, s_lkRoster=false, s_lkCal=false, s_lkDel=false;
// Sync sharing: consent-as-visibility. Deliberately RAM-only — resets OFF at
// every boot, so sharing is a per-session act, never a forgotten-open door.
static bool s_shareP = false, s_shareR = false, s_shareD = false;
// Hosting posture: ON = anyone connected may operate (friends day / match).
// OFF = private pod — every mutating command needs the owner key; everyone
// else is a spectator. RAM-only like the share sliders: every boot starts
// PRIVATE, hosting is a per-session act — a forgotten-open puck can't exist.
// (With no owner password set the gate passes anyway, so a fresh puck still
// behaves fully open out of the box.)
static bool s_hosting = false;

// ---- Diary chain integrity ----
// v2 entries are HMAC'd with a per-device secret born once in NVS. NVS
// survives both firmware and filesystem flashes, so the device can later
// *prove* a restored diary is its own unmodified writing. Only a full chip
// erase (or another device) loses that power — then external anchors
// (printed PDF / CSV hashes) remain the reference.
static String diarySecret() {
    Preferences p; p.begin("shottimer", false);
    String s = p.getString("dsec", "");
    if (!s.length()) {
        uint8_t r[16]; esp_fill_random(r, sizeof(r));
        char hex[33];
        for (int i = 0; i < 16; i++) sprintf(hex + i*2, "%02x", r[i]);
        s = hex; p.putString("dsec", s);
        Serial.println("[diary] device secret generated");
    }
    p.end();
    return s;
}
static String diaryHash(const String& secret, const String& prev, const String& core, bool v2) {
    String input = (v2 ? secret : String("")) + prev + core;
    uint8_t md[32];
    mbedtls_sha256((const unsigned char*)input.c_str(), input.length(), md, 0);
    char hex[17];
    for (int i = 0; i < 8; i++) sprintf(hex + i*2, "%02x", md[i]);
    hex[16] = 0;
    return String(hex);
}
// Verify one stored line against the running chain. Returns true and
// advances prev on success. Lines are our own writer's compact JSON, so
// the h field is the tail: ,"h":"16hex"}
static bool diaryVerifyLine(const String& secret, String& prev, const String& line, uint32_t* idOut) {
    int hi = line.lastIndexOf(",\"h\":\"");
    if (hi < 0 || !line.endsWith("\"}")) return false;
    String h = line.substring(hi + 6, line.length() - 2);
    if (h.length() != 16) return false;
    String core = line.substring(0, hi) + "}";
    bool v2 = core.indexOf("\"v\":2") >= 0;
    // stored p must equal the chain's prev (truncated as the writer does)
    int pi = core.indexOf("\"p\":\"");
    if (pi < 0) return false;
    int pe = core.indexOf('"', pi + 5);
    if (core.substring(pi + 5, pe) != prev.substring(0, 16)) return false;
    if (diaryHash(secret, prev, core, v2) != h) return false;
    if (idOut) {
        int ii = core.indexOf("\"id\":");
        *idOut = ii >= 0 ? (uint32_t)core.substring(ii + 5).toInt() : 0;
    }
    prev = h;
    return true;
}
static String lockedMarker() {
    JsonDocument d; d["trace_locked"] = true;
    JsonObject s = d["share"].to<JsonObject>();
    s["runs"] = s_shareR; s["drills"] = s_shareD;
    String out; serializeJson(d, out); return out;
}
static bool ownerLockReject(AsyncWebSocketClient* c, const char* what) {
    JsonDocument d; d["type"]="owner_locked"; d["what"]=what;
    String out; serializeJson(d,out); c->text(out);
    return true;
}

// Commands that mutate match state — spectator-blocked in competition mode.
// Diary/armory keep their own (personal) password; reactions stay open.
static bool isRoCmd(const char* c) {
    static const char* L[] = {"start","stop","set","roster_add","roster_del",
        "delete","testshot","clear","squad","drillcfg","drill_add","drill_del",
        "preset_add","preset_del","calset","calmon","clear_tloc","wifi","score",
        "set_owner","guest_add","guest_del","run_import"};
    for (auto s : L) if (!strcmp(c, s)) return true;
    return false;
}
static bool roOk(JsonDocument& doc) {
    if (!s_compMode || !s_roPass.length()) return true;
    return s_roPass == String((const char*)(doc["rokey"] | ""));
}

// WiFi configuration, persisted in NVS, editable from the settings UI.
struct WifiCfg {
    uint8_t mode;      // 0 = own AP only, 1 = join network only, 2 = repeater (AP + join + NAT)
    String  host;      // mDNS name -> http://<host>.local
    String  apSsid, apPass;
    String  staSsid, staPass;
};
static WifiCfg s_cfg;
static bool    s_staMode = false;   // what we actually ended up in
static String  s_ipStr;             // address for our own AP clients
static String  s_staIpStr;          // address on the uplink network (host phone side)

static void loadWifiCfg() {
    Preferences p;
    p.begin("wifi", true);
    s_cfg.mode    = p.getUChar("mode", 0);
    s_cfg.host    = p.getString("host", DEF_HOSTNAME);
    s_cfg.apSsid  = p.getString("apssid", AP_SSID);
    s_cfg.apPass  = p.getString("appass", AP_PASS);
    s_cfg.staSsid = p.getString("stassid", "");
    s_cfg.staPass = p.getString("stapass", "");
    p.end();
    Serial.printf("[net] cfg loaded: mode=%u host='%s' ap='%s' (pass %u ch) sta='%s' (pass %u ch)\n",
                  s_cfg.mode, s_cfg.host.c_str(), s_cfg.apSsid.c_str(),
                  s_cfg.apPass.length(), s_cfg.staSsid.c_str(), s_cfg.staPass.length());
}

// ---------------------------------------------------------------------------
// Outbound messages
// ---------------------------------------------------------------------------
static const char* stateName(session::State s) {
    switch (s) {
        case session::State::IDLE:  return "idle";
        case session::State::DELAY: return "delay";
        case session::State::LIVE:  return "live";
    }
    return "?";
}

// Diary access control: optional password stored in NVS. Plaintext storage —
// the threat model is "casual snooping by squad members on the AP", not
// forensics; the WiFi password already gates the network itself.
static bool diaryAuthOk(JsonDocument& doc) {
    Preferences p; p.begin("shottimer", true);
    String pw = p.getString("diarypass", "");
    p.end();
    if (!pw.length()) return true;
    return pw == String((const char*)(doc["pass"] | ""));
}

// Dry-fire phone audio: the session task must NEVER touch the network
// stack (AsyncTCP locking stalls the timing loop — v0.48.2 lesson). It
// drops a byte in this ring; the broadcast happens from net's own loop.
static volatile char    s_beepRing[8];
static volatile uint8_t s_beepHead = 0, s_beepTail = 0;
void queueBeep(char kind) {
    uint8_t h = s_beepHead;
    s_beepRing[h & 7] = kind;
    s_beepHead = h + 1;
}
static void drainBeeps() {
    while (s_beepTail != s_beepHead) {
        char k = s_beepRing[s_beepTail & 7];
        s_beepTail++;
        const char* kind = k=='s' ? "start" : k=='p' ? "par" : "cad";
        char out[40];
        snprintf(out, sizeof(out), "{\"type\":\"beep\",\"k\":\"%s\"}", kind);
        s_ws.textAll(out);
    }
}

static void sendStatus(AsyncWebSocketClient* to) {
    JsonDocument doc;
    doc["type"]    = "status";
    doc["fw"]      = FW_VERSION;
    doc["ip"]      = s_ipStr;
    doc["staip"]   = s_staIpStr;   // "" unless joined to an uplink
    doc["host"]    = s_cfg.host;
    doc["wmode"]   = s_cfg.mode;
    doc["staok"]   = s_staMode;
    doc["apssid"]  = s_cfg.apSsid;
    doc["appass"]  = s_cfg.apPass;   // shown on the connect card to onboard others
    doc["stapassok"] = s_cfg.staPass.length() > 0;
    doc["stassid"] = s_cfg.staSsid;
    doc["state"]   = stateName(session::getState());
    doc["preset"]  = audio::getPreset();
    doc["par"]     = session::getPar();
    doc["floor"]   = audio::noiseFloor();
    doc["shooter"] = session::getShooter();
    doc["stage"]   = session::getStage();
    doc["drill"]   = session::getDrill();
    doc["gun"]     = session::getGun();
    {
        JsonArray ps = doc["presets"].to<JsonArray>();
        for (int i = 0; i < 8; i++) {
            const char* nm = audio::presetName(i);
            if (nm[0]) { JsonObject o = ps.add<JsonObject>(); o["i"] = i; o["n"] = nm; }
        }
    }
    time_t now = time(nullptr);
    doc["epoch"]   = now > 1600000000 ? (uint32_t)now : 0;   // 0 = no NTP time
    {
        Preferences p; p.begin("shottimer", true);
        doc["diarylocked"] = p.getString("diarypass", "").length() > 0;
        p.end();
    }
    doc["comp"] = s_compMode;
    doc["open"] = s_hosting;
    {
        JsonObject lk = doc["locks"].to<JsonObject>();
        lk["drill"]=s_lkDrill; lk["roster"]=s_lkRoster;
        lk["cal"]=s_lkCal; lk["del"]=s_lkDel;
    }
    {
        JsonObject sh = doc["share"].to<JsonObject>();
        sh["p"]=s_shareP; sh["r"]=s_shareR; sh["d"]=s_shareD;
    }
    {
    }
    {
        uint8_t mac[6]; esp_read_mac(mac, ESP_MAC_WIFI_STA);   // eFuse-derived: valid even with STA down
        char devid[7];
        snprintf(devid, sizeof(devid), "%02x%02x%02x", mac[3], mac[4], mac[5]);
        doc["devid"] = devid;
        Preferences p; p.begin("shottimer", true);
        doc["owner"] = p.getString("owner", "");
        doc["nick"] = p.getString("nick", "");
        doc["nickon"] = p.getBool("nickon", false);
        p.end();
    }
    String out; serializeJson(doc, out);
    if (to) to->text(out); else s_ws.textAll(out);
}

// ---------------------------------------------------------------------------
// Roster (shared shooter + stage lists), persisted at /roster.json
// ---------------------------------------------------------------------------
#define ROSTER_PATH "/roster.json"
#define ROSTER_MAX  32   // per list

// Names are embedded in hand-built JSON (storage.cpp), so restrict them to
// safe characters and length at the door.
static void sanitizeName(const char* in, char* out, size_t outLen) {
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j < outLen - 1; i++) {
        char c = in[i];
        if (isalnum((unsigned char)c) || c==' ' || c=='_' || c=='-' || c=='.' || c=='#')
            out[j++] = c;
    }
    out[j] = 0;
    // trim trailing spaces
    while (j > 0 && out[j-1] == ' ') out[--j] = 0;
}

static void sendRoster(AsyncWebSocketClient* to) {
    File f = LittleFS.open(ROSTER_PATH, "r");
    String data = "{\"shooters\":[],\"stages\":[]}";
    if (f) { data = f.readString(); f.close(); }
    String out = "{\"type\":\"roster\",\"data\":" + data + "}";
    if (to) to->text(out); else s_ws.textAll(out);
}

static void rosterEdit(const char* kind, const char* rawName, bool remove) {
    char name[NAME_MAX];
    sanitizeName(rawName, name, sizeof(name));
    if (!name[0]) return;

    JsonDocument doc;
    File f = LittleFS.open(ROSTER_PATH, "r");
    if (f) { deserializeJson(doc, f); f.close(); }
    const char* key = !strcmp(kind, "stage") ? "stages" : "shooters";
    JsonArray arr = doc[key].is<JsonArray>() ? doc[key].as<JsonArray>()
                                             : doc[key].to<JsonArray>();
    // ensure the other list exists too
    const char* other = !strcmp(key, "stages") ? "shooters" : "stages";
    if (!doc[other].is<JsonArray>()) doc[other].to<JsonArray>();

    // find existing
    int foundIdx = -1; int i = 0;
    for (JsonVariant v : arr) { if (!strcmp(v.as<const char*>(), name)) { foundIdx = i; break; } i++; }

    if (remove) { if (foundIdx >= 0) arr.remove(foundIdx); }
    else if (foundIdx < 0 && arr.size() < ROSTER_MAX) arr.add(name);

    File w = LittleFS.open(ROSTER_PATH, "w");
    if (w) { serializeJson(doc, w); w.close(); }
    sendRoster(nullptr);
}

void pushState(session::State s, uint32_t stringId) {
    JsonDocument doc;
    doc["type"]   = "state";
    doc["state"]  = stateName(s);
    doc["string"] = stringId;
    String out; serializeJson(doc, out);
    s_ws.textAll(out);
}

void pushShot(uint32_t stringId, const session::Shot& shot) {
    JsonDocument doc;
    doc["type"]   = "shot";
    doc["string"] = stringId;
    doc["seq"]    = shot.seq;
    doc["t"]      = shot.t_ms;
    String out; serializeJson(doc, out);
    s_ws.textAll(out);
}

// Squad mode: if enabled, advance the selected shooter to the next name in
// the stored order after every finished run. Manual dropdown changes are
// respected — we advance from whoever actually shot, wherever they sit in
// the order (loose gang days shuffle; the timer follows).
static void squadAdvance(const char* finished) {
    JsonDocument doc;
    File f = LittleFS.open(ROSTER_PATH, "r");
    if (f) { deserializeJson(doc, f); f.close(); }
    if (!(doc["squadOn"] | false)) return;
    JsonArray sq = doc["squad"].as<JsonArray>();
    if (!sq || sq.size() == 0) return;
    int idx = -1, i = 0;
    for (JsonVariant v : sq) {
        if (finished && !strcmp(v.as<const char*>(), finished)) { idx = i; break; }
        i++;
    }
    const char* next = sq[(idx + 1) % (int)sq.size()];
    session::cmdSetShooter(next);
    sendStatus(nullptr);
}

void pushStringEnd(const session::StringResult& r) {
    // Reuse the storage serialization so live-end and replayed history are
    // byte-identical formats for the client.
    JsonDocument doc;
    doc["type"]    = "string_end";
    doc["id"]      = r.id;
    doc["par"]     = r.par_ms;
    doc["shooter"] = r.shooter;
    doc["stage"]   = r.stage;
    doc["drill"]   = r.drill;
    doc["gun"]     = r.gun;
    doc["ts"]      = r.ts;
    doc["dur"]     = r.dur_ms;
    JsonArray hits = doc["hits"].to<JsonArray>();
    for (int i = 0; i < HITS_N; i++) hits.add(r.hits[i]);
    JsonArray shots = doc["shots"].to<JsonArray>();
    for (int i = 0; i < r.shotCount; i++) {
        JsonArray s = shots.add<JsonArray>();
        s.add(r.shots[i].seq);
        s.add(r.shots[i].t_ms);
    }
    String out; serializeJson(doc, out);
    s_ws.textAll(out);
    squadAdvance(r.shooter);
}

// ---------------------------------------------------------------------------
// Inbound commands
// {"cmd":"start"} {"cmd":"stop"}
// {"cmd":"set","par":2000,"preset":1}
// {"cmd":"sync","after":17}          -> replays history strings with id > 17
// {"cmd":"clear"}                    -> wipe history
// {"cmd":"callog","on":true}         -> serial peak logging for calibration
// ---------------------------------------------------------------------------
struct ReplayCtx { AsyncWebSocketClient* client; };

static void replayEmit(const char* jsonLine, void* vctx) {
    auto* ctx = (ReplayCtx*)vctx;
    // Wrap the stored line as a history message.
    String out = "{\"type\":\"history\",\"data\":";
    out += jsonLine;
    out += '}';
    ctx->client->text(out);
}

static String   s_lastCmd = "(none)";
static uint32_t s_lastCmdMs = 0;
static String   s_lastParseErr = "";

static void handleMessage(AsyncWebSocketClient* client, const char* data, size_t len) {
    JsonDocument doc;
    DeserializationError derr = deserializeJson(doc, data, len);
    if (derr != DeserializationError::Ok) {
        s_lastParseErr = String(derr.c_str()) + " (" + String((unsigned)len) + " bytes)";
        Serial.printf("[ws] parse error: %s\n", s_lastParseErr.c_str());
        return;
    }
    const char* cmd = doc["cmd"] | "";
    s_lastCmd = cmd; s_lastCmdMs = millis();
    if (isRoCmd(cmd) && !roOk(doc)) {
        client->text("{\"type\":\"ro_locked\"}");
        return;
    }
    // Private pod: only reads, reactions, and key-carrying owners get through.
    if (!s_hosting) {
        static const char* EXEMPT[] = {"sync","react","ro_auth"};
        bool ex = false;
        for (auto e : EXEMPT) if (!strcmp(cmd, e)) { ex = true; break; }
        if (!ex && !diaryAuthOk(doc)) {
            ownerLockReject(client, "this puck is private — operating it");
            return;
        }
    }

    if (!strcmp(cmd, "start")) session::cmdStart();
    else if (!strcmp(cmd, "stop")) session::cmdStop();
    else if (!strcmp(cmd, "set")) {
        if (doc["par"].is<uint32_t>())  session::cmdSetPar(doc["par"].as<uint32_t>());
        if (doc["preset"].is<int>())    audio::setPreset(doc["preset"].as<int>());
        if (doc["shooter"].is<const char*>()) {
            char n[NAME_MAX]; sanitizeName(doc["shooter"], n, sizeof(n));
            session::cmdSetShooter(n);
        }
        if (doc["stage"].is<const char*>()) {
            char n[NAME_MAX]; sanitizeName(doc["stage"], n, sizeof(n));
            session::cmdSetStage(n);
        }
        if (doc["gun"].is<const char*>()) {
            char n[NAME_MAX]; sanitizeName(doc["gun"], n, sizeof(n));
            session::cmdSetGun(n);
        }
        sendStatus(nullptr);  // broadcast so all viewers stay consistent
    }
    else if (!strcmp(cmd, "roster_add")) {
        if (s_lkRoster && !diaryAuthOk(doc)) { ownerLockReject(client,"roster editing"); return; }
        rosterEdit(doc["kind"] | "shooter", doc["name"] | "", false);
    }
    else if (!strcmp(cmd, "roster_del")) {
        if (s_lkRoster && !diaryAuthOk(doc)) { ownerLockReject(client,"roster editing"); return; }
        rosterEdit(doc["kind"] | "shooter", doc["name"] | "", true);
    }
    else if (!strcmp(cmd, "score")) {
        uint32_t id = doc["id"] | 0;
        uint8_t hits[HITS_N] = {0};
        JsonArray h = doc["hits"].as<JsonArray>();
        for (int i = 0; i < HITS_N && i < (int)h.size(); i++) hits[i] = h[i].as<uint8_t>();
        // Optional tap locations: [[x,y],...] normalized 0..1000, cap 32 pts
        String tloc = "";
        JsonArray tl = doc["tloc"].as<JsonArray>();
        if (tl.size()) {
            int np = 0; tloc = "[";
            for (JsonVariant p : tl) {
                if (np >= 32) break;
                int x = p[0] | 0, y = p[1] | 0;
                if (x < -100 || x > 1100 || y < -100 || y > 1100) continue;
                if (np) tloc += ',';
                tloc += '['; tloc += x; tloc += ','; tloc += y; tloc += ']';
                np++;
            }
            tloc += "]";
            if (np == 0) tloc = "";
        }
        // Target type the taps were placed on (whitelisted)
        String tgt = (const char*)(doc["tgt"] | "");
        if (tgt != "ipsc" && tgt != "ring" && tgt != "plate") tgt = "";
        String updated;
        bool rescoreAuth = s_roPass.length()
            ? (s_roPass == String((const char*)(doc["rokey"] | "")))
            : diaryAuthOk(doc);
        bool ok = storage::updateHits(id, hits, tloc, tgt, rescoreAuth, updated);
        if (!ok) {
            JsonDocument r; r["type"] = "score_locked"; r["id"] = id;
            String out; serializeJson(r, out);
            client->text(out);
            return;
        }
        if (updated.length()) {
            String out = "{\"type\":\"updated\",\"data\":" + updated + "}";
            s_ws.textAll(out);
        }
    }
    else if (!strcmp(cmd, "delete")) {
        if (s_lkDel && !diaryAuthOk(doc)) { ownerLockReject(client,"run deletion"); return; }
        uint32_t id = doc["id"] | 0;
        if (storage::deleteString(id)) {
            JsonDocument r; r["type"] = "deleted"; r["id"] = id;
            String out; serializeJson(r, out);
            s_ws.textAll(out);
        }
    }
    else if (!strcmp(cmd, "testshot")) {
        // Inject a fake detection — lets the whole pipeline (splits, history,
        // scoring, leaderboard) be exercised before the mic hardware exists.
        // Only has an effect while a string is LIVE.
        ShotEvent ev{ esp_timer_get_time(), 0 };
        xQueueSend(audio::shotQueue, &ev, 0);
    }
    else if (!strcmp(cmd, "sync")) {
        uint32_t after = doc["after"] | 0;
        ReplayCtx ctx{ client };
        storage::replay(after, HISTORY_REPLAY_MAX, replayEmit, &ctx);
        sendStatus(client);
    }
    else if (!strcmp(cmd, "clear")) {
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        String ow;
        {
            Preferences p; p.begin("shottimer", true);
            ow = p.getString("owner", "");
            p.end();
        }
        if (ow.length()) storage::archiveOwner(ow.c_str());
        else             storage::clearAll();
        LittleFS.remove("/reacts.json");
        s_ws.textAll("{\"type\":\"cleared\"}");
    }
    else if (!strcmp(cmd, "squad")) {
        // {"cmd":"squad","on":true,"order":["a","b","c"]}  /  {"cmd":"squad","on":false}
        JsonDocument r;
        File f = LittleFS.open(ROSTER_PATH, "r");
        if (f) { deserializeJson(r, f); f.close(); }
        r["squadOn"] = doc["on"] | false;
        r["relay"]   = doc["relay"] | false;
        if (doc["order"].is<JsonArray>()) {
            JsonArray dst = r["squad"].to<JsonArray>();  // to<> clears existing
            for (JsonVariant v : doc["order"].as<JsonArray>()) {
                char n[NAME_MAX]; sanitizeName(v.as<const char*>(), n, sizeof(n));
                if (n[0]) dst.add(n);
            }
        }
        File w = LittleFS.open(ROSTER_PATH, "w");
        if (w) { serializeJson(r, w); w.close(); }
        sendRoster(nullptr);
        // Push line-mode roster into the session (empty disables fan-out)
        {
            char names[12][NAME_MAX]; uint8_t cnt = 0;
            if ((r["squadOn"] | false) && (r["relay"] | false))
                for (JsonVariant v : r["squad"].as<JsonArray>()) {
                    if (cnt >= 12) break;
                    strlcpy(names[cnt++], v.as<const char*>(), NAME_MAX);
                }
            session::cmdSetRelay(names, cnt);
        }
        // Enabling rotation selects the first name so the next run is attributed.
        if ((r["squadOn"] | false) && !(r["relay"] | false)
            && r["squad"].as<JsonArray>().size() > 0) {
            session::cmdSetShooter(r["squad"][0]);
            sendStatus(nullptr);
        }
    }
    else if (!strcmp(cmd, "wifi")) {
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        // {"cmd":"wifi","mode":0|1,"host":"..","apssid":"..","appass":"..",
        //  "stassid":"..","stapass":".."}  — omitted fields keep old values.
        Preferences p;
        p.begin("wifi", false);
        if (doc["mode"].is<int>()) {
            int m = doc["mode"].as<int>();
            if (m < 0 || m > 2) m = 0;   // 0=AP, 1=join, 2=repeater
            p.putUChar("mode", (uint8_t)m);
        }
        if (doc["host"].is<const char*>()) {
            // hostname: lowercase alnum + dash, <= 24 chars
            String h; const char* in = doc["host"];
            for (size_t i = 0; in[i] && h.length() < 24; i++) {
                char c = tolower((unsigned char)in[i]);
                if (isalnum((unsigned char)c) || c == '-') h += c;
            }
            if (h.length()) p.putString("host", h);
        }
        if (doc["apssid"].is<const char*>()) {
            char n[33]; sanitizeName(doc["apssid"], n, sizeof(n));
            if (n[0]) p.putString("apssid", n);
        }
        if (doc["appass"].is<const char*>()) {
            String v = doc["appass"].as<const char*>();
            // WPA2 requires >= 8 chars; anything shorter becomes an open AP
            p.putString("appass", v.length() >= 8 ? v : "");
        }
        if (doc["stassid"].is<const char*>()) {
            String v = doc["stassid"].as<const char*>();
            v.trim();
            if (v.length()) p.putString("stassid", v);
        }
        if (doc["stapass"].is<const char*>()) p.putString("stapass", doc["stapass"].as<const char*>());
        p.end();
        // Read back what actually landed in NVS — diagnosis for credential
        // persistence issues (logs password LENGTH only, never the password).
        {
            Preferences q;
            q.begin("wifi", true);
            Serial.printf("[net] wifi SAVED: mode=%u host='%s' ap='%s' (pass %u ch) sta='%s' (pass %u ch)\n",
                          q.getUChar("mode", 0), q.getString("host", "").c_str(),
                          q.getString("apssid", "").c_str(), q.getString("appass", "").length(),
                          q.getString("stassid", "").c_str(), q.getString("stapass", "").length());
            q.end();
        }
        s_ws.textAll("{\"type\":\"info\",\"msg\":\"WiFi settings saved. Rebooting — reconnect on the new network.\"}");
        s_rebootPending = true;
    }
    else if (!strcmp(cmd, "drillcfg")) {
        // {"cmd":"drillcfg","name":"Bill Drill","beeps":[1000,2000]}  ("" clears)
        char nname[NAME_MAX]; sanitizeName(doc["name"] | "", nname, sizeof(nname));
        uint32_t beeps[MAX_SEQ_BEEPS]; uint8_t nb = 0;
        JsonArray b = doc["beeps"].as<JsonArray>();
        uint32_t prev = 0;
        for (JsonVariant v : b) {
            uint32_t ms = v.as<uint32_t>();
            if (nb >= MAX_SEQ_BEEPS || ms <= prev || ms > 120000) break;
            beeps[nb++] = ms; prev = ms;
        }
        session::cmdSetDrill(nname, beeps, nb);
        sendStatus(nullptr);
    }
    else if (!strcmp(cmd, "diary_add")) {
        if (!diaryAuthOk(doc)) {
            Serial.println("[diary] add REJECTED: wrong/missing password");
            client->text("{\"type\":\"diary_locked\"}"); return;
        }
        // Append-only, hash-chained signed record. Firmware stamps id, time,
        // and the chain; the client supplies the content and signature strokes.
        JsonDocument e;
        e["id"] = storage::nextDiaryId();
        time_t devNow = time(nullptr);
        if (devNow > 1600000000) { e["ts"] = (uint32_t)devNow; e["tsrc"] = "ntp"; }
        else { e["ts"] = doc["ts"] | 0; e["tsrc"] = "phone"; }
        auto cp=[&](const char* k, size_t maxLen){
            String v = (const char*)(doc[k] | "");
            if (v.length() > maxLen) v = v.substring(0, maxLen);
            e[k] = v;
        };
        cp("who",40); cp("where",60); cp("ro",40);
        cp("info",400);
        // Guns: array of {g,c,s} lines — one signed entry covers the whole
        // range day across multiple firearms. Total shots = sum.
        uint32_t totalShots = 0; int gn = 0;
        JsonArray gin  = doc["guns"].as<JsonArray>();
        JsonArray gout = e["guns"].to<JsonArray>();
        for (JsonVariant gv : gin) {
            if (gn++ >= 8) break;
            String g = (const char*)(gv["g"] | ""); if (g.length() > 60) g = g.substring(0, 60);
            String c = (const char*)(gv["c"] | ""); if (c.length() > 24) c = c.substring(0, 24);
            uint32_t sN = gv["s"] | 0;
            JsonObject go = gout.add<JsonObject>();
            go["g"] = g; go["c"] = c; go["s"] = sN;
            totalShots += sN;
        }
        e["shots"] = gn ? totalShots : (uint32_t)(doc["shots"] | 0);
        // signature: array of strokes, each an array of [x,y]; cap total points
        JsonArray sigIn = doc["sig"].as<JsonArray>();
        JsonArray sig = e["sig"].to<JsonArray>();
        int pts = 0;
        for (JsonVariant stroke : sigIn) {
            JsonArray so = sig.add<JsonArray>();
            for (JsonVariant p : stroke.as<JsonArray>()) {
                if (pts++ > 4000) break;
                JsonArray po = so.add<JsonArray>();
                po.add(p[0].as<int>()); po.add(p[1].as<int>());
            }
        }
        // hash chain v2: h = sha256(deviceSecret + prevHash + entry-without-h)
        // The secret makes the chain forgery-proof to anyone but this device.
        Preferences hp; hp.begin("shottimer", false);
        String prev = hp.getString("diaryhash", "genesis");
        e["p"] = prev.substring(0, 16);
        e["v"] = 2;
        String core; serializeJson(e, core);
        String h = diaryHash(diarySecret(), prev, core, true);
        e["h"] = h;
        hp.putString("diaryhash", h);
        hp.end();
        String line; serializeJson(e, line);
        size_t sz = storage::appendDiaryLine(line);
        Serial.printf("[diary] entry #%u saved (%u bytes payload, file %u bytes)\n",
                      (unsigned)(e["id"] | 0), line.length(), (unsigned)sz);
        String out = "{\"type\":\"diary\",\"data\":" + line + "}";
        s_ws.textAll(out);
        if (sz > DIARY_WARN_BYTES)
            s_ws.textAll("{\"type\":\"info\",\"msg\":\"Diary storage is filling up — export the PDF and consider clearing old entries.\"}");
        // Armory: bump lifetime round counts for every matched gun line
        {
            JsonDocument r;
            File f = LittleFS.open(ROSTER_PATH, "r");
            if (f) { deserializeJson(r, f); f.close(); }
            bool changed = false;
            for (JsonVariant line : e["guns"].as<JsonArray>()) {
                const char* gunName = line["g"] | "";
                uint32_t addShots = line["s"] | 0;
                if (!gunName[0] || !addShots) continue;
                for (JsonVariant g : r["guns"].as<JsonArray>()) {
                    if (!strcmp(g["n"] | "", gunName)) {
                        g["t"] = (g["t"] | 0) + addShots;
                        changed = true; break;
                    }
                }
            }
            if (changed) {
                File w = LittleFS.open(ROSTER_PATH, "w");
                if (w) { serializeJson(r, w); w.close(); }
                sendRoster(nullptr);
            }
        }
    }
    else if (!strcmp(cmd, "diary_verify")) {
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        String secret = diarySecret(), prev = "genesis";
        uint32_t count = 0, badId = 0, tombs = 0, retracted = 0; bool ok = true;
        // pass 1: collect retraction targets so counts speak human
        uint32_t delIds[64]; int delN = 0;
        File f = LittleFS.open(DIARY_PATH, "r");
        if (f) {
            while (f.available() && delN < 64) {
                String line = f.readStringUntil('\n');
                int di = line.indexOf("\"del\":");
                if (di >= 0) delIds[delN++] = (uint32_t)line.substring(di + 6).toInt();
            }
            f.close();
        }
        f = LittleFS.open(DIARY_PATH, "r");
        if (f) {
            while (f.available()) {
                String line = f.readStringUntil('\n'); line.trim();
                if (!line.length()) continue;
                uint32_t id = 0;
                if (!diaryVerifyLine(secret, prev, line, &id)) { ok = false; badId = id; break; }
                count++;
                if (line.indexOf("\"del\":") >= 0) tombs++;
                else for (int i = 0; i < delN; i++)
                    if (delIds[i] == id) { retracted++; break; }
            }
            f.close();
        }
        JsonDocument r; r["type"] = "diary_verify";
        r["ok"] = ok; r["count"] = count; r["head"] = prev;
        r["visible"] = count - tombs - retracted; r["retracted"] = retracted;
        if (!ok) r["badId"] = badId;
        String out; serializeJson(r, out);
        client->text(out);
    }
    else if (!strcmp(cmd, "diary_import")) {
        // Verified restore, chunked: {seq:0.., entries:[...], done:bool}
        // Only onto an EMPTY diary; every line must re-derive under this
        // device's secret and link cleanly, or the whole import is rejected.
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        static String impPrev; static uint32_t impCount, impMaxId; static bool impActive;
        auto fail=[&](const char* why){
            LittleFS.remove("/diary.tmp"); impActive = false;
            JsonDocument r; r["type"]="diary_verify"; r["ok"]=false;
            r["reason"]=why; r["count"]=impCount;
            String out; serializeJson(r,out); client->text(out);
        };
        uint32_t seq = doc["seq"] | 0;
        if (seq == 0) {
            File d = LittleFS.open(DIARY_PATH, "r");
            bool empty = !d || d.size() == 0;
            if (d) d.close();
            if (!empty) { fail("diary not empty - restore is for a fresh device"); return; }
            LittleFS.remove("/diary.tmp");
            // Seed from the first entry's own link: a chain that began after
            // an earlier wipe starts from that era's head, not genesis. The
            // HMAC still proves every entry is this device's unmodified
            // writing and the segment is contiguous — which is the promise.
            impPrev = "genesis";
            JsonArray ents = doc["entries"].as<JsonArray>();
            if (ents.size()) {
                const char* p0 = ents[0]["p"] | "genesis";
                impPrev = p0;
            }
            impCount = 0; impMaxId = 0; impActive = true;
        }
        if (!impActive) { fail("import not started"); return; }
        String secret = diarySecret();
        File t = LittleFS.open("/diary.tmp", "a");
        for (JsonVariant ev : doc["entries"].as<JsonArray>()) {
            String line; serializeJson(ev, line);
            uint32_t id = 0;
            if (!diaryVerifyLine(secret, impPrev, line, &id)) {
                t.close(); fail("hash mismatch - entry altered or from another device"); return;
            }
            t.println(line);
            impCount++; if (id > impMaxId) impMaxId = id;
        }
        t.close();
        if (doc["done"] | false) {
            LittleFS.remove(DIARY_PATH);
            LittleFS.rename("/diary.tmp", DIARY_PATH);
            Preferences p; p.begin("shottimer", false);
            p.putString("diaryhash", impPrev);
            if (p.getUInt("diaryid", 0) < impMaxId) p.putUInt("diaryid", impMaxId);
            p.end();
            impActive = false;
            JsonDocument r; r["type"]="diary_verify"; r["ok"]=true;
            r["count"]=impCount; r["head"]=impPrev; r["restored"]=true;
            String out; serializeJson(r,out); client->text(out);
        }
    }
    else if (!strcmp(cmd, "diary_sync")) {
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        client->text("{\"type\":\"diary_auth\",\"ok\":true}");
        uint32_t after = doc["after"] | 0;
        ReplayCtx ctx{ client };
        storage::replayFile(DIARY_PATH, after, 200,
            [](const char* line, void* vctx){
                auto* c = (ReplayCtx*)vctx;
                String out = "{\"type\":\"diary\",\"data\":";
                out += line; out += '}';
                c->client->text(out);
            }, &ctx);
    }
    else if (!strcmp(cmd, "diary_clear")) {
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        storage::clearDiary();
        s_ws.textAll("{\"type\":\"diary_cleared\"}");
    }
    else if (!strcmp(cmd, "diary_del")) {
        // Tombstone, not removal: an append-only chain must never lose a
        // link. "Deleting" appends a chained retraction entry; the UI hides
        // the target. Even deletions stay auditable — and every backup of
        // the diary remains verifiable forever.
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        uint32_t target = doc["id"] | 0;
        if (!target) return;
        JsonDocument e;
        e["id"] = storage::nextDiaryId();
        time_t devNow = time(nullptr);
        if (devNow > 1600000000) { e["ts"] = (uint32_t)devNow; e["tsrc"] = "ntp"; }
        else { e["ts"] = doc["ts"] | 0; e["tsrc"] = "phone"; }
        e["del"] = target;
        Preferences hp; hp.begin("shottimer", false);
        String prev = hp.getString("diaryhash", "genesis");
        e["p"] = prev.substring(0, 16);
        e["v"] = 2;
        String core; serializeJson(e, core);
        String hh = diaryHash(diarySecret(), prev, core, true);
        e["h"] = hh;
        hp.putString("diaryhash", hh);
        hp.end();
        String line; serializeJson(e, line);
        storage::appendDiaryLine(line);
        String out = "{\"type\":\"diary\",\"data\":" + line + "}";
        s_ws.textAll(out);
    }
    else if (!strcmp(cmd, "diary_pass")) {
        // {"cmd":"diary_pass","old":"..","new":".."} — new "" removes the lock
        Preferences p; p.begin("shottimer", false);
        String cur = p.getString("diarypass", "");
        if (cur.length() && cur != String((const char*)(doc["old"] | ""))) {
            p.end();
            client->text("{\"type\":\"diary_locked\"}");
        } else {
            String nv = (const char*)(doc["new"] | "");
            if (nv.length() > 32) nv = nv.substring(0, 32);
            p.putString("diarypass", nv);
            p.end();
            sendStatus(nullptr);
            client->text("{\"type\":\"info\",\"msg\":\"Diary password updated.\"}");
        }
    }
    else if (!strcmp(cmd, "drill_add")) {
        if (s_lkDrill && !diaryAuthOk(doc)) { ownerLockReject(client,"drill editing"); return; }
        // {"cmd":"drill_add","name":"..","desc":"..","rounds":6,"par":3000,"beeps":[1000,2000]}
        // Stored on-device in roster.json so drills survive reloads and sync
        // to every phone. Same name replaces (edit-by-resave).
        char nm[NAME_MAX]; sanitizeName(doc["name"] | "", nm, sizeof(nm));
        if (nm[0]) {
            String desc = (const char*)(doc["desc"] | "");
            if (desc.length() > 60) desc = desc.substring(0, 60);
            uint32_t rounds = doc["rounds"] | 0; if (rounds > 99) rounds = 99;
            uint32_t par    = doc["par"]    | 0; if (par > 600000) par = 600000;
            uint32_t beeps[MAX_SEQ_BEEPS]; uint8_t nb = 0; uint32_t prevB = 0;
            for (JsonVariant v : doc["beeps"].as<JsonArray>()) {
                uint32_t ms = v.as<uint32_t>();
                if (nb >= MAX_SEQ_BEEPS || ms <= prevB || ms > 120000) break;
                beeps[nb++] = ms; prevB = ms;
            }
            JsonDocument r;
            File f = LittleFS.open(ROSTER_PATH, "r");
            if (f) { deserializeJson(r, f); f.close(); }
            JsonArray ds = r["drills"].is<JsonArray>() ? r["drills"].as<JsonArray>()
                                                       : r["drills"].to<JsonArray>();
            int i = 0;                                  // replace same-named
            for (JsonVariant d : ds) {
                if (!strcmp(d["n"] | "", nm)) { ds.remove(i); break; }
                i++;
            }
            if (ds.size() < 24) {
                JsonObject d = ds.add<JsonObject>();
                d["n"] = nm; d["d"] = desc; d["r"] = rounds; d["p"] = par;
                JsonArray b = d["b"].to<JsonArray>();
                for (uint8_t k = 0; k < nb; k++) b.add(beeps[k]);
            }
            File w = LittleFS.open(ROSTER_PATH, "w");
            if (w) { serializeJson(r, w); w.close(); }
            sendRoster(nullptr);
        }
    }
    else if (!strcmp(cmd, "drill_del")) {
        if (s_lkDrill && !diaryAuthOk(doc)) { ownerLockReject(client,"drill editing"); return; }
        JsonDocument r;
        File f = LittleFS.open(ROSTER_PATH, "r");
        if (f) { deserializeJson(r, f); f.close(); }
        JsonArray ds = r["drills"].as<JsonArray>();
        int i = 0;
        for (JsonVariant d : ds) {
            if (!strcmp(d["n"] | "", doc["name"] | "")) { ds.remove(i); break; }
            i++;
        }
        File w = LittleFS.open(ROSTER_PATH, "w");
        if (w) { serializeJson(r, w); w.close(); }
        sendRoster(nullptr);
    }
    else if (!strcmp(cmd, "roster_import")) {
        // Device JSON restore: shooters, stages, guns (incl lifetime counts +
        // share flags), guests. MERGES by name/id — idempotent, and lifetime
        // counts take the larger value so a stale backup can't shrink truth.
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        JsonDocument r;
        File f = LittleFS.open(ROSTER_PATH, "r");
        if (f) { deserializeJson(r, f); f.close(); }
        auto mergeNames=[&](const char* key){
            JsonArray dst = r[key].is<JsonArray>() ? r[key].as<JsonArray>() : r[key].to<JsonArray>();
            for (JsonVariant v : doc[key].as<JsonArray>()) {
                const char* nm = v.as<const char*>(); if (!nm || !*nm) continue;
                bool have=false;
                for (JsonVariant x : dst) if (!strcmp(x.as<const char*>(), nm)) { have=true; break; }
                if (!have && dst.size() < 24) dst.add(nm);
            }
        };
        mergeNames("shooters"); mergeNames("stages");
        {
            JsonArray dst = r["guns"].is<JsonArray>() ? r["guns"].as<JsonArray>() : r["guns"].to<JsonArray>();
            for (JsonVariant v : doc["guns"].as<JsonArray>()) {
                String nm = (const char*)(v["n"] | ""); if (!nm.length()) continue;
                if (nm.length() > 60) nm = nm.substring(0, 60);
                JsonVariant hit;
                for (JsonVariant x : dst) if (nm == (const char*)(x["n"] | "")) { hit = x; break; }
                if (hit.isNull()) {
                    if (dst.size() >= 12) continue;
                    JsonObject g = dst.add<JsonObject>();
                    g["n"] = nm;
                    String cl = (const char*)(v["c"] | ""); if (cl.length() > 24) cl = cl.substring(0, 24);
                    g["c"] = cl;
                    g["t"] = (uint32_t)(v["t"] | 0);
                    if (v["s"].is<bool>()) g["s"] = (bool)v["s"];
                } else {
                    uint32_t t = v["t"] | 0;
                    if (t > (uint32_t)(hit["t"] | 0)) hit["t"] = t;   // never shrink
                    if (v["s"].is<bool>()) hit["s"] = (bool)v["s"];
                }
            }
        }
        {
            JsonArray dst = r["guests"].is<JsonArray>() ? r["guests"].as<JsonArray>() : r["guests"].to<JsonArray>();
            for (JsonVariant v : doc["guests"].as<JsonArray>()) {
                const char* id = v["id"] | ""; if (!*id) continue;
                bool have=false;
                for (JsonVariant x : dst) if (!strcmp(x["id"] | "", id)) { have=true; break; }
                if (!have && dst.size() < 16) dst.add(v);
            }
        }
        File w = LittleFS.open(ROSTER_PATH, "w");
        if (w) { serializeJson(r, w); w.close(); }
        sendRoster(nullptr);
        JsonDocument rep; rep["type"]="info"; rep["msg"]="Device data merged.";
        String out; serializeJson(rep,out); client->text(out);
    }
    else if (!strcmp(cmd, "gun_add")) {
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        // {"cmd":"gun_add","name":"CZ Shadow 2","cal":"9x19"}
        char nm[41] = {0}, cl[25] = {0};
        strlcpy(nm, doc["name"] | "", sizeof(nm));
        strlcpy(cl, doc["cal"] | "", sizeof(cl));
        if (nm[0]) {
            JsonDocument r;
            File f = LittleFS.open(ROSTER_PATH, "r");
            if (f) { deserializeJson(r, f); f.close(); }
            JsonArray guns = r["guns"].is<JsonArray>() ? r["guns"].as<JsonArray>()
                                                       : r["guns"].to<JsonArray>();
            bool exists = false;
            for (JsonVariant g : guns)
                if (!strcmp(g["n"] | "", nm)) { g["c"] = cl; exists = true; break; }
            if (!exists && guns.size() < 32) {
                JsonObject g = guns.add<JsonObject>();
                g["n"] = nm; g["c"] = cl; g["t"] = 0;
            }
            File w = LittleFS.open(ROSTER_PATH, "w");
            if (w) { serializeJson(r, w); w.close(); }
            sendRoster(nullptr);
        }
    }
    else if (!strcmp(cmd, "gun_del")) {
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        JsonDocument r;
        File f = LittleFS.open(ROSTER_PATH, "r");
        if (f) { deserializeJson(r, f); f.close(); }
        JsonArray guns = r["guns"].as<JsonArray>();
        int i = 0;
        for (JsonVariant g : guns) {
            if (!strcmp(g["n"] | "", doc["name"] | "")) { guns.remove(i); break; }
            i++;
        }
        File w = LittleFS.open(ROSTER_PATH, "w");
        if (w) { serializeJson(r, w); w.close(); }
        sendRoster(nullptr);
    }
    else if (!strcmp(cmd, "share_sync")) {
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        const char* k = doc["k"] | ""; bool on = doc["on"] | false;
        if      (!strcmp(k,"profile")) s_shareP = on;   // all RAM-only:
        else if (!strcmp(k,"runs"))    s_shareR = on;   // reset OFF at boot,
        else if (!strcmp(k,"drills"))  s_shareD = on;   // consent per session
        sendStatus(nullptr);
    }
    else if (!strcmp(cmd, "gun_share")) {
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        JsonDocument r;
        File f = LittleFS.open(ROSTER_PATH, "r");
        if (f) { deserializeJson(r, f); f.close(); }
        for (JsonVariant g : r["guns"].as<JsonArray>())
            if (!strcmp(g["n"] | "", doc["name"] | "")) { g["s"] = (bool)(doc["on"] | true); break; }
        File w = LittleFS.open(ROSTER_PATH, "w");
        if (w) { serializeJson(r, w); w.close(); }
        sendRoster(nullptr);
    }
    else if (!strcmp(cmd, "drill_share")) {
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        JsonDocument r;
        File f = LittleFS.open(ROSTER_PATH, "r");
        if (f) { deserializeJson(r, f); f.close(); }
        for (JsonVariant d : r["drills"].as<JsonArray>())
            if (!strcmp(d["n"] | "", doc["name"] | "")) { d["s"] = (bool)(doc["on"] | true); break; }
        File w = LittleFS.open(ROSTER_PATH, "w");
        if (w) { serializeJson(r, w); w.close(); }
        sendRoster(nullptr);
    }
    else if (!strcmp(cmd, "invite_get")) {
        // Match-invite credentials (the JOINED network's SSID/pass + this
        // puck's address on it). Deliberately: owner-key gated on EVERY
        // request, replied only to the asking client, never broadcast —
        // spectators and keyless phones can never receive these.
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        JsonDocument r; r["type"] = "invite";
        Preferences p; p.begin("wifi", true);
        String ss = p.getString("stassid", "");
        String sp = p.getString("stapass", "");
        p.end();
        bool joined = ss.length() && WiFi.status() == WL_CONNECTED;
        if (!joined) { r["off"] = true; }
        else {
            r["ssid"] = ss; r["pass"] = sp;
            r["ip"] = WiFi.localIP().toString();
        }
        String out; serializeJson(r, out);
        client->text(out);
    }
    else if (!strcmp(cmd, "factory_reset")) {
        // Back to out-of-box: clears BOTH NVS namespaces (owner, passwords,
        // nickname, locks, calibration — and the diary signing key, so diary
        // backups made before this can never verify-restore again) plus every
        // data file. The UI (/www) survives; the next client meets onboarding.
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        {
            Preferences p;
            p.begin("shottimer", false); p.clear(); p.end();
            p.begin("wifi", false);      p.clear(); p.end();
        }
        LittleFS.remove(LOG_PATH);
        LittleFS.remove(DIARY_PATH);
        LittleFS.remove("/roster.json");
        LittleFS.remove("/reacts.json");
        Serial.println("[factory] wiped - rebooting to onboarding");
        s_rebootPending = true;
    }
    else if (!strcmp(cmd, "host_mode")) {
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        s_hosting = doc["on"] | true;   // RAM-only — see declaration
        sendStatus(nullptr);
    }
    else if (!strcmp(cmd, "set_lock")) {
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        const char* k = doc["k"] | ""; bool on = doc["on"] | false;
        const char* key = nullptr;
        if      (!strcmp(k,"drill"))  { s_lkDrill=on;  key="lkdrill"; }
        else if (!strcmp(k,"roster")) { s_lkRoster=on; key="lkroster"; }
        else if (!strcmp(k,"cal"))    { s_lkCal=on;    key="lkcal"; }
        else if (!strcmp(k,"del"))    { s_lkDel=on;    key="lkdel"; }
        if (key) {
            Preferences p; p.begin("shottimer", false);
            p.putBool(key, on); p.end();
            sendStatus(nullptr);
        }
    }
    else if (!strcmp(cmd, "set_nick")) {
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        char nm[NAME_MAX]; sanitizeName(doc["name"] | "", nm, sizeof(nm));
        Preferences p; p.begin("shottimer", false);
        p.putString("nick", nm);
        if (!doc["on"].isNull()) p.putBool("nickon", (bool)doc["on"]);
        p.end();
        sendStatus(nullptr);
    }
    else if (!strcmp(cmd, "set_owner")) {
        if (!diaryAuthOk(doc)) { client->text("{\"type\":\"diary_locked\"}"); return; }
        char nm[NAME_MAX]; sanitizeName(doc["name"] | "", nm, sizeof(nm));
        Preferences p; p.begin("shottimer", false);
        p.putString("owner", nm);
        p.end();
        if (nm[0]) {
            rosterEdit("shooter", nm, false);            // owner is always on the roster
            if (!session::getShooter()[0]) session::cmdSetShooter(nm);
        }
        sendStatus(nullptr);
    }
    else if (!strcmp(cmd, "guest_add")) {
        // {"cmd":"guest_add","id":"95af18","owner":"Anna","guns":[{"n":"..","c":".."}]}
        char id[8] = {0}; int ii = 0;
        for (const char* p = doc["id"] | ""; *p && ii < 7; p++)
            if (isalnum((unsigned char)*p)) id[ii++] = tolower(*p);
        char owner[NAME_MAX]; sanitizeName(doc["owner"] | "", owner, sizeof(owner));
        if (id[0] && owner[0]) {
            JsonDocument r;
            File f = LittleFS.open(ROSTER_PATH, "r");
            if (f) { deserializeJson(r, f); f.close(); }
            JsonArray gs = r["guests"].is<JsonArray>() ? r["guests"].as<JsonArray>()
                                                       : r["guests"].to<JsonArray>();
            int di = 0;                                   // replace same device id
            for (JsonVariant g : gs) {
                if (!strcmp(g["id"] | "", id)) { gs.remove(di); break; }
                di++;
            }
            // display-name collision with a different device → disambiguate
            String disp = owner;
            for (JsonVariant g : gs)
                if (disp == (const char*)(g["owner"] | "")) { disp += "·"; disp += id; break; }
            JsonObject go = gs.add<JsonObject>();
            go["id"] = id; go["owner"] = disp;
            JsonArray ggo = go["guns"].to<JsonArray>();
            int gn = 0;
            for (JsonVariant gv : doc["guns"].as<JsonArray>()) {
                if (gn++ >= 8) break;
                String g = (const char*)(gv["n"] | ""); if (g.length() > 60) g = g.substring(0, 60);
                String c = (const char*)(gv["c"] | ""); if (c.length() > 24) c = c.substring(0, 24);
                if (!g.length()) continue;
                JsonObject o = ggo.add<JsonObject>(); o["n"] = g; o["c"] = c;
            }
            // ensure the shooter list carries the display name
            JsonArray sh = r["shooters"].is<JsonArray>() ? r["shooters"].as<JsonArray>()
                                                         : r["shooters"].to<JsonArray>();
            bool have = false;
            for (JsonVariant v : sh) if (disp == (const char*)v.as<const char*>()) { have = true; break; }
            if (!have) sh.add(disp);
            File w = LittleFS.open(ROSTER_PATH, "w");
            if (w) { serializeJson(r, w); w.close(); }
            sendRoster(nullptr);
        }
    }
    else if (!strcmp(cmd, "guest_del")) {
        JsonDocument r;
        File f = LittleFS.open(ROSTER_PATH, "r");
        if (f) { deserializeJson(r, f); f.close(); }
        JsonArray gs = r["guests"].as<JsonArray>();
        int di = 0;
        for (JsonVariant g : gs) {
            if (!strcmp(g["id"] | "", doc["id"] | "")) { gs.remove(di); break; }
            di++;
        }
        File w = LittleFS.open(ROSTER_PATH, "w");
        if (w) { serializeJson(r, w); w.close(); }
        sendRoster(nullptr);
    }
    else if (!strcmp(cmd, "run_import")) {
        // {"cmd":"run_import","src":"95af18","srcName":"Anna's timer","runs":[...]}
        // Foreign runs come home: new local ids, provenance kept, dupes skipped.
        char src[8] = {0}; int si = 0;
        for (const char* p = doc["src"] | ""; *p && si < 7; p++)
            if (isalnum((unsigned char)*p)) src[si++] = tolower(*p);
        String srcName = (const char*)(doc["srcName"] | "");
        if (srcName.length() > 24) srcName = srcName.substring(0, 24);
        int imported = 0, skipped = 0;
        for (JsonVariant rv : doc["runs"].as<JsonArray>()) {
            uint32_t srcid = rv["id"] | 0;
            char key[40];
            snprintf(key, sizeof(key), "\"src\":\"%s\",\"srcid\":%lu,", src, (unsigned long)srcid);
            if (src[0] && srcid && storage::hasSubstr(key)) { skipped++; continue; }
            JsonDocument out;
            out["id"]      = storage::nextStringId();
            out["src"]     = src;
            out["srcid"]   = srcid;
            out["srcName"] = srcName;
            for (const char* k : {"par","preset","stage","drill","gun","hits",
                                  "shots","ts","dur","tloc","tgt","arc"})
                if (!rv[k].isNull()) out[k] = rv[k];
            char nm[NAME_MAX]; sanitizeName(rv["shooter"] | "", nm, sizeof(nm));
            out["shooter"] = nm;
            String line; serializeJson(out, line);
            if (line.length() > 4000) { skipped++; continue; }
            storage::appendRaw(line);
            JsonDocument msg; msg["type"] = "history"; msg["data"] = out;
            String ms; serializeJson(msg, ms);
            s_ws.textAll(ms);
            imported++;
        }
        JsonDocument r; r["type"] = "info";
        r["msg"] = String("Imported ") + imported + " run(s)"
                 + (skipped ? String(", skipped ") + skipped + " duplicate(s)." : ".");
        String out2; serializeJson(r, out2);
        client->text(out2);
    }
    else if (!strcmp(cmd, "ro_auth")) {
        bool ok = !s_roPass.length() || s_roPass == String((const char*)(doc["rokey"] | ""));
        client->text(ok ? "{\"type\":\"ro_auth\",\"ok\":true}"
                        : "{\"type\":\"ro_auth\",\"ok\":false}");
    }
    else if (!strcmp(cmd, "ro_pass")) {
        // {"cmd":"ro_pass","old":"..","new":".."} — "" clears (and ends comp mode)
        if (s_roPass.length() && s_roPass != String((const char*)(doc["old"] | ""))) {
            client->text("{\"type\":\"ro_locked\"}");
        } else {
            String nv = (const char*)(doc["new"] | "");
            if (nv.length() > 32) nv = nv.substring(0, 32);
            s_roPass = nv;
            if (!nv.length()) s_compMode = false;
            Preferences p; p.begin("shottimer", false);
            p.putString("ropass", s_roPass);
            p.putBool("comp", s_compMode);
            p.end();
            sendStatus(nullptr);
            client->text("{\"type\":\"info\",\"msg\":\"RO password updated.\"}");
        }
    }
    else if (!strcmp(cmd, "compmode")) {
        // {"cmd":"compmode","on":true,"ro":".."} — needs the RO key both ways
        if (!s_roPass.length()) {
            client->text("{\"type\":\"info\",\"msg\":\"Set an RO password first — competition mode needs a staff key.\"}");
        } else if (s_roPass != String((const char*)(doc["rokey"] | ""))) {
            client->text("{\"type\":\"ro_locked\"}");
        } else {
            s_compMode = doc["on"] | false;
            Preferences p; p.begin("shottimer", false);
            p.putBool("comp", s_compMode);
            p.end();
            sendStatus(nullptr);
        }
    }
    else if (!strcmp(cmd, "react")) {
        // {"cmd":"react","id":17,"cid":"a1b2c3","e":"🔥"}  (e:"" removes)
        uint32_t id = doc["id"] | 0;
        const char* cidIn = doc["cid"] | "";
        const char* eIn   = doc["e"]   | "";
        char cid[17] = {0}; int ci = 0;
        for (const char* p = cidIn; *p && ci < 16; p++)
            if (isalnum((unsigned char)*p)) cid[ci++] = *p;
        if (!id || !cid[0] || strlen(eIn) > 8) return;
        JsonDocument all;
        File f = LittleFS.open("/reacts.json", "r");
        if (f) { deserializeJson(all, f); f.close(); }
        char key[12]; snprintf(key, sizeof(key), "%lu", (unsigned long)id);
        if (eIn[0]) all[key][cid] = eIn;
        else { all[key].remove(cid); if (all[key].size() == 0) all.remove(key); }
        File w = LittleFS.open("/reacts.json", "w");
        if (w) { serializeJson(all, w); w.close(); }
        JsonDocument r; r["type"] = "reacts"; r["id"] = id;
        if (!all[key].isNull()) r["data"] = all[key];
        String out; serializeJson(r, out);
        s_ws.textAll(out);
    }
    else if (!strcmp(cmd, "calmon")) s_calMon = doc["on"] | false;
    else if (!strcmp(cmd, "preset_add")) {
        if (s_lkCal && !diaryAuthOk(doc)) { ownerLockReject(client,"calibration"); return; }
        // {"cmd":"preset_add","name":"My range","base":0} → clones base's
        // current effective floor/lockout into a free custom slot.
        char nm[20]; sanitizeName(doc["name"] | "", nm, sizeof(nm));
        uint8_t base = doc["base"] | 0; if (base > 3) base = 0;
        if (nm[0]) {
            int slot = -1;
            char en[20]; uint8_t eb; int32_t ef; uint32_t el;
            for (int s = 0; s < 4; s++)                       // same name → reuse
                if (audio::customGet(s, en, sizeof(en), eb, ef, el) && !strcmp(en, nm)) { slot = s; break; }
            if (slot < 0) for (int s = 0; s < 4; s++)         // else first free
                if (!audio::customGet(s, en, sizeof(en), eb, ef, el)) { slot = s; break; }
            if (slot >= 0) {
                int32_t f = audio::effectiveFloor(base);
                uint32_t l = audio::effectiveLockout(base);
                audio::setCustom(slot, nm, base, f, l, true);
                Preferences pr; pr.begin("cal", false);
                char kn[5]={'c',(char)('0'+slot),'n',0}, kb[5]={'c',(char)('0'+slot),'b',0},
                     kf[5]={'c',(char)('0'+slot),'f',0}, kl[5]={'c',(char)('0'+slot),'l',0},
                     ku[5]={'c',(char)('0'+slot),'u',0};
                pr.putBool(ku,true); pr.putString(kn,nm); pr.putUChar(kb,base);
                pr.putInt(kf,f); pr.putUInt(kl,l); pr.end();
                audio::setPreset(slot + 4);
                sendStatus(nullptr);
            } else {
                client->text("{\"type\":\"info\",\"msg\":\"All 4 custom preset slots are in use — delete one first.\"}");
            }
        }
    }
    else if (!strcmp(cmd, "preset_del")) {
        if (s_lkCal && !diaryAuthOk(doc)) { ownerLockReject(client,"calibration"); return; }
        int idx = doc["preset"] | -1;
        if (idx >= 4 && idx < 8) {
            int slot = idx - 4;
            audio::setCustom(slot, "", 0, 0, 0, false);
            Preferences pr; pr.begin("cal", false);
            char ku[5]={'c',(char)('0'+slot),'u',0};
            pr.putBool(ku, false); pr.end();
            sendStatus(nullptr);
        }
    }
    else if (!strcmp(cmd, "clear_tloc")) {
        storage::stripAllTloc();
        s_ws.textAll("{\"type\":\"tloc_cleared\"}");
    }
    else if (!strcmp(cmd, "calset")) {
        if (s_lkCal && !diaryAuthOk(doc)) { ownerLockReject(client,"calibration"); return; }
        // {"cmd":"calset","preset":i,"floor":N,"lockout":ms}  (0,0 = defaults for 0-3)
        int p = doc["preset"] | -1;
        if (p >= 4 && p < 8) {
            char en[20]; uint8_t eb; int32_t ef; uint32_t el;
            if (audio::customGet(p-4, en, sizeof(en), eb, ef, el)) {
                int32_t  f = doc["floor"]   | 0; if (f <= 0) f = ef;
                uint32_t l = doc["lockout"] | 0; if (!l || l > 2000) l = el;
                audio::setCustom(p-4, en, eb, f, l, true);
                Preferences pr; pr.begin("cal", false);
                char kf[5]={'c',(char)('0'+(p-4)),'f',0}, kl[5]={'c',(char)('0'+(p-4)),'l',0};
                pr.putInt(kf,f); pr.putUInt(kl,l); pr.end();
            }
        }
        else if (p >= 0 && p < 4) {
            int32_t  f = doc["floor"]   | 0;
            uint32_t l = doc["lockout"] | 0;
            if (f < 0) f = 0;
            if (l > 2000) l = 2000;
            audio::setOverride(p, f, l);
            Preferences pr; pr.begin("cal", false);
            char kf[4] = {'f', (char)('0'+p), 0};
            char kl[4] = {'l', (char)('0'+p), 0};
            pr.putInt(kf, f); pr.putUInt(kl, l);
            pr.end();
            Serial.printf("[cal] preset %d override: floor=%ld lockout=%lu\n",
                          p, (long)f, (unsigned long)l);
        }
    }
    else if (!strcmp(cmd, "callog")) audio::setPeakLogging(doc["on"] | false);
}

// Incoming WS messages can be fragmented into ~1.4 KB packets; anything large
// (diary entries with signature strokes) arrives in pieces. Reassemble per
// client before parsing — without this, big messages are silently dropped.
struct WsBuf { uint32_t cid = 0; String buf; };
static WsBuf s_wsBufs[AP_MAX_CLIENTS + 2];

static String& wsBufFor(uint32_t cid) {
    for (auto& s : s_wsBufs) if (s.cid == cid) return s.buf;
    for (auto& s : s_wsBufs) if (s.cid == 0)  { s.cid = cid; s.buf = ""; return s.buf; }
    s_wsBufs[0].cid = cid; s_wsBufs[0].buf = "";   // evict oldest slot
    return s_wsBufs[0].buf;
}

static void onWsEvent(AsyncWebSocket*, AsyncWebSocketClient* client,
                      AwsEventType type, void* arg, uint8_t* data, size_t len) {
    if (type == WS_EVT_CONNECT) {
        Serial.printf("[ws] client %u connected\n", client->id());
        sendRoster(client);   // roster first so status' shooter/stage can be applied
        sendStatus(client);
        File rf = LittleFS.open("/reacts.json", "r");
        if (rf) {
            String data = rf.readString(); rf.close();
            if (data.length() > 2)
                client->text("{\"type\":\"reacts_all\",\"data\":" + data + "}");
        }
    } else if (type == WS_EVT_DISCONNECT) {
        for (auto& s : s_wsBufs) if (s.cid == client->id()) { s.cid = 0; s.buf = ""; }
    } else if (type == WS_EVT_DATA) {
        auto* info = (AwsFrameInfo*)arg;
        if (info->message_opcode != WS_TEXT && info->opcode != WS_TEXT) return;
        String& b = wsBufFor(client->id());
        if (info->index == 0 && b.length() > 65536) b = "";   // safety cap
        if (info->index == 0 && info->num == 0) b = "";        // new message
        b.concat((const char*)data, len);
        if (info->final && info->index + len == info->len) {
            handleMessage(client, b.c_str(), b.length());
            b = "";
        }
    }
}

// ---------------------------------------------------------------------------
void begin() {
    loadWifiCfg();

    // Anti-bootloop insurance: if the previous boot died in a panic or
    // watchdog, run this boot as a plain own-network AP regardless of the
    // stored mode. The stored settings are NOT changed — a clean power
    // cycle returns to normal — but the UI is always reachable to fix
    // whatever caused the crash.
    esp_reset_reason_t rr = esp_reset_reason();
    if (rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT) {
        Serial.printf("[net] previous boot crashed (reset reason %d) — SAFE MODE: own AP only this boot\n", rr);
        s_cfg.mode = 0;
    }

    // Hostname MUST be set before WiFi.mode() on this core, or the interface
    // keeps its default "esp32-XXXXXX" name in the hotspot's device list.
    WiFi.persistent(false);
    WiFi.setHostname(s_cfg.host.c_str());

    const bool wantSta = s_cfg.mode >= 1 && s_cfg.staSsid.length() > 0;
    const bool wantApCfg = s_cfg.mode != 1;   // modes 0 and 2 run our own AP

    // --- Bring up station link (join hotspot / existing WiFi) if configured ---
    s_staMode = false;
    if (wantSta) {
        WiFi.mode(s_cfg.mode == 2 ? WIFI_AP_STA : WIFI_STA);
        // Belt-and-suspenders: also set the hostname directly on the netif.
        esp_netif_t* staIf = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (staIf) esp_netif_set_hostname(staIf, s_cfg.host.c_str());
        WiFi.begin(s_cfg.staSsid.c_str(), s_cfg.staPass.c_str());
        Serial.printf("[net] joining '%s' ...\n", s_cfg.staSsid.c_str());
        uint32_t t0 = millis();
        while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) delay(250);
        s_staMode = WiFi.status() == WL_CONNECTED;
        if (!s_staMode) {
            Serial.println("[net] join FAILED -> running own AP so the timer stays reachable");
            WiFi.disconnect(true);
        }
    }

    // --- Own AP: modes 0 and 2, and the fallback when joining failed ---
    const bool runAp = wantApCfg || !s_staMode;
    if (runAp) {
        if (!wantSta) { WiFi.mode(WIFI_AP); delay(100); }
        else if (!s_staMode) WiFi.mode(WIFI_AP);   // mode 1 fallback
        // Note: in AP+STA the AP is forced onto the station's channel — normal.
        WiFi.softAP(s_cfg.apSsid.c_str(),
                    s_cfg.apPass.length() >= 8 ? s_cfg.apPass.c_str() : nullptr,
                    1, 0, AP_MAX_CLIENTS);
    }
    // Reduce TX power (default 19.5 dBm) to soften current spikes — helps
    // brownout-prone USB supplies enormously. Raise toward WIFI_POWER_19_5dBm
    // once the bulk capacitor is installed if you need more reach.
    WiFi.setTxPower(WIFI_POWER_11dBm);
    // Modem power-save is ON by default and makes a web *server* behind the
    // station link stall for seconds-to-minutes per request (exactly the
    // hotspot-side reload hangs). Disable it. Costs some idle current —
    // revisit for the battery-powered Stage B build (WIFI_PS_MIN_MODEM).
    WiFi.setSleep(false);

    // Where clients should browse to: our AP address whenever the AP runs,
    // otherwise the address the uplink gave us.
    s_ipStr = runAp ? WiFi.softAPIP().toString() : WiFi.localIP().toString();
    s_staIpStr = s_staMode ? WiFi.localIP().toString() : "";
    Serial.printf("[net] mode %u — ui at %s / http://%s.local%s\n",
                  s_cfg.mode, s_ipStr.c_str(), s_cfg.host.c_str(),
                  s_staMode ? " (uplink connected)" : "");
    if (s_staMode && runAp)
        Serial.printf("[net] hotspot-side address (for the hosting phone): %s\n",
                      s_staIpStr.c_str());

    // Competition mode + RO staff key
    {
        Preferences p; p.begin("shottimer", true);
        s_roPass  = p.getString("ropass", "");
        s_compMode = p.getBool("comp", false) && s_roPass.length();
        s_lkDrill  = p.getBool("lkdrill", false);
        s_lkRoster = p.getBool("lkroster", false);
        s_lkCal    = p.getBool("lkcal", false);
        s_lkDel    = p.getBool("lkdel", false);
        p.end();
    }

    // Diary chain sanity: littlefs flashes erase the file but not NVS, so a
    // surviving head hash would make the next "first" entry link to a ghost.
    {
        File d = LittleFS.open(DIARY_PATH, "r");
        bool empty = !d || d.size() == 0;
        if (d) d.close();
        if (empty) {
            Preferences p; p.begin("shottimer", false);
            if (p.getString("diaryhash", "genesis") != "genesis") {
                p.putString("diaryhash", "genesis");
                p.putUInt("diaryid", 0);
                Serial.println("[diary] file empty - chain state reset to genesis");
            }
            p.end();
        }
    }

    // Owner: ensure roster membership and default shooter selection at boot
    {
        Preferences p; p.begin("shottimer", true);
        String ow = p.getString("owner", "");
        p.end();
        if (ow.length()) {
            rosterEdit("shooter", ow.c_str(), false);
            if (!session::getShooter()[0]) session::cmdSetShooter(ow.c_str());
        }
    }

    // Restore line-mode roster into the session after reboot
    {
        JsonDocument r;
        File f = LittleFS.open(ROSTER_PATH, "r");
        if (f) { deserializeJson(r, f); f.close(); }
        char names[12][NAME_MAX]; uint8_t cnt = 0;
        if ((r["squadOn"] | false) && (r["relay"] | false))
            for (JsonVariant v : r["squad"].as<JsonArray>()) {
                if (cnt >= 12) break;
                strlcpy(names[cnt++], v.as<const char*>(), NAME_MAX);
            }
        session::cmdSetRelay(names, cnt);
    }

    // Load persisted detector calibration overrides + custom presets.
    {
        Preferences pr; pr.begin("cal", true);
        for (int p = 0; p < 4; p++) {
            char kf[4] = {'f', (char)('0'+p), 0};
            char kl[4] = {'l', (char)('0'+p), 0};
            audio::setOverride(p, pr.getInt(kf, 0), pr.getUInt(kl, 0));
        }
        for (int s = 0; s < 4; s++) {
            char kn[5]={'c',(char)('0'+s),'n',0}, kb[5]={'c',(char)('0'+s),'b',0},
                 kf[5]={'c',(char)('0'+s),'f',0}, kl[5]={'c',(char)('0'+s),'l',0},
                 ku[5]={'c',(char)('0'+s),'u',0};
            if (pr.getBool(ku, false))
                audio::setCustom(s, pr.getString(kn,"").c_str(), pr.getUChar(kb,0),
                                 pr.getInt(kf,0), pr.getUInt(kl,70), true);
        }
        pr.end();
    }

    // NTP when an uplink exists — gives the diary credible timestamps.
    if (s_staMode) configTime(0, 0, "pool.ntp.org", "time.google.com");

    // mDNS: http://<host>.local (iOS/macOS/Windows resolve it natively; many
    // Android setups don't — the IP always works).
    if (MDNS.begin(s_cfg.host.c_str())) MDNS.addService("http", "tcp", 80);

    auto redirect = [](AsyncWebServerRequest* r) {
        r->redirect("http://" + s_ipStr + "/");
    };

    // --- Repeater plumbing: NAT our AP clients out through the uplink ---
    if (s_cfg.mode == 2 && s_staMode && runAp) {
#if HAS_NAPT
        esp_netif_t* ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
        if (ap) {
            // Hand AP clients a real DNS server (the uplink's) via DHCP.
            esp_netif_dns_info_t dns;
            dns.ip.type = ESP_IPADDR_TYPE_V4;
            dns.ip.u_addr.ip4.addr = (uint32_t)WiFi.dnsIP();
            esp_netif_dhcps_stop(ap);
            esp_netif_set_dns_info(ap, ESP_NETIF_DNS_MAIN, &dns);
            uint8_t offerDns = 1;
            esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET,
                                   ESP_NETIF_DOMAIN_NAME_SERVER, &offerDns, sizeof(offerDns));
            esp_netif_dhcps_start(ap);
            // IMPORTANT: use the esp_netif wrapper, which runs the enable in
            // the TCP/IP task context. Calling raw ip_napt_enable() from here
            // trips lwIP's thread-safety assert on IDF 5 -> panic -> bootloop.
            esp_err_t err = esp_netif_napt_enable(ap);
            if (err == ESP_OK)
                Serial.println("[net] repeater: NAT enabled — AP clients get internet via the uplink");
            else
                Serial.printf("[net] repeater: NAT enable failed (%d) — AP clients have no internet\n", err);
        }
#else
        Serial.println("[net] repeater requested but this core lacks NAPT — AP clients have no internet");
#endif
    }

#if WIFI_LOCAL_ONLY
    if (runAp && s_cfg.mode != 2) {
        // Local-only network: stop offering ourselves as gateway/DNS via DHCP.
        // Phones then classify this AP as "no internet route" and (on most
        // OSes) keep using mobile data, while the timer stays reachable.
        esp_netif_t* ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
        if (ap) {
            esp_netif_dhcps_stop(ap);
            uint8_t off = 0;
            esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET,
                                   ESP_NETIF_ROUTER_SOLICITATION_ADDRESS, &off, sizeof(off));
            esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET,
                                   ESP_NETIF_DOMAIN_NAME_SERVER, &off, sizeof(off));
            esp_netif_dhcps_start(ap);
        }
        Serial.println("[net] local-only AP: no captive popup; browse to the IP or .local name");
    }
#else
    if (runAp && s_cfg.mode != 2) {
        // Captive portal: answer every DNS query with our IP...
        s_dns.start(53, "*", WiFi.softAPIP());
        // ...and answer OS connectivity probes with a redirect so the sign-in
        // sheet pops open with the UI.
        s_server.on("/generate_204", HTTP_GET, redirect);        // Android
        s_server.on("/hotspot-detect.html", HTTP_GET, redirect); // iOS/macOS
        s_server.on("/connecttest.txt", HTTP_GET, redirect);     // Windows
        s_server.on("/ncsi.txt", HTTP_GET, redirect);
    }
#endif

    s_ws.onEvent(onWsEvent);
    s_server.addHandler(&s_ws);

    // ---- Sync endpoints: pucks are readable to each other's browsers ----
    // CORS-open by design: profile and runs match the trust level already
    // granted to anyone on the WiFi (spectators receive runs over WS too).
    // Always-on identity beacon: exactly what the radio already broadcasts
    // (SSID = name, BSSID = MAC), nothing more. Lets a roaming launcher or
    // scanner recognize "that's my puck" regardless of sharing consent.
    s_server.on("/id.json", HTTP_GET, [](AsyncWebServerRequest* req) {
        JsonDocument d;
        uint8_t mac[6]; esp_read_mac(mac, ESP_MAC_WIFI_STA);   // eFuse-derived: valid even with STA down
        char devid[7], full[18];
        snprintf(devid, sizeof(devid), "%02x%02x%02x", mac[3], mac[4], mac[5]);
        snprintf(full, sizeof(full), "%02x:%02x:%02x:%02x:%02x:%02x",
                 mac[0],mac[1],mac[2],mac[3],mac[4],mac[5]);
        d["id"] = devid; d["mac"] = full;
        {
            Preferences p; p.begin("shottimer", true);
            d["name"] = p.getString("host", "tracer");
            p.end();
        }
        String out; serializeJson(d, out);
        AsyncWebServerResponse* res = req->beginResponse(200, "application/json", out);
        res->addHeader("Access-Control-Allow-Origin", "*");
        req->send(res);
    });
    // Manifest with the device's own name, so the installed icon says whose
    // timer it is. Overrides the static fallback in /www/.
    s_server.on("/manifest.json", HTTP_GET, [](AsyncWebServerRequest* req) {
        String host;
        {
            Preferences p; p.begin("shottimer", true);
            host = p.getString("host", "tracer");
            p.end();
        }
        JsonDocument d;
        d["name"] = "TRACE @" + host;
        d["short_name"] = host.substring(0, 12);
        d["start_url"] = "/"; d["scope"] = "/";
        d["display"] = "standalone";
        d["background_color"] = "#0b0e11"; d["theme_color"] = "#0b0e11";
        JsonArray ic = d["icons"].to<JsonArray>();
        JsonObject a = ic.add<JsonObject>();
        a["src"]="/icon-192.png"; a["sizes"]="192x192"; a["type"]="image/png"; a["purpose"]="any maskable";
        JsonObject b = ic.add<JsonObject>();
        b["src"]="/icon-512.png"; b["sizes"]="512x512"; b["type"]="image/png"; b["purpose"]="any maskable";
        String out; serializeJson(d, out);
        req->send(200, "application/manifest+json", out);
    });
    s_server.on("/profile.json", HTTP_GET, [](AsyncWebServerRequest* req) {
        if (!s_shareP) {
            AsyncWebServerResponse* res = req->beginResponse(200,
                "application/json", lockedMarker());
            res->addHeader("Access-Control-Allow-Origin", "*");
            req->send(res);
            return;
        }
        JsonDocument d;
        JsonObject p = d["trace_profile"].to<JsonObject>();
        uint8_t mac[6]; esp_read_mac(mac, ESP_MAC_WIFI_STA);   // eFuse-derived: valid even with STA down
        char devid[7];
        snprintf(devid, sizeof(devid), "%02x%02x%02x", mac[3], mac[4], mac[5]);
        p["id"] = devid;
        {
            // Border alias: the shared profile carries the nickname when the
            // owner has switched it on — truth at home, alias at the border.
            Preferences pr; pr.begin("shottimer", true);
            String ow = pr.getString("owner", "");
            if (pr.getBool("nickon", false)) {
                String nk = pr.getString("nick", "");
                if (nk.length()) ow = nk;
            }
            p["owner"] = ow;
            pr.end();
        }
        JsonArray guns = p["guns"].to<JsonArray>();
        {
            JsonDocument r;
            File f = LittleFS.open(ROSTER_PATH, "r");
            if (f) { deserializeJson(r, f); f.close(); }
            for (JsonVariant g : r["guns"].as<JsonArray>()) {
                if (g["s"].is<bool>() && !(bool)g["s"]) continue;   // owner opted out
                JsonObject o = guns.add<JsonObject>();
                o["n"] = (const char*)(g["n"] | "");
                o["c"] = (const char*)(g["c"] | "");
            }
        }
        p["share"]["runs"] = s_shareR; p["share"]["drills"] = s_shareD;
        String out; serializeJson(d, out);
        AsyncWebServerResponse* res = req->beginResponse(200, "application/json", out);
        res->addHeader("Access-Control-Allow-Origin", "*");
        req->send(res);
    });
    s_server.on("/drills.json", HTTP_GET, [](AsyncWebServerRequest* req) {
        JsonDocument d;
        if (!s_shareD) {
            AsyncWebServerResponse* res = req->beginResponse(200,
                "application/json", lockedMarker());
            res->addHeader("Access-Control-Allow-Origin", "*");
            req->send(res);
            return;
        }
        JsonArray ds = d["trace_drills"].to<JsonArray>();
        {
            JsonDocument r;
            File f = LittleFS.open(ROSTER_PATH, "r");
            if (f) { deserializeJson(r, f); f.close(); }
            for (JsonVariant x : r["drills"].as<JsonArray>()) {
                if (x["s"].is<bool>() && !(bool)x["s"]) continue;
                JsonObject o = ds.add<JsonObject>();
                o["name"]=(const char*)(x["n"]|""); o["desc"]=(const char*)(x["d"]|"");
                o["rounds"]=(uint32_t)(x["r"]|0);
                o["par"]=((uint32_t)(x["p"]|0))/1000.0;
                o["beeps"]=x["b"];
            }
        }
        String out; serializeJson(d, out);
        AsyncWebServerResponse* res = req->beginResponse(200, "application/json", out);
        res->addHeader("Access-Control-Allow-Origin", "*");
        req->send(res);
    });
    s_server.on("/runs.json", HTTP_GET, [](AsyncWebServerRequest* req) {
        if (!s_shareR) {
            AsyncWebServerResponse* res = req->beginResponse(200,
                "application/json", lockedMarker());
            res->addHeader("Access-Control-Allow-Origin", "*");
            req->send(res);
            return;
        }
        // Raw JSONL run log — one JSON object per line; filtering is the
        // fetcher's job (client-side, where the CPU is free).
        AsyncWebServerResponse* res = LittleFS.exists(LOG_PATH)
            ? req->beginResponse(LittleFS, LOG_PATH, "application/x-ndjson")
            : req->beginResponse(200, "application/x-ndjson", "");
        res->addHeader("Access-Control-Allow-Origin", "*");
        req->send(res);
    });

    // The puck distributes its own desktop app: the UI file, downloaded.
    // Opened from disk (file://) it self-activates as the read-only viewer.
    s_server.on("/viewer.html", HTTP_GET, [](AsyncWebServerRequest* req) {
        if (!LittleFS.exists("/www/index.html")) { req->send(404); return; }
        AsyncWebServerResponse* res =
            req->beginResponse(LittleFS, "/www/index.html", "text/html");
        res->addHeader("Content-Disposition",
                       "attachment; filename=\"trace-viewer.html\"");
        req->send(res);
    });

    // ---- /diag: remote diagnostics when serial isn't available ----
    s_server.on("/diag", HTTP_GET, [](AsyncWebServerRequest* req) {
        JsonDocument d;
        d["fw"] = FW_VERSION;
        d["uptime_s"] = millis() / 1000;
        d["reset_reason"] = (int)esp_reset_reason();
        d["heap_free"] = ESP.getFreeHeap();
        d["heap_min"] = ESP.getMinFreeHeap();          // worst case since boot
        d["sketch"] = ESP.getSketchSize();             // firmware bytes used
        d["sketch_free"] = ESP.getFreeSketchSpace();   // room left in the app slot
        d["fs_used"] = LittleFS.usedBytes();
        d["fs_total"] = LittleFS.totalBytes();
        d["last_cmd"] = s_lastCmd;
        d["last_cmd_age_s"] = s_lastCmdMs ? (millis() - s_lastCmdMs) / 1000 : -1;
        d["last_parse_error"] = s_lastParseErr;
        d["ws_clients"] = s_ws.count();
        File f = LittleFS.open(DIARY_PATH, "r");
        d["diary_bytes"] = f ? f.size() : 0;
        if (f) f.close();
        Preferences p; p.begin("shottimer", true);
        d["diary_locked"] = p.getString("diarypass", "").length() > 0;
        p.end();
        String out; serializeJson(d, out);
        req->send(200, "application/json", out);
    });

    // ---- CSV export: streams the whole run log as a spreadsheet ----
    s_server.on("/export.csv", HTTP_GET, [](AsyncWebServerRequest* req) {
        struct CsvState { File f; String pending; };
        auto st = std::make_shared<CsvState>();
        st->f = LittleFS.open(LOG_PATH, "r");
        st->pending = "id,shooter,stage,time_s,shots,A,B,C,D,M,NS,P\r\n";
        auto* res = req->beginChunkedResponse("text/csv",
            [st](uint8_t* buf, size_t maxLen, size_t) -> size_t {
                while (st->pending.length() == 0 && st->f && st->f.available()) {
                    String line = st->f.readStringUntil('\n');
                    line.trim();
                    if (!line.length()) continue;
                    JsonDocument d;
                    if (deserializeJson(d, line) != DeserializationError::Ok) continue;
                    JsonArray shots = d["shots"].as<JsonArray>();
                    uint32_t t = shots.size()
                        ? shots[shots.size()-1][1].as<uint32_t>() : 0;
                    String row; row.reserve(96);
                    row += String(d["id"].as<uint32_t>()); row += ',';
                    row += (const char*)(d["shooter"] | ""); row += ',';
                    row += (const char*)(d["stage"] | "");   row += ',';
                    row += String(t / 1000.0f, 2);           row += ',';
                    row += String((uint32_t)shots.size());
                    JsonArray h = d["hits"].as<JsonArray>();
                    for (int i = 0; i < HITS_N; i++) {
                        row += ',';
                        row += String(i < (int)h.size() ? h[i].as<int>() : 0);
                    }
                    row += "\r\n";
                    st->pending = row;
                }
                if (st->pending.length() == 0) return 0;  // done
                size_t n = min(maxLen, (size_t)st->pending.length());
                memcpy(buf, st->pending.c_str(), n);
                st->pending.remove(0, n);
                return n;
            });
        res->addHeader("Content-Disposition", "attachment; filename=shot-timer.csv");
        req->send(res);
    });

    // ---- OTA: browse to /update, pick firmware.bin or littlefs.bin ----
    // OTA lives in the app's Owner section now. The old open /update page is
    // GONE (it was the last unguarded device-alterer). USB reflash remains
    // the always-works recovery path — the device cannot be soft-bricked
    // behind a lost password.
    s_server.on("/update", HTTP_GET, [](AsyncWebServerRequest* req) {
        req->send(404, "text/plain",
                  "Updates moved: Settings > Owner > Update & backup (owner key).");
    });
    s_server.on("/update", HTTP_POST,
        [](AsyncWebServerRequest* req) {
            if (req->_tempObject && *(bool*)req->_tempObject == false) {
                delete (bool*)req->_tempObject; req->_tempObject = nullptr;
                req->send(403, "text/plain", "owner key required");
                return;
            }
            if (req->_tempObject) { delete (bool*)req->_tempObject; req->_tempObject = nullptr; }
            bool ok = !Update.hasError();
            auto* res = req->beginResponse(200, "text/plain",
                ok ? "OK - rebooting, reconnect in ~10 s"
                   : "FAILED - check serial log, device NOT rebooted");
            res->addHeader("Connection", "close");
            req->send(res);
            if (ok) s_rebootPending = true;
        },
        [](AsyncWebServerRequest* req, String filename, size_t index,
           uint8_t* data, size_t len, bool final) {
            if (index == 0) {
                // Owner key rides as ?pass= on the upload URL. No key set on
                // the device = open, consistent with the whole lock model.
                String stored;
                {
                    Preferences p; p.begin("shottimer", true);
                    stored = p.getString("diarypass", "");
                    p.end();
                }
                String given;
                if (req->hasParam("pass"))            given = req->getParam("pass")->value();
                else if (req->hasParam("pass", true)) given = req->getParam("pass", true)->value();
                bool authed = !stored.length() || stored == given;
                req->_tempObject = new bool(authed);
                if (!authed) {
                    Serial.println("[ota] REJECTED - bad/missing owner key");
                    return;
                }
                // Target chosen explicitly by the uploader (?target=fs|fw),
                // with a filename-sniff fallback for the raw /update path.
                bool wantFs;
                if (req->hasParam("target"))
                    wantFs = req->getParam("target")->value() == "fs";
                else
                    wantFs = filename.indexOf("littlefs") >= 0
                          || filename.indexOf("spiffs") >= 0
                          || filename.indexOf("filesystem") >= 0
                          || filename.indexOf("fs.bin") >= 0;
                int cmd = wantFs ? U_SPIFFS : U_FLASH;
                Serial.printf("[ota] start %s -> %s\n", filename.c_str(),
                              wantFs ? "FILESYSTEM(littlefs)" : "FIRMWARE(app)");
                if (!Update.begin(UPDATE_SIZE_UNKNOWN, cmd))
                    Update.printError(Serial);
            }
            if (req->_tempObject && *(bool*)req->_tempObject == false) return;
            if (len && Update.write(data, len) != len) Update.printError(Serial);
            if (final) {
                if (Update.end(true)) Serial.println("[ota] success");
                else Update.printError(Serial);
            }
        });

    // If the UI hasn't been uploaded (pio run -t uploadfs), serve a
    // diagnostic page instead of redirect-looping into a blank screen.
    const bool uiPresent = LittleFS.exists("/www/index.html");
    if (uiPresent) {
        // no-cache: after an OTA filesystem flash the phone must fetch the
        // new UI immediately, not serve a stale copy for minutes.
        s_server.serveStatic("/", LittleFS, "/www/")
                .setDefaultFile("index.html")
                .setCacheControl("no-cache");
        s_server.onNotFound(redirect);
    } else {
        Serial.println("[net] WARNING: /www/index.html missing — run: pio run -t uploadfs");
        s_server.onNotFound([](AsyncWebServerRequest* r) {
            r->send(200, "text/html",
                "<html><body style='background:#0b0e11;color:#e8edf2;"
                "font-family:sans-serif;padding:2em'>"
                "<h2>TRACE is running &#9989;</h2>"
                "<p>...but the web UI files are not flashed yet.</p>"
                "<p>Run <code style='color:#39d353'>pio run -t uploadfs</code> "
                "and reboot the board.</p></body></html>");
        });
    }
    s_server.begin();
}

void loop() {
    drainBeeps();
    if (s_calMon && millis() - s_calLastMs >= 200 && s_ws.count()) {
        s_calLastMs = millis();
        int p = audio::getPreset();
        JsonDocument d;
        d["type"]    = "cal";
        d["peak"]    = audio::takeMonitorPeak();
        d["noise"]   = (uint32_t)audio::noiseFloor();
        d["floor"]   = audio::effectiveFloor(p);
        d["lockout"] = audio::effectiveLockout(p);
        d["preset"]  = p;
        String out; serializeJson(d, out);
        s_ws.textAll(out);
    }
    if (s_rebootPending) {
        delay(300);   // let the HTTP response flush
        ESP.restart();
    }
#if !WIFI_LOCAL_ONLY
    if (!s_staMode) s_dns.processNextRequest();
#endif
    static uint32_t lastCleanup = 0;
    if (millis() - lastCleanup > 1000) {
        lastCleanup = millis();
        s_ws.cleanupClients();
    }
}

} // namespace net
