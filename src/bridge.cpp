// UGREEN CM624 CEC bridge (ESP32-C3 inside the switch).
// - Wi-Fi client (setup access point + captive page when no network is configured or reachable)
// - web UI and REST API: inputs, status, settings, devices, live CEC log, raw CEC send, firmware updates
// - listens to the shared CEC bus on GPIO3 and can send raw frames; the switching logic itself runs in the ZB32
// - talks to the ZB32 firmware (zb32fw) over UART (115200) and can reflash it over SWD
#include <Arduino.h>
#include <WiFi.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <Update.h>
#include <HTTPClient.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include "driver/gpio.h"
#include "esp_timer.h"
#include "soc/gpio_reg.h"
#include "pins.h"
#include "swd.h"
#include "zbprog.h"
#include "webui.h"
#include <IRrecv.h>
#include <IRutils.h>

#define FW_VERSION "2.2"
// device settings (NVS namespace "dev")
static String hostName = "ugreen-switch";   // network name, also the setup access point prefix
static String webPass;                      // HTTP Basic password for user "admin"; empty = no password
static String inLabel[3];                   // optional labels for inputs 1..3

// Home Assistant webhook (push events); settings in NVS namespace "ha"
static String hookUrl;                      // e.g. http://homeassistant.local:8123/api/webhook/ugreen_switch
static bool hookIrAll = false, hookEvents = true;
static void hookSend(const String &json);   // queued, sent by a background task
static void zbSend(const String &cmd);

static void loadDevSettings() {
  Preferences pr; pr.begin("dev", true);
  hostName = pr.getString("name", "ugreen-switch");
  webPass = pr.getString("pass", "");
  for (int i = 0; i < 3; i++) inLabel[i] = pr.getString(String("l" + String(i + 1)).c_str(), "");
  pr.end();
  if (!hostName.length()) hostName = "ugreen-switch";
}

AsyncWebServer server(80);
AsyncWebSocket ws("/ws");
DNSServer dns;
static bool apOn = false;

