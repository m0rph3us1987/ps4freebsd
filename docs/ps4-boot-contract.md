# PS4 boot contract (FreeBSD 9.3 amd64)

This document describes what a loader has to hand to the FreeBSD kernel that
is built from this tree (`sys/amd64/conf/PS4`).  Everything in here is derived
from the tree itself; the file and line references are to this source tree
unless stated otherwise.

The tree is FreeBSD stable/9 (9.3).  It is *not* the old `sys/i386` layout:
the amd64 port uses the modern `sys/x86` split and the kernel entry contract
is the *preload metadata* mechanism, not `struct bootinfo` (which only exists
for i386/ia64/mips).

## 1. Artifacts

`./build_kernel.sh` (with `KERNCONF=PS4`) produces, in the object directory:

| file            | contents                                              |
|-----------------|-------------------------------------------------------|
| `kernel`        | linked kernel with the symbol table                   |
| `kernel.debug`  | linked kernel with debug information                  |
| `kernel.symbols`| separate debug information for `kernel.debug`          |
| `kernel.image`  | fully stripped image (this is what goes to the device) |
| `kernel.manifest`| entry point, load address, sizes and SHA-256 digests  |

The manifest is the authoritative description of a build; the loader should
verify `image_sha256` before using the image.

Current build (PS4, AEOLIA):

```
entry:          0xffffffff80757470      (== btext)
load_vaddr:     0xffffffff80700000      (first PT_LOAD)
image_size:     6483800
```

The image is **not** at `KERNBASE + 0x1000`: the console does not map the
whole low memory (the direct map of the kernel has a hole at
`[0x680000, 0x700000)` and the kernel map stops at 1 MiB), so the loader
could neither write the image nor zero its `.bss` there.  `kernphys` is
therefore `0x700000` (`hostbuild/ldscript.gnu`, `sys/conf/ldscript.amd64`),
right after the hole, and the loader has to agree with it
(`FBSD_KERNPHYS` in the loader).

## 2. Image layout

The kernel is an ELF64 `ET_EXEC` linked at `KERNBASE` (`sys/amd64/include/
vmparam.h`, `KERNBASE = 0xffffffff80000000`).  It needs no relocation: all
relocations are resolved by the linker, so the loader only has to place the
file image at the addresses the program headers name.

Program headers of `kernel.image` (from `readelf -l`):

```
LOAD  off 0x000000  vaddr 0xffffffff80700000  filesz 0x5eaff8  memsz 0x5eaff8  R E
LOAD  off 0x05eb000  vaddr 0xffffffff807ec000  filesz 0x43910   memsz 0x109e58  RW
```

* The first segment starts at `KERNBASE + kernphys` (the linker script puts
  `. = kernbase + kernphys + SIZEOF_HEADERS`, `sys/conf/ldscript.amd64`), so
  the ELF header itself is part of the image.
* The second segment contains `.data` and `.bss`; `memsz > filesz`, so the
  loader must zero the difference (`0x109e58 - 0x43910` bytes).
* **The entry point is `btext` = 0xffffffff80757470**, not
  `KERNBASE + kernphys`.  `btext` is the start of `.text`
  (`sys/amd64/amd64/locore.S:52`); the ELF header and the relocation
  sections in front of it are the first ~350 KiB of the first segment.
  The loader must jump to the ELF entry point from the manifest.

## 3. Register and stack state at entry

`sys/amd64/amd64/locore.S:52-81` documents and implements the entry contract.
When the kernel is entered, the 64-bit stack must look like this:

```
0(%rsp)   32 bit  return address (unused by the kernel)
4(%rsp)   32 bit  modulep   - offset of the preload metadata from KERNBASE
8(%rsp)   32 bit  kernend   - physical address of the end of the kernel image
```

The kernel copies the two values into registers (`locore.S:71-73`) and passes
them to `hammer_time(modulep, physfree)`:

* `modulep` is an *offset*: `preload_metadata = modulep + KERNBASE`
  (`sys/amd64/amd64/machdep.c:1699`).  The metadata therefore has to live
  inside the region the loader maps at `KERNBASE` (the natural place is
  directly behind the kernel image).
