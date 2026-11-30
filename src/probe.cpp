// Stage 1 probe for the UGREEN CM624 switch: USB console that sniffs the switch's
// UART, the four CEC segments and the IR receiver, and dumps the
// ZB32L003 flash over SWD. All pins start as inputs; nothing is driven until a
// command asks for it.
#include <Arduino.h>
#include "driver/gpio.h"
#include "esp_timer.h"
#include "soc/gpio_reg.h"
#include "soc/gpio_struct.h"
#include "pins.h"
#include "swd.h"
#include <Preferences.h>

static const uint8_t CEC_PIN[4] = {P_CEC0, P_CEC1, P_CEC2, P_CEC3};
static const char *CEC_NAME[4] = {"out", "in1", "in2", "in3"};
enum : uint8_t { SRC_IR = 4, SRC_URX = 5 };

static bool cecPrint = true, irPrint = true, uartHex = false;

// ---------------------------------------------------------------- output helpers
static void stamp() { Serial.printf("[%9.3f] ", millis() / 1000.0); }

// ---------------------------------------------------------------- edge capture
struct Ev { uint32_t t; uint8_t src; uint8_t lvl; };
static const int EVN = 1024;
static volatile Ev evbuf[EVN];
static volatile uint16_t evHead = 0, evTail = 0;
static volatile uint32_t evDrop = 0;
// storm guard: a floating / half-level input can fire millions of interrupts and starve the CPU
static volatile uint32_t evCount[6] = {0};
static volatile uint8_t stormed[6] = {0};
static const uint32_t STORM_LIMIT[6] = {400, 400, 400, 400, 600, 30000};  // edges per 100 ms
static const uint8_t SRC_PIN[6] = {P_CEC0, P_CEC1, P_CEC2, P_CEC3, P_IR, P_URX};
static const char *SRC_NAME[6] = {"CECout", "CECin1", "CECin2", "CECin3", "IR", "U_TX"};

static void IRAM_ATTR onEdge(void *arg) {
  uint32_t a = (uint32_t)(uintptr_t)arg;
  uint8_t pin = a & 0xFF, src = a >> 8;
  if (++evCount[src] > STORM_LIMIT[src]) { GPIO.pin[pin].int_ena = 0; stormed[src] = 1; return; }
  uint32_t t = (uint32_t)esp_timer_get_time();
  uint8_t lvl = (REG_READ(GPIO_IN_REG) >> pin) & 1;
  uint16_t h = evHead, n = (h + 1) & (EVN - 1);
  if (n == evTail) { evDrop++; return; }
  evbuf[h].t = t; evbuf[h].src = src; evbuf[h].lvl = lvl;
  evHead = n;
}

static void attachEdge(uint8_t pin, uint8_t src) {
  attachInterruptArg(pin, onEdge, (void *)(uintptr_t)((src << 8) | pin), CHANGE);
}

// ---------------------------------------------------------------- CEC decoder
struct CecRx {
  uint32_t tFall = 0, tLast = 0;
  bool low = false, active = false, stuckReported = false;
  uint8_t bytes[20], acks[20];
  int nbytes = 0, nbits = 0;
  uint16_t cur = 0;
};
static CecRx cec[4];

static const char *cecOpName(uint8_t op) {
  switch (op) {
    case 0x00: return "FeatureAbort";        case 0x04: return "ImageViewOn";
    case 0x0D: return "TextViewOn";          case 0x36: return "Standby";
    case 0x44: return "UserControlPressed";  case 0x45: return "UserControlReleased";
    case 0x46: return "GiveOSDName";         case 0x47: return "SetOSDName";
    case 0x70: return "SystemAudioModeReq";  case 0x72: return "SetSystemAudioMode";
    case 0x7A: return "ReportAudioStatus";   case 0x7D: return "GiveSysAudioStatus";
    case 0x7E: return "SysAudioModeStatus";  case 0x80: return "RoutingChange";
    case 0x81: return "RoutingInformation";  case 0x82: return "ActiveSource";
    case 0x83: return "GivePhysicalAddr";    case 0x84: return "ReportPhysicalAddr";
    case 0x85: return "RequestActiveSource"; case 0x86: return "SetStreamPath";
    case 0x87: return "DeviceVendorID";      case 0x89: return "VendorCommand";
    case 0x8C: return "GiveDeviceVendorID";  case 0x8D: return "MenuRequest";
    case 0x8E: return "MenuStatus";          case 0x8F: return "GivePowerStatus";
    case 0x90: return "ReportPowerStatus";   case 0x9D: return "InactiveSource";
    case 0x9E: return "CECVersion";          case 0x9F: return "GetCECVersion";
    case 0xA0: return "VendorCommandWithID"; case 0xA3: return "ReportShortAudioDesc";
    case 0xA4: return "RequestShortAudioDesc"; case 0xA7: return "RequestCurrentLatency";
    case 0xA8: return "ReportCurrentLatency";
    case 0xC0: return "InitiateARC";         case 0xC1: return "ReportARCInitiated";
    case 0xC2: return "ReportARCTerminated"; case 0xC3: return "RequestARCInitiation";
    case 0xC4: return "RequestARCTermination"; case 0xC5: return "TerminateARC";
    default: return nullptr;
  }
}

static void autoFrame(const uint8_t *b, int n);

static void cecFlush(int i, const char *why) {
  CecRx &r = cec[i];
  if (cecPrint && r.nbytes > 0) {
    stamp();
    Serial.printf("CEC %s ", CEC_NAME[i]);
    for (int k = 0; k < r.nbytes; k++) Serial.printf(k ? ":%02X" : "%02X", r.bytes[k]);
    bool bcast = (r.bytes[0] & 0x0F) == 0x0F;
    // ACK bit on the wire: 0 = a follower pulled it (ACK for directed, reject for broadcast)
    bool allAck = true, anyPull = false;
    for (int k = 0; k < r.nbytes; k++) { if (r.acks[k]) allAck = false; else anyPull = true; }
    if (bcast) Serial.print(anyPull ? "  [REJECTED]" : "  [bcast]");
    else Serial.print(allAck ? "  [ACK]" : "  [NACK]");
    if (r.nbytes == 1) Serial.print("  <poll>");
    else {
      uint8_t op = r.bytes[1];
      const char *n = cecOpName(op);
      if (n) Serial.printf("  %s", n);
      auto pa = [&](int k) {
        if (r.nbytes > k + 1) Serial.printf(" %d.%d.%d.%d", r.bytes[k] >> 4, r.bytes[k] & 15, r.bytes[k + 1] >> 4, r.bytes[k + 1] & 15);
      };
      if (op == 0x82 || op == 0x84 || op == 0x86 || op == 0x81 || op == 0x9D) pa(2);
      if (op == 0x80) { pa(2); Serial.print(" ->"); pa(4); }
      if (op == 0x47) { Serial.print(" \""); for (int k = 2; k < r.nbytes; k++) Serial.print((char)r.bytes[k]); Serial.print("\""); }
    }
    if (why) Serial.printf("  (%s)", why);
    Serial.println();
  }
  if (i == 0 && !why && r.nbytes > 1) autoFrame(r.bytes, r.nbytes);
  r.nbytes = 0; r.nbits = 0; r.cur = 0;
}

