/* ZB32L003F8: 64 KB flash at 0, 4 KB SRAM. 0xFA00 = CEC config sector, 0xFC00 = saved port; both stay out of the image. */
MEMORY
{
  FLASH (rx)  : ORIGIN = 0x00000000, LENGTH = 0xFA00
  RAM   (rwx) : ORIGIN = 0x20000000, LENGTH = 4K
}
ENTRY(Reset_Handler)
_estack = ORIGIN(RAM) + LENGTH(RAM);

SECTIONS
{
  .text :
  {
    KEEP(*(.vectors))
    *(.text*)
    *(.rodata*)
    . = ALIGN(4);
  } > FLASH
  _sidata = LOADADDR(.data);
  .data :
  {
    _sdata = .;
    *(.data*)
    . = ALIGN(4);
    _edata = .;
  } > RAM AT > FLASH
  .bss (NOLOAD) :
  {
    _sbss = .;
    *(.bss*)
    *(COMMON)
    . = ALIGN(4);
    _ebss = .;
  } > RAM
}