// ---------------------------------------------------------------- small helpers
static String jsonEsc(const char *s) {
  String o;
  for (; *s; s++) {
    if (*s == '"' || *s == '\\') { o += '\\'; o += *s; }
    else if ((uint8_t)*s < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", *s); o += b; }
    else o += *s;
  }
  return o;
}
static void fmtPa(char *o, uint16_t a) { sprintf(o, "%d.%d.%d.%d", a >> 12, (a >> 8) & 15, (a >> 4) & 15, a & 15); }
static void broadcast(const String &json) {
  if (ws.count()) ws.textAll(json);
}
static void event(const char *kind, const String &text) {
  Serial.printf("[%s] %s\n", kind, text.c_str());
  broadcast(String("{\"type\":\"") + kind + "\",\"t\":" + millis() + ",\"text\":\"" + jsonEsc(text.c_str()) + "\"}");
}

// ---------------------------------------------------------------- CEC: edge capture (GPIO3)
struct Ev { uint32_t t; uint8_t lvl; };
static const int EVN = 512;
static volatile Ev evbuf[EVN];
static volatile uint16_t evHead, evTail;

static void IRAM_ATTR onCecEdge(void *) {
  uint32_t t = (uint32_t)esp_timer_get_time();
  uint8_t lvl = (REG_READ(GPIO_IN_REG) >> P_CEC0) & 1;
  uint16_t h = evHead, n = (h + 1) & (EVN - 1);
  if (n == evTail) return;
  evbuf[h].t = t; evbuf[h].lvl = lvl;
  evHead = n;
}

// ---------------------------------------------------------------- CEC: frames, devices, TV state
struct Frame { uint32_t ms; uint8_t n, tx; int8_t ack; uint8_t b[16]; };
static const int LOGN = 256;
static Frame logbuf[LOGN];
static uint32_t logCount;

struct Dev { uint16_t phys = 0xFFFF; char name[15] = ""; uint32_t vendor = 0; int8_t power = -1; uint32_t seen = 0; };
static Dev dev[16];
static int8_t activeLa = -1;
static const char *tvState = "unknown";

static const char *opName(uint8_t op) {
  switch (op) {
    case 0x00: return "FeatureAbort";        case 0x04: return "ImageViewOn";
    case 0x0D: return "TextViewOn";          case 0x36: return "Standby";
    case 0x44: return "UserControlPressed";  case 0x45: return "UserControlReleased";
    case 0x46: return "GiveOSDName";         case 0x47: return "SetOSDName";
    case 0x70: return "SystemAudioModeRequest"; case 0x72: return "SetSystemAudioMode";
    case 0x7A: return "ReportAudioStatus";   case 0x7D: return "GiveSystemAudioModeStatus";
    case 0x7E: return "SystemAudioModeStatus"; case 0x80: return "RoutingChange";
    case 0x81: return "RoutingInformation";  case 0x82: return "ActiveSource";
    case 0x83: return "GivePhysicalAddress"; case 0x84: return "ReportPhysicalAddress";
    case 0x85: return "RequestActiveSource"; case 0x86: return "SetStreamPath";
    case 0x87: return "DeviceVendorID";      case 0x89: return "VendorCommand";
    case 0x8C: return "GiveDeviceVendorID";  case 0x8D: return "MenuRequest";
    case 0x8E: return "MenuStatus";          case 0x8F: return "GiveDevicePowerStatus";
    case 0x90: return "ReportPowerStatus";   case 0x9D: return "InactiveSource";
    case 0x9E: return "CECVersion";          case 0x9F: return "GetCECVersion";
    case 0xA0: return "VendorCommandWithID"; case 0xA3: return "ReportShortAudioDescriptor";
    case 0xA4: return "RequestShortAudioDescriptor";
    case 0xC0: return "InitiateARC";         case 0xC1: return "ReportARCInitiated";
    case 0xC2: return "ReportARCTerminated"; case 0xC3: return "RequestARCInitiation";
    case 0xC4: return "RequestARCTermination"; case 0xC5: return "TerminateARC";
    default: return "";
  }
}

static String frameJson(const Frame &f) {
  char hex[64]; int o = 0;
  for (int i = 0; i < f.n && o < 60; i++) o += sprintf(hex + o, i ? ":%02X" : "%02X", f.b[i]);
  String info;
  if (f.n >= 2) {
    uint8_t op = f.b[1];
    char pa[12], pb[12];
    if ((op == 0x82 || op == 0x84 || op == 0x86 || op == 0x81 || op == 0x9D) && f.n >= 4) { fmtPa(pa, f.b[2] << 8 | f.b[3]); info = pa; }
    if (op == 0x80 && f.n >= 6) { fmtPa(pa, f.b[2] << 8 | f.b[3]); fmtPa(pb, f.b[4] << 8 | f.b[5]); info = String(pa) + " -> " + pb; }
    if (op == 0x47) { for (int i = 2; i < f.n; i++) info += (char)f.b[i]; }
    if (op == 0x90 && f.n >= 3) info = f.b[2] == 0 ? "on" : f.b[2] == 1 ? "standby" : f.b[2] == 2 ? "waking" : "going to standby";
    if (op == 0x44 && f.n >= 3) { char k[8]; sprintf(k, "key %02X", f.b[2]); info = k; }
  }
  const char *ack = f.ack < 0 ? "" : ((f.b[0] & 15) == 15) ? (f.ack ? "bcast" : "rejected") : (f.ack ? "ack" : "nack");
  String j = "{\"type\":\"cec\",\"t\":" + String(f.ms) + ",\"tx\":" + (f.tx ? "true" : "false") + ",\"hex\":\"" + hex +
             "\",\"from\":" + (f.b[0] >> 4) + ",\"to\":" + (f.b[0] & 15) + ",\"op\":\"" + (f.n > 1 ? opName(f.b[1]) : "poll") +
             "\",\"info\":\"" + jsonEsc(info.c_str()) + "\",\"ack\":\"" + ack + "\"}";
  return j;
}

static void frameSeen(const uint8_t *b, int n, int8_t ack, bool tx) {
  Frame &f = logbuf[logCount++ % LOGN];
  f.ms = millis(); f.n = n; f.tx = tx; f.ack = ack;
  memcpy(f.b, b, n);
  broadcast(frameJson(f));
  // device table
  int la = b[0] >> 4;
  if (la < 15) dev[la].seen = millis();
  if (n < 2) return;
  uint8_t op = b[1];
  if ((op == 0x84 || op == 0x82) && n >= 4) dev[la].phys = b[2] << 8 | b[3];
  if (op == 0x82 && activeLa != la) {
    activeLa = la;
    char pa[12]; fmtPa(pa, b[2] << 8 | b[3]);
    if (hookEvents) hookSend(String("{\"event\":\"active_source\",\"name\":\"") + jsonEsc(dev[la].name) + "\",\"la\":" + la + ",\"path\":\"" + pa + "\"}");
  }
  if (op == 0x9D && activeLa == la) activeLa = -1;
  if (op == 0x47 && la < 15) { int m = min(n - 2, 14); memcpy(dev[la].name, b + 2, m); dev[la].name[m] = 0; }
  if (op == 0x87 && n >= 5) dev[la].vendor = b[2] << 16 | b[3] << 8 | b[4];
  if (op == 0x90 && n >= 3) dev[la].power = b[2];
  const char *tvBefore = tvState;
  if (la == 0) {
    if (op == 0x36 && (b[0] & 15) == 15) tvState = "standby";
    else if (op == 0x90 && n >= 3) tvState = b[2] == 0 ? "on" : "standby";
    else if (op == 0x80 || op == 0x86 || op == 0x85 || op == 0x82) tvState = "on";
  }
  if ((op == 0x04 || op == 0x0D) && (b[0] & 15) == 0) tvState = "on";
  if (tvState != tvBefore && hookEvents) hookSend(String("{\"event\":\"tv\",\"state\":\"") + tvState + "\"}");
}

// decoder (same timing rules as the probe)
static struct { uint32_t tFall, tLast; bool low, active; uint8_t b[16], ack[16]; int nbytes, nbits; uint16_t cur; } rx;

static void rxFlush() {
  if (rx.nbytes > 0) {
    bool bcast = (rx.b[0] & 15) == 15, pulled = false, allAck = true;
    for (int k = 0; k < rx.nbytes; k++) { if (rx.ack[k]) allAck = false; else pulled = true; }
    int8_t ack = bcast ? !pulled : allAck;
    frameSeen(rx.b, rx.nbytes, ack, false);
  }
  rx.nbytes = 0; rx.nbits = 0; rx.cur = 0; rx.active = false;
}

static void rxEdge(uint8_t lvl, uint32_t t) {
  rx.tLast = t;
  if (!lvl) { rx.tFall = t; rx.low = true; return; }
  if (!rx.low) return;
  rx.low = false;
  uint32_t lw = t - rx.tFall;
  if (lw >= 3200 && lw <= 4300) { if (rx.active && rx.nbytes) rxFlush(); rx.active = true; rx.nbytes = rx.nbits = 0; rx.cur = 0; return; }
  if (!rx.active) return;
  int bit;
  if (lw >= 250 && lw < 1050) bit = 1;
  else if (lw >= 1050 && lw <= 2100) bit = 0;
  else { rxFlush(); return; }
  rx.cur = (rx.cur << 1) | bit;
  if (++rx.nbits == 10) {
    if (rx.nbytes < 16) { rx.b[rx.nbytes] = rx.cur >> 2; rx.ack[rx.nbytes] = rx.cur & 1; rx.nbytes++; }
    bool eom = (rx.cur >> 1) & 1;
    rx.nbits = 0; rx.cur = 0;
    if (eom) rxFlush();
  }
}

static bool txActive = false;
static void cecPump() {
  while (evTail != evHead) {
    uint16_t i = evTail;
    Ev e; e.t = evbuf[i].t; e.lvl = evbuf[i].lvl;
    evTail = (i + 1) & (EVN - 1);
    if (!txActive) rxEdge(e.lvl, e.t);
  }
  if (rx.active && !rx.low && (uint32_t)esp_timer_get_time() - rx.tLast > 8000) rxFlush();
}

// ---------------------------------------------------------------- CEC: transmit (per-bit critical sections)
static portMUX_TYPE cecMux = portMUX_INITIALIZER_UNLOCKED;

// 1 = acknowledged (broadcast: not rejected), 0 = NACK / rejected, -1 = arbitration lost / bus error, -2 = bus busy
static int cecTx1(const uint8_t *b, int n) {
  gpio_num_t g = (gpio_num_t)P_CEC0;
  uint32_t w0 = millis();
  for (;;) {
    cecPump();
    if (!rx.low && !rx.active && (uint32_t)esp_timer_get_time() - rx.tLast > 17000 && gpio_get_level(g)) break;
    if (millis() - w0 > 1000) return -2;
    delay(1);
  }
  int result = 1;
  bool bcast = (b[0] & 15) == 15;
  auto until = [](int64_t t) { while (esp_timer_get_time() < t) {} };
  txActive = true;
  gpio_set_level(g, 1);
  gpio_set_direction(g, GPIO_MODE_INPUT_OUTPUT_OD);
  int64_t t = esp_timer_get_time();
  portENTER_CRITICAL(&cecMux);
  gpio_set_level(g, 0); until(t + 3700); gpio_set_level(g, 1);
  portEXIT_CRITICAL(&cecMux);
  t += 4500; until(t);
  for (int i = 0; i < n && result == 1; i++) {
    for (int k = 0; k < 10; k++) {
      int bit = k < 8 ? (b[i] >> (7 - k)) & 1 : k == 8 ? (i == n - 1) : 1;
      portENTER_CRITICAL(&cecMux);
      gpio_set_level(g, 0); until(t + (bit ? 600 : 1500)); gpio_set_level(g, 1);
      int lv = 1;
      if (bit) { until(t + 1050); lv = gpio_get_level(g); }
      portEXIT_CRITICAL(&cecMux);
      if (bit) {
        if (k == 9) { bool pulled = !lv; if (bcast ? pulled : !pulled) result = 0; }
        else if (!lv) { result = -1; break; }
      }
      t += 2400; until(t);
    }
  }
  gpio_set_level(g, 1);
  gpio_set_direction(g, GPIO_MODE_INPUT);
  evTail = evHead;               // drop our own edges
  rx.tLast = (uint32_t)esp_timer_get_time();
  txActive = false;
  return result;
}

static int cecSend(const uint8_t *b, int n) {
  int r = -2;
  for (int i = 0; i < 3; i++) { r = cecTx1(b, n); if (r == 1) break; delay(10); }
  frameSeen(b, n, r == 1 ? 1 : r == 0 ? 0 : -1, true);
  return r;
}

// queue: API handlers run in the async_tcp task, transmission happens in loop()
static QueueHandle_t txQueue;
struct TxReq { uint8_t n; uint8_t b[16]; };

static int parseHexFrame(const String &s, uint8_t *b) {
  int n = 0;
  for (size_t i = 0; i < s.length() && n < 16;) {
    char c = s[i];
    if (c == ':' || c == ' ' || c == '-') { i++; continue; }
    if (i + 1 >= s.length() || !isxdigit(c) || !isxdigit(s[i + 1])) return -1;
    b[n++] = strtoul(s.substring(i, i + 2).c_str(), nullptr, 16);
    i += 2;
  }
  return n;
}

// ---------------------------------------------------------------- IR sniffer (GPIO7 = switch's IR receiver output)
// Decoding by IRremoteESP8266 (~100 protocols); anything unknown is reported as raw mark/space timings.
static IRrecv irrecv(P_IR, 1024, 15, true);
static decode_results irRes;
struct IrCode { uint32_t ms; char proto[24]; uint32_t addr, cmd; uint64_t value; uint16_t bits; bool repeat; };
static IrCode irLog[32]; static uint32_t irCount;
static String irLast = "{}";

static String u64hex(uint64_t v) { char b[20]; snprintf(b, sizeof b, "%llX", (unsigned long long)v); return b; }

static String irJson(const IrCode &c, const String &raw) {
  String j = "{\"type\":\"ir\",\"t\":" + String(c.ms) + ",\"proto\":\"" + c.proto + "\",\"addr\":\"" + String(c.addr, HEX) +
             "\",\"cmd\":\"" + String(c.cmd, HEX) + "\",\"value\":\"" + u64hex(c.value) + "\",\"bits\":" + c.bits +
             ",\"repeat\":" + (c.repeat ? "true" : "false");
  if (raw.length()) j += ",\"raw\":\"" + raw + "\"";
  return j + "}";
}

// IR actions: "learned" code -> action. Stored in NVS "ir"/"rules", one rule per line, fields tab separated:
// name, protocol, value (hex), action (input|next|cec|zb|hook), argument, repeat (1 = also on held-key repeats)
struct IrRule { String name, proto, value, action, arg; bool rep; };
static std::vector<IrRule> irRules;
static String irRulesText;

static void irRulesParse(const String &text) {
  irRules.clear();
  int a = 0;
  while (a < (int)text.length()) {
    int e = text.indexOf('\n', a); if (e < 0) e = text.length();
    String line = text.substring(a, e); a = e + 1;
    String f[6]; int k = 0, b = 0;
    for (int i = 0; i <= (int)line.length() && k < 6; i++)
      if (i == (int)line.length() || line[i] == '\t') { f[k++] = line.substring(b, i); b = i + 1; }
    if (k >= 5 && f[1].length() && f[2].length()) irRules.push_back({f[0], f[1], f[2], f[3], f[4], f[5] == "1"});
  }
  irRulesText = text;
}

static void irRun(const IrRule &r, const IrCode &c) {
  event("ir_action", r.name + ": " + r.action + " " + r.arg);
  if (r.action == "input") zbSend("port " + r.arg);
  else if (r.action == "next") zbSend("next");
  else if (r.action == "zb") zbSend(r.arg);
  else if (r.action == "cec") { TxReq q; int n = parseHexFrame(r.arg, q.b); if (n > 0) { q.n = n; xQueueSend(txQueue, &q, 0); } }
  if (r.action == "hook" || (hookEvents && hookUrl.length()))
    hookSend("{\"event\":\"ir_action\",\"name\":\"" + jsonEsc(r.name.c_str()) + "\",\"action\":\"" + r.action +
             "\",\"arg\":\"" + jsonEsc(r.arg.c_str()) + "\"}");
}

static void irActions(const IrCode &c) {
  static String lastKey; static uint32_t lastMs;
  String key = String(c.proto) + ":" + u64hex(c.value);
  bool held = c.repeat || (key == lastKey && millis() - lastMs < 350);   // repeat frames, or the same frame again
  lastKey = key; lastMs = millis();
  if (hookIrAll && !held)
    hookSend("{\"event\":\"ir\",\"proto\":\"" + String(c.proto) + "\",\"value\":\"" + u64hex(c.value) + "\",\"addr\":\"" +
             String(c.addr, HEX) + "\",\"cmd\":\"" + String(c.cmd, HEX) + "\"}");
  for (auto &r : irRules)
    if (r.proto.equalsIgnoreCase(c.proto) && r.value.equalsIgnoreCase(u64hex(c.value)) && (!held || r.rep)) irRun(r, c);
}

static void irPump() {
  if (!irrecv.decode(&irRes)) return;
  bool retried = false;
  // Some remotes (Samsung) leave a short spurious pulse right after the frame; the strict decoders then reject
  // it. Second attempt with pulses under 200 us filtered out (all common protocols use >= 400 us).
  if (irRes.decode_type == decode_type_t::UNKNOWN && irrecv.decode(&irRes, nullptr, 0, 200) &&
      irRes.decode_type != decode_type_t::UNKNOWN) retried = true;
  IrCode &c = irLog[irCount++ % 32];
  c.ms = millis();
  strncpy(c.proto, typeToString(irRes.decode_type).c_str(), sizeof c.proto - 1); c.proto[sizeof c.proto - 1] = 0;
  c.addr = irRes.address; c.cmd = irRes.command; c.value = irRes.value; c.bits = irRes.bits; c.repeat = irRes.repeat;
  String raw;
  if (irRes.decode_type == decode_type_t::UNKNOWN)
    for (uint16_t i = 1; i < irRes.rawlen && raw.length() < 1600; i++)
      raw += String(i > 1 ? " " : "") + (i & 1 ? "" : "-") + String(irRes.rawbuf[i] * kRawTick);
  irLast = irJson(c, raw);
  if (retried) irLast = irLast.substring(0, irLast.length() - 1) + ",\"filtered\":true}";
  broadcast(irLast);
  Serial.printf("[ir] %s addr=%lX cmd=%lX value=%s bits=%u%s\n", c.proto, (unsigned long)c.addr, (unsigned long)c.cmd,
                u64hex(c.value).c_str(), c.bits, c.repeat ? " repeat" : "");
  if (c.value || irRes.decode_type != decode_type_t::UNKNOWN) irActions(c);
  irrecv.resume();
}

// ---------------------------------------------------------------- ZB32 link (UART1: GPIO20 RX, GPIO21 TX)
static struct {
  bool online = false;
  uint32_t lastLine = 0;
  String ver;
  int port = 0;              // 1..3
  bool pending = false;
  uint8_t signal = 0;        // bit (input-1)
  bool cfgAuto = true;
  String cfgBase, cfgSleep;
  int cfgDelay = 60;
  int cfgBoot = 0, cfgLeds = 1, cfgIr = 1, cfgRoute = 1, cfgAutoSig = 0;
} zb;
struct ZbDev { int la; String pa; int in; bool active; String name; };
static std::vector<ZbDev> zbDevs, zbDevsNew;
static bool zbPaused = false;
static String zbLineBuf;

static void zbSend(const String &cmd) {
  if (zbPaused) return;
  Serial1.print(cmd); Serial1.print("\r\n");
}

static uint16_t parsePa(const String &s);

static void zbLine(const String &l) {
  if (millis() < 4000 && l.startsWith("err unknown")) return;   // ESP ROM boot text that reached the ZB32 RX
  zb.lastLine = millis();
  zb.online = true;
  int p;
  if (l.startsWith("boot zb32fw ")) { zb.ver = l.substring(12, l.indexOf(' ', 12)); zbSend("cfg"); zbSend("devs"); zbSend("status"); }
  else if (l.startsWith("ver zb32fw ")) zb.ver = l.substring(11, l.indexOf(' ', 11));
  else if ((p = l.indexOf("port=")) >= 0 && !l.startsWith("status")) { zb.port = l.charAt(p + 5) - '0'; zb.pending = true; }
  else if (l.startsWith("switched ")) {
    zb.port = l.charAt(9) - '0'; zb.pending = false;
    if (hookEvents) hookSend("{\"event\":\"input\",\"input\":" + String(zb.port) + "}");
  }
  else if (l.startsWith("status ")) {
    if ((p = l.indexOf("port=")) >= 0) zb.port = l.charAt(p + 5) - '0';
    if ((p = l.indexOf("pending=")) >= 0) zb.pending = l.charAt(p + 8) == '1';
    if ((p = l.indexOf("r11=")) >= 0) {
      uint8_t m = strtoul(l.substring(p + 4, p + 6).c_str(), nullptr, 16), s = 0;
      for (int in = 1; in <= 3; in++) if (m & (1 << (3 - in))) s |= 1 << (in - 1);   // reversed: bit2 = input 1
      zb.signal = s;
    }
  } else if (l.startsWith("cfg ")) {
    auto val = [&](const char *k) { int a = l.indexOf(k); if (a < 0) return String(); a += strlen(k); int e = l.indexOf(' ', a); return l.substring(a, e < 0 ? l.length() : e); };
    zb.cfgAuto = val("auto=") == "1";
    zb.cfgBase = val("base=");
    zb.cfgDelay = val("delay=").toInt();
    if (val("boot=").length()) zb.cfgBoot = val("boot=").toInt();
    if (val("leds=").length()) zb.cfgLeds = val("leds=").toInt();
    if (val("ir=").length()) zb.cfgIr = val("ir=").toInt();
    if (val("route=").length()) zb.cfgRoute = val("route=").toInt();
    if (val("autosig=").length()) zb.cfgAutoSig = val("autosig=").toInt();
    int s = l.indexOf("sleep=");
    zb.cfgSleep = s >= 0 ? l.substring(s + 6) : "";
  } else if (l.startsWith("dev ")) {
    // dev <la> <pa> in=<n> [active] [<name>]
    ZbDev d;
    String f[4]; int k = 0, p0 = 4;
    for (int i = 4; i <= (int)l.length() && k < 3; i++)
      if (i == (int)l.length() || l[i] == ' ') { f[k++] = l.substring(p0, i); p0 = i + 1; }
    String rest = p0 < (int)l.length() ? l.substring(p0) : "";
    d.la = f[0].toInt(); d.pa = f[1]; d.in = f[2].startsWith("in=") ? f[2].substring(3).toInt() : 0;
    d.active = rest == "active" || rest.startsWith("active ");
    d.name = d.active ? (rest.length() > 7 ? rest.substring(7) : "") : rest;
    zbDevsNew.push_back(d);
    if (d.la >= 0 && d.la < 15) {
      uint16_t pa = parsePa(d.pa);
      if (pa != 0xFFFF) dev[d.la].phys = pa;
      if (d.name.length() && !dev[d.la].name[0]) strncpy(dev[d.la].name, d.name.c_str(), 14);
      if (d.active) activeLa = d.la;
    }
  } else if (l == "devs end") { zbDevs = zbDevsNew; zbDevsNew.clear(); }
  // replies to the periodic polls only update state; everything else is an event
  if (l.startsWith("status ") || l.startsWith("cfg ") || l.startsWith("dev ") || l == "devs end" || l.startsWith("ver ")) return;
  event("zb32", l);
}

static void zbPoll() {
  if (zbPaused) return;
  while (Serial1.available()) {
    char c = Serial1.read();
    if (c == '\n') { zbLineBuf.trim(); if (zbLineBuf.length()) zbLine(zbLineBuf); zbLineBuf = ""; }
    else if (c != '\r' && zbLineBuf.length() < 200) zbLineBuf += c;
  }
  static uint32_t lastStatus, lastDevs;
  if (millis() - lastStatus > 5000) { lastStatus = millis(); zbSend("status"); }
  if (millis() - lastDevs > 30000) { lastDevs = millis(); zbSend("devs"); }
  if (zb.online && millis() - zb.lastLine > 15000) zb.online = false;
}

// ---------------------------------------------------------------- ZB32 firmware upload buffer
static uint8_t *zbImg;              // 64 KB, allocated on first upload
static uint32_t zbImgLen;
static volatile bool zbFlashReq;
static String zbFlashResult = "none";

class EventPrint : public Print {
 public:
  String line;
  size_t write(uint8_t c) override {
    if (c == '\n') { event("flash", line); line = ""; } else line += (char)c;
    return 1;
  }
};

static void doZbFlash() {
  zbPaused = true;
  event("flash", String("ZB32: programming ") + zbImgLen + " bytes");
  EventPrint ep;
  uint32_t len = (zbImgLen + 511) & ~511u;
  bool ok = zbFlash(zbImg, 0, len, ep);
  zbReset();
  zbFlashResult = ok ? "ok" : "failed";
  delay(300);
  while (Serial1.available()) Serial1.read();
  zbPaused = false;
  zbSend(""); zbSend("ver"); zbSend("cfg"); zbSend("devs"); zbSend("status");
}

// ---------------------------------------------------------------- Wi-Fi
static String wifiSsid, wifiPass;
static uint32_t wifiStartMs;

static void startAp() {
  if (apOn) return;
  uint8_t mac[6]; WiFi.macAddress(mac);
  char ap[48]; snprintf(ap, sizeof ap, "%s-%02X%02X", hostName.c_str(), mac[4], mac[5]);
  WiFi.mode(wifiSsid.length() ? WIFI_AP_STA : WIFI_AP);
  WiFi.softAP(ap);
  dns.start(53, "*", WiFi.softAPIP());
  apOn = true;
  event("wifi", String("setup access point ") + ap + " at " + WiFi.softAPIP().toString());
}
static void stopAp() {
  if (!apOn) return;
  dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  apOn = false;
  event("wifi", "setup access point off");
}

static void wifiBegin() {
  Preferences pr; pr.begin("wifi", true);
  wifiSsid = pr.getString("ssid", ""); wifiPass = pr.getString("pass", "");
  pr.end();
  WiFi.setHostname(hostName.c_str());
  if (!wifiSsid.length()) { startAp(); return; }
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);   // modem sleep drops multicast (mDNS) and adds latency
  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  wifiStartMs = millis();
  // start mDNS before the connection comes up: it enables the interface (and joins 224.0.0.251) on the IP event
  if (MDNS.begin(hostName.c_str())) MDNS.addService("http", "tcp", 80);
}