static void cecEdge(int i, uint8_t lvl, uint32_t t) {
  CecRx &r = cec[i];
  r.tLast = t;
  if (lvl == 0) { r.tFall = t; r.low = true; return; }
  if (!r.low) return;
  r.low = false;
  if (r.stuckReported) { r.stuckReported = false; if (cecPrint) { stamp(); Serial.printf("CEC %s line released\n", CEC_NAME[i]); } }
  uint32_t lw = t - r.tFall;
  if (lw >= 3200 && lw <= 4300) {  // start bit
    if (r.active && (r.nbytes || r.nbits)) cecFlush(i, "restart");
    r.active = true; r.nbytes = 0; r.nbits = 0; r.cur = 0;
    return;
  }
  if (!r.active) return;
  int bit;
  if (lw >= 250 && lw < 1050) bit = 1;
  else if (lw >= 1050 && lw <= 2100) bit = 0;
  else { char w[24]; snprintf(w, sizeof w, "bad low %luus", (unsigned long)lw); cecFlush(i, w); r.active = false; return; }
  r.cur = (r.cur << 1) | bit;
  if (++r.nbits == 10) {
    if (r.nbytes < 20) { r.bytes[r.nbytes] = r.cur >> 2; r.acks[r.nbytes] = r.cur & 1; r.nbytes++; }
    bool eom = (r.cur >> 1) & 1;
    r.nbits = 0; r.cur = 0;
    if (eom) { cecFlush(i, nullptr); r.active = false; }
  }
}

static void cecTimeouts(uint32_t now) {
  for (int i = 0; i < 4; i++) {
    CecRx &r = cec[i];
    if (r.active && !r.low && now - r.tLast > 8000) { cecFlush(i, "timeout"); r.active = false; }
    if (r.low && !r.stuckReported && now - r.tFall > 50000) {
      r.stuckReported = true; r.active = false;
      if (cecPrint) { stamp(); Serial.printf("CEC %s line stuck LOW\n", CEC_NAME[i]); }
    }
  }
}

// ---------------------------------------------------------------- IR decoder
struct IrRx { bool active = false; uint32_t tLast = 0; int n = 0; int32_t dur[200]; };  // +mark(low) / -space
static IrRx ir;
static uint32_t lastNec = 0; static bool haveNec = false;

static bool near(int32_t v, int32_t want, int32_t tol) { return v >= want - tol && v <= want + tol; }

static void irFlush() {
  ir.active = false;
  if (!irPrint || ir.n < 2) return;
  stamp();
  bool nec = ir.n >= 2 && near(ir.dur[0], 9000, 1200);
  if (nec && near(-ir.dur[1], 2250, 500)) { Serial.println("IR NEC repeat"); return; }
  if (nec && near(-ir.dur[1], 4500, 700) && ir.n >= 66) {
    uint32_t v = 0; bool ok = true;
    for (int b = 0; b < 32 && ok; b++) {
      int32_t m = ir.dur[2 + 2 * b], s = -ir.dur[3 + 2 * b];
      if (!near(m, 560, 250)) ok = false;
      else if (near(s, 560, 300)) {}
      else if (near(s, 1690, 400)) v |= 1u << b;
      else ok = false;
    }
    if (ok) {
      uint8_t a = v, an = v >> 8, c = v >> 16, cn = v >> 24;
      lastNec = v; haveNec = true;
      if ((uint8_t)(a ^ an) == 0xFF) Serial.printf("IR NEC addr=0x%02X cmd=0x%02X", a, c);
      else Serial.printf("IR NEC ext addr=0x%04X cmd=0x%02X", (unsigned)(v & 0xFFFF), c);
      if ((uint8_t)(c ^ cn) != 0xFF) Serial.printf(" (cmd check fails: %02X)", cn);
      Serial.printf("  raw32=0x%08lX\n", (unsigned long)v);
      return;
    }
  }
  Serial.printf("IR raw (%d):", ir.n);
  for (int k = 0; k < ir.n; k++) Serial.printf(" %+ld", (long)ir.dur[k]);
  Serial.println();
}

static void irEdge(uint8_t lvl, uint32_t t) {
  if (!ir.active) {
    if (lvl == 0) { ir.active = true; ir.n = 0; ir.tLast = t; }
    return;
  }
  int32_t d = t - ir.tLast;
  ir.tLast = t;
  if (ir.n < 200) ir.dur[ir.n++] = lvl ? d : -d;  // rising edge ends a mark
}

static void irSend32(uint32_t v, int repeats) {
  detachInterrupt(P_IR);
  gpio_set_level((gpio_num_t)P_IR, 1);
  gpio_set_direction((gpio_num_t)P_IR, GPIO_MODE_INPUT_OUTPUT_OD);
  auto mark = [](uint32_t us) { gpio_set_level((gpio_num_t)P_IR, 0); delayMicroseconds(us); };
  auto space = [](uint32_t us) { gpio_set_level((gpio_num_t)P_IR, 1); delayMicroseconds(us); };
  mark(9000); space(4500);
  for (int b = 0; b < 32; b++) { mark(560); space((v >> b) & 1 ? 1690 : 560); }
  mark(560); space(40000);
  for (int r = 0; r < repeats; r++) { mark(9000); space(2250); mark(560); space(96000); }
  gpio_set_level((gpio_num_t)P_IR, 1);
  gpio_set_direction((gpio_num_t)P_IR, GPIO_MODE_INPUT);
  attachEdge(P_IR, SRC_IR);
}

// ---------------------------------------------------------------- switch UART
static bool uartOn = false; static String ubuf; static uint32_t uLastMs = 0;

static void zbLine(const String &l);

static void uartFlush() {
  if (!ubuf.length()) return;
  stamp(); Serial.print("U< "); Serial.println(ubuf);
  zbLine(ubuf);
  ubuf = "";
}

static void uartPoll() {
  if (!uartOn) return;
  while (Serial1.available()) {
    int c = Serial1.read();
    uLastMs = millis();
    if (uartHex) { char h[4]; snprintf(h, sizeof h, "%02x ", c); ubuf += h; if (ubuf.length() >= 96) uartFlush(); continue; }
    if (c == '\n') { uartFlush(); continue; }
    if (c == '\r') continue;
    if (c >= 0x20 && c < 0x7F) ubuf += (char)c;
    else { char h[6]; snprintf(h, sizeof h, "\\x%02x", c); ubuf += h; }
    if (ubuf.length() >= 160) uartFlush();
  }
  if (ubuf.length() && millis() - uLastMs > 50) uartFlush();
}

static void uartStop() {
  if (uartOn) { uartFlush(); Serial1.end(); uartOn = false; }
  gpio_set_direction((gpio_num_t)P_UTX, GPIO_MODE_INPUT);
  gpio_set_direction((gpio_num_t)P_URX, GPIO_MODE_INPUT);
}

static void uartStart(uint32_t baud, bool withTx) {
  uartStop();
  Serial1.setRxBufferSize(4096);
  Serial1.begin(baud, SERIAL_8N1, P_URX, withTx ? P_UTX : -1);
  uartOn = true;
}

// ---------------------------------------------------------------- CEC auto switching
// The switch's own physical address (base) is learned from the devices behind it: a device at base + x
// (x = 1..3 in the next nibble) sits on connector 4 - x (the IT6636 numbers its inputs in reverse).
static bool autoOn = true;
static int zbPort = 0;                // 1..3 from the ZB32 firmware, 0 = unknown
static uint16_t cecBase = 0xFFFF;     // unknown
static uint16_t devPhys[16];          // per logical address, 0xFFFF = unknown
static char devName[16][15];
static uint16_t candBase[16];         // base candidate per logical address

