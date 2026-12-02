// Smart-Home-Wandpanel für ESP32-2432S028R („Cheap Yellow Display“)
// Oberfläche: Übersicht (4 Raumkacheln), Raumansicht, Ressourcen (Proxmox-Hosts).
//
// Holt den Zustand von einem Smart-Home-Server (GET /api/panel als Long-Poll):
// Der Server antwortet sofort, wenn sich etwas ändert, sonst nach POLL_W Sekunden. Schalten über POST /api/panel/call.
//
// Aufbau (gehärtet für häufiges Ein- und Ausstecken):
//  - Kern 0: pollTask (Long-Poll) und cmdTask (Schaltbefehle) mit eigenen Verbindungen, damit Schalten nie
//    auf eine laufende Abfrage warten muss.
//  - Kern 1: Oberfläche (loop): Touch, Zeichnen nur bei Änderung, WLAN-Überwachung, OTA, serielle Befehle.
//  - Task-Watchdog auf allen drei Tasks. Neustart, wenn 10 min keine Verbindung oder Speicher knapp, aber nur,
//    wenn gerade niemand das Display bedient.
//  - Im Betrieb keine Flash-Schreibzugriffe (WLAN-Daten werden nicht vom WiFi-Stack gespeichert, nur bei der
//    Einrichtung in NVS). Stromausfall jederzeit unkritisch.
//  - Offline werden keine Befehle angenommen oder gepuffert, damit nichts verspätet schaltet.
//
// Einrichtung: ohne WLAN-Daten startet ein Einrichtungs-WLAN „SmartPanel-Setup“ (Passwort auf dem Display),
// alternativ seriell (115200 Baud): set ssid …, set pass …, set url …, set key …, show, reboot, cal, portal.

#include <Arduino.h>
#include <ArduinoJson.h>
#include <ArduinoOTA.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_task_wdt.h>

#include "fonts_gen.h"
#include "lgfx_cyd.h"

#ifndef FW_VERSION
#define FW_VERSION "dev"
#endif

// ── Einstellungen ─────────────────────────────────────────────────────────────────────────────
static const int POLL_W = 20;                               // Long-Poll-Wartezeit (s), Server erlaubt ≤ 25
static const uint32_t ONLINE_GRACE = POLL_W * 1000 + 8000;  // so lange gilt die letzte Antwort als „online“
static const uint32_t DIM_AFTER = 30000;                    // Hintergrundlicht dimmen nach 30 s ohne Berührung
static const uint8_t BL_ON = 255, BL_DIM = 18;
static const uint32_t REBOOT_OFFLINE = 10 * 60 * 1000UL;    // Neustart nach 10 min ohne Serverantwort
static const uint32_t CMD_MAX_AGE = 4000;                   // ältere Befehle werden verworfen
static const uint32_t PEND_TIMEOUT = 7000;                  // so lange wartet ein Knopf auf die Bestätigung
static const int WDT_S = 45;                                // > HTTP-Timeouts

#define LED_R 4
#define LED_G 16
#define LED_B 17

// ── Farben des Designs (RGB565) ───────────────────────────────────────────────────────────────
static constexpr uint16_t hex(uint32_t c) {
  return (((c >> 16) & 0xF8) << 8) | (((c >> 8) & 0xFC) << 3) | ((c & 0xFF) >> 3);
}
static const uint32_t X_ACCENT = 0xf07c00;
static const uint16_t C_BG = hex(0x0e0d12), C_TEXT = hex(0xece9f1), C_MUTED = hex(0xa29eab), C_MUTED2 = hex(0x8c8894),
                      C_TILE = hex(0x17151c), C_TILE_BD = hex(0x2a2730), C_TILE_LIT = hex(0x1d1712),
                      C_LAMP_LIT = hex(0x2a1d10), C_BTN = hex(0x1b1922), C_BTN_BD = hex(0x3a3644),
                      C_BTN_BD2 = hex(0x2e2b36), C_DOT_OFF = hex(0x6d6976), C_ACCENT = hex(X_ACCENT),
                      C_ON_TEXT = hex(0x140c04), C_GREEN = hex(0x4ccd7a), C_AMBER = hex(0xe8a93a),
                      C_RED = hex(0xff5d73), C_BLUE = hex(0x4a9eff), C_TOAST_BG = hex(0x3a1418);

static uint16_t mix(uint32_t a, uint32_t b, float t) {  // a→b, t = 0…1 (für weiche Ränder/Leuchten)
  auto ch = [&](int s) { return (uint8_t)(((a >> s) & 0xFF) * (1 - t) + ((b >> s) & 0xFF) * t); };
  return hex(((uint32_t)ch(16) << 16) | ((uint32_t)ch(8) << 8) | ch(0));
}

// ── Schriften (VLW, aus dem Flash) ────────────────────────────────────────────────────────────
struct VFont {
  lgfx::PointerWrapper data;
  lgfx::VLWfont font;
  void begin(const uint8_t* p) {
    data.set(p);
    font.loadFont(&data);
  }
};
static VFont I18B, I16B, I13B, I12B, I12S, M24B, M15S, M14B, M12S, M11S, M10, ICON;
enum : uint16_t { IC_PULSE = 0xE000, IC_POWER, IC_BULB11, IC_SHIELD, IC_BACK, IC_HOME, IC_BULB14, IC_SHIELD_ALERT,
                  IC_BULB_L, IC_POWER_L, IC_PULSE_L, IC_THERMO };
static const uint8_t ICON_SIZE[] = {16, 14, 11, 11, 16, 14, 14, 11, 34, 26, 24, 24};

static void loadFonts() {
  I18B.begin(F_I18B_vlw);
  I16B.begin(F_I16B_vlw);
  I13B.begin(F_I13B_vlw);
  I12B.begin(F_I12B_vlw);
  I12S.begin(F_I12S_vlw);
  M24B.begin(F_M24B_vlw);
  M15S.begin(F_M15S_vlw);
  M14B.begin(F_M14B_vlw);
  M12S.begin(F_M12S_vlw);
  M11S.begin(F_M11S_vlw);
  M10.begin(F_M10_vlw);
  ICON.begin(F_ICON_vlw);
}

// ── Konfiguration (NVS) ───────────────────────────────────────────────────────────────────────
struct Cfg {
  char ssid[33] = "";
  char pass[65] = "";
  char url[96] = "http://192.168.1.10:3020";
  char key[65] = "";
} cfg;
Preferences prefs;

static void loadCfg() {
  prefs.begin("cfg", true);
  if (prefs.isKey("ssid")) prefs.getString("ssid", cfg.ssid, sizeof cfg.ssid);
  if (prefs.isKey("pass")) prefs.getString("pass", cfg.pass, sizeof cfg.pass);
  if (prefs.isKey("url")) prefs.getString("url", cfg.url, sizeof cfg.url);
  if (prefs.isKey("key")) prefs.getString("key", cfg.key, sizeof cfg.key);
  prefs.end();
  size_t n = strlen(cfg.url);
  while (n && cfg.url[n - 1] == '/') cfg.url[--n] = 0;
}

static void saveCfgStr(const char* k, const char* v) {
  prefs.begin("cfg", false);
  prefs.putString(k, v);
  prefs.end();
}

// ── Datenmodell ───────────────────────────────────────────────────────────────────────────────
static const int MAX_R = 4, MAX_L = 6;
struct LightS {
  char id[48];
  char name[24];
  int8_t st;   // 1 an, 0 aus, -1 nicht verfügbar
  int8_t bri;  // 0–100, -1 = nicht dimmbar
  uint8_t fl;  // 1 = Funksteckdose (angenommener Zustand)
};
struct RoomS {
  char name[16];
  float T, H;
  int8_t Tq, Hq;  // 0 optimal, 1 grenzwertig, 2 außerhalb, 3 keine Daten
  bool door;      // Türkontakt gehört zu diesem Raum
  uint8_t n;
  LightS l[MAX_L];
};
struct MetricsS {  // Ressourcen-Monitor (Werte < -100 = unbekannt)
  bool have;
  uint32_t up;
  int16_t cpuPct, cpuTemp, cores;
  float load;
  int16_t ramPct, ramTotal;
  float ramUsed, swap;
  uint8_t nd;
  char dLabel[2][6];
  int16_t dPct[2], dUsed[2], dTotal[2];
  int16_t nvme;
  bool net;
  float down, upl;
  int16_t netPct, syncD, syncU;
  uint8_t nCpu, nMem, nDown;
  uint8_t spCpu[48], spMem[48], spDown[48];
  int16_t gRun, gTot;
  uint8_t nTop;
  char top[3][13];
  float topCpu[3];
  bool h2, h2on;
  char h2name[8], gpu[12];
  int16_t h2cpu, h2ram, gpuUtil, gpuTemp, gpuMemT;
  float gpuMem;
  int16_t alN;
  char alText[64], alLvl[6];
};
struct SceneS {  // Szenen des Raums in der Mitte
  bool have;
  char room[16];
  uint8_t n;
  char names[6][12];
  int8_t cur;  // Index der passenden Szene, -1 = keine
};
struct ModelS {
  bool valid;
  long v;
  uint32_t t;    // Serverzeit (Unix)
  int32_t tz;    // Versatz zu UTC
  uint32_t tAt;  // millis() beim Empfang
  bool ok;
  char err[64];
  int8_t door;   // 1 offen, 0 zu, -1 unbekannt
  uint8_t nr;
  RoomS r[MAX_R];
  MetricsS m;
  SceneS sc;
};
static ModelS model, tmpModel;          // model: vom Netz geschrieben (unter mtx)
static ModelS ui;                       // Kopie nur für die Oberfläche (Kern 1)
static SemaphoreHandle_t mtx;
static volatile uint32_t modelSeq = 0;  // erhöht bei jeder neuen Antwort
static volatile uint32_t lastOkMs = 0;
static volatile bool everOk = false;
// Laufzeit-Statistik (für /stats)
static volatile uint32_t stPolls = 0, stPollFails = 0, stPollMsLast = 0, stCmds = 0, stCmdFails = 0, stWifiRetries = 0;
static TaskHandle_t hPoll = nullptr, hCmd = nullptr, hLoop = nullptr;
static uint32_t stLoopUsAvg = 0, stLoopUsMax = 0, stRenderUsMax = 0, stBusyPct = 0;

struct CmdResult {
  uint32_t seq;
  bool ok;
  char msg[64];
} cmdRes;

enum CmdKind : uint8_t { CMD_LIGHT, CMD_ROOM, CMD_ALL, CMD_SCENE };
struct Cmd {
  CmdKind kind;
  char id[48];  // Lampe oder Raumname
  char a[4];
  int8_t b;
  uint32_t at;
};
static QueueHandle_t cmdQ;

// Protokoll: letzte Zeilen im RAM, abrufbar über GET /log?k=<Schlüssel> (falls die serielle Verbindung unzuverlässig ist)
static char logBuf[2048];
static size_t logLen = 0;
static void logf(const char* fmt, ...) {
  char line[128];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  if (n <= 0) return;
  n = min<int>(n, sizeof line - 1);
  Serial.print(line);
  char stamp[16];
  int m = snprintf(stamp, sizeof stamp, "%lu ", (unsigned long)(millis() / 1000));
  if (logLen + m + n > sizeof logBuf) {  // vordere Hälfte verwerfen
    size_t cut = logLen / 2;
    while (cut < logLen && logBuf[cut - 1] != '\n') cut++;
    memmove(logBuf, logBuf + cut, logLen - cut);
    logLen -= cut;
  }
  memcpy(logBuf + logLen, stamp, m);
  logLen += m;
  memcpy(logBuf + logLen, line, n);
  logLen += n;
}

// vergangene Zeit seit t – nie negativ, auch wenn t (z. B. vom anderen Kern) minimal nach millis() gesetzt wurde
static inline uint32_t since(uint32_t t) {
  int32_t d = (int32_t)(millis() - t);
  return d < 0 ? 0 : (uint32_t)d;
}

