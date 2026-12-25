ENTRY(_start)
SECTIONS
{
    . = 0x40200000;
    .text : { *(.text.start) *(.text*) *(.rodata*) }
    . = ALIGN(4096);
    .data : { *(.data*) }
    .bss : { *(.bss*) *(COMMON) }
}