* the second value is used as `thread0.td_kstack = physfree + KERNBASE`
  (`machdep.c`, `hammer_time()`), i.e. it is the physical address where the
  kernel may put the initial thread's kernel stack.  It has to point at free
  physical memory.

The kernel then switches to its own stack (`bootstack`, `locore.S:76`) and
builds its own GDT and page tables; the loader only has to provide a valid
long-mode environment for the first instructions.

## 4. Preload metadata

The kernel consumes the metadata through `preload_search_by_type()` and
`preload_search_info()` (`sys/kern/subr_module.c:76` and `:156`).

### 4.1 Record format

The metadata is a flat array of fields:

```
uint32_t type;       /* MODINFO_* or MODINFO_METADATA | MODINFOMD_* */
uint32_t len;        /* length of the payload in bytes */
char     data[len];  /* payload, padded so that the next field is 8 byte aligned */
```

The next field starts at `roundup(8 + len, sizeof(u_long))` from the current
one; the list is terminated by a field with `type == 0 && len == 0`
(`sys/kern/subr_module.c:102`, `:190`).

A *module* is a run of fields that starts with a `MODINFO_NAME` field;
`preload_search_by_type("elf kernel")` returns the module whose
`MODINFO_TYPE` field matches (`subr_module.c:97`).  `machdep.c:1701-1703`
looks for `"elf kernel"` first and falls back to `"elf64 kernel"`.

### 4.2 Fields the kernel needs

| field                                             | value                              |
|---------------------------------------------------|------------------------------------|
| `MODINFO_NAME` (0x0001)                           | module name, e.g. `"kernel"`        |
| `MODINFO_TYPE` (0x0002)                           | `"elf kernel"` or `"elf64 kernel"`  |
| `MODINFO_ADDR` (0x0003)                           | image offset from `KERNBASE`; the kernel relocates it (`sys/kern/subr_module.c:275`) |
| `MODINFO_METADATA\|MODINFOMD_HOWTO` (0x8007)      | `int boothowto`                    |
| `MODINFO_METADATA\|MODINFOMD_ENVP` (0x8006)       | offset of the environment block from `KERNBASE` |
| `MODINFO_METADATA\|MODINFOMD_SMAP` (0x9001)       | the BIOS style memory map          |
| `MODINFO_METADATA\|MODINFOMD_SSYM/ESYM` (0x8003/4) | optional, DDB symbol range; the kernel relocates both |

The identifiers are in `sys/sys/linker.h:193-214`; `MODINFOMD_SMAP` is
machine specific and lives in `sys/amd64/include/metadata.h`.

### 4.3 Memory map (MODINFOMD_SMAP)

The kernel requires the map; without it it panics with
`"No BIOS smap info from loader!"` (`machdep.c`, `getmemsize()`).  The payload
is an array of

```c
struct bios_smap {
        u_int64_t base;
        u_int64_t length;
        u_int32_t type;
} __packed;                                     /* sys/amd64/include/pc/bios.h */
```