static void wifiPoll() {
  static bool wasUp = false;
  bool up = WiFi.status() == WL_CONNECTED;
  if (up && !wasUp) {
    event("wifi", "connected to " + wifiSsid + ", IP " + WiFi.localIP().toString() + ", http://" + hostName + ".local/");
    WiFi.setSleep(false);
    if (apOn) stopAp();
  }
  if (!up && wasUp) { event("wifi", "connection lost"); wifiStartMs = millis(); }
  wasUp = up;
  if (!up && !apOn && millis() - wifiStartMs > 30000) startAp();   // keep trying STA in AP_STA mode
  if (apOn) dns.processNextRequest();
}

// ---------------------------------------------------------------- HTTP API
static uint16_t parsePa(const String &s) {
  int v[4] = {0}, k = 0;
  for (char c : s) { if (c == '.') { if (++k > 3) return 0xFFFF; } else if (isdigit(c)) v[k] = v[k] * 10 + (c - '0'); else return 0xFFFF; }
  return k == 3 ? (v[0] << 12 | v[1] << 8 | v[2] << 4 | v[3]) : 0xFFFF;
}
static int inputFor(uint16_t base, uint16_t a) {   // connector 1..3 of a path under the switch, else 0
  int d = 0; for (int k = 0; k < 4; k++) if ((base >> (12 - 4 * k)) & 15) d = k + 1;
  if (d >= 4) return 0;
  for (int k = 0; k < d; k++) if (((a ^ base) >> (12 - 4 * k)) & 15) return 0;
  int x = (a >> (12 - 4 * d)) & 15;
  return (x >= 1 && x <= 3) ? 4 - x : 0;
}