// ── Netzwerk ──────────────────────────────────────────────────────────────────────────────────
static bool parseModel(const String& body) {
  JsonDocument doc;
  if (deserializeJson(doc, body)) return false;
  ModelS& m = tmpModel;
  memset(&m, 0, sizeof m);
  m.valid = true;
  m.v = doc["v"] | -1L;
  m.t = doc["t"] | 0UL;
  m.tz = doc["tz"] | 3600L;
  m.tAt = millis();
  m.ok = (doc["ok"] | 0) == 1;
  strlcpy(m.err, doc["err"] | "", sizeof m.err);
  m.door = doc["d"] | -1;
  for (JsonObjectConst r : doc["r"].as<JsonArrayConst>()) {
    if (m.nr >= MAX_R) break;
    RoomS& R = m.r[m.nr++];
    strlcpy(R.name, r["n"] | "?", sizeof R.name);
    R.T = r["T"].isNull() ? NAN : r["T"].as<float>();
    R.H = r["H"].isNull() ? NAN : r["H"].as<float>();
    R.Tq = r["Tq"] | 3;
    R.Hq = r["Hq"] | 3;
    R.door = (r["dr"] | 0) == 1;
    for (JsonArrayConst l : r["l"].as<JsonArrayConst>()) {
      if (R.n >= MAX_L) break;
      LightS& L = R.l[R.n++];
      strlcpy(L.id, l[0] | "", sizeof L.id);
      strlcpy(L.name, l[1] | "?", sizeof L.name);
      L.st = l[2] | -1;
      L.bri = l[3] | -1;
      L.fl = l[4] | 0;
    }
  }
  JsonObjectConst mm = doc["m"];
  MetricsS& M = m.m;
  auto num = [](JsonVariantConst v, int def = -999) { return v.isNull() ? def : v.as<int>(); };
  if (!mm.isNull() && mm.size()) {
    M.have = true;
    M.up = mm["up"] | 0UL;
    JsonArrayConst a = mm["cpu"];
    M.cpuPct = num(a[0]);
    M.cpuTemp = num(a[1]);
    M.load = a[2] | 0.0f;
    M.cores = num(a[3], 0);
    a = mm["ram"];
    M.ramPct = num(a[0]);
    M.ramUsed = a[1] | 0.0f;
    M.ramTotal = num(a[2], 0);
    M.swap = a[3] | 0.0f;
    for (JsonArrayConst d : mm["disk"].as<JsonArrayConst>()) {
      if (M.nd >= 2) break;
      strlcpy(M.dLabel[M.nd], d[0] | "", sizeof M.dLabel[0]);
      M.dPct[M.nd] = num(d[1], 0);
      M.dUsed[M.nd] = num(d[2], 0);
      M.dTotal[M.nd] = num(d[3], 0);
      M.nd++;
    }
    M.nvme = num(mm["nvme"]);
    if ((a = mm["net"])) {
      M.net = true;
      M.down = a[0] | 0.0f;
      M.upl = a[1] | 0.0f;
      M.netPct = num(a[2], 0);
      M.syncD = num(a[3], 0);
      M.syncU = num(a[4], 0);
    }
    auto sp = [&](const char* k, uint8_t* out, uint8_t& n) {
      n = 0;
      for (JsonVariantConst v : mm["sp"][k].as<JsonArrayConst>())
        if (n < 48) out[n++] = constrain(v.as<int>(), 0, 100);
    };
    sp("cpu", M.spCpu, M.nCpu);
    sp("mem", M.spMem, M.nMem);
    sp("down", M.spDown, M.nDown);
    a = mm["g"];
    M.gRun = num(a[0], 0);
    M.gTot = num(a[1], 0);
    for (JsonArrayConst t : a[2].as<JsonArrayConst>()) {
      if (M.nTop >= 3) break;
      strlcpy(M.top[M.nTop], t[0] | "", sizeof M.top[0]);
      M.topCpu[M.nTop++] = t[1] | 0.0f;
    }
    if ((a = mm["h2"])) {
      M.h2 = true;
      strlcpy(M.h2name, a[0] | "", sizeof M.h2name);
      M.h2on = a[1] | false;
      M.h2cpu = num(a[2]);
      M.h2ram = num(a[3]);
      strlcpy(M.gpu, a[4] | "", sizeof M.gpu);
      M.gpuUtil = num(a[5]);
      M.gpuTemp = num(a[6]);
      M.gpuMem = a[7] | 0.0f;
      M.gpuMemT = num(a[8], 0);
    }
    a = mm["al"];
    M.alN = num(a[0], 0);
    strlcpy(M.alText, a[1] | "", sizeof M.alText);
    strlcpy(M.alLvl, a[2] | "", sizeof M.alLvl);
  }
  JsonObjectConst sc = doc["sc"];
  if (!sc.isNull()) {
    m.sc.have = true;
    strlcpy(m.sc.room, sc["r"] | "", sizeof m.sc.room);
    for (JsonVariantConst v : sc["n"].as<JsonArrayConst>())
      if (m.sc.n < 6) strlcpy(m.sc.names[m.sc.n++], v | "", sizeof m.sc.names[0]);
    m.sc.cur = sc["c"] | -1;
  }
  xSemaphoreTake(mtx, portMAX_DELAY);
  memcpy(&model, &tmpModel, sizeof model);
  modelSeq++;
  xSemaphoreGive(mtx);
  return true;
}

static void pollTask(void*) {
  esp_task_wdt_add(nullptr);
  uint32_t fails = 0;
  for (;;) {
    esp_task_wdt_reset();
    if (WiFi.status() != WL_CONNECTED) {
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }
    long v;
    xSemaphoreTake(mtx, portMAX_DELAY);
    v = model.valid ? model.v : -1;
    xSemaphoreGive(mtx);
    // Nach Ausfällen erst eine schnelle Abfrage ohne Warten, damit die Anzeige sofort aktuell ist
    int w = (fails || !everOk) ? 0 : POLL_W;
    char url[160];
    snprintf(url, sizeof url, "%s/api/panel?v=%ld&w=%d", cfg.url, v, w);
    WiFiClient client;
    HTTPClient http;
    http.setReuse(false);
    http.setConnectTimeout(3000);
    http.setTimeout((w + 6) * 1000);
    bool good = false;
    uint32_t t0 = millis();
    if (http.begin(client, url)) {
      http.addHeader("X-Panel-Fw", FW_VERSION);
      int code = http.GET();
      if (w == 0) stPollMsLast = since(t0);  // Antwortzeit nur ohne Long-Poll-Wartezeit aussagekräftig
      if (code == 200) {
        String body = http.getString();
        good = parseModel(body);
      } else {
        Serial.printf("[poll] HTTP %d\n", code);
      }
      http.end();
    }
    stPolls++;
    if (good) {
      lastOkMs = millis();
      everOk = true;
      fails = 0;
    } else {
      fails++;
      stPollFails++;
      uint32_t d = min<uint32_t>(500u << min<uint32_t>(fails, 5u), 10000u);  // 1 s … 10 s
      for (uint32_t t = 0; t < d; t += 200) {
        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(200));
      }
    }
  }
}

static void setResult(bool ok, const char* msg) {
  xSemaphoreTake(mtx, portMAX_DELAY);
  cmdRes.ok = ok;
  strlcpy(cmdRes.msg, msg, sizeof cmdRes.msg);
  cmdRes.seq++;
  xSemaphoreGive(mtx);
}

static void cmdTask(void*) {
  esp_task_wdt_add(nullptr);
  Cmd c;
  for (;;) {
    esp_task_wdt_reset();
    if (xQueueReceive(cmdQ, &c, pdMS_TO_TICKS(1000)) != pdTRUE) continue;
    if (since(c.at) > CMD_MAX_AGE || WiFi.status() != WL_CONNECTED) {
      setResult(false, "Keine Verbindung");
      continue;
    }
    char url[128], body[128];
    snprintf(url, sizeof url, "%s/api/panel/call", cfg.url);
    if (c.kind == CMD_LIGHT) snprintf(body, sizeof body, "{\"id\":\"%s\",\"a\":\"%s\",\"b\":%d}", c.id, c.a, c.b);
    else if (c.kind == CMD_ROOM) snprintf(body, sizeof body, "{\"room\":\"%s\",\"a\":\"%s\"}", c.id, c.a);
    else if (c.kind == CMD_SCENE) snprintf(body, sizeof body, "{\"scene\":\"%s\"}", c.id);
    else snprintf(body, sizeof body, "{\"all\":1,\"a\":\"%s\"}", c.a);
    int code = -1;
    String resp;
    // Befehle sind eindeutig (an/aus/Helligkeit, kein Umschalten) – Wiederholen bei Verbindungsfehler ist sicher
    for (int i = 0; i < 2 && code < 0 && since(c.at) < CMD_MAX_AGE; i++) {
      WiFiClient client;
      HTTPClient http;
      http.setReuse(false);
      http.setConnectTimeout(2500);
      http.setTimeout(10000);
      if (http.begin(client, url)) {
        http.addHeader("Content-Type", "application/json");
        http.addHeader("X-Panel-Key", cfg.key);
        code = http.POST((uint8_t*)body, strlen(body));
        if (code > 0) resp = http.getString();
        http.end();
      }
      esp_task_wdt_reset();
    }
    logf("[cmd] %s -> %d\n", body, code);
    stCmds++;
    if (code != 200) stCmdFails++;
    if (code == 200) {
      setResult(true, "");
    } else {
      char msg[64] = "Server nicht erreichbar";
      if (code > 0) {
        JsonDocument d;
        if (!deserializeJson(d, resp)) strlcpy(msg, d["error"] | "Fehler", sizeof msg);
        else snprintf(msg, sizeof msg, "Fehler (HTTP %d)", code);
      }
      setResult(false, msg);
    }
  }
}

// WLAN-Überwachung (aus loop): neu verbinden, wenn die Verbindung fehlt; WiFi-Autoreconnect hilft zusätzlich
static uint32_t wifiLastBegin = 0;
static void wifiStart() {
  WiFi.persistent(false);  // keine Flash-Schreibzugriffe durch den WiFi-Stack
  WiFi.mode(WIFI_STA);
  WiFi.setHostname("smartpanel");
  WiFi.setSleep(false);  // Netzteil statt Akku: kurze Reaktionszeit wichtiger
  WiFi.setAutoReconnect(true);
  WiFi.begin(cfg.ssid, cfg.pass);
  wifiLastBegin = millis();
}
static void wifiTick() {
  if (WiFi.status() == WL_CONNECTED) return;
  if (since(wifiLastBegin) > 15000) {  // alle 15 s neuer Anlauf
    Serial.println("[wifi] neuer Verbindungsversuch");
    stWifiRetries++;
    WiFi.disconnect(false, false);
    WiFi.begin(cfg.ssid, cfg.pass);
    wifiLastBegin = millis();
  }
}

// ── Anzeige: Grundbausteine ───────────────────────────────────────────────────────────────────
static LGFX lcd;
static LGFX_Sprite spr(&lcd);   // 152 × 96: Kacheln, Lampen, Knöpfe (wiederverwendet)
static LGFX_Sprite head(&lcd);  // 320 × 40: Kopfzeilen
static const int SPR_W = 152, SPR_H = 96, HEAD_W = 320, HEAD_H = 40;

// gezeichneten Ausschnitt (w × h, oben links im Sprite) an x/y aufs Display
static void pushPart(LGFX_Sprite& s, int x, int y, int w, int h) {
  if (w == s.width()) {
    lcd.pushImage(x, y, w, h, (const lgfx::swap565_t*)s.getBuffer());
    return;
  }
  for (int row = 0; row < h; row++)
    lcd.pushImage(x, y + row, w, 1, (const lgfx::swap565_t*)s.getBuffer() + row * s.width());
}

// Fläche mit Rand (Design: 1,5 px) – 1 px voll + 1 px halb gemischt
static void card(LGFX_Sprite& s, int w, int h, uint32_t fill, uint32_t border, int r = 6) {
  s.fillRect(0, 0, w, h, C_BG);
  s.fillSmoothRoundRect(0, 0, w, h, r, hex(border));
  s.fillSmoothRoundRect(1, 1, w - 2, h - 2, r - 1, mix(border, fill, 0.5f));
  s.fillSmoothRoundRect(2, 2, w - 4, h - 4, r - 2, hex(fill));
}
static void cardThin(LGFX_Sprite& s, int x, int y, int w, int h, uint32_t fill, uint32_t border, int r = 6) {
  s.fillSmoothRoundRect(x, y, w, h, r, hex(border));
  s.fillSmoothRoundRect(x + 1, y + 1, w - 2, h - 2, r - 1, hex(fill));
}

static void icon(LGFX_Sprite& s, uint16_t code, int x, int y, uint16_t color) {
  // Icon-Glyphen stehen auf der Grundlinie; Größe aus der Tabelle → obere linke Ecke an x/y
  s.setFont(&ICON.font);
  s.setTextColor(color);
  s.setTextDatum(baseline_left);
  char buf[4];
  buf[0] = 0xE0 | (code >> 12);
  buf[1] = 0x80 | ((code >> 6) & 0x3F);
  buf[2] = 0x80 | (code & 0x3F);
  buf[3] = 0;
  s.drawString(buf, x, y + ICON_SIZE[code - 0xE000]);
}

