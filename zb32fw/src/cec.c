// HDMI-CEC on PD4 (shared bus of all four HDMI connectors) and the switching logic.
// The switch has no logical address of its own: it listens to everything and sends as "unregistered" (F),
// except the wake-up <Set Stream Path>, which only the TV may send and which is the one wake-up the PS5 accepts.
//
// Logic (developed on the ESP32 probe first):
//  - the switch's own physical address (base) is learned once from two devices agreeing, or set by command;
//    connector N of the switch is path base + (4 - N) in the next nibble (the IT6636 numbers its inputs in reverse)
//  - <Active Source>, <Set Stream Path>, <Routing Change>, <Routing Information> to a path behind the switch
//    select that input
//  - <Set Stream Path> / routing to the switch itself is answered with <Routing Information> of the active input,
//    and if no device on that input is active, its device is woken
//  - devices on the sleep list get <Standby> some time after the switch leaves their input; if the input is chosen
//    again while they go down, they are woken once they report <Inactive Source>
#include <string.h>
#include "regs.h"
#include "common.h"

#define CEC_PORT PD
#define CEC_PIN 4
#define CFG_ADDR 0xFA00u
#define CFG_MAGIC 0xCEC10002u

// ---------------------------------------------------------------- persistent config (sector 0xFA00)
static struct {
  uint32_t magic;
  uint16_t base;            // 0xFFFF = unknown
  uint8_t autoOn;
  uint8_t pad;
  uint16_t sleepDelay;      // seconds
  uint16_t pad2;
  char sleep[40];           // comma separated OSD names
  char names[16][15];       // OSD name per logical address
  options_t opts;           // appended in 0.3: older sectors hold 0xFF here
} cfg;
options_t *const opt = &cfg.opts;
static uint32_t cfgDirtyAt;

static void cfg_load(void) {
  memcpy(&cfg, (const void *)CFG_ADDR, sizeof cfg);
  if (cfg.magic != CFG_MAGIC) {
    memset(&cfg, 0, sizeof cfg);
    cfg.magic = CFG_MAGIC; cfg.base = 0xFFFF; cfg.autoOn = 1; cfg.sleepDelay = 60;
    cfg.opts.leds = 1; cfg.opts.ir = 1; cfg.opts.route = 1;
  }
  cfg.sleep[sizeof cfg.sleep - 1] = 0;
  for (int i = 0; i < 16; i++) cfg.names[i][14] = 0;
  if (cfg.opts.bootPort > 3) cfg.opts.bootPort = 0;
  if (cfg.opts.leds > 1) cfg.opts.leds = 1;
  if (cfg.opts.ir > 1) cfg.opts.ir = 1;
  if (cfg.opts.route > 1) cfg.opts.route = 1;
  if (cfg.opts.autoSig > 1) cfg.opts.autoSig = 0;
}
static void cfg_dirty(void) { cfgDirtyAt = ms | 1; }
static void cfg_flush(void) {
  if (!cfgDirtyAt || ms - cfgDirtyAt < 2000) return;
  cfgDirtyAt = 0;
  if (memcmp(&cfg, (const void *)CFG_ADDR, sizeof cfg)) flash_write_sector(CFG_ADDR, &cfg, sizeof cfg);
}

// ---------------------------------------------------------------- helpers
static int nib(uint16_t a, int k) { return (a >> (12 - 4 * k)) & 15; }
static int depthOf(uint16_t b) { int d = 0; for (int k = 0; k < 4; k++) if (nib(b, k)) d = k + 1; return d; }
static void putpa(uint16_t a) { for (int k = 0; k < 4; k++) { if (k) putc_('.'); putdec(nib(a, k)); } }
static void puthexframe(const uint8_t *b, int n) { for (int i = 0; i < n; i++) { if (i) putc_(':'); puthex2(b[i]); } }

static int inputFor(uint16_t a) {   // connector 1..3 for a path under the base, else 0
  if (cfg.base == 0xFFFF) return 0;
  int d = depthOf(cfg.base);
  if (d >= 4) return 0;
  for (int k = 0; k < d; k++) if (nib(a, k) != nib(cfg.base, k)) return 0;
  int x = nib(a, d);
  return (x >= 1 && x <= 3) ? 4 - x : 0;
}

