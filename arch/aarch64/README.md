# OpenWindows Arch64 port (`arch/aarch64`)

This directory is the **AArch64 ("Arch64", ARM 64-bit)** port of the OpenWindows
kernel, laid out the way Linux organises multi-ISA code
(`arch/<isa>/` per instruction set + shared top-level code; per-ISA headers in
`include/asm/`; a per-ISA `Makefile`; per-ISA `boot/`, `kernel/`, `mm/`).

## Interpretation of "Arch64"

We read **Arch64** as **AArch64** — the 64-bit ARM architecture (`arm64` in
Linux naming).  The common header `inc/ow_arch.h` already reserves
`OW_ARCH_AARCH64` (`OW_ARCH == 2`) for this target and `OW_ARCH_NOVA64` for a
separate, still-unimplemented architecture; nothing here touches Nova64.  The
build selects the ISA with `OW_ARCH`, mirroring Linux `ARCH=`.

## What works today (verified on this checkout)

Building requires a clang with the AArch64 backend + `ld.lld`
(or a GNU `aarch64-linux-gnu-` cross toolchain):

```sh
make -C arch/aarch64                 # -> build-arch64/openwinkrnl-aarch64.elf
```

Boot-test under QEMU (aarch64 `virt`, PL011 serial), producing a self-test
report and powering off via PSCI:

```sh
qemu-system-aarch64 -machine virt -cpu cortex-a53 -nographic -no-reboot \
    -kernel build-arch64/openwinkrnl-aarch64.elf
```

What the verified slice does on real AArch64 instructions:

- AArch64 reset stub (`boot/boot_aarch64.S`): mask PSTATE.DAIF, set SP, clear
  `.bss`, tail-call `ow_arch64_main`.
- AArch64 exception vector table (`boot/vectors_aarch64.S`, `VBAR_EL1`,
  16 x 0x80 entries) with a reporter trap handler (`ESR_EL1/FAR_EL1/ELR_EL1`).
- PL011 UART console (`kernel/ow_uart_aarch64.c`, MMIO; QEMU virt base
  `0x09000000`, `OW_AARCH64_UART_BASE` overridable) + `OwHalUartWriteChar`.
- **AArch64 interrupt backend** (`kernel/ow_irq_backend_aarch64.c`) behind the
  common `OW_IRQ_ARCH_BACKEND` interface (`inc/ow_arch.h`):
  `OwIrqBackendAarch64SetIrql/GetIrql/LockIrq/UnlockIrq`.  Logical IRQL
  (`IRQL_MINIMUM..IRQL_MAXIMUM`) maps to a per-CPU shadow bitmap exactly as the
  x86-64 backend; `LockIrq`/`UnlockIrq` is a real **PSTATE.DAIF.I** critical
  section (`mrs daif`, `msr daifset,#2`, `msr daif`, `#2` = IRQ).  It shares
  nothing x86-specific; set/get are pure C.
- The **shared, architecture-neutral** engines `irql/ow_irql.c` +
  `kirql/ow_kirql.c`, `arch/ow_arch.c`, `arch/ow_irq_backend_stub.c`,
  `lib/kprintf.c` build and run unchanged on AArch64; the backend registry
  selects `OW_ARCH_AARCH64`.
- Multi-ISA `inc/ow_io.h`: on `__aarch64__`, `ow_cli/ow_sti/ow_irq_save/
  ow_irq_restore` map to **DAIF**; `ow_hlt_loop` uses `wfi`; port I/O
  (`ow_inb/ow_outb/ow_inw/ow_outw`) are explicit no-ops (AArch64 has no port
  I/O - drivers must use MMIO); `ow_poweroff` halts.
- Per-ISA header `include/asm/ow_irqflags.h`.
- PSCI `SYSTEM_OFF` (`hvc #0`, fn `0x84000008`) on exit.

The self-test prints `OW_ARCH64_READY` and N passed/failed checks.

## Same API, per-ISA implementation (the Linux multi-ISA rule)

