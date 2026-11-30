// Custom firmware for the UGREEN CM624 switch MCU (ZB32L003).
// Same job as the stock V2.0.0 (button, NEC remote, port LEDs, IT6636 select over I2C, port kept in flash),
// plus a text command interface on UART1 (115200 8N1) for the ESP32:
//   port <1-3> | next | status | ver | i2c r <reg> | i2c w <reg> <val>
// Events printed unprompted: "boot ...", "key", "ir <addr> <cmd>", "port=<n> src=<why>", "switched <n>".
// PC7/PD1 (SWD) are never touched, so the chip stays programmable. PD4 is kept free for CEC later.
#include <stdint.h>
#include <string.h>
#include "regs.h"
#include "common.h"

#define FW_VERSION "0.4"
#define I2C_ADDR 0xB0      // IT6636 host interface (7-bit 0x58)
#define CFG_ADDR 0xFC00u   // saved port byte, same place as the stock firmware

// ---------------------------------------------------------------- time
volatile uint32_t ms;
void SysTick_Handler(void) { ms++; }

uint32_t micros(void) {
  uint32_t m, v;
  do {
    m = ms;
    v = SYST_CVR;
  } while (m != ms);
  if ((SCB_ICSR & (1u << 26)) && v > 12000) m++;  // tick pending, counter already wrapped
  return m * 1000u + (23999u - v) / 24u;
}

static void delay_us(uint32_t us) {
  uint32_t t = micros();
  while (micros() - t < us) {}
}
static void delay_ms(uint32_t n) { uint32_t t = ms; while (ms - t < n) {} }
void delay_ms_(uint32_t n) { delay_ms(n); }

// ---------------------------------------------------------------- clock
static void rcc_write(volatile uint32_t *r, uint32_t v) {
  RCC_UNLOCK = 0x55AA6699;
  *r = 0x5A690000u | v;
  RCC_UNLOCK = 0x55AA6698;
}

static void clock_init(void) {
  rcc_write(&RCC_SYSCLKCR, 1);  // HIRC on
  uint16_t trim = HIRC_TRIM_24M;
  if ((trim & 0xE00) != 0xE00 && (trim & 0xE00) != 0) rcc_write(&RCC_HIRCCR, trim & 0xFFF);
  RCC_HCLKDIV = 0;
  RCC_PCLKDIV = 0;
  rcc_write(&RCC_SYSCLKSEL, 1);  // SYSCLK = HIRC 24 MHz
  RCC_HCLKEN |= 0x0F;            // GPIOA..D
  RCC_PCLKEN |= 0x02;            // UART1
  SYST_RVR = 23999;              // 1 ms
  SYST_CVR = 0;
  SYST_CSR = 7;
}

// ---------------------------------------------------------------- GPIO helpers
static void pin_out(int port, int pin, int od, int level) {
  if (level) GPIO_ODSET(port) = 1u << pin; else GPIO_ODCLR(port) = 1u << pin;
  if (od) GPIO_OTYPER(port) |= 1u << pin; else GPIO_OTYPER(port) &= ~(1u << pin);
  GPIO_DIRCR(port) |= 1u << pin;
}
static void pin_in(int port, int pin, int pull) {
  GPIO_DIRCR(port) &= ~(1u << pin);
  GPIO_PUPDR(port) = (GPIO_PUPDR(port) & ~(3u << (2 * pin))) | ((uint32_t)pull << (2 * pin));
}
static void pin_af(int port, int pin, int af, int pull) {
  GPIO_AFR(port) = (GPIO_AFR(port) & ~(0xFu << (4 * pin))) | ((uint32_t)af << (4 * pin));
  GPIO_PUPDR(port) = (GPIO_PUPDR(port) & ~(3u << (2 * pin))) | ((uint32_t)pull << (2 * pin));
}
static inline void pin_set(int port, int pin, int level) {
  if (level) GPIO_ODSET(port) = 1u << pin; else GPIO_ODCLR(port) = 1u << pin;
}
static inline int pin_get(int port, int pin) { return (GPIO_IDR(port) >> pin) & 1; }