static String statusJson() {
  uint16_t base = parsePa(zb.cfgBase);
  String j = "{\"input\":" + String(zb.port) + ",\"pending\":" + (zb.pending ? "true" : "false") + ",\"inputs\":[";
  for (int in = 1; in <= 3; in++) {
    String name; int la = -1; bool active = false;
    for (auto &d : zbDevs) if (d.in == in) { name = d.name; la = d.la; active = d.active; }
    if (!name.length() && base != 0xFFFF) {   // fallback: the ESP's own table
      for (int k = 1; k < 15; k++) if (dev[k].phys != 0xFFFF && inputFor(base, dev[k].phys) == in) { name = dev[k].name; la = k; active = k == activeLa; }
    }
    if (in > 1) j += ",";
    String label = inLabel[in - 1];
    j += "{\"n\":" + String(in) + ",\"name\":\"" + jsonEsc((label.length() ? label : name).c_str()) + "\",\"device\":\"" +
         jsonEsc(name.c_str()) + "\",\"label\":\"" + jsonEsc(label.c_str()) + "\",\"la\":" + la + ",\"signal\":" +
         ((zb.signal >> (in - 1)) & 1 ? "true" : "false") + ",\"active\":" + (active ? "true" : "false") + "}";
  }
  j += "],\"active\":";
  if (activeLa >= 0) {
    char pa[12]; fmtPa(pa, dev[activeLa].phys);
    j += "{\"la\":" + String(activeLa) + ",\"name\":\"" + jsonEsc(dev[activeLa].name) + "\",\"path\":\"" + pa + "\"}";
  } else j += "null";
  j += ",\"tv\":\"" + String(tvState) + "\"";
  j += ",\"config\":{\"auto\":" + String(zb.cfgAuto ? "true" : "false") + ",\"base\":\"" + jsonEsc(zb.cfgBase.c_str()) +
       "\",\"delay\":" + zb.cfgDelay + ",\"sleep\":\"" + jsonEsc(zb.cfgSleep.c_str()) + "\",\"boot\":" + zb.cfgBoot +
       ",\"leds\":" + (zb.cfgLeds ? "true" : "false") + ",\"ir\":" + (zb.cfgIr ? "true" : "false") +
       ",\"route\":" + (zb.cfgRoute ? "true" : "false") + ",\"autosig\":" + (zb.cfgAutoSig ? "true" : "false") + "}";
  j += ",\"device\":{\"name\":\"" + jsonEsc(hostName.c_str()) + "\",\"password\":" + (webPass.length() ? "true" : "false") + "}";
  j += ",\"ha\":{\"url\":\"" + jsonEsc(hookUrl.c_str()) + "\",\"irall\":" + (hookIrAll ? "true" : "false") + ",\"events\":" + (hookEvents ? "true" : "false") + "}";
  j += ",\"zb32\":{\"online\":" + String(zb.online ? "true" : "false") + ",\"version\":\"" + jsonEsc(zb.ver.c_str()) +
       "\",\"flash\":\"" + zbFlashResult + "\"}";
  j += ",\"esp\":{\"version\":\"" FW_VERSION "\",\"build\":\"" __DATE__ " " __TIME__ "\",\"uptime\":" + String(millis() / 1000) +
       ",\"ip\":\"" + WiFi.localIP().toString() + "\",\"ssid\":\"" + jsonEsc(wifiSsid.c_str()) + "\",\"rssi\":" + WiFi.RSSI() +
       ",\"ap\":" + (apOn ? "true" : "false") + ",\"heap\":" + ESP.getFreeHeap() + "}}";
  return j;
}