// ---------------------------------------------------------------- bus: receive (both-edge interrupt on PD4)
#define EVN 128
static volatile uint32_t evT[EVN];
static volatile uint8_t evL[EVN];
static volatile uint8_t evHead, evTail;

void GPIOD_IRQHandler(void) {
  GPIO_INTCLR(CEC_PORT) = 1u << CEC_PIN;
  uint8_t n = (evHead + 1) % EVN;
  if (n == evTail) return;
  evT[evHead] = micros();
  evL[evHead] = (GPIO_IDR(CEC_PORT) >> CEC_PIN) & 1;
  evHead = n;
}

static struct { uint32_t tFall, tLast; uint8_t low, active, nbytes, nbits; uint16_t cur; uint8_t b[16], ack[16]; } rx;
static void frame_received(const uint8_t *b, int n);

static void rx_reset(void) { rx.active = 0; rx.nbytes = 0; rx.nbits = 0; rx.cur = 0; }

static void rx_edge(uint8_t lvl, uint32_t t) {
  rx.tLast = t;
  if (!lvl) { rx.tFall = t; rx.low = 1; return; }
  if (!rx.low) return;
  rx.low = 0;
  uint32_t lw = t - rx.tFall;
  if (lw >= 3200 && lw <= 4300) { rx_reset(); rx.active = 1; return; }        // start bit
  if (!rx.active) return;
  int bit;
  if (lw >= 250 && lw < 1050) bit = 1;
  else if (lw >= 1050 && lw <= 2100) bit = 0;
  else { rx_reset(); return; }
  rx.cur = (rx.cur << 1) | bit;
  if (++rx.nbits == 10) {
    if (rx.nbytes < 16) { rx.b[rx.nbytes] = rx.cur >> 2; rx.ack[rx.nbytes] = rx.cur & 1; rx.nbytes++; }
    int eom = (rx.cur >> 1) & 1;
    rx.nbits = 0; rx.cur = 0;
    if (eom) { if (rx.nbytes > 1) frame_received(rx.b, rx.nbytes); rx_reset(); }
  }
}

static void rx_poll(void) {
  while (evTail != evHead) {
    uint8_t i = evTail;
    rx_edge(evL[i], evT[i]);
    evTail = (i + 1) % EVN;
  }
  if (rx.active && !rx.low && micros() - rx.tLast > 8000) rx_reset();
}

// ---------------------------------------------------------------- bus: transmit (open drain on PD4, busy-wait timing)
static inline void bus_low(void) { GPIO_ODCLR(CEC_PORT) = 1u << CEC_PIN; }
static inline void bus_rel(void) { GPIO_ODSET(CEC_PORT) = 1u << CEC_PIN; }
static inline int bus_get(void) { return (GPIO_IDR(CEC_PORT) >> CEC_PIN) & 1; }
static void until_us(uint32_t t) { while ((int32_t)(micros() - t) < 0) {} }

// 1 = acknowledged (broadcast: not rejected), 0 = NACK, -1 = arbitration lost / bus error, -2 = bus busy
static int tx1(const uint8_t *b, int n) {
  uint32_t w0 = ms;
  for (;;) {   // signal free time: 7 bit periods without an edge
    rx_poll();
    if (!rx.low && !rx.active && micros() - rx.tLast > 17000 && bus_get()) break;
    if (ms - w0 > 1000) return -2;
  }
  int result = 1, bcast = (b[0] & 15) == 15;
  bus_rel();
  GPIO_DIRCR(CEC_PORT) |= 1u << CEC_PIN;     // open-drain output, released
  uint32_t t = micros();
  bus_low(); until_us(t + 3700); bus_rel();   // start bit
  t += 4500; until_us(t);
  for (int i = 0; i < n && result == 1; i++) {
    for (int k = 0; k < 10; k++) {
      int bit = k < 8 ? (b[i] >> (7 - k)) & 1 : k == 8 ? (i == n - 1) : 1;  // data, EOM, ACK slot
      bus_low(); until_us(t + (bit ? 600 : 1500)); bus_rel();
      if (bit) {
        until_us(t + 1050);
        int lv = bus_get();
        if (k == 9) { int pulled = !lv; if (bcast ? pulled : !pulled) result = 0; }
        else if (!lv) { result = -1; break; }
      }
      t += 2400; until_us(t);
    }
  }
  bus_rel();
  GPIO_DIRCR(CEC_PORT) &= ~(1u << CEC_PIN);
  evTail = evHead;   // drop our own edges: the buffer must have room for the reply that follows right away
  rx_reset(); rx.low = 0; rx.tLast = micros();
  return result;
}

