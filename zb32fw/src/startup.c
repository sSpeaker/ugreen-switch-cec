// Vector table and reset handler for the ZB32L003.
#include <stdint.h>

extern uint32_t _estack, _sidata, _sdata, _edata, _sbss, _ebss;
int main(void);
void SysTick_Handler(void);
void GPIOC_IRQHandler(void);
void GPIOD_IRQHandler(void);
void UART1_IRQHandler(void);

void Reset_Handler(void) {
  for (uint32_t *s = &_sidata, *d = &_sdata; d < &_edata;) *d++ = *s++;
  for (uint32_t *d = &_sbss; d < &_ebss;) *d++ = 0;
  main();
  for (;;) {}
}

static void Default_Handler(void) { for (;;) {} }

__attribute__((section(".vectors"), used)) static void (*const vectors[48])(void) = {
    (void (*)(void))(&_estack),
    Reset_Handler,
    Default_Handler,  // NMI
    Default_Handler,  // HardFault
    0, 0, 0, 0, 0, 0, 0,
    Default_Handler,  // SVCall
    0, 0,
    Default_Handler,  // PendSV
    SysTick_Handler,
    Default_Handler, Default_Handler,  // IRQ0 GPIOA, IRQ1 GPIOB
    GPIOC_IRQHandler,                  // IRQ2
    GPIOD_IRQHandler,                  // IRQ3
    Default_Handler, Default_Handler, Default_Handler,  // IRQ4..6
    UART1_IRQHandler,                  // IRQ7
    Default_Handler, Default_Handler, Default_Handler, Default_Handler,  // IRQ8..31
    Default_Handler, Default_Handler, Default_Handler, Default_Handler,
    Default_Handler, Default_Handler, Default_Handler, Default_Handler,
    Default_Handler, Default_Handler, Default_Handler, Default_Handler,
    Default_Handler, Default_Handler, Default_Handler, Default_Handler,
    Default_Handler, Default_Handler, Default_Handler, Default_Handler,
};
