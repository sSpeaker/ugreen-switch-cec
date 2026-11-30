// Shared between main.c (board, UART, IT6636) and cec.c (CEC bus + switching logic).
#pragma once
#include <stdint.h>

extern volatile uint32_t ms;
uint32_t micros(void);
void delay_ms_(uint32_t n);

void putc_(char c);
void puts_(const char *s);
void putln(const char *s);
void puthex2(uint8_t v);
void putdec(uint32_t v);

extern uint8_t port;                              // 0..2 = input 1..3
void select_port(uint8_t p, const char *why);     // calls cec_port_changed()
void flash_write_sector(uint32_t addr, const void *data, uint32_t len);

// options kept in the CEC config sector (cec.c); 0xFF in flash = default
typedef struct {
  uint8_t bootPort;   // 0 = last used, 1..3 = fixed input at power-up
  uint8_t leds;       // 1 = port LEDs on
  uint8_t ir;         // 1 = react to the switch's own remote
  uint8_t route;      // 1 = answer the TV's routing requests / wake the device on "External device"
  uint8_t autoSig;    // 1 = switch to an input when a new source signal appears there
} options_t;
extern options_t *const opt;

// cec.c
void cec_init(void);
void cec_poll(void);
void cec_port_changed(uint8_t from, uint8_t to);  // 0..2
int cec_command(char *line);                      // 1 if the line was a CEC/config command