static String devicesJson() {
  String j = "[";
  bool first = true;
  for (int la = 0; la < 15; la++) {
    Dev &d = dev[la];
    if (d.phys == 0xFFFF && !d.name[0] && !d.seen) continue;
    char pa[12] = "?"; if (d.phys != 0xFFFF) fmtPa(pa, d.phys);
    char vend[8] = ""; if (d.vendor) sprintf(vend, "%06lX", (unsigned long)d.vendor);
    int in = 0;
    for (auto &z : zbDevs) if (z.la == la) in = z.in;
    j += String(first ? "" : ",") + "{\"la\":" + la + ",\"path\":\"" + pa + "\",\"name\":\"" + jsonEsc(d.name) + "\",\"vendor\":\"" + vend +
         "\",\"power\":" + d.power + ",\"input\":" + in + ",\"active\":" + (la == activeLa ? "true" : "false") +
         ",\"seen\":" + (d.seen ? (long)((millis() - d.seen) / 1000) : -1L) + "}";
    first = false;
  }
  return j + "]";
}

static String arg(AsyncWebServerRequest *r, const char *k) {
  if (r->hasParam(k, true)) return r->getParam(k, true)->value();
  if (r->hasParam(k)) return r->getParam(k)->value();
  return String();
}

static void ok(AsyncWebServerRequest *r, const String &extra = "") { r->send(200, "application/json", "{\"ok\":true" + extra + "}"); }
static void bad(AsyncWebServerRequest *r, const String &msg) { r->send(400, "application/json", "{\"ok\":false,\"error\":\"" + jsonEsc(msg.c_str()) + "\"}"); }

