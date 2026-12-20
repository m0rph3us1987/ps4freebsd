# PS4 kernel facts (evidence from the dumps)

Everything in this document was read out of the artifacts in `/media/
m0rph3us1987/DATA_EXT4/ps4/DUMPS` or out of the handover sources in
`psfbsdk/modules/f0f-ps4-kexec/source`.  Nothing here is a guess; each item
names the file and the offset or symbol it comes from.

## 1. How the Orbis kernel was read

`DUMPS/kernel-1.76.elf` is an ELF64 `ET_EXEC` with a `PT_DYNAMIC` segment but
without section headers, so `nm`/`objdump` cannot use it directly.  The
dynamic symbol table can still be reached through the dynamic segment:

```
PT_DYNAMIC  file offset 0x8fbde0, size 0xd8
  DT_HASH     0xffffffff82200160   (nbucket, nchain)
  DT_SYMTAB   0xffffffff82215060   (Elf64_Sym, 24 bytes each)
  DT_STRTAB   0xffffffff82262880
  DT_STRSZ    0x3d03a
```

The first `PT_LOAD` maps file offset 0 to VA `0xffffffff82200000`, so a
virtual address is converted with `file_offset = va - 0xffffffff82200000`.
The dump yields 2543 dynamic symbols, among them `mi_startup`, `vm_init`,
`preload_metadata`, `kern_envp`, `elf_load`, `uart_bus_attach`,
`uart_getenv`, `uart_cpu_getdev`, `uart_ns8250_class`, `tc_init`,
`aeolia_rtc_init` and `hpet_get_map_addr`.

`DUMPS/FW1200/kernel-12.00.elf` is the same kind of image (stripped ELF64
FreeBSD `ET_EXEC`, interpreter `/DUMPY`) but carries no symbol table; it is
only useful for byte level comparisons.

## 2. The UART

### 2.1 Register layout

SCE's kernel drives the very same UART with the stock FreeBSD uart(4)
framework, but its `uart_bus_probe()` and `uart_cpu_getdev()` are patched
(the stock amd64 versions are much shorter).

`uart_cpu_getdev()` at `0xffffffff82619a70` (158 bytes) disassembles to:

```
  di->ops       = uart_getops(&uart_ns8250_class)   ; 0xffffffff832ab520
  di->bas.bst   = uart_bus_space_mem                ; 0xffffffff8325d880
  di->bas.bsh   = 0xfffffe00d0340000                ; interface 0
  di->bas.bsh   = 0xfffffe00d0341000                ; interface 1 (devtype 0x63)
  di->bas.chan  = 0
  di->bas.rclk  = 0            ; -> class default 1843200
  di->bas.regshft = 0
  di->baudrate  = 115200, databits 8, stopbits 1, parity none
```

`uart_cpu_getdev()` is called with `devtype == 0` from the generic console
probe (`0xffffffff82374b50`) and with `devtype == 0x63` from the debug port
setup (`0xffffffff8287fb40`), so the *console* is interface 0.

The patched `uart_bus_probe()` at `0xffffffff82371730` writes the same
constants into the softc:

```
  0xffffffff82371795:  movabs $0xfffffe00d0340000,%rax
  0xffffffff8237179f:  mov %rax,0x18(%r12)      ; sc_bas.bsh
  0xffffffff823717a4:  mov 0xffffffff8325d880,%rax
  0xffffffff823717ac:  mov %rax,0x10(%r12)      ; sc_bas.bst = memory space
```

The 16550 driver in that kernel accesses the registers with a shift of two.
From the driver code (`0xffffffff82372300` ff.):

```
  0xffffffff82372356:  movabs $0xfffffe00d0340014,%r12   ; LSR at +0x14
  0xffffffff8237236a:  testb $0x20,(%r12)                 ; byte read of LSR
  0xffffffff82372378:  movabs $0xfffffe00d0340000,%rax   ; DATA at +0x00
  0xffffffff82372382:  mov %r14d,(%rax)                  ; 32 bit write of DATA
```

So the register file is 32 bit wide with a four byte stride, and byte
accesses to the status registers are valid:

| offset | register                     |
|--------|------------------------------|
| 0x00   | data (receive / transmit)    |
| 0x04   | interrupt enable             |
| 0x08   | interrupt identification     |
| 0x0c   | line control                 |
| 0x10   | modem control                |
| 0x14   | line status                  |
| 0x18   | modem status                 |

This is exactly the layout the handover module assumes
(`psfbsdk/modules/f0f-ps4-kexec/source/uart.c`):

```c
#define UART_REG(size, intf, reg) \
        PHYS_TO_DMAP(size, AEOLIA_UART_BASE + (intf << 12) + (reg << 2))
```

with `AEOLIA_UART_BASE = 0xD0340000` and `BAIKAL_UART_BASE = 0xC890E000`.
The handover reads the data register as 8 bit and the control/status
registers as 32 bit, which is consistent with the dump.