static void text(LGFX_Sprite& s, const VFont& f, const char* t, int x, int y, uint16_t c, textdatum_t d) {
  s.setFont(&f.font);
  s.setTextColor(c);
  s.setTextDatum(d);
  s.drawString(t, x, y);
}

// Text kürzen (mit …), damit er in maxW passt
static void fit(LGFX_Sprite& s, const VFont& f, const char* in, int maxW, char* out, size_t n) {
  s.setFont(&f.font);
  strlcpy(out, in, n);
  if (s.textWidth(out) <= maxW) return;
  size_t len = strlen(out);
  while (len > 1) {
    do len--; while (len > 0 && (out[len] & 0xC0) == 0x80);  // UTF-8-Grenze
    char tmp[40];
    memcpy(tmp, out, len);
    strcpy(tmp + len, "…");
    if (s.textWidth(tmp) <= maxW || len <= 1) {
      strlcpy(out, tmp, n);
      return;
    }
  }
}

static uint32_t fnv(const void* p, size_t n, uint32_t h = 2166136261u) {
  const uint8_t* b = (const uint8_t*)p;
  while (n--) h = (h ^ *b++) * 16777619u;
  return h;
}

static uint32_t qHex(int8_t q) { return q == 0 ? 0x4ccd7a : q == 1 ? 0xe8a93a : q == 2 ? 0xff5d73 : 0x8c8894; }

static void fmtDec(char* out, size_t n, float v, int dec) {  // deutsches Komma
  if (isnan(v)) {
    strlcpy(out, "–", n);
    return;
  }
  snprintf(out, n, dec ? "%.1f" : "%.0f", v);
  if (char* p = strchr(out, '.')) *p = ',';
}

// ── Zustand der Oberfläche ────────────────────────────────────────────────────────────────────
enum Screen : uint8_t { SCR_HOME, SCR_ROOM, SCR_MON, SCR_ROOMS };
static Screen screen = SCR_HOME;
static uint8_t curRoom = 0;
static uint32_t lastTouchMs = 0;
static bool dimmed = false;
static bool forceRedraw = true;

struct Pend {
  bool used;
  char id[48];
  int8_t want;     // 1 an, 0 aus
  int8_t wantBri;  // -1 egal
  uint32_t at;
};
static Pend pend[16];
static char toastMsg[64] = "";
static uint32_t toastUntil = 0;
static int8_t pendScene = -1;  // vorläufig angezeigte Szene, bis der Server sie meldet
static uint32_t pendSceneAt = 0;
static int overlayLight = -1;  // Lampe mit offener Helligkeitsauswahl (Raumansicht)
static uint32_t overlayAt = 0;

static uint32_t hHead = 0, hTile[8] = {0}, hCol[3] = {0}, hLamp[MAX_L] = {0}, hBar = 0, hOverlay = 0;

static void toast(const char* m) {
  strlcpy(toastMsg, m, sizeof toastMsg);
  toastUntil = millis() + 3500;
  logf("[ui] %s\n", m);
}

enum NetState : uint8_t { NS_WIFI, NS_SERVER, NS_HA, NS_ONLINE };
static NetState netState() {
  if (WiFi.status() != WL_CONNECTED) return NS_WIFI;
  if (!everOk || since(lastOkMs) > ONLINE_GRACE) return NS_SERVER;
  if (!ui.ok) return NS_HA;
  return NS_ONLINE;
}
static bool controlsEnabled() { return netState() == NS_ONLINE; }

static Pend* findPend(const char* id) {
  for (auto& p : pend)
    if (p.used && !strcmp(p.id, id)) return &p;
  return nullptr;
}
static void addPend(const char* id, int8_t want, int8_t wantBri) {
  Pend* p = findPend(id);
  if (!p)
    for (auto& q : pend)
      if (!q.used) { p = &q; break; }
  if (!p) return;
  p->used = true;
  strlcpy(p->id, id, sizeof p->id);
  p->want = want;
  p->wantBri = wantBri;
  p->at = millis();
}

// angezeigter Zustand einer Lampe (mit vorläufigem Wunschzustand)
static int8_t viewSt(const LightS& L, int8_t* bri = nullptr, bool* pending = nullptr) {
  int8_t st = L.st;
  if (bri) *bri = L.bri;
  if (pending) *pending = false;
  if (Pend* p = findPend(L.id)) {
    st = p->want;
    if (bri && p->wantBri >= 0) *bri = p->wantBri;
    if (pending) *pending = true;
  }
  return st;
}
static int roomOn(const RoomS& R) {
  int n = 0;
  for (int i = 0; i < R.n; i++) n += viewSt(R.l[i]) == 1;
  return n;
}
static int totalOn() {
  int n = 0;
  for (int r = 0; r < ui.nr; r++) n += roomOn(ui.r[r]);
  return n;
}

static void clockStr(char* out) {
  strcpy(out, "--:--");
  if (ui.valid && ui.t) {
    time_t t = ui.t + ui.tz + since(ui.tAt) / 1000;
    struct tm tm;
    gmtime_r(&t, &tm);
    snprintf(out, 6, "%02d:%02d", tm.tm_hour, tm.tm_min);
  }
}

static uint16_t statusColor(NetState ns) {
  return ns == NS_ONLINE ? C_GREEN : (ns == NS_HA || everOk) ? C_RED : C_AMBER;
}
static const char* statusText(NetState ns) {
  return ns == NS_WIFI ? "WLAN …" : ns == NS_SERVER ? "Server …" : ns == NS_HA ? "HA fehlt" : nullptr;
}

// ── Kopfzeilen ────────────────────────────────────────────────────────────────────────────────
// Übersicht/Monitor: Punkt · Uhr · „N an“ bzw. „Ressourcen“; rechts Knöpfe
static const int HB_MON_X = 180, HB_ALL_X = 226, HB_Y = 4, HB_H = 28;  // Übersicht: Monitor 40 × 28, Alle aus 88 × 28
static const int HB_ROOMS_X = 236;                                    // Monitor: „Räume“ 78 × 28

static void drawHeader() {
  NetState ns = netState();
  char clk[6];
  clockStr(clk);
  bool toastOn = millis() < toastUntil;
  int total = totalOn();
  struct {
    uint8_t scr, ns, room;
    char clk[6];
    int16_t total;
    bool toast;
    char tm[64];
    float T, H;
    int8_t Tq, Hq;
    bool en;
  } key;
  memset(&key, 0, sizeof key);
  key.scr = screen;
  key.ns = ns;
  key.room = curRoom;
  strcpy(key.clk, clk);
  key.total = total;
  key.toast = toastOn;
  if (toastOn) strcpy(key.tm, toastMsg);
  key.en = controlsEnabled();
  if (screen == SCR_ROOM && curRoom < ui.nr) {
    key.T = ui.r[curRoom].T, key.H = ui.r[curRoom].H, key.Tq = ui.r[curRoom].Tq, key.Hq = ui.r[curRoom].Hq;
  }
  uint32_t h = fnv(&key, sizeof key);
  if (h == hHead && !forceRedraw) return;
  hHead = h;

  auto& s = head;
  s.fillScreen(C_BG);
  int hh = screen == SCR_ROOM ? 40 : 36;
  if (toastOn) {
    cardThin(s, 4, 4, HEAD_W - 8, hh - 8, 0x3a1418, 0xff5d73);
    char t[64];
    fit(s, I12S, toastMsg, HEAD_W - 24, t, sizeof t);
    text(s, I12S, t, HEAD_W / 2, hh / 2, hex(0xffc2ca), middle_center);
    pushPart(s, 0, 0, HEAD_W, hh);
    return;
  }
  if (screen == SCR_ROOM) {
    const RoomS* R = curRoom < ui.nr ? &ui.r[curRoom] : nullptr;
    cardThin(s, 4, 4, 44, 32, 0x1b1922, 0x2e2b36);
    icon(s, IC_BACK, 4 + 14, 4 + 8, C_TEXT);
    text(s, I16B, R ? R->name : "", 54, 20, C_TEXT, middle_left);
    // rechts: Temperatur · Luftfeuchte (+ Verbindungspunkt, wenn nicht online)
    char t[12], hu[12];
    fmtDec(t, sizeof t, R ? R->T : NAN, 1);
    strcat(t, "°");
    fmtDec(hu, sizeof hu, R ? R->H : NAN, 0);
    strcat(hu, "%");
    int x = HEAD_W - 8;
    if (ns != NS_ONLINE) {
      s.fillSmoothCircle(x - 3, 20, 3, statusColor(ns));
      x -= 14;
    }
    s.setFont(&M14B.font);
    text(s, M14B, hu, x, 20, hex(R ? qHex(R->Hq) : 0x8c8894), middle_right);
    x -= s.textWidth(hu) + 6;
    text(s, M14B, t, x, 20, hex(R ? qHex(R->Tq) : 0x8c8894), middle_right);
    pushPart(s, 0, 0, HEAD_W, hh);
    return;
  }
  // Übersicht / Monitor
  s.fillSmoothCircle(13, 18, 3, statusColor(ns));
  int x = 24;
  text(s, M12S, clk, x, 18, C_TEXT, middle_left);
  s.setFont(&M12S.font);
  x += s.textWidth(clk) + 8;
  text(s, M12S, "·", x, 18, C_MUTED, middle_left);
  x += s.textWidth("·") + 8;
  if (screen == SCR_MON) {
    text(s, I13B, "Ressourcen", x, 18, C_TEXT, middle_left);
    cardThin(s, HB_ROOMS_X, HB_Y, 78, HB_H, 0x1b1922, 0x3a3644);
    icon(s, IC_HOME, HB_ROOMS_X + 12, HB_Y + 7, C_TEXT);
    text(s, I12B, "Räume", HB_ROOMS_X + 32, HB_Y + HB_H / 2, C_TEXT, middle_left);
  } else {
    const char* st = statusText(ns);
    char buf[16];
    if (st) text(s, M12S, st, x, 18, statusColor(ns), middle_left);
    else {
      snprintf(buf, sizeof buf, "%d an", total);
      text(s, M12S, buf, x, 18, total ? C_ACCENT : C_MUTED, middle_left);
    }
    cardThin(s, HB_MON_X, HB_Y, 40, HB_H, 0x1b1922, 0x3a3644);
    icon(s, IC_PULSE, HB_MON_X + 12, HB_Y + 6, C_TEXT);
    bool lit = total > 0 && key.en;
    if (lit) cardThin(s, HB_ALL_X, HB_Y, 88, HB_H, X_ACCENT, X_ACCENT);
    else cardThin(s, HB_ALL_X, HB_Y, 88, HB_H, 0x1b1922, 0x2e2b36);
    uint16_t fg = lit ? C_ON_TEXT : C_MUTED2;
    icon(s, IC_POWER, HB_ALL_X + 12, HB_Y + 7, fg);
    text(s, I12B, "Alle aus", HB_ALL_X + 32, HB_Y + HB_H / 2, fg, middle_left);
  }
  pushPart(s, 0, 0, HEAD_W, hh);
}

// ── Startseite: links Alle aus · Mitte Szenenraum · rechts Monitor ──────────
static const int COL_Y = 6, COL_H = 228, COL_L_X = 6, COL_W = 72, MID_X = 84, MID_W = 152, COL_R_X = 242;
static const int CIRC_CX = MID_W / 2, CIRC_CY = 134, CIRC_R = 38;
static const int R_TOP_H = 111, R_BOT_Y = COL_Y + R_TOP_H + 6, R_BOT_H = COL_H - R_TOP_H - 6;  // rechte Spalte: Monitor | Räume

// Fläche mit Rand an beliebiger Stelle (y darf negativ sein – Streifen-Zeichnen)
static void cardAt(LGFX_Sprite& s, int x, int y, int w, int h, uint32_t fill, uint32_t border, int r = 8) {
  s.fillSmoothRoundRect(x, y, w, h, r, hex(border));
  s.fillSmoothRoundRect(x + 1, y + 1, w - 2, h - 2, r - 1, mix(border, fill, 0.5f));
  s.fillSmoothRoundRect(x + 2, y + 2, w - 4, h - 4, r - 2, hex(fill));
}

// hohe Spalten in 96-px-Streifen über das Sprite zeichnen
static void drawStrips(int x, int y, int w, int h, void (*fn)(LGFX_Sprite&, int)) {
  for (int oy = 0; oy < h; oy += SPR_H) {
    int hh = min(SPR_H, h - oy);
    spr.fillRect(0, 0, SPR_W, SPR_H, C_BG);
    fn(spr, -oy);
    pushPart(spr, x, y + oy, w, hh);
  }
}

