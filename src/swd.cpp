// Bit-banged SWD, modelled on the CMSIS-DAP SWD_Transfer sequence.
#include "swd.h"
#include "pins.h"
#include "driver/gpio.h"
#include "soc/gpio_reg.h"

namespace swd {

int halfPeriodUs = 1;
uint8_t lastAck = 0;

static inline void dly() { if (halfPeriodUs) delayMicroseconds(halfPeriodUs); }
static inline void clkLo() { REG_WRITE(GPIO_OUT_W1TC_REG, 1u << P_SWCLK); }
static inline void clkHi() { REG_WRITE(GPIO_OUT_W1TS_REG, 1u << P_SWCLK); }
static inline void dioOut(int b) { REG_WRITE(b ? GPIO_OUT_W1TS_REG : GPIO_OUT_W1TC_REG, 1u << P_SWDIO); }
static inline int dioIn() { return (REG_READ(GPIO_IN_REG) >> P_SWDIO) & 1; }
static inline void dioDrive() { REG_WRITE(GPIO_ENABLE_W1TS_REG, 1u << P_SWDIO); }
static inline void dioFloat() { REG_WRITE(GPIO_ENABLE_W1TC_REG, 1u << P_SWDIO); }

static void cycle() { clkLo(); dly(); clkHi(); dly(); }
static void wbit(int b) { dioOut(b); clkLo(); dly(); clkHi(); dly(); }
static int rbit() { clkLo(); dly(); int b = dioIn(); clkHi(); dly(); return b; }
static void wbits(uint32_t v, int n) { for (int i = 0; i < n; i++) wbit((v >> i) & 1); }

static void pinsUp() {
  gpio_set_level((gpio_num_t)P_SWCLK, 1);
  gpio_set_level((gpio_num_t)P_SWDIO, 1);
  gpio_config_t c = {};
  c.pin_bit_mask = (1ULL << P_SWDIO) | (1ULL << P_SWCLK);
  c.mode = GPIO_MODE_INPUT_OUTPUT;
  c.pull_up_en = GPIO_PULLUP_ENABLE;
  c.pull_down_en = GPIO_PULLDOWN_DISABLE;
  c.intr_type = GPIO_INTR_DISABLE;
  gpio_config(&c);
}

void release() {
  gpio_config_t c = {};
  c.pin_bit_mask = (1ULL << P_SWDIO) | (1ULL << P_SWCLK);
  c.mode = GPIO_MODE_INPUT;
  c.pull_up_en = GPIO_PULLUP_DISABLE;
  c.pull_down_en = GPIO_PULLDOWN_DISABLE;
  c.intr_type = GPIO_INTR_DISABLE;
  gpio_config(&c);
}

void resetAssert(bool low) {
  if (low) {
    gpio_set_level((gpio_num_t)P_NRST, 0);
    gpio_set_direction((gpio_num_t)P_NRST, GPIO_MODE_INPUT_OUTPUT);
  } else {
    gpio_set_direction((gpio_num_t)P_NRST, GPIO_MODE_INPUT);  // target pull-up takes it high
  }
}

// req bits: 0 APnDP, 1 RnW, 2..3 A[3:2]
static uint8_t xfer1(uint8_t req, uint32_t *data) {
  int ap = req & 1, rnw = (req >> 1) & 1, a2 = (req >> 2) & 1, a3 = (req >> 3) & 1;
  dioDrive();
  wbit(1); wbit(ap); wbit(rnw); wbit(a2); wbit(a3); wbit(ap ^ rnw ^ a2 ^ a3); wbit(0); wbit(1);
  dioFloat();
  cycle();  // turnaround
  uint8_t ack = rbit();
  ack |= rbit() << 1;
  ack |= rbit() << 2;
  if (ack == ACK_OK) {
    if (rnw) {
      uint32_t v = 0; int p = 0;
      for (int i = 0; i < 32; i++) { int b = rbit(); v |= (uint32_t)b << i; p ^= b; }
      int pb = rbit();
      cycle();  // turnaround
      dioDrive();
      if (pb != p) ack = ACK_PARITY; else *data = v;
    } else {
      cycle();  // turnaround
      dioDrive();
      uint32_t v = *data; int p = 0;
      for (int i = 0; i < 32; i++) { int b = (v >> i) & 1; wbit(b); p ^= b; }
      wbit(p);
    }
    dioOut(0); cycle(); cycle();  // idle
    dioOut(1);
    return ack;
  }
  if (ack == ACK_WAIT || ack == ACK_FAULT) {
    cycle();
    dioDrive(); dioOut(1);
    return ack;
  }
  for (int i = 0; i < 34; i++) cycle();  // protocol error: back off a data phase
  dioDrive(); dioOut(1);
  return ack;
}

static bool xfer(uint8_t req, uint32_t *data) {
  for (int i = 0; i < 200; i++) {
    lastAck = xfer1(req, data);
    if (lastAck != ACK_WAIT) break;
  }
  return lastAck == ACK_OK;
}

static bool dpRead(uint8_t a, uint32_t *v) { return xfer(0x02 | (a & 0x0C), v); }
static bool dpWrite(uint8_t a, uint32_t v) { return xfer(0x00 | (a & 0x0C), &v); }
static bool apRead(uint8_t a, uint32_t *v) { return xfer(0x03 | (a & 0x0C), v); }
static bool apWrite(uint8_t a, uint32_t v) { return xfer(0x01 | (a & 0x0C), &v); }

bool readCtrlStat(uint32_t *v) { return dpRead(0x4, v); }
void clearErrors() { dpWrite(0x0, 0x1E); }

bool connect(uint32_t *idcode) {
  pinsUp();
  dioDrive();
  wbits(0xFFFFFFFF, 32); wbits(0xFFFFFFFF, 24);  // line reset (>= 50 ones)
  wbits(0xE79E, 16);                              // JTAG-to-SWD
  wbits(0xFFFFFFFF, 32); wbits(0xFFFFFFFF, 24);
  wbits(0, 8);
  if (!dpRead(0x0, idcode)) return false;
  dpWrite(0x0, 0x1E);          // ABORT: clear sticky errors
  dpWrite(0x8, 0);             // SELECT AP0 bank 0
  if (!dpWrite(0x4, 0x50000000)) return false;  // CSYSPWRUPREQ | CDBGPWRUPREQ
  uint32_t cs = 0;
  for (int i = 0; i < 100; i++) {
    if (dpRead(0x4, &cs) && (cs & 0xA0000000) == 0xA0000000) return apWrite(0x0, 0x23000012);  // CSW: word, auto-inc
  }
  lastAck = 0x10;  // power-up ack never came
  return false;
}

bool apIdr(uint32_t *idr) {
  uint32_t dummy;
  bool ok = dpWrite(0x8, 0xF0) && apRead(0xC, &dummy) && dpRead(0xC, idr);
  dpWrite(0x8, 0);
  return ok;
}

bool memRead(uint32_t addr, uint32_t *out, int words) {
  while (words > 0) {
    int chunk = (0x400 - (addr & 0x3FF)) / 4;  // TAR auto-increment wraps at 1 KB
    if (chunk > words) chunk = words;
    uint32_t dummy;
    if (!apWrite(0x4, addr) || !apRead(0xC, &dummy)) return false;  // AP reads are posted
    for (int i = 0; i < chunk - 1; i++) if (!apRead(0xC, &out[i])) return false;
    if (!dpRead(0xC, &out[chunk - 1])) return false;
    addr += chunk * 4; out += chunk; words -= chunk;
  }
  return true;
}

bool memWrite32(uint32_t addr, uint32_t v) {
  uint32_t dummy;
  return apWrite(0x4, addr) && apWrite(0xC, v) && dpRead(0xC, &dummy);
}

}  // namespace swd
