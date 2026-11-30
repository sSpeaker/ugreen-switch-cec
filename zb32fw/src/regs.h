// ZB32L003 registers used by this firmware (from the ZB32L003 user manual V1.02 and the stock firmware).
#pragma once
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))

// RCC 0x40020000. Protected registers: UNLOCK = 0x55AA6699 first, value carries 0x5A69 in the top half.
#define RCC_BASE      0x40020000u
#define RCC_HCLKDIV   REG(RCC_BASE + 0x00)
#define RCC_PCLKDIV   REG(RCC_BASE + 0x04)
#define RCC_HCLKEN    REG(RCC_BASE + 0x08)   // bit0..3 GPIOA..D, bit8 flash
#define RCC_PCLKEN    REG(RCC_BASE + 0x0C)   // bit1 UART1
#define RCC_SYSCLKCR  REG(RCC_BASE + 0x20)
#define RCC_SYSCLKSEL REG(RCC_BASE + 0x24)
#define RCC_HIRCCR    REG(RCC_BASE + 0x28)
#define RCC_UNLOCK    REG(RCC_BASE + 0x60)
#define HIRC_TRIM_24M (*(volatile uint16_t *)0x180000A0u)  // TSSOP20 factory trim for 24 MHz

// GPIO 0x40021000, ports A..D at +0x400 steps
#define GPIO_BASE(p)  (0x40021000u + 0x400u * (p))
enum { PA = 0, PB = 1, PC = 2, PD = 3 };
#define GPIO_DIRCR(p)   REG(GPIO_BASE(p) + 0x00)  // 1 = output
#define GPIO_OTYPER(p)  REG(GPIO_BASE(p) + 0x04)  // 1 = open drain
#define GPIO_ODR(p)     REG(GPIO_BASE(p) + 0x08)
#define GPIO_IDR(p)     REG(GPIO_BASE(p) + 0x0C)
#define GPIO_INTEN(p)   REG(GPIO_BASE(p) + 0x10)
#define GPIO_INTCLR(p)  REG(GPIO_BASE(p) + 0x1C)
#define GPIO_INTTYP(p)  REG(GPIO_BASE(p) + 0x20)  // 0 = edge
#define GPIO_INTANY(p)  REG(GPIO_BASE(p) + 0x28)  // 1 = both edges
#define GPIO_ODSET(p)   REG(GPIO_BASE(p) + 0x2C)
#define GPIO_ODCLR(p)   REG(GPIO_BASE(p) + 0x30)
#define GPIO_PUPDR(p)   REG(GPIO_BASE(p) + 0x3C)  // 2 bits per pin: 1 = up, 2 = down
#define GPIO_AFR(p)     REG(GPIO_BASE(p) + 0x48)  // 4 bits per pin

// UART1 0x40000400
#define UART1_BASE    0x40000400u
#define UART1_SCON    REG(UART1_BASE + 0x00)  // bit9 DBAUD, [7:6] mode, bit4 REN, bit0 RIEN
#define UART1_SBUF    REG(UART1_BASE + 0x04)
#define UART1_INTSR   REG(UART1_BASE + 0x10)  // bit0 RI, bit1 TI, bit2 FE
#define UART1_INTCLR  REG(UART1_BASE + 0x14)
#define UART1_BAUDCR  REG(UART1_BASE + 0x18)  // bit16 SELF_BRG, BRG[15:0]

// Flash controller 0x40020400: every register write needs BYPASS = 0x5A5A, 0xA5A5 first
#define FMC_BASE      0x40020400u
#define FMC_CR        REG(FMC_BASE + 0x00)    // OP[1:0]: 1 program, 2 sector erase; bit2 BUSY
#define FMC_BYPASS    REG(FMC_BASE + 0x0C)
#define FMC_SLOCK0    REG(FMC_BASE + 0x10)
#define FMC_SLOCK1    REG(FMC_BASE + 0x14)

// Cortex-M0+ core
#define SYST_CSR      REG(0xE000E010u)
#define SYST_RVR      REG(0xE000E014u)
#define SYST_CVR      REG(0xE000E018u)
#define NVIC_ISER     REG(0xE000E100u)
#define NVIC_IPR(n)   REG(0xE000E400u + 4 * ((n) / 4))
#define SCB_ICSR      REG(0xE000ED04u)
#define SCB_VTOR      REG(0xE000ED08u)
#define SCB_SHPR3     REG(0xE000ED20u)
#define SCB_AIRCR     REG(0xE000ED0Cu)

#define IRQ_GPIOC 2
#define IRQ_GPIOD 3
#define IRQ_UART1 7

static inline void irq_off(void) { __asm volatile("cpsid i" ::: "memory"); }
static inline void irq_on(void) { __asm volatile("cpsie i" ::: "memory"); }