static int sceneRoomIdx() {
  if (!ui.sc.have) return -1;
  for (int i = 0; i < ui.nr; i++)
    if (!strcmp(ui.r[i].name, ui.sc.room)) return i;
  return -1;
}
static int8_t viewScene() { return pendScene >= 0 ? pendScene : ui.sc.cur; }
static bool allLit() { return totalOn() > 0 && controlsEnabled(); }

static void colLeft(LGFX_Sprite& s, int oy) {
  bool lit = allLit();
  cardAt(s, 0, oy, COL_W, COL_H, lit ? X_ACCENT : 0x1b1922, lit ? X_ACCENT : 0x2e2b36);
  uint16_t fg = lit ? C_ON_TEXT : C_MUTED2;
  icon(s, IC_POWER_L, (COL_W - 26) / 2, oy + 84, fg);
  text(s, I16B, "Alle", COL_W / 2, oy + 130, fg, middle_center);
  text(s, I16B, "aus", COL_W / 2, oy + 149, fg, middle_center);
}

static void colRight(LGFX_Sprite& s, int oy) {  // oben Monitor (mit Uhr)
  cardAt(s, 0, oy, COL_W, R_TOP_H, 0x1b1922, 0x3a3644);
  char clk[6];
  clockStr(clk);
  s.fillSmoothCircle(14, oy + 20, 3, statusColor(netState()));
  text(s, M12S, clk, 42, oy + 20, C_TEXT, middle_center);
  icon(s, IC_PULSE_L, (COL_W - 24) / 2, oy + 42, C_TEXT);
  text(s, I13B, "Monitor", COL_W / 2, oy + 88, C_TEXT, middle_center);
}

static void colRightBottom(LGFX_Sprite& s, int oy) {  // unten Räume (Temperaturen)
  cardAt(s, 0, oy, COL_W, R_BOT_H, 0x1b1922, 0x3a3644);
  icon(s, IC_THERMO, (COL_W - 24) / 2, oy + 28, C_TEXT);
  text(s, I13B, "Räume", COL_W / 2, oy + 72, C_TEXT, middle_center);
}

static void colMid(LGFX_Sprite& s, int oy) {
  int ri = sceneRoomIdx();
  const RoomS* R = ri >= 0 ? &ui.r[ri] : nullptr;
  int on = R ? roomOn(*R) : 0;
  bool lit = on > 0, pend = pendScene >= 0;
  bool stale = netState() != NS_ONLINE;
  cardAt(s, 0, oy, MID_W, COL_H, lit ? 0x1d1712 : 0x17151c, pend ? 0x4a9eff : lit ? X_ACCENT : 0x2a2730);
  // Titel: Raum + n/m
  char cnt[8];
  snprintf(cnt, sizeof cnt, "%d/%d", on, R ? R->n : 0);
  const char* name = R ? R->name : (ui.sc.have ? ui.sc.room : "–");
  s.setFont(&I18B.font);
  int w1 = s.textWidth(name);
  s.setFont(&M12S.font);
  int w2 = s.textWidth(cnt);
  int x0 = (MID_W - (w1 + 8 + w2)) / 2;
  text(s, I18B, name, x0, oy + 32, C_TEXT, middle_left);
  text(s, M12S, cnt, x0 + w1 + 8, oy + 33, lit ? C_ACCENT : C_MUTED2, middle_left);
  // Temperatur · Luftfeuchte (zentriert)
  char t[12], hu[12];
  fmtDec(t, sizeof t, R ? R->T : NAN, 1);
  fmtDec(hu, sizeof hu, R ? R->H : NAN, 0);
  uint16_t tc = (stale || !R) ? C_MUTED2 : hex(qHex(R->Tq)), hc = (stale || !R) ? C_MUTED2 : hex(qHex(R->Hq));
  s.setFont(&M24B.font);
  int wt = s.textWidth(t);
  s.setFont(&M11S.font);
  int wc = s.textWidth("°C");
  s.setFont(&M15S.font);
  int wh = s.textWidth(hu);
  s.setFont(&M10.font);
  int wp = s.textWidth("%");
  int x = (MID_W - (wt + 2 + wc + 8 + wh + 1 + wp)) / 2, base = oy + 80;
  text(s, M24B, t, x, base, tc, baseline_left);
  x += wt + 2;
  text(s, M11S, "°C", x, base, C_MUTED, baseline_left);
  x += wc + 8;
  text(s, M15S, hu, x, base, hc, baseline_left);
  text(s, M10, "%", x + wh + 1, base, C_MUTED, baseline_left);
  // großer runder Knopf
  int cy = oy + CIRC_CY;
  if (lit) {
    s.fillSmoothCircle(CIRC_CX, cy, CIRC_R + 5, mix(0x1d1712, X_ACCENT, 0.15f));
    s.fillSmoothCircle(CIRC_CX, cy, CIRC_R + 2, mix(0x1d1712, X_ACCENT, 0.35f));
    s.fillSmoothCircle(CIRC_CX, cy, CIRC_R, pend ? mix(X_ACCENT, 0x4a9eff, 0.3f) : C_ACCENT);
  } else {
    s.fillSmoothCircle(CIRC_CX, cy, CIRC_R, pend ? C_BLUE : C_BTN_BD);
    s.fillSmoothCircle(CIRC_CX, cy, CIRC_R - 2, C_BTN);
  }
  icon(s, IC_BULB_L, CIRC_CX - 17, cy - 17, lit ? C_ON_TEXT : (stale ? C_MUTED2 : C_MUTED));
  // Szene, Hinweis, Punkte
  int8_t cur = viewScene();
  const char* sname = !ui.sc.have ? "" : cur >= 0 && cur < ui.sc.n ? ui.sc.names[cur] : "Eigene";
  text(s, I13B, sname, MID_W / 2, oy + 187, (cur > 0 && !stale) ? C_ACCENT : C_MUTED, middle_center);
  char hint[64];
  uint16_t hcol = C_MUTED2;
  if (millis() < toastUntil) {
    fit(s, M10, toastMsg, MID_W - 12, hint, sizeof hint);
    hcol = C_RED;
  } else if (stale) {
    strlcpy(hint, statusText(netState()) ? statusText(netState()) : "offline", sizeof hint);
    hcol = C_RED;
  } else strlcpy(hint, "halten: Einzellampen", sizeof hint);
  text(s, M10, hint, MID_W / 2, oy + 205, hcol, middle_center);
  int n = ui.sc.have ? ui.sc.n : 0;
  if (n) {
    int tw = (n - 1) * 12 + 18, dx = (MID_W - tw) / 2, dy = oy + 219;
    for (int i = 0; i < n; i++) {
      if (i == cur) {
        s.fillSmoothRoundRect(dx, dy - 3, 18, 6, 3, C_TEXT);
        dx += 18 + 6;
      } else {
        s.fillSmoothCircle(dx + 3, dy, 3, C_DOT_OFF);
        dx += 12;
      }
    }
  }
}

static void drawHome() {
  int ri = sceneRoomIdx();
  const RoomS* R = ri >= 0 ? &ui.r[ri] : nullptr;
  char clk[6];
  clockStr(clk);
  struct {
    bool lit, en;
    uint8_t ns;
  } kl = {allLit(), controlsEnabled(), (uint8_t)netState()};
  struct {
    char clk[6];
    uint8_t ns;
  } kr;
  memset(&kr, 0, sizeof kr);
  strcpy(kr.clk, clk);
  kr.ns = netState();
  struct {
    int8_t st[MAX_L], cur, pend, Tq, Hq;
    float T, H;
    uint8_t n, ns, scn;
    bool toast;
    char tm[64];
  } km;
  memset(&km, 0, sizeof km);
  if (R) {
    km.n = R->n;
    for (int i = 0; i < R->n; i++) km.st[i] = viewSt(R->l[i]);
    km.T = R->T, km.H = R->H, km.Tq = R->Tq, km.Hq = R->Hq;
  }
  km.cur = ui.sc.cur;
  km.pend = pendScene;
  km.scn = ui.sc.n;
  km.ns = netState();
  km.toast = millis() < toastUntil;
  if (km.toast) strcpy(km.tm, toastMsg);
  uint32_t h0 = fnv(&kl, sizeof kl), h1 = fnv(&km, sizeof km), h2 = fnv(&kr, sizeof kr);
  if (h0 != hCol[0] || forceRedraw) drawStrips(COL_L_X, COL_Y, COL_W, COL_H, colLeft), hCol[0] = h0;
  if (h1 != hCol[1] || forceRedraw) drawStrips(MID_X, COL_Y, MID_W, COL_H, colMid), hCol[1] = h1;
  if (h2 != hCol[2] || forceRedraw) {
    drawStrips(COL_R_X, COL_Y, COL_W, R_TOP_H, colRight);
    drawStrips(COL_R_X, R_BOT_Y, COL_W, R_BOT_H, colRightBottom);
    hCol[2] = h2;
  }
}

// ── Raumansicht: Lampen 151 × 44, Leiste unten ────────────────────────────────────────────────
static const int LAMP_W = 151, LAMP_H = 44, LAMP_Y0 = 40, BAR_Y = 192;
static void lampXY(int i, int& x, int& y) {
  x = 6 + (i % 2) * (LAMP_W + 6);
  y = LAMP_Y0 + (i / 2) * (LAMP_H + 5);
}

static void drawLamp(int i) {
  const RoomS* R = curRoom < ui.nr ? &ui.r[curRoom] : nullptr;
  bool exists = R && i < R->n;
  struct {
    bool exists, en, pending;
    int8_t st, bri;
    uint8_t fl;
    char name[24];
  } key;
  memset(&key, 0, sizeof key);
  key.exists = exists;
  key.en = controlsEnabled();
  if (exists) {
    key.st = viewSt(R->l[i], &key.bri, &key.pending);
    key.fl = R->l[i].fl;
    strcpy(key.name, R->l[i].name);
  }
  uint32_t h = fnv(&key, sizeof key);
  if (h == hLamp[i] && !forceRedraw) return;
  hLamp[i] = h;

  int x, y;
  lampXY(i, x, y);
  auto& s = spr;
  if (!exists) {
    s.fillRect(0, 0, LAMP_W, LAMP_H, C_BG);
    pushPart(s, x, y, LAMP_W, LAMP_H);
    return;
  }
  bool on = key.st == 1, na = key.st < 0;
  card(s, LAMP_W, LAMP_H, on ? 0x2a1d10 : 0x17151c, key.pending ? 0x4a9eff : on ? X_ACCENT : 0x2a2730);
  int cy = LAMP_H / 2;
  if (on) {  // leuchtender Punkt
    s.fillSmoothCircle(15, cy, 8, mix(0x2a1d10, X_ACCENT, 0.18f));
    s.fillSmoothCircle(15, cy, 7, mix(0x2a1d10, X_ACCENT, 0.35f));
    s.fillSmoothCircle(15, cy, 5, C_ACCENT);
  } else {
    s.fillSmoothCircle(15, cy, 5, na ? C_TILE_BD : C_DOT_OFF);
    s.fillSmoothCircle(15, cy, 3, C_TILE);
  }
  // Zustand rechts
  char st[16];
  if (na) strcpy(st, "—");
  else if (key.pending) strcpy(st, "…");
  else if (on && key.bri > 0 && key.bri < 100) snprintf(st, sizeof st, "%d%%", key.bri);
  else strcpy(st, on ? "AN" : "AUS");
  if (key.fl & 1 && !na && !key.pending) strcat(st, "~");  // Funksteckdose: Zustand nur angenommen
  uint16_t sc = on ? C_ACCENT : C_MUTED2;
  text(s, M11S, st, LAMP_W - 10, cy, sc, middle_right);
  s.setFont(&M11S.font);
  int sw = s.textWidth(st);
  char nm[40];
  fit(s, I12S, key.name, LAMP_W - 28 - sw - 16, nm, sizeof nm);
  text(s, I12S, nm, 28, cy, na || !key.en ? C_MUTED2 : C_TEXT, middle_left);
  pushPart(s, x, y, LAMP_W, LAMP_H);
}