// ---------------------------------------------------------------- UART1 (PD5 TX, PD6 RX)
static volatile uint8_t rxbuf[128];
static volatile uint8_t rxHead, rxTail;

void UART1_IRQHandler(void) {
  if (UART1_INTSR & 1) {
    uint8_t c = UART1_SBUF;
    UART1_INTCLR = 1;
    uint8_t n = (rxHead + 1) & 127;
    if (n != rxTail) { rxbuf[rxHead] = c; rxHead = n; }
  }
  if (UART1_INTSR & 4) UART1_INTCLR = 4;
}

static void uart_init(void) {
  pin_af(PD, 5, 5, 1);
  pin_af(PD, 6, 5, 1);
  UART1_SCON = 0x200 | 0x40 | 0x10;          // DBAUD, mode 1 (8N1), REN
  UART1_BAUDCR = 0x10000 | 12;               // 2*24e6/(32*13) = 115385 Bd
  UART1_INTCLR = 7;
  UART1_SCON |= 1;                           // RIEN
  NVIC_ISER = 1u << IRQ_UART1;
}

void putc_(char c) {
  UART1_SBUF = (uint8_t)c;
  uint32_t t = ms;
  while (!(UART1_INTSR & 2) && ms - t < 5) {}
  UART1_INTCLR = 2;
}
void puts_(const char *s) { while (*s) putc_(*s++); }
void putln(const char *s) { puts_(s); puts_("\r\n"); }
void puthex2(uint8_t v) { const char *h = "0123456789abcdef"; putc_(h[v >> 4]); putc_(h[v & 15]); }
void putdec(uint32_t v) { char b[11]; int i = 10; b[i] = 0; do { b[--i] = '0' + v % 10; v /= 10; } while (v); puts_(b + i); }

// ---------------------------------------------------------------- I2C, bit-banged (PB4 SCL, PB5 SDA, open drain)
#define SCL_H() pin_set(PB, 4, 1)
#define SCL_L() pin_set(PB, 4, 0)
#define SDA_H() pin_set(PB, 5, 1)
#define SDA_L() pin_set(PB, 5, 0)
#define SDA_IN() pin_get(PB, 5)
static void i2c_d(void) { delay_us(5); }  // ~100 kHz

static void i2c_start(void) { SDA_H(); SCL_H(); i2c_d(); SDA_L(); i2c_d(); SCL_L(); i2c_d(); }
static void i2c_stop(void) { SDA_L(); i2c_d(); SCL_H(); i2c_d(); SDA_H(); i2c_d(); }
static int i2c_wbyte(uint8_t b) {
  for (int i = 7; i >= 0; i--) { if ((b >> i) & 1) SDA_H(); else SDA_L(); i2c_d(); SCL_H(); i2c_d(); SCL_L(); }
  SDA_H(); i2c_d(); SCL_H(); i2c_d();
  int ack = !SDA_IN();
  SCL_L(); i2c_d();
  return ack;
}
static uint8_t i2c_rbyte(int nack) {
  uint8_t b = 0;
  SDA_H();
  for (int i = 0; i < 8; i++) { i2c_d(); SCL_H(); i2c_d(); b = (b << 1) | SDA_IN(); SCL_L(); }
  if (nack) SDA_H(); else SDA_L();
  i2c_d(); SCL_H(); i2c_d(); SCL_L(); SDA_H();
  return b;
}
static int i2c_read(uint8_t reg, uint8_t *v) {
  i2c_start();
  if (!i2c_wbyte(I2C_ADDR) || !i2c_wbyte(reg)) { i2c_stop(); return 0; }
  i2c_start();
  if (!i2c_wbyte(I2C_ADDR | 1)) { i2c_stop(); return 0; }
  *v = i2c_rbyte(1);
  i2c_stop();
  return 1;
}
static int i2c_write(uint8_t reg, uint8_t v) {
  i2c_start();
  int ok = i2c_wbyte(I2C_ADDR) && i2c_wbyte(reg) && i2c_wbyte(v);
  i2c_stop();
  return ok;
}

// ---------------------------------------------------------------- flash (saved port at 0xFC00)
static void fmc_reg(volatile uint32_t *r, uint32_t v) { FMC_BYPASS = 0x5A5A; FMC_BYPASS = 0xA5A5; *r = v; }
static void fmc_wait(void) { while (FMC_CR & 4) {} }

