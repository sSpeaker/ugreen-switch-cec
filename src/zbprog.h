#pragma once
#include <Arduino.h>

// Program the ZB32L003 flash over SWD: erase + program only the 512 B sectors of [addr, addr+len) that differ
// from img (img holds the whole 64 KB address space), verify each one. The core is left halted when ok;
// pulse its reset afterwards. Progress and errors go to log.
bool zbFlash(const uint8_t *img, uint32_t addr, uint32_t len, Print &log);
void zbReset();