static void drawRoomBar() {
  const RoomS* R = curRoom < ui.nr ? &ui.r[curRoom] : nullptr;
  int total = totalOn();
  bool anyHere = R && roomOn(*R) > 0, en = controlsEnabled();
  struct {
    uint8_t room;
    bool anyHere, lit, en;
  } key = {curRoom, anyHere, total > 0, en};
  uint32_t h = fnv(&key, sizeof key);
  if (h == hBar && !forceRedraw) return;
  hBar = h;
  auto& s = spr;
  const int W = 151, H = 38, Y = BAR_Y + 4;
  // links: Raum an/aus
  s.fillRect(0, 0, W, H, C_BG);
  cardThin(s, 0, 0, W, H, 0x1b1922, 0x3a3644);
  char t[32];
  snprintf(t, sizeof t, "%s %s", R ? R->name : "", anyHere ? "aus" : "an");
  s.setFont(&I13B.font);
  int tw = s.textWidth(t) + 20;
  icon(s, IC_BULB14, (W - tw) / 2, H / 2 - 7, en ? C_TEXT : C_MUTED2);
  text(s, I13B, t, (W - tw) / 2 + 20, H / 2, en ? C_TEXT : C_MUTED2, middle_left);
  pushPart(s, 6, Y, W, H);
  // rechts: Alle aus
  bool lit = total > 0 && en;
  s.fillRect(0, 0, W, H, C_BG);
  if (lit) cardThin(s, 0, 0, W, H, X_ACCENT, X_ACCENT);
  else cardThin(s, 0, 0, W, H, 0x1b1922, 0x2e2b36);
  uint16_t fg = lit ? C_ON_TEXT : C_MUTED2;
  tw = s.textWidth("Alle aus") + 20;
  icon(s, IC_POWER, (W - tw) / 2, H / 2 - 7, fg);
  text(s, I13B, "Alle aus", (W - tw) / 2 + 20, H / 2, fg, middle_left);
  pushPart(s, 6 + W + 6, Y, W, H);
}

// Helligkeitsauswahl (langes Drücken auf eine dimmbare Lampe) – ersetzt die Lampenliste
static const int OV_STEPS[5] = {20, 40, 60, 80, 100};
static void ovRect(int k, int& x, int& y, int& w, int& h) {  // 0–4 Stufen, 5 Aus, 6 Fertig
  if (k < 5) { w = 57; h = 44; x = 6 + k * 63; y = 70; }
  else { w = 151; h = 44; x = k == 5 ? 6 : 163; y = 122; }
}
static void drawOverlay() {
  const RoomS* R = curRoom < ui.nr ? &ui.r[curRoom] : nullptr;
  if (!R || overlayLight < 0 || overlayLight >= R->n) { overlayLight = -1; return; }
  const LightS& L = R->l[overlayLight];
  int8_t bri;
  bool pending;
  int8_t st = viewSt(L, &bri, &pending);
  struct { int8_t st, bri; bool pending, en; char name[24]; } key;
  memset(&key, 0, sizeof key);
  key.st = st; key.bri = bri; key.pending = pending; key.en = controlsEnabled();
  strcpy(key.name, L.name);
  uint32_t h = fnv(&key, sizeof key);
  if (h == hOverlay && !forceRedraw) return;
  hOverlay = h;
  lcd.fillRect(0, LAMP_Y0, 320, BAR_Y - LAMP_Y0, C_BG);
  auto& s = spr;
  // Titelzeile (über die ganze Breite, daher im Kopfzeilen-Sprite)
  char t[48], f[48];
  snprintf(t, sizeof t, "%s · Helligkeit", L.name);
  head.fillScreen(C_BG);
  fit(head, I12S, t, 300, f, sizeof f);
  text(head, I12S, f, 10, 12, C_MUTED, middle_left);
  pushPart(head, 0, LAMP_Y0 + 6, HEAD_W, 24);
  for (int k = 0; k < 7; k++) {
    int x, y, w, hh;
    ovRect(k, x, y, w, hh);
    bool act = k < 5 ? (st == 1 && abs(bri - OV_STEPS[k]) <= 10) : (k == 5 && st == 0);
    s.fillRect(0, 0, w, hh, C_BG);
    card(s, w, hh, act ? 0x2a1d10 : 0x17151c, act ? X_ACCENT : 0x2a2730);
    char b[12];
    if (k < 5) snprintf(b, sizeof b, "%d%%", OV_STEPS[k]);
    else strcpy(b, k == 5 ? "Aus" : "Fertig");
    text(s, k < 5 ? M11S : I12B, b, w / 2, hh / 2, act ? C_ACCENT : (key.en || k == 6 ? C_TEXT : C_MUTED2), middle_center);
    pushPart(s, x, y, w, hh);
  }
}

// ── Monitor (dicht): Kopfzeile + 7 Kacheln ────────────────────────────────────────────────────
static const int MON_HEAD_H = 26;
struct MonRect { int x, y, w, h; };
static const MonRect MON[7] = {{5, 28, 152, 66},  {163, 28, 152, 66}, {5, 98, 152, 66}, {163, 98, 152, 66},
                               {5, 168, 100, 68}, {110, 168, 100, 68}, {215, 168, 100, 68}};
static uint32_t lvlHex(int p) { return p >= 85 ? 0xff5d73 : p >= 65 ? 0xe8a93a : 0x4ccd7a; }

static void spark(LGFX_Sprite& s, int x, int y, int w, int h, const uint8_t* d, int n, uint32_t col, uint32_t bg) {
  if (n < 2) return;
  uint16_t fill = mix(bg, col, 0.22f), line = hex(col);
  int px = -1, py = 0;
  for (int i = 0; i < w; i++) {
    float f = (float)i * (n - 1) / (w - 1);
    int k = (int)f;
    float v = d[k] + (k + 1 < n ? (d[k + 1] - d[k]) * (f - k) : 0);
    int yy = y + h - 1 - (int)(v * (h - 1) / 100.0f);
    s.drawFastVLine(x + i, yy, y + h - yy, fill);
    if (px >= 0) s.drawLine(px, py, x + i, yy, line);
    px = x + i, py = yy;
  }
}

static void fmtUp(char* out, size_t n, uint32_t up) {
  uint32_t d = up / 86400, h = (up % 86400) / 3600, m = (up % 3600) / 60;
  if (d) snprintf(out, n, "up %luT %luh", (unsigned long)d, (unsigned long)h);
  else snprintf(out, n, "up %luh %lum", (unsigned long)h, (unsigned long)m);
}

// einfacher Zeilenumbruch nach Wörtern (max. 3 Zeilen)
static int wrap3(LGFX_Sprite& s, const VFont& f, const char* in, int maxW, char out[3][40]) {
  s.setFont(&f.font);
  int nl = 0;
  out[0][0] = 0;
  const char* p = in;
  while (*p && nl < 3) {
    const char* sp = strchr(p, ' ');
    int wl = sp ? sp - p : strlen(p);
    char cand[80];
    snprintf(cand, sizeof cand, "%s%s%.*s", out[nl], out[nl][0] ? " " : "", wl, p);
    if (s.textWidth(cand) <= maxW || !out[nl][0]) strlcpy(out[nl], cand, 40);
    else {
      if (++nl >= 3) break;
      snprintf(out[nl], 40, "%.*s", wl, p);
    }
    p += wl;
    while (*p == ' ') p++;
  }
  if (*p && nl >= 3) {  // abgeschnitten → … an die letzte Zeile
    char t[40];
    fit(s, f, (String(out[2]) + " " + p).c_str(), maxW, t, sizeof t);
    strlcpy(out[2], t, 40);
  }
  return min(nl + 1, 3);
}

static void drawMonHead(bool rooms = false) {
  const MetricsS& M = ui.m;
  NetState ns = netState();
  char clk[6], up[24];
  clockStr(clk);
  fmtUp(up, sizeof up, M.up);
  bool toastOn = millis() < toastUntil;
  struct { char clk[6], up[24]; uint8_t ns; bool toast, rooms; char tm[64]; } key;
  memset(&key, 0, sizeof key);
  key.rooms = rooms;
  strcpy(key.clk, clk);
  strcpy(key.up, up);
  key.ns = ns;
  key.toast = toastOn;
  if (toastOn) strcpy(key.tm, toastMsg);
  uint32_t h = fnv(&key, sizeof key);
  if (h == hHead && !forceRedraw) return;
  hHead = h;
  auto& s = head;
  s.fillScreen(C_BG);
  cardThin(s, 4, 2, 76, 22, 0x1b1922, 0x3a3644);
  icon(s, IC_BACK, 6, 5, C_TEXT);
  text(s, I12B, "Zurück", 24, 13, C_TEXT, middle_left);
  if (toastOn) {
    char t[64];
    fit(s, I12S, toastMsg, 230, t, sizeof t);
    text(s, I12S, t, 88, 13, C_RED, middle_left);
  } else {
    const char* title = rooms ? "Räume" : "pve";
    text(s, I13B, title, 88, 13, C_TEXT, middle_left);
    s.setFont(&I13B.font);
    text(s, M11S, rooms ? "Temp · LF" : (M.have ? up : ""), 88 + s.textWidth(title) + 8, 13, C_MUTED,
         middle_left);
  }
  text(s, M12S, clk, 302, 13, C_TEXT, middle_right);
  s.fillSmoothCircle(311, 13, 3, statusColor(ns));
  pushPart(s, 0, 0, HEAD_W, MON_HEAD_H);
}

