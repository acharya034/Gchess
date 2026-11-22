// =====================================================================================
//  debug.h  -  runtime debug log: USB serial + Wi-Fi web console
//
//  Use in code:   DBG(NET, "connected to %s rssi=%d", ssid, rssi);
//
//  Every category is OFF after boot. Switch them while the board is running, no upload needed:
//    * USB serial monitor (115200, line ending "Newline")  -> type a command, press Enter
//    * Web console: open  http://<board ip>:8080/  in any browser on the same Wi-Fi (no USB)
//  Both show the same log and accept the same commands.
//
//  Commands (case does not matter, several can be written in one line):
//    help | list | ?     the table below + this command list
//    sys   or   3        toggle that category (on -> off, off -> on)
//    sys-o   3-o         open  = turn ON
//    sys-c   3-c         close = turn OFF
//    all  (all-o)        everything ON          none  (all-c)  everything OFF
//    only net http       everything OFF, then just these ON
//    status              which categories are ON right now
//    heap | info         memory / version / IP / uptime       reboot   restart the board
// =====================================================================================
#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <stdarg.h>
#include <ctype.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include "gchess_config.h"

// ---- the categories (index = number shown by "help", starting at 1) --------------------
enum DbgCat : uint8_t { DC_TOUCH, DC_UI, DC_EVT, DC_NET, DC_HTTP, DC_GAME, DC_SENS, DC_POWER, DC_SYS, DC_SETUP, DC_COUNT };
struct DbgCatInfo {
  const char* name;
  const char* info;
};
static const DbgCatInfo DBG_CATS[DC_COUNT] = {
  {"TOUCH", "every touch down / up / move (moves are rate limited)"},
  {"UI",    "page changes, buttons, menus, dialogs, notifications, sounds"},
  {"EVT",   "every message between core 0 (UI) and core 1 (network)"},
  {"NET",   "Wi-Fi, Lichess, game slots, account linking, PERF timings"},
  {"HTTP",  "full requests and responses (url, headers, body)"},
  {"GAME",  "moves, hints, wrong-move alarms, board ownership"},
  {"SENS",  "hall sensor changes (which squares changed)"},
  {"POWER", "power button, battery, charger"},
  {"SYS",   "boot info, free memory every 10 s, task stack, settings saved"},
  {"SETUP", "board setup engine: steps, restore, boot check"},
};

static volatile bool gDbgOn[DC_COUNT];      // runtime switches, all OFF at boot (see DBG_BOOT_MASK)
static SemaphoreHandle_t gDbgMux = nullptr; // protects Serial + the ring buffer (both cores print)
static char gDbgRing[DBG_RING_SIZE];        // last log text, read by the web console
static uint32_t gDbgTotal = 0;              // bytes ever written to the ring (never wraps back)

// ---- output: USB serial exactly as before + a copy into the ring for the web console ----
static void dbgRingPut(const char* s) {
  uint32_t t = gDbgTotal;
  while (*s) gDbgRing[t++ % DBG_RING_SIZE] = *s++;
  gDbgTotal = t;
}

// Write "hdr + text + newline" to the serial port and to the ring buffer.
inline void dbgEmit(const char* hdr, const char* text) {
  bool got = gDbgMux && xSemaphoreTake(gDbgMux, pdMS_TO_TICKS(100)) == pdTRUE;
  Serial.print(hdr);
  Serial.print(text);
  Serial.print('\n');
  if (got) {
    dbgRingPut(hdr);
    dbgRingPut(text);
    dbgRingPut("\n");
    xSemaphoreGive(gDbgMux);
  }
}

// Read log text from position 'from'. Returns the number of bytes, *next = position to ask next time.
inline size_t dbgRingRead(uint32_t from, char* out, size_t max, uint32_t* next) {
  out[0] = 0;
  *next = from;
  if (!gDbgMux || xSemaphoreTake(gDbgMux, pdMS_TO_TICKS(50)) != pdTRUE) return 0;
  uint32_t total = gDbgTotal;
  if (from > total) from = total > DBG_RING_SIZE ? total - DBG_RING_SIZE : 0;   // board was restarted
  if (total - from > DBG_RING_SIZE) from = total - DBG_RING_SIZE;               // too old, part is gone
  size_t n = 0;
  while (from < total && n < max - 1) out[n++] = gDbgRing[from++ % DBG_RING_SIZE];
  out[n] = 0;
  *next = from;
  xSemaphoreGive(gDbgMux);
  return n;
}