static int cec_send(const uint8_t *b, int n) {
  int r = -2;
  for (int i = 0; i < 3; i++) { r = tx1(b, n); if (r == 1) break; delay_ms_(10); }
  puts_("cec tx "); puthexframe(b, n);
  putln(r == 1 ? " ok" : r == 0 ? " nack" : r == -1 ? " lost" : " busy");
  return r;
}

// ---------------------------------------------------------------- devices and switching logic
static uint16_t devPhys[16];
static uint16_t candBase[16];
static uint32_t sleepAt[16], sleptAt[16], wakeAt[16];
static int8_t activeLa = -1;
static uint32_t routeAnswerAt, lastExtWake, discoverAt = 3000;
static uint8_t discoverLa = 1;

static int sleepListed(int la) {
  const char *nm = cfg.names[la];
  if (!nm[0]) return 0;
  size_t l = strlen(nm);
  for (const char *p = cfg.sleep; *p;) {
    const char *e = strchr(p, ',');
    size_t len = e ? (size_t)(e - p) : strlen(p);
    if (len == l && !memcmp(p, nm, l)) return 1;
    if (!e) break;
    p = e + 1;
  }
  return 0;
}

static void learnBase(int la, uint16_t a) {
  if (la == 0 || la == 5 || la == 15) return;   // TV, audio system, unregistered
  int j = depthOf(a) - 1;
  if (j < 1) return;
  uint16_t cand = a & ~(0xF000 >> (4 * j));
  int x = nib(a, j);
  candBase[la] = cand;
  if (cfg.base != 0xFFFF || x < 1 || x > 3) return;   // learned once; "set base clear" to relearn
  for (int k = 0; k < 16; k++) {
    if (k == la || candBase[k] != cand) continue;
    cfg.base = cand; cfg_dirty();
    puts_("cec base "); putpa(cand); putln(" learned");
    return;
  }
}

static void wakeDevice(int la) {
  if (devPhys[la] == 0xFFFF) return;
  uint8_t f[4] = {0x0F, 0x86, (uint8_t)(devPhys[la] >> 8), (uint8_t)devPhys[la]};
  puts_("cec wake "); putln(cfg.names[la]);
  cec_send(f, 4);
}

void cec_port_changed(uint8_t from, uint8_t to) {
  int fromIn = from + 1, toIn = to + 1;
  for (int la = 1; la < 15; la++) {
    if (devPhys[la] == 0xFFFF) continue;
    int in = inputFor(devPhys[la]);
    if (in == fromIn && sleepListed(la)) {
      sleepAt[la] = (ms + cfg.sleepDelay * 1000u) | 1;
      puts_("cec sleep "); puts_(cfg.names[la]); puts_(" in "); putdec(cfg.sleepDelay); putln(" s");
    }
    if (in == toIn) {
      sleepAt[la] = 0;
      if (sleptAt[la] && ms - sleptAt[la] < 120000) {   // came back while it goes down: wake it afterwards
        wakeAt[la] = (ms + 30000) | 1;
        puts_("cec wake "); puts_(cfg.names[la]); putln(" after it is down");
      }
    }
  }
}