static void drawMonTile(int i) {
  const MetricsS& M = ui.m;
  bool stale = netState() != NS_ONLINE || !M.have;
  uint32_t h = fnv(&M, sizeof M, fnv(&stale, 1, i * 7919u + 1));
  if (h == hTile[i] && !forceRedraw) return;
  hTile[i] = h;
  const MonRect& r = MON[i];
  auto& s = spr;
  s.fillRect(0, 0, SPR_W, SPR_H, C_BG);
  cardAt(s, 0, 0, r.w, r.h, 0x17151c, 0x2a2730, 6);
  const int L = 8, R = r.w - 8;
  auto valc = [&](uint32_t c) { return stale ? C_MUTED2 : hex(c); };
  char a[32], b[32], c[32];
  switch (i) {
    case 0: {  // CPU
      text(s, M11S, "CPU", L, 11, C_MUTED, middle_left);
      char ld[8];
      fmtDec(ld, sizeof ld, M.load, 1);
      if (M.cpuTemp > -100) snprintf(a, sizeof a, "%d°C · L%s", M.cpuTemp, ld);
      else snprintf(a, sizeof a, "L%s", ld);
      text(s, M11S, a, R, 11, C_MUTED, middle_right);
      snprintf(b, sizeof b, "%d", max<int>(0, M.cpuPct));
      text(s, M24B, b, L, 42, valc(lvlHex(M.cpuPct)), baseline_left);
      s.setFont(&M24B.font);
      text(s, M11S, "%", L + s.textWidth(b) + 2, 42, C_MUTED, baseline_left);
      snprintf(c, sizeof c, "%d Kerne", M.cores);
      text(s, M10, c, R, 40, C_MUTED2, baseline_right);
      spark(s, L, 47, R - L, 14, M.spCpu, M.nCpu, stale ? 0x8c8894 : lvlHex(M.cpuPct), 0x17151c);
      break;
    }
    case 1: {  // RAM
      text(s, M11S, "RAM", L, 11, C_MUTED, middle_left);
      char sw[8];
      fmtDec(sw, sizeof sw, M.swap, 1);
      snprintf(a, sizeof a, "Swap %s G", sw);
      text(s, M11S, a, R, 11, C_MUTED, middle_right);
      snprintf(b, sizeof b, "%d", max<int>(0, M.ramPct));
      text(s, M24B, b, L, 42, valc(lvlHex(M.ramPct)), baseline_left);
      s.setFont(&M24B.font);
      text(s, M11S, "%", L + s.textWidth(b) + 2, 42, C_MUTED, baseline_left);
      char u[8];
      fmtDec(u, sizeof u, M.ramUsed, 1);
      snprintf(c, sizeof c, "%s/%d G", u, M.ramTotal);
      text(s, M11S, c, R, 40, C_MUTED, baseline_right);
      spark(s, L, 47, R - L, 14, M.spMem, M.nMem, stale ? 0x8c8894 : lvlHex(M.ramPct), 0x17151c);
      break;
    }
    case 2: {  // WAN
      text(s, M11S, "WAN", L, 11, C_MUTED, middle_left);
      snprintf(a, sizeof a, "DSL %d/%d", M.syncD, M.syncU);
      text(s, M11S, M.net ? a : "", R, 11, C_MUTED, middle_right);
      fmtDec(b, sizeof b, M.net ? M.down : NAN, 1);
      text(s, M24B, b, L, 42, valc(0x4a9eff), baseline_left);
      s.setFont(&M24B.font);
      text(s, M11S, "MB/s ↓", L + s.textWidth(b) + 3, 42, C_MUTED, baseline_left);
      char u[8];
      fmtDec(u, sizeof u, M.net ? M.upl : NAN, 1);
      snprintf(c, sizeof c, "↑ %s", u);
      text(s, M11S, c, R, 40, C_MUTED, baseline_right);
      spark(s, L, 47, R - L, 14, M.spDown, M.nDown, stale ? 0x8c8894 : 0x4a9eff, 0x17151c);
      break;
    }
    case 3: {  // DISK
      text(s, M11S, "DISK", L, 11, C_MUTED, middle_left);
      if (M.nvme > -100) snprintf(a, sizeof a, "NVMe %d°C", M.nvme);
      else a[0] = 0;
      text(s, M11S, a, R, 11, C_MUTED, middle_right);
      for (int k = 0; k < M.nd; k++) {
        int y = 32 + k * 20;
        snprintf(b, sizeof b, "%s %d%%", M.dLabel[k], M.dPct[k]);
        text(s, M11S, b, L, y, valc(lvlHex(M.dPct[k])), baseline_left);
        snprintf(c, sizeof c, "%d/%d G", M.dUsed[k], M.dTotal[k]);
        text(s, M10, c, R, y, C_MUTED2, baseline_right);
        s.fillSmoothRoundRect(L, y + 4, R - L, 4, 2, C_TILE_BD);
        int bw = (R - L) * constrain(M.dPct[k], 0, 100) / 100;
        if (bw >= 4) s.fillSmoothRoundRect(L, y + 4, bw, 4, 2, valc(lvlHex(M.dPct[k])));
      }
      break;
    }
    case 4: {  // Gäste
      text(s, M11S, "GÄSTE", L, 11, C_MUTED, middle_left);
      snprintf(a, sizeof a, "%d/%d", M.gRun, M.gTot);
      text(s, M11S, a, R, 11, valc(M.gRun == M.gTot ? 0x4ccd7a : 0xe8a93a), middle_right);
      for (int k = 0; k < M.nTop; k++) {
        int y = 32 + k * 14;
        char cpu[8], nm[16];
        fmtDec(cpu, sizeof cpu, M.topCpu[k], 1);
        strcat(cpu, "%");
        s.setFont(&M10.font);
        int cw = s.textWidth(cpu);
        fit(s, M10, M.top[k], R - L - cw - 4, nm, sizeof nm);
        text(s, M10, nm, L, y, C_TEXT, baseline_left);
        text(s, M10, cpu, R, y, C_MUTED2, baseline_right);
      }
      break;
    }
    case 5: {  // zweiter Host
      for (char* q = strcpy(a, M.h2 ? M.h2name : "pve2"); *q; q++) *q = toupper(*q);
      text(s, M11S, a, L, 11, C_MUTED, middle_left);
      s.fillSmoothCircle(R - 3, 11, 3, !M.h2 ? C_MUTED2 : M.h2on ? C_GREEN : C_RED);
      if (M.h2) {
        snprintf(b, sizeof b, "CPU %d%% RAM %d%%", max<int>(0, M.h2cpu), max<int>(0, M.h2ram));
        text(s, M10, b, L, 32, stale ? C_MUTED2 : C_TEXT, baseline_left);
        if (M.gpuUtil > -100) snprintf(c, sizeof c, "%s %d%%", M.gpu, M.gpuUtil);
        else strlcpy(c, M.gpu, sizeof c);
        text(s, M10, c, L, 46, stale ? C_MUTED2 : C_TEXT, baseline_left);
        char gm[8];
        fmtDec(gm, sizeof gm, M.gpuMem, 1);
        if (M.gpuTemp > -100) snprintf(b, sizeof b, "%d°C  %s/%dG", M.gpuTemp, gm, M.gpuMemT);
        else snprintf(b, sizeof b, "%s/%dG", gm, M.gpuMemT);
        text(s, M10, b, L, 60, C_MUTED2, baseline_left);
      }
      break;
    }
    default: {  // Hinweise
      text(s, M11S, "HINWEISE", L, 11, C_MUTED, middle_left);
      snprintf(a, sizeof a, "%d", M.alN);
      uint32_t ac = M.alN == 0 ? 0x4ccd7a : strcmp(M.alLvl, "warn") ? 0xff5d73 : 0xe8a93a;
      text(s, M11S, a, R, 11, valc(ac), middle_right);
      if (M.alN == 0) text(s, M10, M.have ? "alles ok" : "", L, 32, valc(0x4ccd7a), baseline_left);
      else {
        char lines[3][40];
        int n = wrap3(s, M10, M.alText, R - L, lines);
        for (int k = 0; k < n; k++) text(s, M10, lines[k], L, 32 + k * 14, valc(ac), baseline_left);
      }
      break;
    }
  }
  pushPart(s, r.x, r.y, r.w, r.h);
}

// ── Räume-Übersicht (nur Anzeige): 2 × 2 Kacheln ──────────────────────────────────────────────
static void drawClimateTile(int i) {
  const RoomS* R = i < ui.nr ? &ui.r[i] : nullptr;
  bool stale = netState() != NS_ONLINE;
  struct { bool have, stale; char name[16]; float T, H; int8_t Tq, Hq, door, on, n; } key;
  memset(&key, 0, sizeof key);
  key.have = R != nullptr;
  key.stale = stale;
  if (R) {
    strcpy(key.name, R->name);
    key.T = R->T, key.H = R->H, key.Tq = R->Tq, key.Hq = R->Hq;
    key.door = R->door ? ui.door : -2;
    key.on = roomOn(*R);
    key.n = R->n;
  }
  uint32_t h = fnv(&key, sizeof key);
  if (h == hTile[i] && !forceRedraw) return;
  hTile[i] = h;
  const int W = 152, H = 96, x = i % 2 ? 163 : 5, y = i / 2 ? 134 : 32;
  auto& s = spr;
  s.fillRect(0, 0, SPR_W, SPR_H, C_BG);
  if (!R) return pushPart(s, x, y, W, H);
  cardAt(s, 0, 0, W, H, 0x17151c, 0x2a2730, 6);
  text(s, I16B, R->name, 10, 17, C_TEXT, middle_left);
  // rechts oben: Tür (Flur) oder Lampen an/gesamt
  if (R->door && ui.door >= 0) {
    bool open = ui.door == 1;
    uint16_t dc = stale ? C_MUTED2 : open ? C_RED : C_GREEN;
    const char* dt = open ? "offen" : "zu";
    text(s, M11S, dt, W - 10, 17, dc, middle_right);
    s.setFont(&M11S.font);
    icon(s, open ? IC_SHIELD_ALERT : IC_SHIELD, W - 10 - s.textWidth(dt) - 14, 17 - 6, dc);
  } else if (R->n) {
    char b[8];
    snprintf(b, sizeof b, "%d/%d", key.on, R->n);
    uint16_t bc = key.on ? C_ACCENT : C_MUTED2;
    text(s, M11S, b, W - 10, 17, bc, middle_right);
    s.setFont(&M11S.font);
    icon(s, IC_BULB11, W - 10 - s.textWidth(b) - 14, 17 - 6, bc);
  }
  char t[12], hu[12];
  fmtDec(t, sizeof t, R->T, 1);
  fmtDec(hu, sizeof hu, R->H, 0);
  uint16_t tc = stale ? C_MUTED2 : hex(qHex(R->Tq)), hc = stale ? C_MUTED2 : hex(qHex(R->Hq));
  text(s, M24B, t, 10, 60, tc, baseline_left);
  s.setFont(&M24B.font);
  text(s, M11S, "°C", 10 + s.textWidth(t) + 2, 60, C_MUTED, baseline_left);
  text(s, M10, "%", W - 10, 60, C_MUTED, baseline_right);
  s.setFont(&M10.font);
  int pw = s.textWidth("%") + 1;
  text(s, M24B, hu, W - 10 - pw, 60, hc, baseline_right);
  // Bewertung
  auto q = [](int8_t v) { return v == 0 ? "optimal" : v == 1 ? "grenzw." : v == 2 ? "außerhalb" : "–"; };
  text(s, M10, q(R->Tq), 10, 80, tc, middle_left);
  text(s, M10, q(R->Hq), W - 10, 80, hc, middle_right);
  pushPart(s, x, y, W, H);
}

static void render() {
  static Screen lastScreen = (Screen)255;
  static int lastOverlay = -2;
  if (screen != lastScreen || (overlayLight >= 0) != (lastOverlay >= 0)) {
    lcd.fillScreen(C_BG);
    lastScreen = screen;
    lastOverlay = overlayLight;
    forceRedraw = true;
  }
  if (screen == SCR_HOME) {
    drawHome();
  } else if (screen == SCR_MON) {
    drawMonHead();
    for (int i = 0; i < 7; i++) drawMonTile(i);
  } else if (screen == SCR_ROOMS) {
    drawMonHead(true);
    for (int i = 0; i < 4; i++) drawClimateTile(i);
  } else {
    drawHeader();
    if (overlayLight >= 0) drawOverlay();
    else
      for (int i = 0; i < MAX_L; i++) drawLamp(i);
    drawRoomBar();
  }
  forceRedraw = false;
}

static void go(Screen s, int room = -1) {
  screen = s;
  if (room >= 0) curRoom = room;
  overlayLight = -1;
  memset(hTile, 0, sizeof hTile);
  memset(hCol, 0, sizeof hCol);
  hHead = 0;
  forceRedraw = true;
}

// ── Bedienung ─────────────────────────────────────────────────────────────────────────────────
static bool queueCmd(CmdKind kind, const char* id, const char* a, int b) {
  if (!controlsEnabled()) {
    toast(netState() == NS_HA ? "Home Assistant nicht erreichbar" : "Keine Verbindung");
    return false;
  }
  Cmd c = {};
  c.kind = kind;
  strlcpy(c.id, id, sizeof c.id);
  strlcpy(c.a, a, sizeof c.a);
  c.b = b;
  c.at = millis();
  if (xQueueSend(cmdQ, &c, 0) != pdTRUE) {
    toast("Zu viele Befehle – kurz warten");
    return false;
  }
  return true;
}

static void cmdLight(const LightS& L, bool on) {
  if (queueCmd(CMD_LIGHT, L.id, on ? "on" : "off", 0)) addPend(L.id, on, -1);
}
static void cmdRoom(const RoomS& R, bool on) {
  if (!queueCmd(CMD_ROOM, R.name, on ? "on" : "off", 0)) return;
  for (int i = 0; i < R.n; i++)
    if (R.l[i].st >= 0) addPend(R.l[i].id, on, -1);
}
static void cmdAllOff() {
  if (!queueCmd(CMD_ALL, "", "off", 0)) return;
  for (int r = 0; r < ui.nr; r++)
    for (int i = 0; i < ui.r[r].n; i++)
      if (viewSt(ui.r[r].l[i]) == 1 || (ui.r[r].l[i].fl & 1)) addPend(ui.r[r].l[i].id, 0, -1);
}

static void cmdNextScene() {
  if (!ui.sc.have || ui.sc.n < 2) return toast("Keine Szenen");
  int8_t cur = viewScene();
  int8_t next = (cur < 0 || cur + 1 >= ui.sc.n) ? (cur < 0 ? 1 : 0) : cur + 1;  // Aus → Morgen → … → Aus
  if (!queueCmd(CMD_SCENE, ui.sc.names[next], "", 0)) return;
  pendScene = next;
  pendSceneAt = millis();
}

static bool hit(int x, int y, int bx, int by, int bw, int bh) { return x >= bx && x < bx + bw && y >= by && y < by + bh; }

static void onTap(int x, int y) {
  logf("[tap] x=%d y=%d screen=%d\n", x, y, screen);
  if (screen == SCR_HOME) {
    if (x < MID_X - 2) {  // linke Spalte: Alle aus
      if (totalOn() == 0) return toast("Schon alles aus");
      return cmdAllOff();
    }
    if (x > MID_X + MID_W + 2) return go(y < R_BOT_Y - 3 ? SCR_MON : SCR_ROOMS);  // rechte Spalte: oben | unten
    if (y > 84 && y < 200) return cmdNextScene();   // runder Knopf (großzügig)
    return;
  }
  if (screen == SCR_MON || screen == SCR_ROOMS) {
    if (y < 34 && x < 120) return go(SCR_HOME);
    return;
  }
  // Raumansicht
  const RoomS* R = curRoom < ui.nr ? &ui.r[curRoom] : nullptr;
  if (hit(x, y, 0, 0, 70, 40) && overlayLight < 0) return go(SCR_HOME);
  if (hit(x, y, 0, 0, 70, 40)) {  // Helligkeitsauswahl offen: Zurück schließt erst die Auswahl
    overlayLight = -1;
    forceRedraw = true;
    return;
  }
  if (!R) return;
  if (y >= BAR_Y) {
    if (x < 160) return cmdRoom(*R, roomOn(*R) == 0);
    if (totalOn() == 0) return toast("Alle Lampen sind schon aus");
    return cmdAllOff();
  }
  if (overlayLight >= 0) {
    overlayAt = millis();
    if (overlayLight >= R->n) return go(SCR_ROOM);
    const LightS& L = R->l[overlayLight];
    for (int k = 0; k < 7; k++) {
      int bx, by, bw, bh;
      ovRect(k, bx, by, bw, bh);
      if (hit(x, y, bx, by, bw, bh)) {
        if (k == 6) {
          overlayLight = -1;
          forceRedraw = true;
          return;
        }
        if (k == 5) cmdLight(L, false);
        else if (queueCmd(CMD_LIGHT, L.id, "bri", OV_STEPS[k])) addPend(L.id, 1, OV_STEPS[k]);
        return;
      }
    }
    return;
  }
  for (int i = 0; i < R->n; i++) {
    int bx, by;
    lampXY(i, bx, by);
    if (hit(x, y, bx, by, LAMP_W, LAMP_H)) {
      const LightS& L = R->l[i];
      int8_t st = viewSt(L);
      if (st < 0) return toast("Lampe nicht erreichbar");
      return cmdLight(L, st != 1);
    }
  }
}