// Erase the 512 B sector at addr and program len bytes (word writes, padded with 0xFF). Runs from flash:
// the CPU stalls during erase/program; the sector must not hold code.
void flash_write_sector(uint32_t addr, const void *data, uint32_t len) {
  const uint8_t *d = data;
  uint32_t bit = (addr >> 10) & 31;
  volatile uint32_t *slock = addr < 0x8000 ? &FMC_SLOCK0 : &FMC_SLOCK1;
  irq_off();
  fmc_wait();
  fmc_reg(slock, *slock | (1u << bit));
  fmc_reg(&FMC_CR, (FMC_CR & ~3u) | 2);   // sector erase
  *(volatile uint32_t *)addr = 0x5555AAAA;
  fmc_wait();
  for (uint32_t o = 0; o < len && o < 512; o += 4) {
    uint32_t w = 0xFFFFFFFF;
    for (int k = 0; k < 4 && o + k < len; k++) w = (w & ~(0xFFu << (8 * k))) | ((uint32_t)d[o + k] << (8 * k));
    if (w == 0xFFFFFFFF) continue;
    fmc_reg(&FMC_CR, (FMC_CR & ~3u) | 1);   // program
    *(volatile uint32_t *)(addr + o) = w;
    fmc_wait();
  }
  fmc_reg(&FMC_CR, FMC_CR & ~3u);
  fmc_reg(slock, *slock & ~(1u << bit));
  irq_on();
}

static void cfg_save(uint8_t p) {
  if (*(volatile uint8_t *)CFG_ADDR != p) flash_write_sector(CFG_ADDR, &p, 1);
}

// ---------------------------------------------------------------- port state
uint8_t port;                   // 0..2 = input 1..3
static uint8_t pending;         // IT6636 select not yet confirmed
static uint32_t changedAt;      // for the delayed flash save
static uint8_t saveDue;

static void leds_show(uint8_t p) {  // active low: PA2 / PC3 / PC6 = input 1 / 2 / 3
  if (!opt->leds) p = 0xFF;
  pin_set(PA, 2, p != 0);
  pin_set(PC, 3, p != 1);
  pin_set(PC, 6, p != 2);
}
static void mux_set(uint8_t p) {    // PD3/PD2 as the stock firmware drives them
  if (p == 0) pin_set(PD, 3, 0);
  else { pin_set(PD, 3, 1); pin_set(PD, 2, p == 2); }
}
void select_port(uint8_t p, const char *why) {
  if (p > 2) return;
  uint8_t from = port;
  port = p;
  if (from != p) cec_port_changed(from, p);
  leds_show(p);
  mux_set(p);
  pending = 1;
  saveDue = 1;
  changedAt = ms;
  puts_("port="); putdec(p + 1); puts_(" src="); putln(why);
}

void opts_changed(void) { leds_show(port); }

// Source signal per input from IT6636 reg 0x11 (bit 2 = input 1, bit 1 = input 2, bit 0 = input 3).
static void signal_poll(void) {
  static uint32_t last; static uint8_t prev = 0xFF;
  if (ms - last < 500) return;
  last = ms;
  uint8_t r = 0;
  if (!i2c_read(0x11, &r)) return;
  r &= 7;
  if (prev != 0xFF && r != prev) {
    puts_("signal "); for (int in = 1; in <= 3; in++) putc_((r >> (3 - in)) & 1 ? '1' + in - 1 : '-'); putln("");
    uint8_t rising = r & ~prev;
    for (int in = 1; in <= 3; in++)
      if (opt->autoSig && ((rising >> (3 - in)) & 1) && port != in - 1) { select_port(in - 1, "signal"); break; }
  }
  prev = r;
}

static void it6636_poll(void) {  // as the stock firmware: reg 0x10 = 2 - port, then 0xFD = 4 when 0xFD reads 0
  static uint32_t last;
  if (!pending || ms - last < 10) return;
  last = ms;
  uint8_t want = 2 - port, v = 0xFF, busy = 1;
  if (!i2c_read(0x10, &v)) return;
  if (v == want) { pending = 0; puts_("switched "); putdec(port + 1); putln(""); return; }
  if (!i2c_read(0xFD, &busy) || busy) return;
  i2c_write(0x10, want);
  i2c_write(0xFD, 0x04);
}