static uint8_t dbg;
static void frame_received(const uint8_t *b, int n) {
  if (dbg) { puts_("cec rx "); puthexframe(b, n); putln(""); }
  int la = b[0] >> 4, op = b[1];
  uint16_t a = n >= 4 ? (uint16_t)(b[2] << 8 | b[3]) : 0xFFFF;
  if ((op == 0x84 || op == 0x82) && n >= 4) { devPhys[la] = a; learnBase(la, a); }
  if (op == 0x47 && la < 15) {
    char nm[15]; int m = n - 2 > 14 ? 14 : n - 2;
    memcpy(nm, b + 2, m); nm[m] = 0;
    if (strcmp(nm, cfg.names[la])) { strcpy(cfg.names[la], nm); cfg_dirty(); }
  }
  if (op == 0x82 && la < 15) { wakeAt[la] = 0; sleptAt[la] = 0; activeLa = la; }
  if (op == 0x9D && la < 15) {
    if (wakeAt[la]) wakeAt[la] = (ms + 3000) | 1;   // finished going down: wake it now
    if (la == activeLa) activeLa = -1;
  }
  uint16_t target = 0xFFFF;
  if (op == 0x82 || op == 0x86 || op == 0x81) target = a;
  else if (op == 0x80 && n >= 6) target = b[4] << 8 | b[5];
  if (target == 0xFFFF || !cfg.autoOn || cfg.base == 0xFFFF) return;
  if (target == cfg.base && (op == 0x86 || op == 0x80 || op == 0x81)) {
    if (!cfg.opts.route) return;
    routeAnswerAt = (ms + 50) | 1;
    if (op == 0x86 && ms - lastExtWake > 30000) {   // "External device" chosen: make sure something shows
      int shown = activeLa >= 0 && devPhys[activeLa] != 0xFFFF && inputFor(devPhys[activeLa]) == port + 1;
      for (int k = 1; k < 15 && !shown; k++)
        if (devPhys[k] != 0xFFFF && inputFor(devPhys[k]) == port + 1) { lastExtWake = ms; wakeAt[k] = (ms + 500) | 1; break; }
    }
    return;
  }
  int in = inputFor(target);
  if (!in || in == port + 1) return;
  puts_("cec select "); puthex2(op); putc_(' '); putpa(target); puts_(" -> "); putdec(in); putln("");
  select_port(in - 1, "cec");
}

static void timers(void) {
  if (routeAnswerAt && (int32_t)(ms - routeAnswerAt) >= 0) {
    routeAnswerAt = 0;
    int d = depthOf(cfg.base);
    if (d < 4) {
      uint16_t path = cfg.base | ((3 - port) << (12 - 4 * d));
      uint8_t f[4] = {0xFF, 0x81, (uint8_t)(path >> 8), (uint8_t)path};
      cec_send(f, 4);
    }
  }
  for (int la = 1; la < 15; la++) {
    if (sleepAt[la] && (int32_t)(ms - sleepAt[la]) >= 0) {
      sleepAt[la] = 0;
      if (devPhys[la] != 0xFFFF && inputFor(devPhys[la]) != port + 1) {
        uint8_t f[2] = {(uint8_t)(0xF0 | la), 0x36};
        puts_("cec standby "); putln(cfg.names[la]);
        cec_send(f, 2);
        sleptAt[la] = ms | 1;
      }
    }
    if (wakeAt[la] && (int32_t)(ms - wakeAt[la]) >= 0) {
      wakeAt[la] = 0; sleptAt[la] = 0;
      if (devPhys[la] != 0xFFFF && inputFor(devPhys[la]) == port + 1) wakeDevice(la);
    }
  }
  if (discoverAt && (int32_t)(ms - discoverAt) >= 0) {   // after boot: physical addresses of known devices
    while (discoverLa < 15 && (!cfg.names[discoverLa][0] || devPhys[discoverLa] != 0xFFFF)) discoverLa++;
    if (discoverLa >= 15) discoverAt = 0;
    else {
      uint8_t f[2] = {(uint8_t)(0xF0 | discoverLa), 0x83};
      cec_send(f, 2);
      discoverLa++;
      discoverAt = (ms + 300) | 1;
    }
  }
}

// ---------------------------------------------------------------- public
void cec_init(void) {
  cfg_load();
  memset(devPhys, 0xFF, sizeof devPhys);
  memset(candBase, 0xFF, sizeof candBase);
  GPIO_DIRCR(CEC_PORT) &= ~(1u << CEC_PIN);                         // input; weak pull-up so an unwired pin
  GPIO_PUPDR(CEC_PORT) = (GPIO_PUPDR(CEC_PORT) & ~(3u << (2 * CEC_PIN))) | (1u << (2 * CEC_PIN));  // cannot float
  GPIO_OTYPER(CEC_PORT) |= 1u << CEC_PIN;                           // open drain when transmitting
  GPIO_ODSET(CEC_PORT) = 1u << CEC_PIN;
  GPIO_INTTYP(CEC_PORT) &= ~(1u << CEC_PIN);
  GPIO_INTANY(CEC_PORT) |= 1u << CEC_PIN;
  GPIO_INTCLR(CEC_PORT) = 1u << CEC_PIN;
  GPIO_INTEN(CEC_PORT) |= 1u << CEC_PIN;
  NVIC_ISER = 1u << IRQ_GPIOD;
}

void cec_poll(void) {
  rx_poll();
  timers();
  cfg_flush();
}