static int nib(uint16_t a, int k) { return (a >> (12 - 4 * k)) & 15; }
static int depthOf(uint16_t b) { int d = 0; for (int k = 0; k < 4; k++) if (nib(b, k)) d = k + 1; return d; }
static void fmtPa(char *o, uint16_t a) { sprintf(o, "%d.%d.%d.%d", nib(a, 0), nib(a, 1), nib(a, 2), nib(a, 3)); }

static int inputFor(uint16_t a) {     // connector 1..3 for a path under the base, else 0
  if (cecBase == 0xFFFF) return 0;
  int d = depthOf(cecBase);
  if (d >= 4) return 0;
  for (int k = 0; k < d; k++) if (nib(a, k) != nib(cecBase, k)) return 0;
  int x = nib(a, d);
  return (x >= 1 && x <= 3) ? 4 - x : 0;
}

static void zbSend(const char *cmd) {
  if (!uartOn) return;
  Serial1.print(cmd); Serial1.print("\r\n");
}

// Devices whose OSD name is in this list get <Standby> when the switch leaves their input.
static String sleepNames;                     // comma separated, kept in NVS
static uint32_t sleepAt[16];                  // millis() when to send, 0 = none
static uint32_t sleepDelayS = 60;             // seconds after leaving the input, kept in NVS
static uint32_t sleptAt[16];                  // millis() when we sent <Standby>, 0 = never
static uint32_t wakeAt[16];                   // millis() when to wake the device, 0 = none

static bool sleepListed(uint8_t la) {
  if (!devName[la][0] || !sleepNames.length()) return false;
  String names = "," + sleepNames + ",";
  return names.indexOf("," + String(devName[la]) + ",") >= 0;
}

static void onPortChange(int from, int to) {
  for (int la = 1; la < 15; la++) {   // came back to a device we just sent to sleep: wake it once it is down
    if (devPhys[la] == 0xFFFF || inputFor(devPhys[la]) != to || !sleptAt[la] || millis() - sleptAt[la] > 120000) continue;
    wakeAt[la] = millis() + 30000;    // fallback if it never reports <Inactive Source>
    stamp(); Serial.printf("WAKE %s (la %d) after it finishes going to sleep\n", devName[la], la);
  }
  for (int la = 1; la < 15; la++) {
    if (devPhys[la] == 0xFFFF || inputFor(devPhys[la]) != from || !sleepListed(la)) continue;
    sleepAt[la] = millis() + sleepDelayS * 1000 + 1;
    stamp(); Serial.printf("SLEEP %s (la %d) in %lu s: left input %d for %d\n", devName[la], la, (unsigned long)sleepDelayS, from, to);
  }
}

static void zbLine(const String &l) {
  int p = l.indexOf("port="), np = 0;
  if (p >= 0) np = l.charAt(p + 5) - '0';
  else if (l.startsWith("switched ")) np = l.charAt(9) - '0';
  if (np < 1 || np > 3) return;
  if (zbPort && np != zbPort) onPortChange(zbPort, np);
  zbPort = np;
}

static void learnBase(uint8_t la, uint16_t a) {
  if (la == 0 || la == 5 || la == 15) return;          // TV, audio system, broadcast
  int j = depthOf(a) - 1;
  if (j < 1) return;                                   // device right on a TV input: no switch above it
  uint16_t cand = a & ~(0xF000 >> (4 * j));
  int x = nib(a, j);
  candBase[la] = cand;
  // Learn only once (a known base is never overwritten; "base clear" to relearn) and only when two
  // different devices point at the same switch address: a lone device could sit on another repeater.
  if (cecBase != 0xFFFF || x < 1 || x > 3) return;
  int agree = 0;
  for (int k = 0; k < 16; k++) if (k != la && candBase[k] == cand) agree++;
  if (agree >= 1) {
    cecBase = cand;
    char t[12]; fmtPa(t, cand);
    stamp(); Serial.printf("AUTO switch address learned: %s\n", t);
    Preferences pr; pr.begin("cec", false); pr.putUShort("base", cand); pr.end();
  }
}

static int cecSend(const uint8_t *b, int n);
static uint32_t routeAnswerAt;   // millis() when to answer with <Routing Information>, 0 = none
static int activeLa = -1;        // logical address of the current <Active Source>, -1 = none/unknown
static uint32_t lastExtWake;

static void autoFrame(const uint8_t *b, int n) {
  uint8_t la = b[0] >> 4, op = b[1];
  uint16_t a = n >= 4 ? (b[2] << 8 | b[3]) : 0xFFFF;
  if ((op == 0x84 || op == 0x82) && n >= 4) { devPhys[la] = a; learnBase(la, a); }
  if (op == 0x47) {
    char nm[15]; int m = min(n - 2, 14); memcpy(nm, b + 2, m); nm[m] = 0;
    if (strcmp(nm, devName[la])) {
      strcpy(devName[la], nm);
      char key[6]; snprintf(key, sizeof key, "n%d", la);
      Preferences pr; pr.begin("cec", false); pr.putString(key, nm); pr.end();
    }
  }
  uint16_t target = 0xFFFF;
  if (op == 0x82 || op == 0x86 || op == 0x81) target = a;        // ActiveSource, SetStreamPath, RoutingInformation
  else if (op == 0x80 && n >= 6) target = b[4] << 8 | b[5];      // RoutingChange: new path
  if (op == 0x9D && la < 15 && wakeAt[la]) wakeAt[la] = millis() + 3000;   // finished going down: wake it now
  if (op == 0x82 && la < 15) { wakeAt[la] = 0; sleptAt[la] = 0; activeLa = la; }
  if (op == 0x9D && la == activeLa) activeLa = -1;
  if (target == 0xFFFF || !autoOn) return;
  // TV selected the switch itself ("External device"): if nobody on the current input is active, wake its device
  if (target == cecBase && op == 0x86 && zbPort && millis() - lastExtWake > 30000) {
    bool shown = activeLa >= 0 && devPhys[activeLa] != 0xFFFF && inputFor(devPhys[activeLa]) == zbPort;
    for (int k = 1; k < 15 && !shown; k++)
      if (devPhys[k] != 0xFFFF && inputFor(devPhys[k]) == zbPort) { lastExtWake = millis(); wakeAt[k] = millis() + 500; break; }
  }
  // Path ends at the switch itself: a CEC switch answers with the path of its active input (CEC 1.4, 11.2.2).
  if (target == cecBase && (op == 0x86 || op == 0x80 || op == 0x81) && zbPort) { routeAnswerAt = millis() + 50; return; }
  int in = inputFor(target);
  if (!in || in == zbPort) return;
  char t[12], cmd[12]; fmtPa(t, target);
  snprintf(cmd, sizeof cmd, "port %d", in);
  stamp(); Serial.printf("AUTO %s %s -> input %d (was %d)\n", cecOpName(op), t, in, zbPort);
  zbSend(cmd);
}

// ---------------------------------------------------------------- CEC transmit (open drain on the bus line, GPIO3)
static void pump();

