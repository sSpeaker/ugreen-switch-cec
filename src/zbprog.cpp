// ZB32L003 flash programming over SWD (FMC sequence from the stock firmware, see docs/stock-firmware.md).
#include "zbprog.h"
#include "swd.h"

static const uint32_t FMC = 0x40020400, ZB_FLASH = 0x10000, ZB_SECTOR = 512;

static bool fmcReg(uint32_t off, uint32_t v) {  // every FMC register write needs the 5A5A/A5A5 bypass pair
  return swd::memWrite32(FMC + 0x0C, 0x5A5A) && swd::memWrite32(FMC + 0x0C, 0xA5A5) && swd::memWrite32(FMC + off, v);
}
static bool fmcIdle() {
  uint32_t cr;
  for (int i = 0; i < 5000; i++) {
    if (!swd::memRead(FMC, &cr, 1)) return false;
    if (!(cr & 4)) return true;
    delayMicroseconds(100);
  }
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

void zbReset() {
  swd::release();
  swd::resetAssert(true);
  delay(20);
  swd::resetAssert(false);
}

bool zbFlash(const uint8_t *img, uint32_t addr, uint32_t len, Print &log) {
  if ((addr % ZB_SECTOR) || !len || addr + len > ZB_FLASH) { log.println("flash: bad range"); return false; }
  uint32_t id = 0;
  if (!swd::connect(&id)) { log.printf("flash: SWD connect failed (ack %u)\n", swd::lastAck); return false; }
  uint32_t dh = 0;
  // halt, park the PC in RAM (the FMC refuses to erase the sector the PC is in)
  if (!swd::memWrite32(0xE000EDF0, 0xA05F0003) || !swd::memRead(0xE000EDF0, &dh, 1) || !((dh >> 17) & 1)) {
    log.println("flash: cannot halt the core"); swd::release(); return false;
  }
  if (!swd::memWrite32(0x20000F00, 0xE7FEE7FE) || !coreRegWrite(15, 0x20000F00) || !fmcIdle() ||
      !fmcReg(0x10, 0xFFFFFFFF) || !fmcReg(0x14, 0xFFFFFFFF)) {
    log.println("flash: unlock failed"); swd::release(); return false;
  }
  int written = 0, same = 0;
  bool ok = true;
  static uint32_t cur[ZB_SECTOR / 4];
  for (uint32_t sa = addr; sa < addr + len && ok; sa += ZB_SECTOR) {
    const uint32_t *want = (const uint32_t *)(img + sa);
    if (!swd::memRead(sa, cur, ZB_SECTOR / 4)) { log.println("flash: read failed"); ok = false; break; }
    if (!memcmp(cur, want, ZB_SECTOR)) { same++; continue; }
    if (!fmcOp(2) || !swd::memWrite32(sa, 0x5555AAAA) || !fmcIdle()) { log.printf("flash: erase 0x%05lX failed\n", (unsigned long)sa); ok = false; break; }
    for (int w = 0; w < (int)(ZB_SECTOR / 4) && ok; w++) {
      if (want[w] == 0xFFFFFFFF) continue;
      if (!fmcOp(1) || !swd::memWrite32(sa + w * 4, want[w]) || !fmcIdle()) {
        log.printf("flash: program 0x%05lX failed\n", (unsigned long)(sa + w * 4)); ok = false;
      }
    }
    if (!ok) break;
    fmcOp(0);
    if (!swd::memRead(sa, cur, ZB_SECTOR / 4) || memcmp(cur, want, ZB_SECTOR)) {
      log.printf("flash: verify 0x%05lX failed\n", (unsigned long)sa); ok = false; break;
    }
    written++;
  }
  fmcOp(0); fmcReg(0x10, 0); fmcReg(0x14, 0);
  log.printf("flash: %s, %d sectors written, %d unchanged\n", ok ? "done" : "FAILED", written, same);
  swd::release();
  return ok;
}