// commands from the async task are handed to loop() through this queue
static QueueHandle_t cmdQueue;
struct Cmd { char text[96]; };
static void queueZb(const String &s) { Cmd c; strncpy(c.text, s.c_str(), sizeof c.text - 1); c.text[sizeof c.text - 1] = 0; xQueueSend(cmdQueue, &c, 0); }

static volatile bool rebootReq;

// ---------------------------------------------------------------- Home Assistant webhook sender (own task: HTTP blocks)
static QueueHandle_t hookQueue;
static void hookSend(const String &json) {
  if (!hookUrl.length() || !hookQueue) return;
  String *p = new String(json);
  if (xQueueSend(hookQueue, &p, 0) != pdTRUE) delete p;
}
static void hookTask(void *) {
  for (;;) {
    String *p;
    if (xQueueReceive(hookQueue, &p, portMAX_DELAY) != pdTRUE) continue;
    if (WiFi.status() == WL_CONNECTED && hookUrl.length()) {
      HTTPClient http;
      http.setTimeout(3000);
      if (http.begin(hookUrl)) {
        http.addHeader("Content-Type", "application/json");
        int code = http.POST(*p);
        if (code < 200 || code >= 300) Serial.printf("[hook] HTTP %d\n", code);
        http.end();
      }
    }
    delete p;
  }
}
static void loadHook() {
  Preferences pr; pr.begin("ha", true);
  hookUrl = pr.getString("url", ""); hookIrAll = pr.getBool("irall", false); hookEvents = pr.getBool("events", true);
  pr.end();
  pr.begin("ir", true); irRulesParse(pr.getString("rules", "")); pr.end();
}

static bool authOk(AsyncWebServerRequest *r) {
  return !webPass.length() || r->authenticate("admin", webPass.c_str());
}