// 1 = acknowledged (broadcast: not rejected), 0 = NACK / rejected, -1 = arbitration lost or bus error, -2 = bus busy
static int cecTx1(const uint8_t *b, int n) {
  gpio_num_t g = (gpio_num_t)P_CEC0;
  uint32_t w0 = millis();
  for (;;) {   // signal free time: no edge for 7 bit periods
    pump();
    uint32_t now = (uint32_t)esp_timer_get_time();
    if (!cec[0].low && !cec[0].active && now - cec[0].tLast > 17000 && gpio_get_level(g)) break;
    if (millis() - w0 > 1000) return -2;
    delay(1);
  }
  int result = 1;
  bool bcast = (b[0] & 15) == 15;
  gpio_set_level(g, 1);
  gpio_set_direction(g, GPIO_MODE_INPUT_OUTPUT_OD);
  auto until = [](int64_t t) { while (esp_timer_get_time() < t) {} };
  int64_t t = esp_timer_get_time();
  gpio_set_level(g, 0); until(t + 3700); gpio_set_level(g, 1);  // start bit
  t += 4500; until(t);
  for (int i = 0; i < n && result == 1; i++) {
    for (int k = 0; k < 10; k++) {
      int bit = k < 8 ? (b[i] >> (7 - k)) & 1 : k == 8 ? (i == n - 1) : 1;  // data, EOM, ACK slot
      gpio_set_level(g, 0); until(t + (bit ? 600 : 1500)); gpio_set_level(g, 1);
      if (bit) {
        until(t + 1050);
        int lv = gpio_get_level(g);
        if (k == 9) { bool pulled = !lv; if (bcast ? pulled : !pulled) result = 0; }
        else if (!lv) { result = -1; break; }   // someone else holds the line
      }
      t += 2400; until(t);
    }
  }
  gpio_set_level(g, 1);
  gpio_set_direction(g, GPIO_MODE_INPUT);
  return result;
}

static int cecSend(const uint8_t *b, int n) {
  int r = -2;
  for (int i = 0; i < 3; i++) {
    r = cecTx1(b, n);
    if (r == 1) break;
    delay(10);
  }
  char h[64]; int o = 0;
  for (int k = 0; k < n && o < 60; k++) o += sprintf(h + o, k ? ":%02X" : "%02X", b[k]);
  stamp(); Serial.printf("CEC TX %s -> %s\n", h, r == 1 ? "ok" : r == 0 ? "NACK" : r == -1 ? "lost/bus error" : "bus busy");
  return r;
}

// After boot: ask every logical address that has a known name for its physical address (reply is broadcast).
static uint32_t discoverAt = 3000; static int discoverLa = 1;
static void discoverRun() {
  if (!discoverAt || millis() < discoverAt) return;
  while (discoverLa < 15 && (!devName[discoverLa][0] || devPhys[discoverLa] != 0xFFFF)) discoverLa++;
  if (discoverLa >= 15) { discoverAt = 0; return; }
  uint8_t f[2] = {(uint8_t)(0xF0 | discoverLa), 0x83};
  cecSend(f, 2);
  discoverLa++;
  discoverAt = millis() + 300;
}

// Wake a device on its path: <Set Stream Path> as the TV would send it (the only wake-up the PS5 accepts).
static void wakeDevice(int la) {
  if (devPhys[la] == 0xFFFF) return;
  uint8_t f[4] = {0x0F, 0x86, (uint8_t)(devPhys[la] >> 8), (uint8_t)devPhys[la]};
  stamp(); Serial.printf("WAKE sending Set Stream Path for %s (la %d)\n", devName[la], la);
  cecSend(f, 4);
}

static void wakeRun() {
  for (int la = 1; la < 15; la++) {
    if (!wakeAt[la] || (int32_t)(millis() - wakeAt[la]) < 0) continue;
    wakeAt[la] = 0; sleptAt[la] = 0;
    if (devPhys[la] != 0xFFFF && inputFor(devPhys[la]) == zbPort) wakeDevice(la);
  }
}

static void routeRun() {
  if (!routeAnswerAt || (int32_t)(millis() - routeAnswerAt) < 0) return;
  routeAnswerAt = 0;
  if (cecBase == 0xFFFF || !zbPort) return;
  int d = depthOf(cecBase);
  if (d >= 4) return;
  uint16_t path = cecBase | ((4 - zbPort) << (12 - 4 * d));
  uint8_t f[4] = {0xFF, 0x81, (uint8_t)(path >> 8), (uint8_t)path};
  cecSend(f, 4);
}

static void sleepRun() {
  for (int la = 1; la < 15; la++) {
    if (!sleepAt[la] || (int32_t)(millis() - sleepAt[la]) < 0) continue;
    sleepAt[la] = 0;
    if (devPhys[la] != 0xFFFF && inputFor(devPhys[la]) == zbPort) continue;  // came back meanwhile
    uint8_t f[2] = {(uint8_t)(0xF0 | la), 0x36};
    stamp(); Serial.printf("SLEEP sending Standby to %s (la %d)\n", devName[la], la);
    cecSend(f, 2);
    sleptAt[la] = millis();
  }
}

static void cecDevs() {
  char t[12];
  if (cecBase == 0xFFFF) Serial.println("switch address: unknown"); else { fmtPa(t, cecBase); Serial.printf("switch address: %s, input now %d\n", t, zbPort); }
  for (int k = 0; k < 16; k++) {
    if (devPhys[k] == 0xFFFF && !devName[k][0]) continue;
    fmtPa(t, devPhys[k]);
    int in = devPhys[k] != 0xFFFF ? inputFor(devPhys[k]) : 0;
    Serial.printf("  la %2d  %-9s  %-14s %s\n", k, devPhys[k] == 0xFFFF ? "?" : t, devName[k], in ? (String("input ") + in).c_str() : "");
  }
}

// autobaud: shortest interval between edges on the switch TX line
static volatile bool abOn = false;
static uint32_t abLast = 0, abMin = 0xFFFFFFFF, abEdges = 0;
static uint32_t abHist[256];                       // pulse widths 1..255 us
static uint32_t abBurstStart = 0, abBurstEdges = 0, abBurstMin = 0xFFFFFFFF;

static void abBurstEnd() {
  if (abBurstEdges) {
    stamp();
    Serial.printf("U_TX burst: %lu edges in %lu us, min pulse %lu us\n", (unsigned long)abBurstEdges,
                  (unsigned long)(abLast - abBurstStart), (unsigned long)abBurstMin);
  }
  abBurstEdges = 0; abBurstMin = 0xFFFFFFFF;
}

// ---------------------------------------------------------------- event pump
static void pump() {
  while (evTail != evHead) {
    Ev e; uint16_t t = evTail;
    e.t = evbuf[t].t; e.src = evbuf[t].src; e.lvl = evbuf[t].lvl;
    evTail = (t + 1) & (EVN - 1);
    if (e.src < 4) cecEdge(e.src, e.lvl, e.t);
    else if (e.src == SRC_IR) irEdge(e.lvl, e.t);
    else if (e.src == SRC_URX && abOn) {
      uint32_t d = e.t - abLast;
      if (abEdges && d > 20000) abBurstEnd();
      if (!abBurstEdges) abBurstStart = e.t;
      else {
        if (d >= 2 && d < abMin) abMin = d;
        if (d >= 2 && d < abBurstMin) abBurstMin = d;
        if (d < 256) abHist[d]++;
      }
      abLast = e.t; abEdges++; abBurstEdges++;
    }
  }
  uint32_t now = (uint32_t)esp_timer_get_time();
  static uint32_t stormWin = 0, stormRearm[6] = {0};
  if (now - stormWin > 100000) {
    stormWin = now;
    for (int i = 0; i < 6; i++) {
      if (stormed[i] == 1) {
        stormed[i] = 2; stormRearm[i] = now;
        stamp(); Serial.printf("!! interrupt storm on %s (G%d, level %d) - paused 2 s\n", SRC_NAME[i], SRC_PIN[i], (int)((REG_READ(GPIO_IN_REG) >> SRC_PIN[i]) & 1));
      } else if (stormed[i] == 2 && now - stormRearm[i] > 2000000) {
        stormed[i] = 0;
        if (i != SRC_URX || abOn) gpio_intr_enable((gpio_num_t)SRC_PIN[i]);
      }
      evCount[i] = 0;
    }
  }
  cecTimeouts(now);
  if (ir.active && now - ir.tLast > 30000) irFlush();
  uartPoll();
  if (evDrop) { stamp(); Serial.printf("!! %lu edge events dropped\n", (unsigned long)evDrop); evDrop = 0; }
}

