# arch/aarch64/mm

AArch64 memory management (MMU, `TTBR0_EL1`/`TTBR1_EL1`, `MAIR_EL1`, `TCR_EL1`,
4 KiB granule paging, `tlbi`) is **not yet ported**.  The minimal Arch64 slice
runs with the MMU off and a single flat address space, matching the early
x86-64 boot path before paging is enabled.

This directory mirrors Linux `arch/arm64/mm/`.  When MMU support lands it will
contain `mmu.c`, page-table setup, and `proc.S`, and the shared `core/memory.c`
x86-64 paging paths (`mov cr3`, `invlpg`, CR2 page-fault address) will move
behind per-ISA hooks.  See `../README.md`.