static void setupWeb() {
  server.addMiddleware([](AsyncWebServerRequest *r, ArMiddlewareNext next) {
    if (authOk(r)) return next();
    r->requestAuthentication(AsyncAuthType::AUTH_BASIC, hostName.c_str());
  });
  server.on("/api/settings", HTTP_POST, [](AsyncWebServerRequest *r) {
    Preferences pr; pr.begin("dev", false);
    bool restart = false;
    if (r->hasParam("name", true)) {
      String n = arg(r, "name"); n.trim(); n.toLowerCase();
      String clean; for (char c : n) if (isalnum(c) || c == '-') clean += c;
      if (clean.length() && clean != hostName) { pr.putString("name", clean); restart = true; }
    }
    for (int i = 0; i < 3; i++) {
      String k = "l" + String(i + 1);
      if (r->hasParam(k.c_str(), true)) { inLabel[i] = arg(r, k.c_str()); inLabel[i].trim(); pr.putString(k.c_str(), inLabel[i]); }
    }
    if (r->hasParam("password", true)) { webPass = arg(r, "password"); pr.putString("pass", webPass); }
    pr.end();
    ok(r, restart ? ",\"restart\":true" : "");
    if (restart) rebootReq = true;
  });
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *r) { r->send(200, "text/html", WEBUI_HTML); });
  server.on("/api/status", HTTP_GET, [](AsyncWebServerRequest *r) { r->send(200, "application/json", statusJson()); });
  server.on("/api/devices", HTTP_GET, [](AsyncWebServerRequest *r) { r->send(200, "application/json", devicesJson()); });
  server.on("/api/input", HTTP_POST, [](AsyncWebServerRequest *r) {
    int n = arg(r, "n").toInt();
    if (n < 1 || n > 3) return bad(r, "n must be 1..3");
    queueZb("port " + String(n)); ok(r);
  });
  server.on("/api/config", HTTP_POST, [](AsyncWebServerRequest *r) {
    String v;
    if ((v = arg(r, "auto")).length()) queueZb(String("set auto ") + (v == "1" || v == "true" || v == "on" ? "1" : "0"));
    if ((v = arg(r, "delay")).length()) queueZb("set delay " + String(v.toInt()));
    if (r->hasParam("sleep", true) || r->hasParam("sleep")) queueZb("set sleep " + arg(r, "sleep"));
    if ((v = arg(r, "base")).length()) queueZb("set base " + v);
    auto flag = [&](const char *k, const char *cmd) {
      String x = arg(r, k);
      if (x.length()) queueZb(String(cmd) + (x == "true" || x == "on" ? "1" : x == "false" || x == "off" ? "0" : x.substring(0, 1).c_str()));
    };
    flag("boot", "set boot "); flag("leds", "set leds "); flag("ir", "set ir "); flag("route", "set route "); flag("autosig", "set autosig ");
    queueZb("cfg");
    ok(r);
  });
  server.on("/api/cec/send", HTTP_POST, [](AsyncWebServerRequest *r) {
    TxReq q; int n = parseHexFrame(arg(r, "frame"), q.b);
    if (n < 1) return bad(r, "frame: hex bytes like F4:36");
    q.n = n; xQueueSend(txQueue, &q, 0); ok(r, ",\"queued\":true");
  });
  server.on("/api/cec/log", HTTP_GET, [](AsyncWebServerRequest *r) {
    int want = arg(r, "n").toInt(); if (want <= 0 || want > LOGN) want = 100;
    uint32_t have = min<uint32_t>(logCount, LOGN), from = logCount - min<uint32_t>(have, want);
    String j = "[";
    for (uint32_t i = from; i < logCount; i++) { if (i > from) j += ","; j += frameJson(logbuf[i % LOGN]); }
    r->send(200, "application/json", j + "]");
  });
  server.on("/api/ir/actions", HTTP_GET, [](AsyncWebServerRequest *r) {
    String j = "[";
    for (size_t i = 0; i < irRules.size(); i++) {
      auto &x = irRules[i];
      j += String(i ? "," : "") + "{\"name\":\"" + jsonEsc(x.name.c_str()) + "\",\"proto\":\"" + jsonEsc(x.proto.c_str()) + "\",\"value\":\"" +
           jsonEsc(x.value.c_str()) + "\",\"action\":\"" + x.action + "\",\"arg\":\"" + jsonEsc(x.arg.c_str()) + "\",\"repeat\":" + (x.rep ? "true" : "false") + "}";
    }
    r->send(200, "application/json", j + "]");
  });
  server.on("/api/ir/actions", HTTP_POST, [](AsyncWebServerRequest *r) {   // rules=<lines, tab separated fields>
    String t = arg(r, "rules");
    if (t.length() > 3000) return bad(r, "too many rules");
    irRulesParse(t);
    Preferences pr; pr.begin("ir", false); pr.putString("rules", irRulesText); pr.end();
    ok(r, ",\"count\":" + String(irRules.size()));
  });
  server.on("/api/ha", HTTP_POST, [](AsyncWebServerRequest *r) {   // url=, irall=0|1, events=0|1, test=1
    Preferences pr; pr.begin("ha", false);
    if (r->hasParam("url", true)) { hookUrl = arg(r, "url"); hookUrl.trim(); pr.putString("url", hookUrl); }
    if (r->hasParam("irall", true)) { hookIrAll = arg(r, "irall") == "1"; pr.putBool("irall", hookIrAll); }
    if (r->hasParam("events", true)) { hookEvents = arg(r, "events") == "1"; pr.putBool("events", hookEvents); }
    pr.end();
    if (arg(r, "test") == "1") hookSend("{\"event\":\"test\",\"text\":\"hello from " + hostName + "\"}");
    ok(r);
  });
  server.on("/api/ir/last", HTTP_GET, [](AsyncWebServerRequest *r) { r->send(200, "application/json", irLast); });
  server.on("/api/ir/log", HTTP_GET, [](AsyncWebServerRequest *r) {
    String j = "["; uint32_t from = irCount > 32 ? irCount - 32 : 0;
    for (uint32_t i = from; i < irCount; i++) { if (i > from) j += ","; j += irJson(irLog[i % 32], ""); }
    r->send(200, "application/json", j + "]");
  });
  server.on("/api/zb32/command", HTTP_POST, [](AsyncWebServerRequest *r) {
    String c = arg(r, "cmd"); if (!c.length()) return bad(r, "cmd missing");
    queueZb(c); ok(r);
  });
  server.on("/api/zb32/reset", HTTP_POST, [](AsyncWebServerRequest *r) { queueZb("\x01reset"); ok(r); });
  server.on("/api/reboot", HTTP_POST, [](AsyncWebServerRequest *r) { rebootReq = true; ok(r); });
  server.on("/api/wifi", HTTP_POST, [](AsyncWebServerRequest *r) {
    String s = arg(r, "ssid"), p = arg(r, "pass");
    if (!s.length()) return bad(r, "ssid missing");
    Preferences pr; pr.begin("wifi", false); pr.putString("ssid", s); pr.putString("pass", p); pr.end();
    ok(r); rebootReq = true;
  });
  // ESP firmware update
  server.on("/api/update/esp", HTTP_POST,
      [](AsyncWebServerRequest *r) {
        bool good = !Update.hasError();
        r->send(good ? 200 : 500, "application/json", good ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"update failed\"}");
        if (good) rebootReq = true;
      },
      [](AsyncWebServerRequest *r, const String &fn, size_t index, uint8_t *data, size_t len, bool final) {
        if (!authOk(r)) return;
        if (!index) { event("update", "ESP: receiving " + fn); Update.begin(UPDATE_SIZE_UNKNOWN); }
        if (Update.write(data, len) != len) Update.printError(Serial);
        if (final) { bool e = Update.end(true); event("update", String("ESP: ") + (e ? "image ok, rebooting" : "image rejected")); }
      });
  // ZB32 firmware update (raw .bin from address 0)
  server.on("/api/update/zb32", HTTP_POST,
      [](AsyncWebServerRequest *r) {
        if (!zbImgLen) return bad(r, "empty upload");
        if (zbImgLen > 0xFA00 && zbImgLen != 0x10000) return bad(r, "image too large (max 0xFA00, or a full 64 KB dump)");
        zbFlashResult = "running"; zbFlashReq = true; ok(r, ",\"queued\":true");
      },
      [](AsyncWebServerRequest *r, const String &fn, size_t index, uint8_t *data, size_t len, bool final) {
        if (!authOk(r)) return;
        if (!index) {
          if (!zbImg) zbImg = (uint8_t *)malloc(0x10000);
          zbImgLen = 0;
          if (zbImg) memset(zbImg, 0xFF, 0x10000);
          event("update", "ZB32: receiving " + fn);
        }
        if (!zbImg || index + len > 0x10000) { zbImgLen = 0x20000; return; }
        memcpy(zbImg + index, data, len);
        zbImgLen = index + len;
      });
  ws.onEvent([](AsyncWebSocket *, AsyncWebSocketClient *c, AwsEventType t, void *, uint8_t *, size_t) {
    if (t == WS_EVT_CONNECT) c->text("{\"type\":\"hello\",\"text\":\"connected\"}");
  });
  server.addHandler(&ws);
  server.onNotFound([](AsyncWebServerRequest *r) {
    if (apOn) return r->redirect("http://" + WiFi.softAPIP().toString() + "/");   // captive portal
    r->send(404, "text/plain", "not found");
  });
  server.begin();
}

