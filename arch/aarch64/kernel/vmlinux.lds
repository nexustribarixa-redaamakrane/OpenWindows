/* vmlinux.lds - AArch64 ("Arch64") kernel linker script.
 *
 * Linux-style per-ISA linker script (arch/arm64/kernel/vmlinux.lds.S analog).
 * QEMU `virt` loads at RAM base 0x40000000 for `-machine virt`.
 */
OUTPUT_FORMAT("elf64-littleaarch64")
OUTPUT_ARCH(aarch64)
ENTRY(_start)

PHDRS
{
    text PT_LOAD FLAGS(5);   /* R-X */
    data PT_LOAD FLAGS(6);   /* RW- */
}

SECTIONS
{
    . = 0x40000000;
    __image_start = .;

    .text.boot : {
        *(.text.boot)
    } :text

    .text.vectors : {
        . = ALIGN(0x800);
        *(.text.vectors)
    } :text

    .text : {
        *(.text .text.*)
    } :text

    . = ALIGN(8);
    .rodata : {
        *(.rodata .rodata.*)
    } :text

    . = ALIGN(8);
    __data_start = .;
    .data : {
        *(.data .data.*)
    } :data

    . = ALIGN(8);
    .bss : {
        __bss_start = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(8);
        __bss_end = .;
    } :data

    . = ALIGN(16);
    . += 0x40000;            /* 256 KiB boot stack (AArch64 bring-up: avoids kprintf/SCTE stack pressure) */
    __stack_top = .;

    __image_end = .;

    /DISCARD/ : { *(.comment .note .note.*) }
}