static void pumpFor(uint32_t ms) { uint32_t s = millis(); while (millis() - s < ms) { pump(); delay(1); } }

// ---------------------------------------------------------------- commands
static uint32_t crc32Update(uint32_t crc, const uint8_t *p, size_t n) {
  crc = ~crc;
  while (n--) { crc ^= *p++; for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320 & -(crc & 1)); }
  return ~crc;
}

static const char *ackName(uint8_t a) {
  switch (a) {
    case swd::ACK_OK: return "OK"; case swd::ACK_WAIT: return "WAIT"; case swd::ACK_FAULT: return "FAULT";
    case swd::ACK_PARITY: return "PARITY"; case 7: return "no response (line high)"; case 0: return "no response (line low)";
    case 0x10: return "debug power-up not acknowledged";
    default: return "protocol error";
  }
}

static bool swdUp(bool quiet = false) {
  uint32_t id = 0;
  if (!swd::connect(&id)) {
    Serial.printf("SWD connect failed: %s (ack %u)\n", ackName(swd::lastAck), swd::lastAck);
    return false;
  }
  if (!quiet) Serial.printf("SWD DPIDR=0x%08lX\n", (unsigned long)id);
  return true;
}

static void swdFail(const char *what) {
  uint32_t cs = 0;
  uint8_t a = swd::lastAck;
  bool ok = swd::readCtrlStat(&cs);
  Serial.printf("SWD %s failed: %s; CTRL/STAT=%s0x%08lX\n", what, ackName(a), ok ? "" : "?", (unsigned long)cs);
  swd::clearErrors();
}

static void cmdSwd(char **tok, int nt) {
  const char *sub = nt > 1 ? tok[1] : "id";
  if (!strcmp(sub, "off")) { swd::release(); swd::resetAssert(false); Serial.println("SWD pins released"); return; }
  if (!strcmp(sub, "clk")) { if (nt > 2) swd::halfPeriodUs = atoi(tok[2]); Serial.printf("SWD half period %d us\n", swd::halfPeriodUs); return; }
  if (!strcmp(sub, "id")) {
    if (!swdUp()) return;
    uint32_t v;
    if (swd::apIdr(&v)) Serial.printf("AP0 IDR=0x%08lX\n", (unsigned long)v); else swdFail("AP IDR");
    if (swd::memRead(0xE000ED00, &v, 1)) Serial.printf("CPUID=0x%08lX\n", (unsigned long)v); else swdFail("CPUID read");
    if (swd::memRead(0xE000EDF0, &v, 1)) Serial.printf("DHCSR=0x%08lX (%s)\n", (unsigned long)v, (v >> 17) & 1 ? "halted" : "running"); else swdFail("DHCSR read");
    uint32_t vt[2];
    if (swd::memRead(0x00000000, vt, 2)) Serial.printf("flash[0]: SP=0x%08lX reset=0x%08lX\n", (unsigned long)vt[0], (unsigned long)vt[1]); else swdFail("flash read");
    return;
  }
  if (!strcmp(sub, "rd")) {
    if (nt < 3) { Serial.println("usage: swd rd <addr> [words]"); return; }
    uint32_t a = strtoul(tok[2], nullptr, 0) & ~3u; int n = nt > 3 ? atoi(tok[3]) : 1;
    if (n < 1) n = 1; if (n > 64) n = 64;
    if (!swdUp(true)) return;
    uint32_t buf[64];
    if (!swd::memRead(a, buf, n)) { swdFail("read"); return; }
    for (int i = 0; i < n; i++) { if (i % 4 == 0) Serial.printf("%s%08lX:", i ? "\n" : "", (unsigned long)(a + i * 4)); Serial.printf(" %08lX", (unsigned long)buf[i]); }
    Serial.println();
    return;
  }
  if (!strcmp(sub, "halt")) {
    if (!swdUp(true)) return;
    uint32_t v = 0;
    if (!swd::memWrite32(0xE000EDF0, 0xA05F0003)) { swdFail("halt"); return; }
    swd::memRead(0xE000EDF0, &v, 1);
    Serial.printf("DHCSR=0x%08lX (%s)\n", (unsigned long)v, (v >> 17) & 1 ? "halted" : "NOT halted");
    return;
  }
  if (!strcmp(sub, "rhalt")) {  // reset and halt at the reset vector, before the firmware runs
    swd::resetAssert(true); delay(5);
    bool up = swdUp(true);
    bool vc = up && swd::memWrite32(0xE000EDFC, 0x00000001) && swd::memWrite32(0xE000EDF0, 0xA05F0003);
    if (up && !vc) swd::clearErrors();
    swd::resetAssert(false); delay(10);
    if (!vc) {  // core not reachable under reset: connect after release, then reset by SYSRESETREQ
      if (!swdUp(true)) return;
      if (!(swd::memWrite32(0xE000EDF0, 0xA05F0003) && swd::memWrite32(0xE000EDFC, 0x00000001) &&
            swd::memWrite32(0xE000ED0C, 0x05FA0004))) { swdFail("reset-halt"); return; }
      delay(10);
      if (!swdUp(true)) return;
    }
    uint32_t v = 0;
    if (!swd::memRead(0xE000EDF0, &v, 1)) { swdFail("DHCSR read"); return; }
    Serial.printf("DHCSR=0x%08lX (%s) via %s\n", (unsigned long)v, (v >> 17) & 1 ? "halted" : "NOT halted", vc ? "nRST" : "SYSRESETREQ");
    return;
  }
  if (!strcmp(sub, "run")) {
    if (!swdUp(true)) return;
    bool ok = swd::memWrite32(0xE000EDFC, 0) && swd::memWrite32(0xE000EDF0, 0xA05F0000);
    Serial.println(ok ? "core running, debug disabled" : "run failed");
    if (!ok) swdFail("run");
    return;
  }
  if (!strcmp(sub, "dump")) {
    if (nt < 4) { Serial.println("usage: swd dump <addr> <bytes>"); return; }
    uint32_t a = strtoul(tok[2], nullptr, 0) & ~3u, len = strtoul(tok[3], nullptr, 0) & ~3u;
    if (!swdUp(true)) return;
    static uint32_t buf[256];
    uint32_t crc = 0, done = 0;
    Serial.printf("DUMP BEGIN 0x%08lX %lu\n", (unsigned long)a, (unsigned long)len);
    while (done < len) {
      uint32_t n = min<uint32_t>(len - done, 1024) / 4;
      if (!swd::memRead(a + done, buf, n)) {
        Serial.printf("DUMP FAIL at 0x%08lX\n", (unsigned long)(a + done));
        swdFail("dump read");
        return;
      }
      const uint8_t *b = (const uint8_t *)buf;
      crc = crc32Update(crc, b, n * 4);
      for (uint32_t o = 0; o < n * 4; o += 32) {
        Serial.printf("D %08lX ", (unsigned long)(a + done + o));
        for (uint32_t k = 0; k < 32 && o + k < n * 4; k++) Serial.printf("%02x", b[o + k]);
        Serial.println();
      }
      done += n * 4;
    }
    Serial.printf("DUMP END %lu CRC32 %08lx\n", (unsigned long)done, (unsigned long)crc);
    return;
  }
  Serial.println("swd: id | rd <addr> [n] | dump <addr> <bytes> | halt | rhalt | run | clk <us> | off");
}