static void onLongPress(int x, int y) {
  logf("[long] x=%d y=%d\n", x, y);
  if (screen == SCR_HOME && x >= MID_X && x <= MID_X + MID_W) {
    int ri = sceneRoomIdx();
    if (ri >= 0) go(SCR_ROOM, ri);
    return;
  }
  if (screen != SCR_ROOM || overlayLight >= 0 || y < LAMP_Y0 || y >= BAR_Y) return;
  const RoomS* R = curRoom < ui.nr ? &ui.r[curRoom] : nullptr;
  if (!R) return;
  for (int i = 0; i < R->n; i++) {
    int bx, by;
    lampXY(i, bx, by);
    if (hit(x, y, bx, by, LAMP_W, LAMP_H)) {
      if (R->l[i].bri < 0) return toast("Nicht dimmbar");
      if (R->l[i].st < 0) return toast("Lampe nicht erreichbar");
      overlayLight = i;
      overlayAt = millis();
      hOverlay = 0;
      forceRedraw = true;
      return;
    }
  }
}

static void requestPortal();

static const uint32_t LONG_MS = 800;  // resistiver Touch: festes Drücken dauert, daher großzügig

static void touchTick() {
  static bool down = false, longFired = false, wakeOnly = false;
  static int sx, sy, lx, ly;
  static uint32_t downAt = 0;
  static uint8_t pressCnt = 0;
  lgfx::touch_point_t tp;
  bool t = lcd.getTouch(&tp) > 0;
  if (t) {  // leicht ungenaue Kalibrierung am Rand: auf die Displayfläche ziehen
    tp.x = constrain(tp.x, 0, 319);
    tp.y = constrain(tp.y, 0, 239);
  }
  pressCnt = t ? min(pressCnt + 1, 3) : 0;
  bool pressed = pressCnt >= 2;  // zwei Messungen hintereinander gegen Störungen
  if (pressed && !down) {
    down = true;
    longFired = false;
    sx = lx = tp.x;
    sy = ly = tp.y;
    downAt = millis();
    wakeOnly = dimmed;  // erste Berührung im gedimmten Zustand weckt nur, schaltet nichts
    lastTouchMs = millis();
    if (dimmed) {
      lcd.setBrightness(BL_ON);
      dimmed = false;
    }
  } else if (pressed && down) {
    lx = tp.x;
    ly = tp.y;
    lastTouchMs = millis();
    uint32_t held = since(downAt);
    if (!longFired && !wakeOnly && held > LONG_MS && abs(lx - sx) < 30 && abs(ly - sy) < 30) {
      longFired = true;
      onLongPress(sx, sy);
    }
    // Monitor-Knopf (rechts oben) 8 s halten → Einrichtung
    if (screen == SCR_HOME && sx > MID_X + MID_W && sy < R_BOT_Y && held > 8000) requestPortal();
  } else if (!pressed && down && pressCnt == 0) {
    down = false;
    if (!wakeOnly && !longFired && since(downAt) <= LONG_MS && abs(lx - sx) < 35 && abs(ly - sy) < 35) onTap(sx, sy);
  }
}

static void pendTick() {
  // Bestätigung: Server meldet den Wunschzustand → vorläufige Anzeige weg; Zeitüberschreitung → Hinweis
  bool timedOut = false;
  for (auto& p : pend) {
    if (!p.used) continue;
    bool confirmed = false;
    for (int r = 0; r < ui.nr && !confirmed; r++)
      for (int i = 0; i < ui.r[r].n; i++) {
        const LightS& L = ui.r[r].l[i];
        if (!strcmp(L.id, p.id) && L.st == p.want && (p.wantBri < 0 || abs(L.bri - p.wantBri) <= 3)) confirmed = true;
      }
    if (confirmed) p.used = false;
    else if (since(p.at) > PEND_TIMEOUT) {
      p.used = false;
      timedOut = true;
    }
  }
  if (timedOut) toast("Keine Rückmeldung der Lampe");
  if (pendScene >= 0) {
    if (ui.sc.cur == pendScene) pendScene = -1;
    else if (since(pendSceneAt) > 10000) {
      pendScene = -1;
      toast("Szene nicht bestätigt");
    }
  }
  static uint32_t seenRes = 0;
  if (cmdRes.seq != seenRes) {
    xSemaphoreTake(mtx, portMAX_DELAY);
    CmdResult r = cmdRes;
    xSemaphoreGive(mtx);
    seenRes = r.seq;
    if (!r.ok) {
      for (auto& p : pend) p.used = false;  // Fehler: wahren Zustand zeigen
      pendScene = -1;
      toast(r.msg);
    }
  }
}

// ── Einrichtung (Access Point) ────────────────────────────────────────────────────────────────
static WebServer* web = nullptr;
static bool portalMode = false;
static uint32_t portalStart = 0;
static char apPass[10];

static void requestPortal() {
  prefs.begin("cfg", false);
  prefs.putBool("portal", true);
  prefs.end();
  Serial.println("[setup] Einrichtung angefordert – Neustart");
  delay(200);
  ESP.restart();
}

static String htmlEsc(const char* s) {
  String o;
  for (; *s; s++) {
    if (*s == '<') o += "&lt;";
    else if (*s == '>') o += "&gt;";
    else if (*s == '"') o += "&quot;";
    else if (*s == '&') o += "&amp;";
    else o += *s;
  }
  return o;
}

static void portalLine(const char* t, int y, uint16_t c, const VFont& f = I12S) {
  head.fillScreen(C_BG);
  text(head, f, t, 14, 20, c, middle_left);
  pushPart(head, 0, y, HEAD_W, HEAD_H);
}

static void portalStartAP() {
  portalMode = true;
  portalStart = millis();
  snprintf(apPass, sizeof apPass, "%08lu", (unsigned long)(esp_random() % 100000000UL));
  WiFi.persistent(false);
  WiFi.mode(WIFI_AP);
  WiFi.softAP("SmartPanel-Setup", apPass);
  web = new WebServer(80);
  web->on("/", HTTP_GET, [] {
    String p = F("<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width'>"
                 "<title>Smart Panel</title><style>body{font-family:sans-serif;max-width:420px;margin:20px auto;padding:0 12px;"
                 "background:#0e0d12;color:#ece9f1}input{width:100%;padding:8px;margin:4px 0 12px;box-sizing:border-box}"
                 "button{padding:10px 18px;background:#f07c00;border:0;border-radius:6px;font-weight:700}</style>"
                 "<h2>Smart Panel einrichten</h2><form method=post action=/save>");
    p += "WLAN-Name<input name=ssid value=\"" + htmlEsc(cfg.ssid) + "\">";
    p += F("WLAN-Passwort (leer = unverändert)<input name=pass type=password>");
    p += "Server<input name=url value=\"" + htmlEsc(cfg.url) + "\">";
    p += F("Panel-Schlüssel (leer = unverändert)<input name=key type=password>");
    p += F("<button>Speichern und neu starten</button></form>");
    web->send(200, "text/html; charset=utf-8", p);
  });
  web->on("/save", HTTP_POST, [] {
    if (web->hasArg("ssid") && web->arg("ssid").length()) saveCfgStr("ssid", web->arg("ssid").c_str());
    if (web->arg("pass").length()) saveCfgStr("pass", web->arg("pass").c_str());
    if (web->arg("url").length()) saveCfgStr("url", web->arg("url").c_str());
    if (web->arg("key").length()) saveCfgStr("key", web->arg("key").c_str());
    web->send(200, "text/html; charset=utf-8", "<meta charset=utf-8>Gespeichert – das Panel startet neu.");
    delay(500);
    ESP.restart();
  });
  web->begin();
  digitalWrite(LED_B, LOW);  // blaue LED: Einrichtung aktiv

  lcd.fillScreen(C_BG);
  char pw[40];
  snprintf(pw, sizeof pw, "Passwort: %s", apPass);
  portalLine("Einrichtung", 4, C_TEXT, I16B);
  portalLine("1. Mit diesem WLAN verbinden:", 44, C_MUTED);
  portalLine("SmartPanel-Setup", 72, C_ACCENT, I13B);
  portalLine(pw, 98, C_ACCENT, I13B);
  portalLine("2. Im Browser öffnen: http://192.168.4.1", 134, C_MUTED);
  portalLine(strlen(cfg.ssid) ? "Ohne Eingabe Neustart nach 10 Minuten." : "Noch kein WLAN eingerichtet.", 190, C_MUTED2);
  Serial.printf("[setup] AP SmartPanel-Setup, Passwort %s\n", apPass);
}

// ── Bildschirmfoto (nur lesend, mit Schlüssel): GET http://<panel>/shot?k=<Panel-Schlüssel> → BMP ─────
static WebServer* webSta = nullptr;
static void shotHandler() {
  if (!strlen(cfg.key) || webSta->arg("k") != cfg.key) {
    webSta->send(403, "text/plain", "Schluessel falsch");
    return;
  }
  const int W = 320, H = 240, ROW = W * 3;
  uint8_t hdr[54] = {'B', 'M'};
  uint32_t size = 54 + ROW * H;
  auto put32 = [&](int o, uint32_t v) { for (int i = 0; i < 4; i++) hdr[o + i] = v >> (8 * i); };
  put32(2, size);
  put32(10, 54);
  put32(14, 40);
  put32(18, W);
  put32(22, H);
  hdr[26] = 1;
  hdr[28] = 24;
  put32(34, ROW * H);
  webSta->setContentLength(size);
  webSta->send(200, "image/bmp", "");
  webSta->sendContent((const char*)hdr, 54);
  static uint8_t row[ROW];
  for (int y = H - 1; y >= 0; y--) {
    lcd.readRectRGB(0, y, W, 1, row);  // Speicherreihenfolge R,G,B
    for (int x = 0; x < W; x++) std::swap(row[x * 3], row[x * 3 + 2]);  // RGB → BGR
    webSta->sendContent((const char*)row, ROW);
    esp_task_wdt_reset();
  }
}

// ── Serielle Befehle ──────────────────────────────────────────────────────────────────────────
static void serialTick() {
  static char line[160];
  static size_t n = 0;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r') continue;
    if (c != '\n') {
      if (n < sizeof line - 1) line[n++] = c;
      continue;
    }
    line[n] = 0;
    n = 0;
    if (!strncmp(line, "set ", 4)) {
      char* k = line + 4;
      char* v = strchr(k, ' ');
      if (!v) { Serial.println("? set <ssid|pass|url|key> <wert>"); continue; }
      *v++ = 0;
      if (!strcmp(k, "ssid") || !strcmp(k, "pass") || !strcmp(k, "url") || !strcmp(k, "key")) {
        saveCfgStr(k, v);
        Serial.printf("ok %s gespeichert (%u Zeichen, wirksam nach reboot)\n", k, (unsigned)strlen(v));
      } else Serial.println("? unbekannter Schlüssel");
    } else if (!strcmp(line, "show")) {
      Serial.printf("fw %s  ssid '%s'  pass %s  url %s  key %u Zeichen\n", FW_VERSION, cfg.ssid,
                    strlen(cfg.pass) ? "gesetzt" : "leer", cfg.url, (unsigned)strlen(cfg.key));
      Serial.printf("wifi %d  ip %s  rssi %d  online %d  heap %u  maxblock %u  up %lus\n", WiFi.status(),
                    WiFi.localIP().toString().c_str(), WiFi.RSSI(), netState() == NS_ONLINE, ESP.getFreeHeap(),
                    ESP.getMaxAllocHeap(), millis() / 1000);
    } else if (!strcmp(line, "reboot")) {
      ESP.restart();
    } else if (!strcmp(line, "cal")) {
      prefs.begin("cfg", false);
      prefs.remove("cal");
      prefs.end();
      Serial.println("ok Kalibrierung gelöscht – Neustart");
      delay(100);
      ESP.restart();
    } else if (!strcmp(line, "portal")) {
      requestPortal();
    } else if (line[0]) {
      Serial.println("? Befehle: set ssid|pass|url|key <wert>, show, reboot, cal, portal");
    }
  }
}