// Call once at the very start of setup().
inline void dbgBegin() {
  Serial.begin(115200);
  gDbgMux = xSemaphoreCreateMutex();
  for (int i = 0; i < DC_COUNT; i++) gDbgOn[i] = (DBG_BOOT_MASK >> i) & 1;
}

// Print one formatted log line with time stamp, CPU core and category.
inline void dbgPrint(DbgCat cat, const char* fmt, ...) {
  char text[400];
  va_list args;
  va_start(args, fmt);
  vsnprintf(text, sizeof(text), fmt, args);
  va_end(args);
  uint32_t ms = millis();
  char hdr[40];
  snprintf(hdr, sizeof(hdr), "[%7lu.%03lu] C%d %-6s ", (unsigned long)(ms / 1000), (unsigned long)(ms % 1000), (int)xPortGetCoreID(), DBG_CATS[cat].name);
  dbgEmit(hdr, text);
}

// DBG(CAT, ...) prints only while that category is switched ON (arguments are not evaluated when OFF).
#define DBG(cat, ...)                                  \
  do {                                                 \
    if (gDbgOn[DC_##cat]) dbgPrint(DC_##cat, __VA_ARGS__); \
  } while (0)

// A reply to a command: always printed (even when every category is OFF).
inline void dbgReply(const char* fmt, ...) {
  char t[240];
  va_list args;
  va_start(args, fmt);
  vsnprintf(t, sizeof(t), fmt, args);
  va_end(args);
  dbgEmit("> ", t);
}

// Hide secrets (Lichess tokens) unless DEBUG_SHOW_SECRETS is 1.
// Example: "lip_AbCdEfGhIjKl" -> "lip_Ab...Kl (16 chars)"
inline const char* dbgSecret(const char* s) {
  static char buf[48];
  if (DEBUG_SHOW_SECRETS || !s) return s ? s : "(null)";
  size_t n = strlen(s);
  if (n <= 8) return "***";
  snprintf(buf, sizeof(buf), "%.6s...%s (%u chars)", s, s + n - 2, (unsigned)n);
  return buf;
}

// Free memory report (helps to find memory leaks).
inline void dbgHeap(const char* where) {
  DBG(SYS, "heap@%s: free=%u min_ever=%u biggest_block=%u", where, (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
}

// Name of a square index (0 = a1 ... 63 = h8) for sensor / move logs.
inline void dbgSquares(uint64_t mask, char* out, size_t n) {
  size_t k = 0;
  out[0] = 0;
  for (int sq = 0; sq < 64; sq++) {
    if (!((mask >> sq) & 1)) continue;
    if (k + 4 >= n) break;
    out[k++] = 'a' + (sq & 7);
    out[k++] = '1' + (sq >> 3);
    out[k++] = ' ';
    out[k] = 0;
  }
}

// =====================================================================================
//  Command interpreter (same for USB serial and web console)
// =====================================================================================
inline void dbgHelp() {
  dbgReply("---- debug categories (all OFF after boot) ----");
  for (int i = 0; i < DC_COUNT; i++) dbgReply("%2d  %-5s  [%s]  %s", i + 1, DBG_CATS[i].name, gDbgOn[i] ? "ON " : "off", DBG_CATS[i].info);
  dbgReply("---- commands (name or number, case does not matter) ----");
  dbgReply("  sys  3       toggle: on -> off, off -> on");
  dbgReply("  sys-o  3-o   open  = turn ON");
  dbgReply("  sys-c  3-c   close = turn OFF");
  dbgReply("  sys net-c 5  several in one line");
  dbgReply("  all | none   everything ON | everything OFF   (all-o / all-c also work)");
  dbgReply("  only net http   everything OFF, then only these ON");
  dbgReply("  status  heap  info  reboot  help");
}

inline void dbgStatus() {
  char t[160];
  size_t k = 0;
  int cnt = 0;
  t[0] = 0;
  for (int i = 0; i < DC_COUNT; i++)
    if (gDbgOn[i]) {
      k += snprintf(t + k, sizeof(t) - k, "%s ", DBG_CATS[i].name);
      cnt++;
    }
  dbgReply("ON now: %s", cnt ? t : "(nothing, all off)");
}

static bool dbgAllDigits(const char* s) {
  if (!*s) return false;
  for (; *s; s++) if (!isdigit((unsigned char)*s)) return false;
  return true;
}

// number (1..DC_COUNT) or name -> category index, or -1
inline int dbgFind(const char* t) {
  if (dbgAllDigits(t)) {
    int n = atoi(t);
    return (n >= 1 && n <= DC_COUNT) ? n - 1 : -1;
  }
  for (int i = 0; i < DC_COUNT; i++) if (!strcasecmp(t, DBG_CATS[i].name)) return i;
  return -1;
}

inline void dbgSetAll(bool v) {
  for (int i = 0; i < DC_COUNT; i++) gDbgOn[i] = v;
}

// Run one command line, e.g. "sys net-c 5".
inline void dbgExec(const char* line) {
  char buf[96];
  strlcpy(buf, line, sizeof(buf));
  for (char* p = buf; *p; p++) *p = tolower((unsigned char)*p);

  bool changed = false;
  char* save = nullptr;
  for (char* tok = strtok_r(buf, " ,;\t", &save); tok; tok = strtok_r(nullptr, " ,;\t", &save)) {
    int mode = -1;                                    // -1 toggle, 1 = -o, 0 = -c
    size_t len = strlen(tok);
    if (len >= 3 && tok[len - 2] == '-' && (tok[len - 1] == 'o' || tok[len - 1] == 'c')) {
      mode = (tok[len - 1] == 'o');
      tok[len - 2] = 0;
    }

    if (!strcmp(tok, "help") || !strcmp(tok, "list") || !strcmp(tok, "ls") || !strcmp(tok, "?") || !strcmp(tok, "h")) { dbgHelp(); continue; }
    if (!strcmp(tok, "status") || !strcmp(tok, "st")) { dbgStatus(); continue; }
    if (!strcmp(tok, "heap")) {
      dbgReply("heap: free=%u min_ever=%u biggest_block=%u", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
      continue;
    }
    if (!strcmp(tok, "info")) {
      dbgReply("%s v%s hw %s  uptime %lu s", GC_NAME, GC_VERSION, GC_HW, (unsigned long)(millis() / 1000));
      if (WiFi.status() == WL_CONNECTED) dbgReply("wifi %s  ip %s  rssi %d  web console http://%s:%d/", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), (int)WiFi.RSSI(), WiFi.localIP().toString().c_str(), DBG_WEB_PORT);
      else dbgReply("wifi not connected");
      continue;
    }
    if (!strcmp(tok, "reboot")) {
      dbgReply("restarting...");
      delay(100);
      ESP.restart();
      continue;
    }
    if (!strcmp(tok, "all")) { dbgSetAll(mode != 0); dbgReply("ALL -> %s", mode != 0 ? "ON" : "OFF"); changed = true; continue; }
    if (!strcmp(tok, "none")) { dbgSetAll(false); dbgReply("ALL -> OFF"); changed = true; continue; }
    if (!strcmp(tok, "only")) { dbgSetAll(false); continue; }   // the names after it are switched on

    int i = dbgFind(tok);
    if (i < 0) { dbgReply("unknown '%s'  (type help)", tok); continue; }
    gDbgOn[i] = (mode < 0) ? !gDbgOn[i] : (mode == 1);
    dbgReply("%s -> %s   (%s)", DBG_CATS[i].name, gDbgOn[i] ? "ON" : "OFF", DBG_CATS[i].info);
    changed = true;
  }
  if (changed) dbgStatus();
}

// Read typed characters from the USB serial port (call from the UI task loop).
inline void dbgSerialPoll() {
  static char line[96];
  static uint8_t n = 0;
  static uint32_t lastCh = 0;
  while (Serial.available()) {
    int c = Serial.read();
    uint32_t now = millis();
    if (now - lastCh > 3000) n = 0;                   // stale / noise (GPIO3 is also the buzzer pin)
    lastCh = now;
    if (c == '\n' || c == '\r') {
      if (n) {
        line[n] = 0;
        n = 0;
        dbgExec(line);
      }
    } else if ((c == 8 || c == 127) && n) n--;
    else if (c >= 32 && c < 127 && n < sizeof(line) - 1) line[n++] = (char)c;
  }
}

// =====================================================================================
//  Web console (no USB needed): http://<board ip>:DBG_WEB_PORT/
//  The page polls /log for new text and sends commands to /cmd. Uses the built-in WebServer only.
// =====================================================================================
static const char DBG_PAGE[] PROGMEM = R"HTML(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Gchess debug</title>
<style>
body{margin:0;background:#10121b;color:#d7dbe6;font:13px ui-monospace,Menlo,Consolas,monospace;display:flex;flex-direction:column;height:100vh}
#top{display:flex;gap:6px;align-items:center;padding:6px;background:#1e222f;flex-wrap:wrap}
#bar{display:flex;gap:4px;flex-wrap:wrap;padding:6px;background:#171a26}
.c,.b{padding:4px 9px;border-radius:10px;background:#2a2f40;cursor:pointer;user-select:none}
.c.on{background:#1f9d73;color:#fff}
.ok{color:#5adc78}.bad{color:#ff5c5c}
#log{flex:1;overflow:auto;white-space:pre-wrap;word-break:break-all;padding:8px}
#in{display:flex;gap:6px;padding:6px;background:#1e222f}
#in input{flex:1;background:#10121b;color:#d7dbe6;border:1px solid #333a50;border-radius:6px;padding:6px;font:inherit}
</style></head><body>
<div id="top"><b>Gchess debug</b><span id="st" class="bad">offline</span>
<span class="b" onclick="send('help')">help</span><span class="b" onclick="send('all')">all</span>
<span class="b" onclick="send('none')">none</span><span class="b" onclick="send('info')">info</span>
<span class="b" onclick="send('heap')">heap</span><span class="b" onclick="$('#log').textContent=''">clear</span>
<label><input type="checkbox" id="as" checked> autoscroll</label></div>
<div id="bar"></div><div id="log"></div>
<form id="in" onsubmit="go();return false"><input id="cmd" autocomplete="off" placeholder="sys   net-o   3-c   only net http   help"><button>send</button></form>
<script>
const $=s=>document.querySelector(s);let pos=0,names=[],on=[];
function add(t){const l=$('#log');l.append(t);while(l.childNodes.length>1500)l.removeChild(l.firstChild);if($('#as').checked)l.scrollTop=l.scrollHeight}
async function poll(){
 try{const r=await fetch('/log?from='+pos,{cache:'no-store'});const nx=+r.headers.get('X-Next'),t=await r.text();
  if(nx<pos)add('--- board restarted ---\n');pos=nx;if(t)add(t);
  $('#st').textContent='connected';$('#st').className='ok';setTimeout(poll,t.length>1400?0:500)}
 catch(e){$('#st').textContent='offline';$('#st').className='bad';setTimeout(poll,1500)}}
async function state(){try{const j=await(await fetch('/state',{cache:'no-store'})).json();names=j.n;on=j.on;
 const b=$('#bar');b.innerHTML='';names.forEach((n,i)=>{const s=document.createElement('span');s.className='c'+(on[i]?' on':'');
 s.textContent=(i+1)+' '+n;s.onclick=()=>send(n.toLowerCase()+(on[i]?'-c':'-o'));b.append(s)})}catch(e){}}
async function send(c){try{await fetch('/cmd?c='+encodeURIComponent(c),{cache:'no-store'})}catch(e){}state()}
function go(){const i=$('#cmd');if(i.value.trim())send(i.value.trim());i.value=''}
poll();state();setInterval(state,2000);
</script></body></html>)HTML";

static WebServer dbgSrv(DBG_WEB_PORT);
static bool gDbgWebUp = false;               // server is listening
static bool gDbgRoutes = false;              // routes are registered (only once, even after a stop / start)
static bool gDbgMdnsUp = false;              // mDNS responder is running (costs ~10 KB of heap)
static uint32_t gDbgLastIp = 0;
static volatile bool gDbgWebHold = false;    // true while an OTA check / download needs the RAM

static void dbgWebRoot() { dbgSrv.send_P(200, "text/html", DBG_PAGE); }

static void dbgWebLog() {
  static char buf[1500];
  uint32_t from = strtoul(dbgSrv.arg("from").c_str(), nullptr, 10);
  uint32_t next = from;
  dbgRingRead(from, buf, sizeof(buf), &next);
  char nx[12];
  snprintf(nx, sizeof(nx), "%lu", (unsigned long)next);
  dbgSrv.sendHeader("X-Next", nx);
  dbgSrv.sendHeader("Cache-Control", "no-store");
  dbgSrv.send(200, "text/plain", buf);
}

static void dbgWebCmd() {
  String c = dbgSrv.arg("c");
  if (c.length()) dbgExec(c.c_str());
  dbgSrv.send(200, "text/plain", "ok");
}

static void dbgWebState() {
  String s;
  s.reserve(220);
  s = "{\"n\":[";
  for (int i = 0; i < DC_COUNT; i++) {
    s += '"';
    s += DBG_CATS[i].name;
    s += '"';
    if (i < DC_COUNT - 1) s += ',';
  }
  s += "],\"on\":[";
  for (int i = 0; i < DC_COUNT; i++) {
    s += gDbgOn[i] ? '1' : '0';
    if (i < DC_COUNT - 1) s += ',';
  }
  s += "]}";
  dbgSrv.sendHeader("Cache-Control", "no-store");
  dbgSrv.send(200, "application/json", s);
}

// Switch the web console and mDNS off right now and give their RAM back (same task as dbgWebTick: the network task).
inline void dbgWebStop() {
#if DBG_WEB_ENABLE
  if (gDbgMdnsUp) {
    MDNS.end();
    gDbgMdnsUp = false;
  }
  if (gDbgWebUp) {
    dbgSrv.client().stop();
    dbgSrv.stop();
    gDbgWebUp = false;
  }
  gDbgLastIp = 0;                                       // announce again when it is switched back on
#endif
}

// OTA: a TLS connection to GitHub needs almost all free RAM, so the web console and mDNS step aside while an
// update check / download runs. dbgWebTick() starts them again by itself after dbgWebRelease().
inline void dbgWebHold() {
  gDbgWebHold = true;
  dbgWebStop();
}
inline void dbgWebRelease() { gDbgWebHold = false; }

// Call often from the network task (core 1). Starts the server once Wi-Fi is connected and
// announces the board again whenever the network (IP address) changes.
inline void dbgWebTick() {
#if DBG_WEB_ENABLE
  if (gDbgWebHold) return;                              // an OTA check / download is using the RAM
  if (WiFi.status() != WL_CONNECTED) return;
  uint32_t ip = (uint32_t)WiFi.localIP();
  if (!gDbgWebUp) {
    if (!gDbgRoutes) {
      dbgSrv.on("/", HTTP_GET, dbgWebRoot);
      dbgSrv.on("/log", HTTP_GET, dbgWebLog);
      dbgSrv.on("/cmd", HTTP_GET, dbgWebCmd);
      dbgSrv.on("/state", HTTP_GET, dbgWebState);
      gDbgRoutes = true;
    }
    dbgSrv.begin();
    gDbgWebUp = true;
  }
  if (ip != gDbgLastIp) {                               // first connect, or a different network / new IP
    gDbgLastIp = ip;
    if (gDbgMdnsUp) MDNS.end();
    gDbgMdnsUp = MDNS.begin(DBG_MDNS_NAME);
    if (gDbgMdnsUp) MDNS.addService("http", "tcp", DBG_WEB_PORT);
    dbgReply("web console: http://%s:%d/  or  http://%s.local:%d/", WiFi.localIP().toString().c_str(), DBG_WEB_PORT, DBG_MDNS_NAME, DBG_WEB_PORT);
  }
  dbgSrv.handleClient();
#endif
}