static void cmdPins() {
  uint32_t in = REG_READ(GPIO_IN_REG);
  struct { uint8_t p; const char *n; } L[] = {
    {P_SWDIO, "DIO"}, {P_SWCLK, "DCLK"}, {P_NRST, "RST"},
    {P_CEC0, "CECout"}, {P_CEC1, "CECin1"}, {P_CEC2, "CECin2"}, {P_CEC3, "CECin3"}, {P_IR, "IR"}, {P_URX, "U_TX>"}, {P_UTX, "U_RX<"}};
  for (auto &x : L) Serial.printf("%s(G%d)=%d ", x.n, x.p, (in >> x.p) & 1);
  Serial.println();
}

static void cmdMv() {  // ADC on GPIO0, 1, 3, 4 (DIO, DCLK, CECout, CECin1)
  const uint8_t ps[] = {P_SWDIO, P_SWCLK, P_CEC0, P_CEC1};
  const char *ns[] = {"DIO", "DCLK", "CECout", "CECin1"};
  for (int i = 0; i < 4; i++) Serial.printf("%s=%lumV ", ns[i], (unsigned long)analogReadMilliVolts(ps[i]));
  Serial.println();
  swd::release();
  pinMode(P_CEC0, INPUT_PULLUP); pinMode(P_CEC1, INPUT_PULLUP);
  attachEdge(P_CEC0, 0); attachEdge(P_CEC1, 1);
  delay(2);
  for (int i = 0; i < 2; i++) { cec[i].low = false; cec[i].active = false; cec[i].stuckReported = false; }
  evTail = evHead;  // drop the edges the ADC switch-over produced
}

// What does the switch itself do on each CEC line? Read with ESP pull-up, pull-down and none.
static void cmdCecProbe() {
  cecPrint = false;
  Serial.print("cecprobe (PU/PD/none):");
  for (int i = 0; i < 4; i++) {
    gpio_num_t g = (gpio_num_t)CEC_PIN[i];
    int r[3]; gpio_pull_mode_t m[3] = {GPIO_PULLUP_ONLY, GPIO_PULLDOWN_ONLY, GPIO_FLOATING};
    for (int k = 0; k < 3; k++) { gpio_set_pull_mode(g, m[k]); delay(5); r[k] = gpio_get_level(g); }
    gpio_set_pull_mode(g, GPIO_PULLUP_ONLY);
    const char *v = (r[0] && r[1]) ? "driven/pulled HIGH" : (!r[0] && !r[1]) ? "driven/pulled LOW" : (r[0] && !r[1]) ? "floating" : "odd";
    Serial.printf("  %s=%d%d%d %s", CEC_NAME[i], r[0], r[1], r[2], v);
  }
  Serial.println();
  delay(10);
  evTail = evHead;
  for (int i = 0; i < 4; i++) { cec[i].low = false; cec[i].active = false; cec[i].stuckReported = false; }
  cecPrint = true;
}

// Which CEC lines does the switch join? Pull one line low (open drain), read the others with pull-ups.
static void cmdCecJoin() {
  cecPrint = false;
  Serial.print("cecjoin (driven -> lines seen low):");
  for (int i = 0; i < 4; i++) gpio_set_pull_mode((gpio_num_t)CEC_PIN[i], GPIO_PULLUP_ONLY);
  for (int d = 0; d < 4; d++) {
    gpio_num_t g = (gpio_num_t)CEC_PIN[d];
    gpio_set_level(g, 0);
    gpio_set_direction(g, GPIO_MODE_INPUT_OUTPUT_OD);
    delay(3);
    Serial.printf("  %s->", CEC_NAME[d]);
    bool any = false;
    for (int k = 0; k < 4; k++) if (k != d && !gpio_get_level((gpio_num_t)CEC_PIN[k])) { Serial.printf("%s%s", any ? "," : "", CEC_NAME[k]); any = true; }
    if (!any) Serial.print("-");
    gpio_set_direction(g, GPIO_MODE_INPUT);
    delay(3);
  }
  Serial.println();
  delay(10);
  evTail = evHead;
  for (int i = 0; i < 4; i++) { cec[i].low = false; cec[i].active = false; cec[i].stuckReported = false; }
  cecPrint = true;
}

static const uint32_t STD_BAUD[] = {1200, 2400, 4800, 9600, 14400, 19200, 38400, 57600, 115200, 230400, 250000, 460800, 921600};

static void cmdUart(char **tok, int nt) {
  if (nt < 2) { Serial.println("uart <baud> [tx] | auto | off | hex | text"); return; }
  if (!strcmp(tok[1], "off")) { uartStop(); Serial.println("uart off"); return; }
  if (!strcmp(tok[1], "hex")) { uartHex = true; Serial.println("uart hex"); return; }
  if (!strcmp(tok[1], "text")) { uartHex = false; Serial.println("uart text"); return; }
  if (!strcmp(tok[1], "auto")) {
    uartStop();
    abMin = 0xFFFFFFFF; abEdges = 0; abBurstEdges = 0; abBurstMin = 0xFFFFFFFF; memset(abHist, 0, sizeof abHist); abOn = true;
    attachEdge(P_URX, SRC_URX);
    uint32_t secs = nt > 2 ? strtoul(tok[2], nullptr, 0) : 5;
    Serial.printf("autobaud: pulsing switch MCU reset, watching its TX line for %lu s\n", (unsigned long)secs);
    swd::resetAssert(true); delay(20); swd::resetAssert(false);
    pumpFor(secs * 1000);
    detachInterrupt(P_URX); abOn = false;
    abBurstEnd();
    Serial.print("autobaud histogram (us:count):");
    for (int k = 1; k < 256; k++) if (abHist[k]) Serial.printf(" %d:%lu", k, (unsigned long)abHist[k]);
    Serial.println();
    if (abEdges < 10) { Serial.printf("autobaud: only %lu edges - no UART activity\n", (unsigned long)abEdges); return; }
    uint32_t est = 1000000 / abMin, best = STD_BAUD[0];
    for (uint32_t b : STD_BAUD) if (abs((int)b - (int)est) < abs((int)best - (int)est)) best = b;
    Serial.printf("autobaud: %lu edges, shortest pulse %lu us (~%lu baud) -> %lu. Start with: uart %lu\n",
                  (unsigned long)abEdges, (unsigned long)abMin, (unsigned long)est, (unsigned long)best, (unsigned long)best);
    return;
  }
  uint32_t baud = strtoul(tok[1], nullptr, 0);
  bool tx = nt > 2 && !strcmp(tok[2], "tx");
  uartStart(baud, tx);
  Serial.printf("uart %lu 8N1, %s\n", (unsigned long)baud, tx ? "RX+TX" : "RX only");
}

static int hexval(char c) { return isdigit(c) ? c - '0' : isxdigit(c) ? (tolower(c) - 'a' + 10) : -1; }