// ── Touch-Kalibrierung (einmalig, in NVS) ─────────────────────────────────────────────────────
static void calibrate() {
  lcd.fillScreen(C_BG);
  portalLine("Touch einrichten", 90, C_TEXT, I16B);
  portalLine("Bitte die Pfeilspitzen der Reihe nach antippen", 120, C_MUTED);
  uint16_t cal[8];
  lcd.calibrateTouch(cal, C_ACCENT, C_BG, 24);
  prefs.begin("cfg", false);
  prefs.putBytes("cal", cal, sizeof cal);
  prefs.end();
  Serial.printf("[touch] kalibriert: %u %u %u %u %u %u %u %u\n", cal[0], cal[1], cal[2], cal[3], cal[4], cal[5], cal[6], cal[7]);
  lcd.fillScreen(C_BG);
}

static void touchSetup() {
  uint16_t cal[8];
  prefs.begin("cfg", true);
  bool have = prefs.isKey("cal") && prefs.getBytes("cal", cal, sizeof cal) == sizeof cal;
  prefs.end();
  // Beim Start 3 s gedrückt halten → neu kalibrieren
  bool held = false;
  if (have) {
    lgfx::touch_point_t tp;
    uint32_t t0 = millis();
    held = true;
    while (millis() - t0 < 300) {
      if (!lcd.getTouchRaw(&tp)) { held = false; break; }
      delay(20);
    }
    if (held) {
      portalLine("Weiter halten: Touch neu einrichten", 100, C_TEXT);
      while (millis() - t0 < 3000) {
        if (!lcd.getTouchRaw(&tp)) { held = false; break; }
        delay(20);
      }
      while (lcd.getTouchRaw(&tp)) delay(20);  // loslassen abwarten
      lcd.fillScreen(C_BG);
    }
  }
  if (!have || held) calibrate();
  else lcd.setTouchCalibrate(cal);
}

// ── Start ─────────────────────────────────────────────────────────────────────────────────────
void setup() {
  for (int p : {LED_R, LED_G, LED_B}) {  // RGB-LED aus (aktiv low) – nachts kein Leuchten
    pinMode(p, OUTPUT);
    digitalWrite(p, HIGH);
  }
  Serial.begin(115200);
  Serial.printf("\n[boot] Smart Panel %s, Grund %d\n", FW_VERSION, (int)esp_reset_reason());
  mtx = xSemaphoreCreateMutex();
  cmdQ = xQueueCreate(4, sizeof(Cmd));
  loadCfg();
  loadFonts();

  lcd.init();
  lcd.setRotation(1);  // quer, USB links
  lcd.setBrightness(BL_ON);
  lcd.fillScreen(C_BG);
  // Sprites gleich am Anfang anlegen (vor WLAN), damit der Speicher nicht zerstückelt
  spr.setColorDepth(16);
  head.setColorDepth(16);
  bool ok = spr.createSprite(SPR_W, SPR_H) && head.createSprite(HEAD_W, HEAD_H);
  if (!ok) Serial.println("[boot] Sprites: zu wenig Speicher");

  touchSetup();

  prefs.begin("cfg", false);
  bool wantPortal = prefs.getBool("portal", false);
  if (wantPortal) prefs.remove("portal");
  prefs.end();
  if (wantPortal || !strlen(cfg.ssid)) {
    portalStartAP();
    return;
  }

  wifiStart();
  ArduinoOTA.setHostname("smartpanel");
  if (strlen(cfg.key)) ArduinoOTA.setPassword(cfg.key);
  ArduinoOTA.onStart([] {
    lcd.fillScreen(C_BG);
    portalLine("Update wird eingespielt …", 100, C_TEXT, I13B);
  });
  ArduinoOTA.onProgress([](unsigned int a, unsigned int b) {
    esp_task_wdt_reset();
    lcd.fillRect(40, 150, 240 * a / (b ? b : 1), 6, C_ACCENT);
  });
  ArduinoOTA.begin();
  webSta = new WebServer(80);
  webSta->on("/shot", HTTP_GET, shotHandler);
  webSta->on("/recal", HTTP_GET, [] {  // Touch neu kalibrieren (nach Neustart)
    if (!strlen(cfg.key) || webSta->arg("k") != cfg.key) return webSta->send(403, "text/plain", "Schluessel falsch");
    prefs.begin("cfg", false);
    prefs.remove("cal");
    prefs.end();
    webSta->send(200, "text/plain", "ok - Neustart, dann die Pfeilspitzen antippen");
    delay(300);
    ESP.restart();
  });
  webSta->on("/ui", HTTP_GET, [] {  // nur Ansicht wechseln (für Screenshots), schaltet nichts
    if (!strlen(cfg.key) || webSta->arg("k") != cfg.key) return webSta->send(403, "text/plain", "Schluessel falsch");
    String v = webSta->arg("s");
    if (v == "mon") go(SCR_MON);
    else if (v == "rooms") go(SCR_ROOMS);
    else if (v == "room") go(SCR_ROOM, max(0, sceneRoomIdx()));
    else go(SCR_HOME);
    lastTouchMs = millis();
    if (dimmed) { lcd.setBrightness(BL_ON); dimmed = false; }
    webSta->send(200, "text/plain", "ok");
  });
  webSta->on("/stats", HTTP_GET, [] {
    if (!strlen(cfg.key) || webSta->arg("k") != cfg.key) return webSta->send(403, "text/plain", "Schluessel falsch");
    char b[900];
    uint32_t up = millis() / 1000;
    snprintf(b, sizeof b,
             "fw %s  up %luh %lum  Neustartgrund %d  CPU %lu MHz  Chip %.0f °C\n"
             "RAM   frei %u B  Tiefststand %u B  groesster Block %u B  (gesamt %u B)\n"
             "Flash Firmware %u B  frei fuer Update %u B  Chip %u B\n"
             "Kern1 (Oberflaeche) Last ~%lu %%  Durchlauf %lu us (max %lu us)  Zeichnen max %lu us\n"
             "Stack-Reserve  loop %u B  poll %u B  cmd %u B\n"
             "WLAN  RSSI %d dBm  Kanal %d  Neuverbindungen %lu  IP %s\n"
             "Netz  Abfragen %lu  Fehler %lu  letzte Antwort %lu ms  Befehle %lu (Fehler %lu)\n",
             FW_VERSION, (unsigned long)(up / 3600), (unsigned long)(up / 60 % 60), (int)esp_reset_reason(),
             (unsigned long)getCpuFrequencyMhz(), temperatureRead(), ESP.getFreeHeap(), ESP.getMinFreeHeap(),
             ESP.getMaxAllocHeap(), ESP.getHeapSize(), ESP.getSketchSize(), ESP.getFreeSketchSpace(), ESP.getFlashChipSize(),
             (unsigned long)stBusyPct, (unsigned long)stLoopUsAvg, (unsigned long)stLoopUsMax, (unsigned long)stRenderUsMax,
             (unsigned)uxTaskGetStackHighWaterMark(hLoop) , hPoll ? (unsigned)uxTaskGetStackHighWaterMark(hPoll) : 0,
             hCmd ? (unsigned)uxTaskGetStackHighWaterMark(hCmd) : 0, WiFi.RSSI(), WiFi.channel(),
             (unsigned long)stWifiRetries, WiFi.localIP().toString().c_str(), (unsigned long)stPolls,
             (unsigned long)stPollFails, (unsigned long)stPollMsLast, (unsigned long)stCmds, (unsigned long)stCmdFails);
    webSta->send(200, "text/plain; charset=utf-8", b);
  });
  webSta->on("/log", HTTP_GET, [] {
    if (!strlen(cfg.key) || webSta->arg("k") != cfg.key) return webSta->send(403, "text/plain", "Schluessel falsch");
    String out;
    out.reserve(logLen + 160);
    out += "fw " FW_VERSION "  up ";
    out += millis() / 1000;
    out += "s  heap ";
    out += ESP.getFreeHeap();
    out += "  rssi ";
    out += WiFi.RSSI();
    out += "\n";
    out.concat(logBuf, logLen);
    webSta->send(200, "text/plain; charset=utf-8", out);
  });
  webSta->begin();

  esp_task_wdt_init(WDT_S, true);  // Neustart, wenn ein Task hängt
  esp_task_wdt_add(nullptr);       // loop
  xTaskCreatePinnedToCore(pollTask, "poll", 8192, nullptr, 2, &hPoll, 0);
  xTaskCreatePinnedToCore(cmdTask, "cmd", 6144, nullptr, 3, &hCmd, 0);
  hLoop = xTaskGetCurrentTaskHandle();
  lastTouchMs = millis();
  render();
}

// Tür offen → 2 px roter Rahmen um den ganzen Bildschirm, blinkt schnell. Alle Ansichten lassen am Rand ≥ 2 px frei.
static bool doorOpenNow() { return ui.valid && ui.door == 1 && netState() == NS_ONLINE; }
static void doorFlash() {
  static bool shown = false;
  static const uint16_t C_ALARM = hex(0xff2020);  // kräftiges Rot
  bool open = doorOpenNow();
  if (open && dimmed) {  // offene Tür: Display hell, auch wenn gedimmt
    lcd.setBrightness(BL_ON);
    dimmed = false;
  }
  bool on = open && (millis() / 150) % 2 == 0;
  if (on) {  // jedes Mal zeichnen: Kopfzeilen können den Rand übermalt haben
    lcd.drawRect(0, 0, 320, 240, C_ALARM);
    lcd.drawRect(1, 1, 318, 238, C_ALARM);
  } else if (shown) {
    lcd.drawRect(0, 0, 320, 240, C_BG);
    lcd.drawRect(1, 1, 318, 238, C_BG);
  }
  shown = on;
}

void loop() {
  if (portalMode) {
    web->handleClient();
    serialTick();
    if (strlen(cfg.ssid) && since(portalStart) > 10 * 60 * 1000UL) ESP.restart();
    delay(5);
    return;
  }
  esp_task_wdt_reset();
  uint32_t loopT0 = micros();
  wifiTick();
  ArduinoOTA.handle();
  webSta->handleClient();
  serialTick();
  touchTick();
  pendTick();

  if (overlayLight >= 0 && since(overlayAt) > 10000) {
    overlayLight = -1;
    forceRedraw = true;
  }
  static bool wasOpen = false;
  if (wasOpen && !doorOpenNow()) lastTouchMs = millis();  // nach dem Schließen noch 30 s hell
  wasOpen = doorOpenNow();
  if (!dimmed && since(lastTouchMs) > DIM_AFTER && !wasOpen) {
    lcd.setBrightness(BL_DIM);
    dimmed = true;
    if (screen != SCR_HOME) go(SCR_HOME);  // gedimmt immer zur Übersicht
  }

  static uint32_t lastRender = 0, seenSeq = 0;
  if (modelSeq != seenSeq) {  // neue Daten vom Netz übernehmen
    xSemaphoreTake(mtx, portMAX_DELAY);
    memcpy(&ui, &model, sizeof ui);
    seenSeq = modelSeq;
    xSemaphoreGive(mtx);
    lastRender = 0;
  }
  if (since(lastRender) > 150 || lastRender == 0) {
    lastRender = millis();
    uint32_t r0 = micros();
    render();
    stRenderUsMax = max<uint32_t>(stRenderUsMax, micros() - r0);
  }
  doorFlash();
  {  // Auslastung Kern 1: Arbeitszeit je Durchlauf gegenüber Durchlauf + Pause (10 ms)
    uint32_t us = micros() - loopT0;
    stLoopUsAvg = (stLoopUsAvg * 31 + us) / 32;
    stLoopUsMax = max<uint32_t>(stLoopUsMax, us);
    stBusyPct = stLoopUsAvg * 100 / (stLoopUsAvg + 10000);
  }

  // Selbstheilung, nur wenn gerade niemand bedient
  bool idle = since(lastTouchMs) > 60000;
  bool longOffline = (everOk ? since(lastOkMs) : millis()) > REBOOT_OFFLINE;
  if (idle && longOffline) {
    Serial.println("[heal] 10 min ohne Server – Neustart");
    ESP.restart();
  }
  if (idle && ESP.getMaxAllocHeap() < 12000) {
    Serial.println("[heal] Speicher knapp – Neustart");
    ESP.restart();
  }
  delay(10);
}