20 bytes per entry; the field length is the size of the array (the kernel
reads the size from the four bytes in front of the payload, which is the
field's `len`).  The types are `SMAP_TYPE_MEMORY` (1), `SMAP_TYPE_RESERVED`
(2), `SMAP_TYPE_ACPI_RECLAIM` (3), `SMAP_TYPE_ACPI_NVS` (4).

The map is what the kernel uses to compute `physmem`/`Maxmem` and to size the
direct map (`sys/amd64/amd64/pmap.c`), so it has to describe the *real* PS4
memory layout of the firmware in use.  The hard coded e820 map in
`psfbsdk/modules/f0f-ps4-kexec/source/linux_boot.c` is for FW 1.01 and must
not be reused as is.

### 4.4 Kernel environment (MODINFOMD_ENVP)

`kern_envp = MD_FETCH(kmdp, MODINFOMD_ENVP, char *) + KERNBASE`
(`machdep.c:1705`), so the value is again an offset from `KERNBASE`.  The
block is a sequence of NUL terminated `name=value` strings, terminated by an
extra NUL (`sys/kern/kern_environment.c:572`).  The kernel parses it after the
memory manager is up (`init_dynamic_kenv()`, `kern_environment.c:225`) and
uses it for the `TUNABLE_*` lookups.

Strings that matter for the PS4:

| variable                     | effect                                                        |
|------------------------------|---------------------------------------------------------------|
| `kern.timecounter.smp_tsc=1` | force the TSC timecounter even if the SMP TSC test fails (`sys/x86/x86/tsc.c:455`) |
| `hw.physmem=<bytes>`         | override the memory size the kernel derives from the map      |
| `vfs.rootdev=...`            | root device (only relevant once a mass storage driver exists)  |

The console is *not* selected through the environment: the PS4 UART driver
publishes itself as the console when it attaches (`sys/dev/uart/uart_bus_ps4.c`).
`hw.uart.console=mm:...` must **not** be used on amd64: the x86
`bus_space_map()` is the identity function (`sys/x86/include/bus.h`), so the
handle would be a physical address used as a virtual address.

## 5. What the handover provides and what the loader has to add

The existing handover (`psfbsdk/modules/f0f-ps4-kexec`) does the following
before it hands control over:

* resets the GPU, stops the HPET counters and masks the interrupt
  controllers (`linux_boot.c`);
* sets up the MTRRs, the VRAM frame buffer and the "fixed" ACPI tables;
* builds page tables that map the low 4 GiB identity and the Orbis DMAP slot;
* copies the image to `0x6000000` and jumps to it through a Linux style
  thunk (`linux_thunk.s`).

For the FreeBSD kernel the handover has to be replaced by a loader that
does the following, in this order:

1. **Map the kernel image at `KERNBASE`.**  The image is at the physical
   address `kernphys` (0x700000), not at 0x1000: see the note in section 1.  The handover's page tables do not
   map `KERNBASE` at all - this is the single biggest gap.  Both `PT_LOAD`
   segments have to be present in the page tables, and the `.bss` part of the
   second segment has to be zeroed.
2. **Build the preload metadata** of section 4 in memory that is covered by
   the `KERNBASE` mapping, and pass its offset in `4(%rsp)`.
3. **Derive the memory map** of section 4.3 from the firmware in use and pass
   it as `MODINFOMD_SMAP`.
4. **Build the environment block** of section 4.4 and pass its offset in
   `MODINFOMD_ENVP`.
5. **Set up the stack** (`0(%rsp)` return address, `4(%rsp)` modulep,
   `8(%rsp)` kernend) and **jump to the ELF entry point** (`btext`).

Everything else - GDT, page tables for the direct map, MTRRs, ACPI tables -
can be taken over from the handover as it is; the kernel rebuilds its own GDT
and page tables during `hammer_time()` and `vm_init()`.

## 6. Kernel side expectations (what the loader can check)

* The kernel expects long mode with a 64-bit stack and the `KERNBASE`
  mapping; the GDT of the handover is only used for the first few
  instructions.
* The kernel reads the memory map before anything else (`getmemsize()` runs
  from `hammer_time()`), so the map has to be valid before the jump.
* The kernel initializes the i8254 registers unconditionally
  (`i8254_init()`, `sys/x86/isa/clock.c:479`, called from `machdep.c:1793`).
  The PS4 has no 8254 that SCE's own kernel uses, so these writes are
  expected to be ignored by the hardware; they must not fault.
* The kernel has no interrupt source for the UART: the port is polled
  (`sys/dev/uart/uart_bus_ps4.c`).
* The clock event source is the local APIC timer (`sys/x86/x86/local_apic.c:
  256`), which is set up from the ACPI MADT; the timebase is the TSC.  If the
  SMP TSC synchronization test fails, the loader should pass
  `kern.timecounter.smp_tsc=1`.
* Console output starts when the UART device attaches, i.e. after the device
  tree has been configured.  Messages printed before that point (the
  copyright banner, the memory size) are lost; the console cannot be
  selected earlier because the register window cannot be mapped before the
  virtual memory system is up.