static void cmdSend(const char *line, bool hex, bool crlf) {
  if (!uartOn) { Serial.println("uart is off (uart <baud> tx)"); return; }
  if (hex) {
    int n = 0;
    for (const char *p = line; *p;) {
      while (*p == ' ' || *p == ':') p++;
      if (!p[0] || !p[1]) break;
      int h = hexval(p[0]), l = hexval(p[1]);
      if (h < 0 || l < 0) { Serial.println("bad hex"); return; }
      Serial1.write((uint8_t)(h << 4 | l)); n++; p += 2;
    }
    Serial.printf("U> %d bytes\n", n);
  } else {
    Serial1.print(line); if (crlf) Serial1.print("\r\n");
    Serial.printf("U> \"%s\"%s\n", line, crlf ? "+CRLF" : "");
  }
}

// ---------------------------------------------------------------- ZB32 flash programmer
// Image is uploaded into RAM with "img" lines, then "swd flash" erases/programs only the 512 B sectors that differ.
static const uint32_t FMC = 0x40020400, ZB_FLASH = 0x10000, ZB_SECTOR = 512;
static uint8_t img[ZB_FLASH];

static bool fmcReg(uint32_t off, uint32_t v) {  // every FMC register write needs the 5A5A/A5A5 bypass pair
  return swd::memWrite32(FMC + 0x0C, 0x5A5A) && swd::memWrite32(FMC + 0x0C, 0xA5A5) && swd::memWrite32(FMC + off, v);
}
static bool fmcIdle() {
  uint32_t cr;
  for (int i = 0; i < 5000; i++) { if (!swd::memRead(FMC, &cr, 1)) return false; if (!(cr & 4)) return true; delayMicroseconds(100); }
  return false;
}
static bool fmcOp(uint32_t op) {
  uint32_t cr;
  return swd::memRead(FMC, &cr, 1) && fmcReg(0x00, (cr & ~3u) | op);
}
static bool coreRegWrite(int reg, uint32_t v) {
  uint32_t d = 0;
  if (!swd::memWrite32(0xE000EDF8, v) || !swd::memWrite32(0xE000EDF4, 0x10000 | reg)) return false;
  for (int i = 0; i < 100; i++) if (swd::memRead(0xE000EDF0, &d, 1) && (d & 0x10000)) return true;
  return false;
}

static void cmdFlash(uint32_t addr, uint32_t len) {
  if ((addr % ZB_SECTOR) || !len || addr + len > ZB_FLASH) { Serial.println("FL FAIL bad range (sector aligned, <= 64 KB)"); return; }
  if (!swdUp(true)) { Serial.println("FL FAIL connect"); return; }
  // halt, park the PC in RAM (the FMC refuses to erase the sector the PC is in)
  uint32_t dh = 0;
  if (!swd::memWrite32(0xE000EDF0, 0xA05F0003) || !swd::memRead(0xE000EDF0, &dh, 1) || !((dh >> 17) & 1)) { swdFail("halt"); Serial.println("FL FAIL halt"); return; }
  if (!swd::memWrite32(0x20000F00, 0xE7FEE7FE) || !coreRegWrite(15, 0x20000F00)) { swdFail("park PC"); Serial.println("FL FAIL park"); return; }
  if (!fmcIdle() || !fmcReg(0x10, 0xFFFFFFFF) || !fmcReg(0x14, 0xFFFFFFFF)) { swdFail("unlock"); Serial.println("FL FAIL unlock"); return; }
  int written = 0, same = 0; bool ok = true;
  static uint32_t cur[ZB_SECTOR / 4];
  for (uint32_t sa = addr; sa < addr + len && ok; sa += ZB_SECTOR) {
    const uint32_t *want = (const uint32_t *)(img + sa);
    if (!swd::memRead(sa, cur, ZB_SECTOR / 4)) { swdFail("read"); ok = false; break; }
    if (!memcmp(cur, want, ZB_SECTOR)) { same++; continue; }
    if (!fmcOp(2) || !swd::memWrite32(sa, 0x5555AAAA) || !fmcIdle()) { swdFail("erase"); Serial.printf("FL sector 0x%05lX erase failed\n", (unsigned long)sa); ok = false; break; }
    for (int w = 0; w < (int)(ZB_SECTOR / 4) && ok; w++) {
      if (want[w] == 0xFFFFFFFF) continue;
      if (!fmcOp(1) || !swd::memWrite32(sa + w * 4, want[w]) || !fmcIdle()) { swdFail("program"); Serial.printf("FL program failed at 0x%05lX\n", (unsigned long)(sa + w * 4)); ok = false; }
    }
    if (!ok) break;
    fmcOp(0);
    if (!swd::memRead(sa, cur, ZB_SECTOR / 4) || memcmp(cur, want, ZB_SECTOR)) { Serial.printf("FL sector 0x%05lX VERIFY FAILED\n", (unsigned long)sa); ok = false; break; }
    written++;
    Serial.printf("FL sector 0x%05lX written\n", (unsigned long)sa);
  }
  fmcOp(0); fmcReg(0x10, 0); fmcReg(0x14, 0);
  Serial.printf("FL %s written=%d same=%d (core halted: use 'rst' to start it)\n", ok ? "DONE" : "FAIL", written, same);
}

static void cmdImg(char **tok, int nt) {
  if (nt > 1 && !strcmp(tok[1], "clear")) { memset(img, 0xFF, sizeof img); Serial.println("img cleared"); return; }
  if (nt > 3 && !strcmp(tok[1], "w")) {
    uint32_t off = strtoul(tok[2], nullptr, 16); const char *h = tok[3]; uint32_t n = strlen(h) / 2;
    if (off + n > sizeof img) { Serial.println("img FAIL range"); return; }
    for (uint32_t i = 0; i < n; i++) {
      int a = hexval(h[2 * i]), b = hexval(h[2 * i + 1]);
      if (a < 0 || b < 0) { Serial.println("img FAIL hex"); return; }
      img[off + i] = a << 4 | b;
    }
    Serial.printf("img ok %05lx %lu\n", (unsigned long)off, (unsigned long)n);
    return;
  }
  if (nt > 2 && !strcmp(tok[1], "crc")) {
    uint32_t len = strtoul(tok[2], nullptr, 0); if (len > sizeof img) len = sizeof img;
    Serial.printf("img crc %lu %08lx\n", (unsigned long)len, (unsigned long)crc32Update(0, img, len));
    return;
  }
  Serial.println("img clear | w <hexoff> <hexdata> | crc <len>");
}

static void help() {
  Serial.println(
      "ugreen-switch-cec probe\n"
      "  pins                 digital level of every wired pin\n"
      "  mv                   ADC millivolts on DIO, DCLK, CECout, CECin1\n"
      "  cecprobe             each CEC line read with ESP pull-up / pull-down / none\n"
      "  cecjoin              pull each CEC line low in turn, list the lines that follow\n"
      "  rst                  pulse ZB32 reset (switch reboots)\n"
      "  uart <baud> [tx] | auto [secs] | off | hex | text\n"
      "  send <text>          send text+CRLF;  sendn <text> without CRLF;  sendhex <hex bytes>\n"
      "  cec on|off   ir on|off   (printing of sniffed events)\n"
      "  auto on|off          CEC auto switching (ActiveSource/SetStreamPath/Routing -> ZB32 'port N')\n"
      "  devs                 CEC devices seen, switch address, input per device\n"
      "  base a.b.c.d|clear   set the switch's CEC physical address (normally learned)\n"
      "  tx F4:36             send a CEC frame (hex, initiator/destination first)\n"
      "  sleeplist NAME[,NAME] OSD names that get <Standby> when the switch leaves their input\n"
      "  sleepdelay <s>       how long after leaving the input (default 60)\n"
      "  irsend <addr> <cmd> [repeats] | irsend last | irsend raw32 <hex>\n"
      "  swd id | rd <addr> [n] | dump <addr> <bytes> | halt | rhalt | run | clk <us> | off\n"
      "  img clear | w <hexoff> <hexdata> | crc <len>      RAM image for the ZB32\n"
      "  swd flash <addr> <len>   erase+program the sectors that differ from the image, verify");
}

