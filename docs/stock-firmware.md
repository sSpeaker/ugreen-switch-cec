# Stock ZB32L003 firmware V2.0.0 (CM624_15604) - map

From the SWD dump (`firmware/stock/`) and its disassembly. Addresses in brackets are the evidence
in the dump. [G] = guess, everything else is confirmed in code.

## Pins (TSSOP20)

| pin | config | function |
|---|---|---|
| PD5 / PD6 | AF5, pull-up | UART1 TX / RX, 115200 8N1 (BRG 12 -> 115385 Bd) |
| PB4 / PB5 | output open-drain | bit-banged I2C SCL / SDA (only bus this MCU drives) |
| PC4 | input pull-up, IRQ both edges | IR receiver (NEC decoded inside the GPIOC ISR, busy-wait) |
| PA3 | input, no pull | front button, active low (30 ms scan, one event per press) |
| PA2 / PC3 / PC6 | output push-pull, active low | per-port line for input 1 / 2 / 3; all low ~1 s at boot [G: LEDs, or the "I1G 612" enables] |
| PD3 / PD2 | output push-pull | 2-bit select: in1 = PD3 0; in2 = PD3 1, PD2 0; in3 = PD3 1, PD2 1 [G: low-speed mux tree] |
| PA1 | open-drain | one 50 ms low pulse at init [G: IT6636 reset] |
| PC5 | output, held low | [G: static enable/strap] |
| PD4 | - | unused |
| PC7 / PD1 | - | SWDIO / SWCLK, never reconfigured |

No hardware I2C, timers, PWM or watchdog are used. Clock: HIRC 24 MHz, SysTick 1 ms.

## Switching (I2C device 0x58, 8-bit 0xB0) [0x1A2C]

Runs every main-loop pass while a switch is pending:
1. read reg 0x11 and 0x13 (ignored),
2. read reg 0x10; if it equals `2 - port` -> done, print `s_channel_change = 0，Switch Done.`,
3. else read reg 0xFD; only if it is 0: write reg 0x10 = `2 - port` (input 1 -> 2, input 2 -> 1, input 3 -> 0),
   then reg 0xFD = 0x04, print `Switch reg Done.`; repeat until reg 0x10 reads back.

There is no IT6636 init table: after the PA1 pulse the IT6636 runs on its own firmware.

## Other behaviour

- Port kept in flash byte 0xFC00 (0/1/2); erased + rewritten on every change and on every boot.
- IR: NEC address 0x80/0x7F; cmd 0x02/0x04/0x06 = input 1/2/3, 0x08 = next; everything else ignored.
- UART1 RX is armed (1-byte interrupt receive) but the bytes are never parsed: no command interface.
- No auto-switch / signal detect (regs 0x11/0x13 read but unused).

## Flash controller (FMC 0x40020400), for programming over SWD

- CR +0x00: OP[1:0] 1 = program, 2 = sector erase, 3 = chip erase; bit2 BUSY. BYPASS +0x0C, SLOCK0 +0x10, SLOCK1 +0x14.
- 512 B sectors; SLOCK bit n unlocks 1 KB (SLOCK0 below 0x8000, SLOCK1 above; 0xFC00 = SLOCK1 bit 31).
- Every CR/SLOCK write must be preceded by BYPASS = 0x5A5A, 0xA5A5 (one register write per pair).
- Erase: unlock sector, set OP=2, write 0x5555AAAA to an address in the sector, wait BUSY=0, lock, OP=0.
- Program: unlock, OP=1, store the data, wait BUSY=0, OP=0, lock.