Consequence for this tree: the FreeBSD 16550 driver has to be used with a
register shift of two (`uart_bus_probe(dev, 2, 0, 0, 0)`), see
`sys/dev/uart/uart_bus_ps4.c`.

### 2.2 Addresses and mapping

The handle that SCE's kernel uses is a direct map address:
`0xfffffe00d0340000` with the Orbis direct map based at `0xfffffe0000000000`,
i.e. the physical address is `0xD0340000`.

This tree uses a different direct map: `PHYS_TO_DMAP(x) = x | DMAP_MIN_ADDRESS`
with `DMAP_MIN_ADDRESS = 0xFF0000000000` (`sys/amd64/include/vmparam.h`), so
the same physical address is mapped at `0xFF000D034000`.  The direct map is
at least 4 GiB large (`sys/amd64/amd64/pmap.c`, `dmaplimit` is clamped to
`1 << 32`), so both the AEOLIA (`0xD0340000`) and the BAIKAL (`0xC890E000`)
register windows are always inside it.

### 2.3 Interrupts

The handover resets the interrupt state before handing over:

```
linux_boot.c:  *(u32*)PA_TO_DM(0xfee00410) = 0x10000;   ; mask LAPIC entries
               for (i = 0x480; i < 0x500; i += 0x10)
                       *(u32*)PA_TO_DM(0xfee00000+i) = 0xffffffff;  ; IOAPIC
```

and SCE's kernel does not use the UART interrupt either (its `uart_bus_probe`
does not allocate any resource at all).  The port is therefore polled, which
is also what the handover module does.

## 3. Clocks

### 3.1 What SCE's kernel uses

* No PIT: the string `i8254` does not occur anywhere in the 1.76 kernel image,
  so the FreeBSD `attimer`/i8254 timecounter is not part of that kernel.
* HPET: the strings `hpet` and `HPET` do occur, and `hpet_get_map_addr()`
  (`0xffffffff822f9770`) walks the ACPI namespace for the HPET device.  The
  handover stops the HPET counters before jumping
  (`linux_boot.c`: `*(u64*)0xd0382010 = 0` and the timer control registers),
  which is the AEOLIA HPET at `0xD0382000`.
* RTC: `aeolia_rtc_init()` (`0xffffffff82306790`) accesses the RTC through
  the I/O ports `0xa0` and `0xa4` (`out`/`in`), not through the PC CMOS ports
  `0x70`/`0x71`.
* TSC: the strings `TSC` are present and the kernel uses the FreeBSD
  timecounter framework (`tc_init` at `0xffffffff82442d20`).

### 3.2 What this tree does

`sys/x86/x86/tsc.c` is in the `standard` file list for amd64, so the TSC
timecounter is always available; its quality is 1000 when the SMP TSC
synchronization test passes (`test_tsc()`, `tsc.c:455`) and the test can be
forced with `kern.timecounter.smp_tsc=1`.

The clock *event* timer is the local APIC timer: `lapic_init()` registers an
event timer named `LAPIC` with quality 600
(`sys/x86/x86/local_apic.c:256-274`).  It is initialized from the ACPI MADT
(`sys/x86/acpica/madt.c:132`), which is why the PS4 configuration keeps the
ACPI bus.

Without an event timer the kernel panics with `"No usable event timer
found!"` (`sys/kern/kern_clocksource.c:650`).

The HPET driver is part of the ACPI bus and therefore compiled in, but its
event timer and timecounter have a lower quality than the LAPIC timer and the
TSC, so it is not selected; the handover's HPET stop is not fatal.

## 4. Handover artefacts the loader can reuse

From `psfbsdk/modules/f0f-ps4-kexec/source/linux_boot.c`:

* Page tables: PML4 entry 0 points at a PDP with four 1 GiB identity pages
  (0 - 4 GiB) and PML4 entry `DM_PML4_BASE` (the Orbis DMAP slot at
  `0xffffff8000000000`) points at the same PDP.  **The FreeBSD kernel is
  linked at `0xffffffff80000000`, which is not mapped at all** - the loader
  has to add that mapping.
* MTRRs: 0-2 GiB write back, 4-8 GiB write back, 8-10 GiB write back, VRAM
  uncacheable, default uncacheable.  The UART at `0xD0340000` therefore sits
  in the uncacheable default range.
* The image is copied to `0x6000000` and entered through a Linux style thunk
  (`linux_thunk.s`, `rdi`=image, `rsi`=bootargs, `rdx`=new_cr3, `rcx`=gdt_ptr).
* The ACPI tables are rebuilt (`fix_acpi_tables()`), including a new IVRS
  table for the SoC IOMMU at `0xfc000000`.

## 5. Open questions for the loader task

* The real memory map of FW 12.00 has to be derived; the hard coded map in
  `linux_boot.c` is from FW 1.01 and does not match the 8 GiB / 16 GiB
  machines.
* Whether the ACPI tables that the handover produces still enumerate the
  local APICs (MADT) and the HPET.
* Whether the UART is interrupt capable through SCE's fabric; the kernel
  does not use it either way.