static void handle(char *line) {
  char copy[1200]; strncpy(copy, line, sizeof copy - 1); copy[sizeof copy - 1] = 0;
  char *tok[8]; int nt = 0;
  for (char *p = strtok(copy, " \t"); p && nt < 8; p = strtok(nullptr, " \t")) tok[nt++] = p;
  if (!nt) return;
  const char *c = tok[0];
  const char *rest = line + strlen(c); while (*rest == ' ') rest++;
  auto onoff = [&](bool &f, const char *n) { if (nt > 1) f = !strcmp(tok[1], "on"); Serial.printf("%s print %s\n", n, f ? "on" : "off"); };
  if (!strcmp(c, "help") || !strcmp(c, "?")) help();
  else if (!strcmp(c, "pins")) cmdPins();
  else if (!strcmp(c, "mv")) cmdMv();
  else if (!strcmp(c, "cecprobe")) cmdCecProbe();
  else if (!strcmp(c, "cecjoin")) cmdCecJoin();
  else if (!strcmp(c, "rst")) { swd::resetAssert(true); delay(20); swd::resetAssert(false); Serial.println("switch MCU reset pulsed"); }
  else if (!strcmp(c, "uart")) cmdUart(tok, nt);
  else if (!strcmp(c, "send")) cmdSend(rest, false, true);
  else if (!strcmp(c, "sendn")) cmdSend(rest, false, false);
  else if (!strcmp(c, "sendhex")) cmdSend(rest, true, false);
  else if (!strcmp(c, "cec")) onoff(cecPrint, "cec");
  else if (!strcmp(c, "ir")) onoff(irPrint, "ir");
  else if (!strcmp(c, "auto")) onoff(autoOn, "auto switching");
  else if (!strcmp(c, "devs")) { cecDevs(); Serial.printf("sleep list: %s\n", sleepNames.c_str()); }
  else if (!strcmp(c, "tx") && nt > 1) {
    uint8_t f[16]; int n = 0;
    for (char *p = tok[1]; *p && n < 16;) {
      int h = hexval(p[0]), l = p[1] ? hexval(p[1]) : -1;
      if (h < 0 || l < 0) { Serial.println("tx: bad hex"); return; }
      f[n++] = h << 4 | l; p += 2; if (*p == ':') p++;
    }
    if (n) cecSend(f, n);
  }
  else if (!strcmp(c, "sleepdelay") && nt > 1) {
    sleepDelayS = strtoul(tok[1], nullptr, 0);
    Preferences pr; pr.begin("cec", false); pr.putUInt("sleepdelay", sleepDelayS); pr.end();
    Serial.printf("sleep delay: %lu s\n", (unsigned long)sleepDelayS);
  }
  else if (!strcmp(c, "sleeplist")) {
    sleepNames = rest; sleepNames.trim();
    Preferences pr; pr.begin("cec", false); pr.putString("sleep", sleepNames); pr.end();
    Serial.printf("sleep list: %s\n", sleepNames.c_str());
  }
  else if (!strcmp(c, "base") && nt > 1) {
    int a[4] = {0};
    if (!strcmp(tok[1], "clear")) cecBase = 0xFFFF;
    else if (sscanf(tok[1], "%d.%d.%d.%d", &a[0], &a[1], &a[2], &a[3]) == 4) cecBase = a[0] << 12 | a[1] << 8 | a[2] << 4 | a[3];
    Preferences pr; pr.begin("cec", false); pr.putUShort("base", cecBase); pr.end();
    cecDevs();
  }
  else if (!strcmp(c, "irsend")) {
    uint32_t v; int rep = 0;
    if (nt > 1 && !strcmp(tok[1], "last")) { if (!haveNec) { Serial.println("no NEC frame captured yet"); return; } v = lastNec; }
    else if (nt > 2 && !strcmp(tok[1], "raw32")) v = strtoul(tok[2], nullptr, 16);
    else if (nt > 2) {
      uint32_t a = strtoul(tok[1], nullptr, 0), cm = strtoul(tok[2], nullptr, 0) & 0xFF;
      uint32_t ab = a > 0xFF ? (a & 0xFFFF) : (a | ((~a & 0xFF) << 8));
      v = ab | (cm << 16) | ((~cm & 0xFF) << 24);
      if (nt > 3) rep = atoi(tok[3]);
    } else { Serial.println("usage: irsend <addr> <cmd> [repeats] | last | raw32 <hex>"); return; }
    Serial.printf("IR send raw32=0x%08lX\n", (unsigned long)v);
    irSend32(v, rep);
  }
  else if (!strcmp(c, "swd") && nt > 3 && !strcmp(tok[1], "flash")) cmdFlash(strtoul(tok[2], nullptr, 0), strtoul(tok[3], nullptr, 0));
  else if (!strcmp(c, "swd")) cmdSwd(tok, nt);
  else if (!strcmp(c, "img")) cmdImg(tok, nt);
  else Serial.printf("unknown: %s (help)\n", c);
}

// ---------------------------------------------------------------- setup / loop
void setup() {
  Serial.setTxBufferSize(8192);
  Serial.setRxBufferSize(4096);
  Serial.begin(115200);
  // everything passive: plain inputs, CEC with the internal pull-up as a weak fallback
  pinMode(P_IR, INPUT);
  pinMode(P_URX, INPUT); pinMode(P_UTX, INPUT);
  swd::release(); swd::resetAssert(false);
  for (int i = 0; i < 4; i++) { pinMode(CEC_PIN[i], INPUT_PULLUP); attachEdge(CEC_PIN[i], i); }
  attachEdge(P_IR, SRC_IR);
  memset(devPhys, 0xFF, sizeof devPhys); memset(candBase, 0xFF, sizeof candBase);
  { Preferences pr; pr.begin("cec", true); cecBase = pr.getUShort("base", 0xFFFF); sleepNames = pr.getString("sleep", ""); sleepDelayS = pr.getUInt("sleepdelay", 60);
    for (int la = 1; la < 15; la++) { char key[6]; snprintf(key, sizeof key, "n%d", la); String v = pr.getString(key, ""); strncpy(devName[la], v.c_str(), 14); }
    pr.end(); }
  uartStart(115200, true);
  delay(300);
  zbSend("");        // flush whatever the ESP ROM printed into the ZB32 RX at boot
  zbSend("status");
  Serial.println("\nugreen-switch-cec probe ready (help)");
}

static char lineBuf[1200]; static int lineLen = 0;

void loop() {
  pump();
  sleepRun();
  routeRun();
  wakeRun();
  discoverRun();
  while (Serial.available()) {
    int c = Serial.read();
    if (c == '\r' || c == '\n') {
      if (lineLen) { lineBuf[lineLen] = 0; Serial.printf("> %s\n", lineBuf); handle(lineBuf); lineLen = 0; }
    } else if (lineLen < (int)sizeof lineBuf - 1) lineBuf[lineLen++] = c;
  }
  delay(1);
}