// ---------------------------------------------------------------- USB console (debugging)
static void console() {
  static String line;
  while (Serial.available()) {
    char c = Serial.read();
    if (c != '\n' && c != '\r') { if (line.length() < 200) line += c; continue; }
    line.trim();
    if (!line.length()) continue;
    if (line.startsWith("zb ")) zbSend(line.substring(3));
    else if (line.startsWith("tx ")) { TxReq q; int n = parseHexFrame(line.substring(3), q.b); if (n > 0) { q.n = n; xQueueSend(txQueue, &q, 0); } }
    else if (line.startsWith("wifi ")) {   // wifi <ssid> <password>
      int sp = line.indexOf(' ', 5);
      Preferences pr; pr.begin("wifi", false);
      pr.putString("ssid", sp > 0 ? line.substring(5, sp) : line.substring(5));
      pr.putString("pass", sp > 0 ? line.substring(sp + 1) : "");
      pr.end();
      Serial.println("wifi saved, rebooting"); delay(200); ESP.restart();
    }
    else if (line.startsWith("webpass")) {   // webpass <password> | webpass (no password)
      webPass = line.length() > 8 ? line.substring(8) : "";
      Preferences pr; pr.begin("dev", false); pr.putString("pass", webPass); pr.end();
      Serial.println(webPass.length() ? "web password set" : "web password cleared");
    }
    else if (line == "status") Serial.println(statusJson());
    else if (line == "devs") Serial.println(devicesJson());
    else if (line == "reboot") ESP.restart();
    else Serial.println("commands: status | devs | zb <cmd> | tx <hex> | wifi <ssid> <pass> | webpass [password] | reboot");
    line = "";
  }
}

// ---------------------------------------------------------------- setup / loop
void setup() {
  Serial.begin(115200);
  txQueue = xQueueCreate(8, sizeof(TxReq));
  cmdQueue = xQueueCreate(16, sizeof(Cmd));
  // all GPIOs passive; SWD released; ZB32 reset not touched
  swd::release(); swd::resetAssert(false);
  irrecv.setUnknownThreshold(12);   // ignore noise bursts shorter than 12 pulses
  irrecv.setTolerance(35);          // default 25 %: the Samsung soundbar's held-key frames use 550 us "0" spaces
  irrecv.enableIRIn();
  pinMode(P_CEC0, INPUT_PULLUP);
  attachInterruptArg(P_CEC0, onCecEdge, nullptr, CHANGE);
  Serial1.setRxBufferSize(2048);
  Serial1.begin(115200, SERIAL_8N1, P_URX, P_UTX);
  delay(200);
  zbSend("");   // flush the ESP ROM boot text that reached the ZB32 RX
  zbSend("ver"); zbSend("cfg"); zbSend("devs"); zbSend("status");
  loadDevSettings();
  loadHook();
  hookQueue = xQueueCreate(16, sizeof(String *));
  xTaskCreate(hookTask, "hook", 6144, nullptr, 1, nullptr);
  wifiBegin();
  setupWeb();
  event("boot", "ugreen-switch bridge " FW_VERSION);
}

void loop() {
  cecPump();
  irPump();
  zbPoll();
  wifiPoll();
  console();
  ws.cleanupClients();
  TxReq q;
  if (xQueueReceive(txQueue, &q, 0) == pdTRUE) cecSend(q.b, q.n);
  Cmd c;
  while (xQueueReceive(cmdQueue, &c, 0) == pdTRUE) {
    if (!strcmp(c.text, "\x01reset")) { zbReset(); event("zb32", "reset pulsed"); }
    else zbSend(c.text);
  }
  if (zbFlashReq) { zbFlashReq = false; doZbFlash(); }
  if (rebootReq) { delay(500); ESP.restart(); }
  delay(1);
}
