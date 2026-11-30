#pragma once
// ESP32-C3 SuperMini pin map inside the UGREEN CM624 (see README.md).
// GPIO2/8/9 (ESP strapping pins) stay unconnected. Port LEDs are not used: the port is known from the
// switch UART log, the IR codes and the CEC in1 level.
enum : uint8_t {
  P_SWDIO = 0,   // ZB32 DIO
  P_SWCLK = 1,   // ZB32 DCLK
  P_CEC0  = 3,   // CEC, output connector (TV side)
  P_CEC1  = 4,   // CEC, input 1 connector, pin 13
  P_CEC2  = 5,   // CEC, input 2
  P_CEC3  = 6,   // CEC, input 3
  P_IR    = 7,   // IR receiver OUT (active low)
  P_NRST  = 10,  // ZB32 RST (ESP only ever pulls it low)
  P_URX   = 20,  // <- switch UART TX
  P_UTX   = 21,  // -> switch UART RX (1k series; ESP ROM prints here at ESP boot)
};
