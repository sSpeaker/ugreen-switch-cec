# Wiring

Board: UGREEN CM624 (3 in / 1 out HDMI 2.1 switch), ITE IT6636FN + Zbit ZB32L003F8 (TSSOP20) host MCU.
Added: an ESP32-C3 SuperMini, plus wires.

## 1. Shared CEC bus

Stock, each HDMI connector's CEC line (pin 13) goes through its own switch chip ("I1G 612") and only the active
input is joined to the output. That isolates the inactive sources: they cannot hear the TV and the TV cannot see them.

Mod: **tie pin 13 of all four connectors together** (input 1, input 2, input 3, output). The connectors are SMD with
all 19 pads in one row; pin 13 is the 7th pad counted from the pin-19 end (pin 19 = HPD at the end, 18 = +5 V,
17 = GND, then 16, 15, 14, 13). Each of pins 13, 14, 15, 16, 19 has a small ESD diode marked "5F"; its signal side is
a convenient solder point, but solder directly on pad 13 if in doubt (a joint on the "5F" part once misbehaved after
flux cleaning).

Two MCUs sit on that bus:

| bus tap | to |
|---|---|
| ZB32L003 **PD4** (TSSOP20 pin 1, next to the pin-1 dot; pins 2 and 3 next to it are the UART) | CEC logic |
| ESP32-C3 **GPIO3** | CEC logger / raw sender |

No pull-up needed: the TV and every source have their own. Both MCUs use only open-drain output on it.

Caveat: an unpowered MCU clamps the bus through its pin protection diodes. If the switch can lose power while the TV
and soundbar keep running, isolate each tap with a BSS138 (classic I2C level-shifter cell: drain to the bus, source to
the MCU pin with 10 kOhm to the MCU's 3.3 V, gate to the MCU's 3.3 V).

## 2. ESP32-C3 SuperMini

| ESP GPIO | to | note |
|---|---|---|
| 3 | shared CEC bus | |
| 7 | IR receiver OUT (3-pin receiver: OUT / GND / VCC; OUT is the leg with a "5F" diode, VCC the one with a ceramic cap) | 3.3 V on this board |
| 0 | ZB32 SWD **DIO** pad (PC7) | |
| 1 | ZB32 SWD **DCLK** pad (PD1) | |
| 10 | ZB32 **RST** pad | ESP only ever pulls it low |
| 20 | ZB32 UART **TX** pad (PD5) | |
| 21 | ZB32 UART **RX** pad (PD6) | direct, no resistor (the ESP ROM prints a few boot lines into it; harmless) |
| GND | switch GND | |
| 5V | switch 5 V for a permanent install | while developing on USB leave it open: the SuperMini has no diode between USB and 5V |
| 2, 4, 5, 6, 8, 9 | not connected | 2 / 8 / 9 are boot strapping pins |

All pads above are 3.3 V logic. The UART, SWD, RST, I2C pads are labelled on the board.

## 3. ZB32L003 pin map (stock firmware, kept by zb32fw)

| pin | function |
|---|---|
| PD5 / PD6 | UART1 TX / RX, 115200 8N1 |
| PB4 / PB5 | bit-banged I2C SCL / SDA to the IT6636 (7-bit address 0x58) |
| PC4 | IR receiver |
| PA3 | front button (active low) |
| PA2 / PC3 / PC6 | port LEDs 1 / 2 / 3 (active low) |
| PD3 / PD2 | low-speed line select (input 1: PD3 = 0; input 2: PD3 = 1, PD2 = 0; input 3: PD3 = 1, PD2 = 1) |
| PA1 | IT6636 reset (50 ms low pulse at boot) |
| PC5 | held low |
| PD4 | free in stock; CEC in zb32fw |
| PC7 / PD1 | SWDIO / SWCLK |

Details of the stock firmware: [stock-firmware.md](stock-firmware.md).
