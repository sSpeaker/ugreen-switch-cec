#pragma once
#include <Arduino.h>

// Minimal bit-banged SWD host (read-mostly). Never erases or programs flash.
namespace swd {
enum : uint8_t { ACK_OK = 1, ACK_WAIT = 2, ACK_FAULT = 4, ACK_PARITY = 8 };

extern int halfPeriodUs;
extern uint8_t lastAck;

bool connect(uint32_t *idcode);   // line reset + JTAG-to-SWD + power-up debug domain
void release();                   // pins back to plain inputs
bool apIdr(uint32_t *idr);
bool memRead(uint32_t addr, uint32_t *out, int words);
bool memWrite32(uint32_t addr, uint32_t v);
bool readCtrlStat(uint32_t *v);
void clearErrors();
void resetAssert(bool low);       // nRST: true = pull low, false = release
}