`inc/ow_arch.h` and `inc/ow_io.h` are **common**; each ISA keeps its own
backend under `arch/<isa>/` and its own instruction helpers under
`arch/<isa>/include/asm/`.  `OW_ARCH` picks the active backend.  The x86-64
backend remains `arch/ow_irq_backend_x86_64.c`; **nothing x86-64 was removed or
weakened**, and the existing host test suite still passes.



## "Port everything" status - what is now true vs not

**Newly true this change:**

- **All shared, architecture-neutral kernel C compiles for AArch64.**  A scan
  compiling every `.c` under core/ hal/ ps/ syscall/ kapi/ sync/ dpc/
  usermode/ kdb/ vfs/ net/ shell/ rc/ cis/ kirql/ irql/ lib/ diag/ sentinel/
  kapa/ sanitizer/ storage/ bancode/ arch/ with
  `clang --target=aarch64-none-elf -mgeneral-regs-only -mstrict-align
  -DOW_ARCH=OW_ARCH_AARCH64` reports **0 failures** (81 files;
  `lib/ow_superunicode.c` needs the build-generated `ow_terminal_font.h`,
  same as x86-64).  This is COMPILATION, not a booted full kernel.
- **Per-ISA MMU hooks `inc/ow_mmu.h`** (Linux `asm/pgtable.h` style):
  every x86-64 raw `movq %%cr3`, `movq %0,%%cr3`, `invlpg`,
  `movq %%cr2` is routed through `ow_mmu_read_root / ow_mmu_write_root /
  ow_mmu_invalidate / ow_mmu_pf_addr`.  x86-64 emits identical instructions
  as before (verified: 1979-test hosttest + CMake kernel + OWX still green).
  On AArch64 these map to `TTBR0_EL1`, `tlbi vaae1is`/`tlbi vmalle1is`
  + `dsb sy;isb`, `FAR_EL1` - again, compile-only; no AArch64 MMU setup
  (MAIR/TCR/page-table format) is performed.
- **x86-only HAL/idt/switch asm guarded or paired per-ISA:**
  `lgdt/ltr` (no GDT/TR on AArch64), `lidt`->VBAR_EL1,
  `rdmsr/wrmsr EFER` (no EFER; NX is per-PTE PXN/UXN),
  `rdtsc`->`CNTPCT_EL0`, `cli;hlt`/`sti;hlt`->`DAIF`+`wfi`.
  Per-ISA scaffolds `arch/aarch64/hal/interrupts_aarch64.S`
  (`OwIsr0..32,OwIsr128`, `ow_generic_isr_entry`, `eret`) and
  `arch/aarch64/ps/switch_aarch64.S` (`ow_ps_capture_frame`/
  `ow_ps_resume_thread`/`ow_ps_switch`/`ow_ps_cold_thread_entry`,
  AAPCS64) are provided; both assemble.  x86-64 `hal/interrupts.S`,
  `ps/switch.S` unchanged.
## NOT yet ported (honest scope)

This is a real, bootable **slice**, not a full AArch64 kernel.  Not done:

- Paging/MMU (`mm/` empty; runs with MMU off; `core/memory.c`'s `mov cr3` /
  `invlpg` / CR2 paths are still x86-64 and are not built here).
- GIC (generic interrupt controller) / interrupt delivery; `hal/interrupts.S`
  (x86 IDT/PIC) is not ported.  DAIF masking is honoured, but no IRQ handler
  is wired.  `ow_poweroff` uses PSCI, not port I/O.
- Context switching (`ps/switch.S` x86-64), syscalls, OWX loading, scheduler,
  PE/OWX output; `core/main.c` full boot is still x86-64.  The Arch64 edition
  has its own entry (`kernel/ow_arch64_main.c`), it does not reuse `OwKernelMain`.
- MMIO drivers; port I/O is a no-op.  No SMP; per-CPU slots are sized
  (`OW_ARCH_MAX_CPUS`) but only CPU 0 is populated.
- Big-endian; requires EL1 (QEMU virt `-kernel`); EL2/EL3 drop is a TODO;
  no hardware testing beyond QEMU `virt`.  No device tree parsing.

Claims above are limited to what actually compiles and runs; nothing here
asserts physical-hardware support.