// ---------------------------------------------------------------- button (PA3, active low, 30 ms scan)
static void button_poll(void) {
  static uint32_t last; static uint8_t st;
  if (ms - last < 30) return;
  last = ms;
  int low = !pin_get(PA, 3);
  if (st == 0 && low) st = 1;
  else if (st == 1) st = low ? 2 : 0;
  else if (st == 2) { st = 3; putln("key"); select_port((port + 1) % 3, "key"); }
  else if (st == 3 && !low) st = 0;
}

// ---------------------------------------------------------------- NEC IR (PC4, active low, both-edge interrupt)
static volatile uint32_t irCode; static volatile uint8_t irNew;
void GPIOC_IRQHandler(void) {
  static uint32_t lastT, bits; static uint8_t st, n;
  GPIO_INTCLR(PC) = 1u << 4;
  uint32_t t = micros(), d = t - lastT;
  lastT = t;
  int rising = pin_get(PC, 4);   // rising edge ends a mark (receiver output is active low)
  switch (st) {
    case 0: if (!rising) st = 1; break;                                         // mark started
    case 1: st = (rising && d > 8000 && d < 10000) ? 2 : (rising ? 0 : 1); break; // 9 ms leader mark
    case 2:
      if (rising) { st = 0; break; }
      if (d > 3500 && d < 5500) { st = 3; n = 0; bits = 0; }                    // 4.5 ms: data follows
      else st = 1;                                                              // repeat or noise
      break;
    case 3: st = (rising && d > 300 && d < 800) ? 4 : 0; break;                 // bit mark
    case 4:
      if (rising) { st = 0; break; }
      if (d > 300 && d < 800) {}
      else if (d > 1300 && d < 2000) bits |= 1u << n;
      else { st = 1; break; }
      if (++n == 32) { irCode = bits; irNew = 1; st = 1; } else st = 3;
      break;
  }
}

static void ir_poll(void) {
  if (!irNew) return;
  irNew = 0;
  uint32_t v = irCode;
  uint8_t a = v, an = v >> 8, c = v >> 16, cn = v >> 24;
  if ((uint8_t)(c ^ cn) != 0xFF) return;
  puts_("ir "); puthex2(a); putc_(' '); puthex2(an); putc_(' '); puthex2(c); putln("");
  if (a != 0x80 || an != 0x7F || !opt->ir) return;
  if (c == 0x02) select_port(0, "ir");
  else if (c == 0x04) select_port(1, "ir");
  else if (c == 0x06) select_port(2, "ir");
  else if (c == 0x08) select_port((port + 1) % 3, "ir");
}

// ---------------------------------------------------------------- commands
static uint8_t hexnum(const char *s, int *ok) {
  unsigned v = 0; *ok = 0;
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
  for (; *s; s++) {
    int d = (*s >= '0' && *s <= '9') ? *s - '0' : ((*s | 32) >= 'a' && (*s | 32) <= 'f') ? (*s | 32) - 'a' + 10 : -1;
    if (d < 0) return 0;
    v = v * 16 + d; *ok = 1;
  }
  return v;
}

static void status(void) {
  uint8_t r10 = 0, r11 = 0, r13 = 0, rfd = 0;
  int ok = i2c_read(0x10, &r10) & i2c_read(0x11, &r11) & i2c_read(0x13, &r13) & i2c_read(0xFD, &rfd);
  puts_("status port="); putdec(port + 1); puts_(" pending="); putdec(pending);
  puts_(" i2c="); puts_(ok ? "ok" : "nack");
  puts_(" r10="); puthex2(r10); puts_(" r11="); puthex2(r11); puts_(" r13="); puthex2(r13); puts_(" rfd="); puthex2(rfd);
  putln("");
}