static void print_cfg(void) {
  puts_("cfg auto="); putdec(cfg.autoOn);
  puts_(" base="); if (cfg.base == 0xFFFF) puts_("unknown"); else putpa(cfg.base);
  puts_(" delay="); putdec(cfg.sleepDelay);
  puts_(" boot="); putdec(cfg.opts.bootPort); puts_(" leds="); putdec(cfg.opts.leds); puts_(" ir="); putdec(cfg.opts.ir);
  puts_(" route="); putdec(cfg.opts.route); puts_(" autosig="); putdec(cfg.opts.autoSig);
  puts_(" sleep="); putln(cfg.sleep);
}

void opts_changed(void);
static int hexv(char c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; }

int cec_command(char *l) {
  if (!strcmp(l, "cfg")) { print_cfg(); return 1; }
  if (!strncmp(l, "dbg ", 4)) { dbg = l[4] == '1'; putln(dbg ? "dbg on" : "dbg off"); return 1; }
  if (!strcmp(l, "devs")) {
    for (int la = 0; la < 15; la++) {
      if (devPhys[la] == 0xFFFF && !cfg.names[la][0]) continue;
      puts_("dev "); putdec(la); putc_(' ');
      if (devPhys[la] == 0xFFFF) puts_("?"); else putpa(devPhys[la]);
      int in = devPhys[la] != 0xFFFF ? inputFor(devPhys[la]) : 0;
      puts_(" in="); putdec(in); puts_(la == activeLa ? " active " : " "); putln(cfg.names[la]);
    }
    putln("devs end");
    return 1;
  }
  if (!strncmp(l, "set auto ", 9)) { cfg.autoOn = l[9] == '1'; cfg_dirty(); print_cfg(); return 1; }
  struct { const char *k; uint8_t *v; uint8_t max; } flags[] = {
    {"set boot ", &cfg.opts.bootPort, 3}, {"set leds ", &cfg.opts.leds, 1}, {"set ir ", &cfg.opts.ir, 1},
    {"set route ", &cfg.opts.route, 1}, {"set autosig ", &cfg.opts.autoSig, 1}};
  for (unsigned i = 0; i < sizeof flags / sizeof flags[0]; i++) {
    size_t kl = strlen(flags[i].k);
    if (strncmp(l, flags[i].k, kl)) continue;
    uint8_t v = l[kl] - '0';
    if (v > flags[i].max || l[kl + 1]) { putln("err value"); return 1; }
    *flags[i].v = v; cfg_dirty(); print_cfg(); opts_changed();
    return 1;
  }
  if (!strncmp(l, "set delay ", 10)) {
    uint32_t v = 0; for (char *p = l + 10; *p >= '0' && *p <= '9'; p++) v = v * 10 + (*p - '0');
    cfg.sleepDelay = v > 3600 ? 3600 : v; cfg_dirty(); print_cfg(); return 1;
  }
  if (!strncmp(l, "set sleep", 9)) {
    const char *v = l[9] == ' ' ? l + 10 : "";
    strncpy(cfg.sleep, v, sizeof cfg.sleep - 1); cfg.sleep[sizeof cfg.sleep - 1] = 0; cfg_dirty(); print_cfg(); return 1;
  }
  if (!strncmp(l, "set base ", 9)) {
    if (!strcmp(l + 9, "clear")) cfg.base = 0xFFFF;
    else {
      int v[4] = {0}, k = 0;
      for (char *p = l + 9; *p && k < 4; p++) { if (*p == '.') k++; else if (*p >= '0' && *p <= '9') v[k] = v[k] * 10 + (*p - '0'); }
      if (k != 3) { putln("err base a.b.c.d|clear"); return 1; }
      cfg.base = v[0] << 12 | v[1] << 8 | v[2] << 4 | v[3];
    }
    cfg_dirty(); print_cfg(); return 1;
  }
  if (!strncmp(l, "cectx ", 6)) {
    uint8_t f[16]; int n = 0;
    for (char *p = l + 6; *p && n < 16;) {
      if (*p == ':' || *p == ' ') { p++; continue; }
      int h = hexv(p[0]), lo = hexv(p[1]);
      if (h < 0 || lo < 0) { putln("err hex"); return 1; }
      f[n++] = h << 4 | lo; p += 2;
    }
    if (n) cec_send(f, n);
    return 1;
  }
  return 0;
}