static void command(char *l) {
  char *a[4]; int n = 0;
  for (char *p = l; *p && n < 4;) {
    while (*p == ' ') *p++ = 0;
    if (!*p) break;
    a[n++] = p;
    while (*p && *p != ' ') p++;
  }
  if (!n) return;
  int ok, ok2;
  if (!strcmp(a[0], "port") && n == 2 && a[1][0] >= '1' && a[1][0] <= '3' && !a[1][1]) select_port(a[1][0] - '1', "cmd");
  else if (!strcmp(a[0], "next")) select_port((port + 1) % 3, "cmd");
  else if (!strcmp(a[0], "status") || !strcmp(a[0], "?")) status();
  else if (!strcmp(a[0], "ver")) putln("ver zb32fw " FW_VERSION " " __DATE__ " " __TIME__);
  else if (!strcmp(a[0], "i2c") && n == 3 && !strcmp(a[1], "r")) {
    uint8_t r = hexnum(a[2], &ok), v = 0;
    if (!ok) { putln("err"); return; }
    if (i2c_read(r, &v)) { puts_("i2c "); puthex2(r); putc_('='); puthex2(v); putln(""); } else putln("i2c nack");
  } else if (!strcmp(a[0], "i2c") && n == 4 && !strcmp(a[1], "w")) {
    uint8_t r = hexnum(a[2], &ok), v = hexnum(a[3], &ok2);
    if (!ok || !ok2) { putln("err"); return; }
    putln(i2c_write(r, v) ? "i2c ok" : "i2c nack");
  } else putln("err unknown (port 1-3|next|status|ver|i2c r REG|i2c w REG VAL)");
}

static void uart_poll(void) {
  static char line[96]; static uint8_t len;
  while (rxTail != rxHead) {
    char c = rxbuf[rxTail];
    rxTail = (rxTail + 1) & 127;
    if (c == '\r' || c == '\n') { if (len) { line[len] = 0; if (!cec_command(line)) command(line); len = 0; } }
    else if (len < sizeof line - 1) line[len++] = c;
  }
}

// ---------------------------------------------------------------- main
int main(void) {
  SCB_VTOR = 0;
  clock_init();
  irq_on();
  uart_init();
  putln("");
  putln("boot zb32fw " FW_VERSION " " __DATE__ " " __TIME__);

  pin_in(PA, 3, 0);                                            // button
  pin_out(PA, 2, 0, 1); pin_out(PC, 3, 0, 1); pin_out(PC, 6, 0, 1);  // LEDs off
  pin_out(PD, 3, 0, 0); pin_out(PD, 2, 0, 0);                  // mux select
  pin_out(PC, 5, 0, 0);                                        // held low as in stock
  pin_out(PB, 4, 1, 1); pin_out(PB, 5, 1, 1);                  // I2C released
  pin_in(PC, 4, 1);                                            // IR, pull-up, both edges
  GPIO_INTTYP(PC) &= ~(1u << 4);
  GPIO_INTANY(PC) |= 1u << 4;
  GPIO_INTCLR(PC) = 1u << 4;
  GPIO_INTEN(PC) |= 1u << 4;
  NVIC_IPR(IRQ_GPIOC) = (NVIC_IPR(IRQ_GPIOC) & ~(0xFFu << 8 * (IRQ_GPIOC % 4))) | (0x80u << 8 * (IRQ_GPIOC % 4));
  NVIC_ISER = 1u << IRQ_GPIOC;

  pin_out(PA, 1, 1, 0); delay_ms(50); pin_set(PA, 1, 1); delay_ms(10);  // IT6636 reset pulse
  i2c_stop();

  cec_init();   // loads the options too
  if (opt->leds) { pin_set(PA, 2, 0); pin_set(PC, 3, 0); pin_set(PC, 6, 0); delay_ms(300); }  // short lamp test
  leds_show(0xFF);

  uint8_t saved = *(volatile uint8_t *)CFG_ADDR;
  if (opt->bootPort) saved = opt->bootPort - 1;
  select_port(saved <= 2 ? saved : 0, "boot");
  saveDue = 0;

  for (;;) {
    uart_poll();
    button_poll();
    ir_poll();
    it6636_poll();
    signal_poll();
    cec_poll();
    if (saveDue && ms - changedAt > 3000) { saveDue = 0; cfg_save(port); }
  }
}
