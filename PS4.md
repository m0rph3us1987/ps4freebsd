# PS4 (Aeolia) FreeBSD kernel

This branch is the FreeBSD 9.2/9.3 based PS4 kernel (the original, working
PS4 port). The repository holds two independent kernels:

| branch     | kernel            | build system                        |
|------------|-------------------|-------------------------------------|
| `main`     | FreeBSD 15.2      | `tools/build/make.py` + LLVM        |
| `stable/9` | FreeBSD 9.2/9.3   | classic `config(8)` + `bmake`       |

This document describes `stable/9`. The md0 boot chain and the design advice
in chapters 2 and 3 are identical on both branches; only the build chapter
differs.

## 1. Building the kernel

### 1.1 Prerequisites

This branch predates the unified `tools/build/make.py` build system, so it is
built with the classic FreeBSD flow: `config(8)` → `bmake` → link. The tree
therefore needs a few host packages:

```sh
sudo ./setup.sh        # installs bmake, bison, flex, gawk, byacc, binutils, ...
```

The tree also ships self contained copies of the tools that are frequently
missing on a stock Linux host in `hostbuild/tools/bin` (`bmake`, `byacc`,
`gawk`, `awk`); the build script prepends that directory to `PATH`, so the
shipped copies take precedence over the host ones.

Manual equivalent:

```sh
sudo apt-get install -y build-essential bmake bison flex gawk byacc \
    binutils lld llvm mtree python3 rsync cpio file xz-utils
```

Further requirements:

* `python3` (used to embed the bootstrap image into the linked kernel),
* `readelf`/`objcopy`/`nm`/`size` from binutils,
* GNU `ld` plus the GNU compatible linker script that the script copies from
  `hostbuild/ldscript.gnu` (FreeBSD's own `ld` has builtins GNU ld does not
  know),
* ~2 GB of free disk space in the object directory.

### 1.2 Build

```sh
cd ps4freebsd
KERNCONF=PS4 ./build_kernel.sh
```

The script runs four stages:

1. **host tools** — builds a BSD `yacc` wrapper, copies `fbsd-cc`, `fbsd-ld`,
   `file2c` and `uudecode` from `hostbuild/`, and rebuilds `config(8)` for the
   host (it needs BSD `sbuf()`/`queue` macros and `strlcpy()`/`strlcat()`,
   which glibc does not provide).
2. **configure** — runs `config -d <objdir> -I <confdir> sys/amd64/conf/PS4`.
3. **build** — `bmake -j$JOBS all` with `CC=fbsd-cc`, `LD=fbsd-ld`,
   `LDSCRIPT=ldscript.gnu`, `NO_MODULES=1` and
   `COPTFLAGS=... -D__FreeBSD__ -U__linux__ -U_LINUX -DPS4_EARLY_CONSOLE`.
4. **package** — strips the debug info into `kernel.image` and embeds the
   bootstrap image (see 2.1).

### 1.3 Environment variables

| variable           | default                       | meaning                                    |
|--------------------|-------------------------------|--------------------------------------------|
| `KERNCONF`         | `GENERIC`                     | kernel configuration (`PS4` or `GENERIC`)   |
| `MAKEOBJDIRPREFIX` | `$HOME/freebsd-obj`           | object tree root                            |
| `JOBS`             | `nproc`                       | parallel jobs                               |
| `UART_BASE`        | unset                         | PS4 Pro UART register base (e.g. `0xC890E000`) |

### 1.4 Output

```
$MAKEOBJDIRPREFIX/sys/PS4/kernel          # linked kernel with symbol table
$MAKEOBJDIRPREFIX/sys/PS4/kernel.debug    # linked kernel with debug information
$MAKEOBJDIRPREFIX/sys/PS4/kernel.symbols  # separate debug information
$MAKEOBJDIRPREFIX/sys/PS4/kernel.image    # fully stripped image for the device
$MAKEOBJDIRPREFIX/sys/PS4/kernel.manifest # entry point, image digest, load info
```

`kernel.image` is the file that is handed to the device; the loader parses it
as a plain ELF image and takes the entry point from the ELF header.

Note that the loader test suite defaults to
`../../freebsd-obj/sys/PS4/kernel.image`, i.e. it expects the object tree in
`../freebsd-obj`. Either build with `MAKEOBJDIRPREFIX=../freebsd-obj` or
pass the image explicitly:

```sh
cd ../freebsdloader
make test KERNEL_IMAGE=$HOME/freebsd-obj/sys/PS4/kernel.image
```

### 1.5 Building the bootstrap image (md0 content)

The kernel embeds a small ext2 filesystem that contains the bootstrap
`/sbin/init`. It is built in the sibling directory:

```sh
cd ../ps4-rootfs
make md_root.img          # 768 KiB ext2 image, contains /sbin/init (bootstrap init)
```

`ps4-rootfs/Makefile` also builds `rootfs.img` and `install.img` (the
installer environment) against the 9.3 sysroot in `ps4-rootfs/sysroot`.

### 1.6 Deploying

Copy `kernel.image` (and optionally `env.txt`) to `/data/freebsd/` on the PS4
HDD and boot through the `freebsdloader` payload. The loader recovers the
EAP HDD key from the running Orbis firmware and injects it, together with
the root mount directive, into the kernel environment.

## 2. How the md0 boot chain works

### 2.1 Kernel side: creating md0

`sys/amd64/conf/PS4` enables:

```
options 	MD_ROOT			# MD is a potential root device
options 	MD_ROOT_SIZE=1024	# 1MB embedded bootstrap rootfs
```

With `MD_ROOT_SIZE` (`sys/dev/md/md.c`) the kernel reserves a one megabyte
slot for the root filesystem:

```c
static struct {
	u_char start[MD_ROOT_SIZE*1024];
	u_char end[128];
} mfs_root = {
	.start = "MFS Filesystem goes here",
	.end = "MFS Filesystem had better STOP here",
};
```

`g_md_init()` calls `md_preloaded(mfs_root.start, ...)` which creates the
first memory disk as **md0**. The same function also sets
`rootdevnames[0] = "ufs:/dev/md0"`.

The slot is filled at packaging time: `build_kernel.sh` strips the kernel
into `kernel.image` and then overwrites the marker region with the bytes of
`md_root.img`:

```
==> embedding md_root.img into kernel.image
embedded 786432 bytes at offset ... (slot 1048576 bytes)
```

The 15.2 branch achieves the same result differently: `sys/dev/md/embedfs.S`
uses `.incbin MFS_IMAGE` to place the image into the kernel at link time, so
no post-link patching is needed.

### 2.2 Root mount

`freebsdloader/module/source/fbsd_orbis.c` adds the following variables to
the kernel environment:

```
vfs.root.mountfrom=ext2fs:/dev/md0
kern.timecounter.smp_tsc=1
ps4.vram_base=...  ps4.vram_size=...  ps4.vram_gb=...
ps4.eap_hdd_key=<64 hex chars>
```

`vfs_mountroot_conf0()` (`sys/kern/vfs_mountroot.c`) reads
`vfs.root.mountfrom` before the `rootdevnames[]` defaults, so md0 is mounted
as an **ext2** root filesystem and the kernel executes `/sbin/init` from it
as PID 1. Without that environment variable the `ufs:/dev/md0` default would
fail and the kernel would panic with `Root device not mounted`.

### 2.3 Userspace side: the bootstrap init

The bootstrap init is `ps4-rootfs/init.c`, compiled with `-DBOOTSTRAP_INIT`
into a statically linked, libc-free 9.3 binary that only implements the
handful of syscalls it needs (`open`, `stat`, `ioctl`, `nmount`, `chroot`,
`execve`, …). It performs the following steps:

1. Opens `/dev/console` and dups it onto fd 0/1/2.
2. Looks for the PS4 **/user partition**: it scans
   `/dev/da0p27.ps4` … `/dev/da7p27.ps4` for ~5 s (10 attempts), so an
   external USB disk that claims `da0` first cannot steal the internal disk.
   The `.ps4` provider is created by `GEOM_PS4CRYPT`
   (`sys/geom/geom_ps4crypt.c`): it takes the GPT partition, decrypts it with
   AES-128-XTS using the EAP HDD key (`ps4.eap_hdd_key` in the kernel
   environment, recovered by the loader from the running Orbis) and exposes it
   as `<part>.ps4`.
3. Mounts that partition `ufs` read-write on `/mnt` (falls back to read-only
   if the RW mount fails; `mount_rw_retry()` also waits out the transient
   GEOM tasting races on a freshly attached disk).
4. Probes the following images, in this order, under `/mnt/data/freebsd/` and
   then `/mnt/freebsd/`:

   | image         | mode             | used for                              |
   |---------------|------------------|---------------------------------------|
   | `system.img`  | read-write       | the installed, persistent system      |
   | `install.img` | read-only        | the installer environment             |
   | `rootfs.img`  | read-only        | legacy fallback                       |

5. Attaches the selected image as **md1** through `/dev/mdctl`:
   `MDIOCATTACH` with `md_type = MD_VNODE`, `md_file = <path>`,
   `md_mediasize = <size>`, `md_options = MD_AUTOUNIT | MD_READONLY`.
   `MD_AUTOUNIT` makes the kernel pick the next free unit, which is md1
   because md0 is already taken by the embedded image.
6. Mounts md1 on `/newroot` (`ufs` for `system.img`, `ext2fs` for the
   read-only images, with `MNT_FORCE` as a fallback for the RW UFS mount).
7. For the installer images, nullfs-mounts `/mnt` over `/newroot/host` so the
   installer can create `/host/data/freebsd/system.img` directly on the PS4
   /user partition.
8. `chdir("/newroot")`, `chroot(".")`, `execve("/sbin/init")` — the real
   init of the real root filesystem takes over as PID 1.
9. If anything fails, the bootstrap drops into its built-in mini shell
   (`ps4-boot#`) which offers `ls`, `cat`, `cd`, `ifconfig`, `ifup`, `ping`
   and `reboot`. This is the rescue path for a broken installation.

### 2.4 Summary of the chain

```
loader  ->  kernel.image (ELF, md0 embedded)
         ->  vfs.root.mountfrom=ext2fs:/dev/md0
         ->  md0 = embedded md_root.img (768 KiB ext2, bootstrap init)
         ->  GEOM_PS4CRYPT decrypts /user partition -> /dev/da*p27.ps4
         ->  bootstrap init mounts /user on /mnt
         ->  attaches system.img/install.img as md1
         ->  mounts md1 on /newroot, chroot, exec /sbin/init
         ->  real system (SSH on 192.168.0.1, root/toor)
```

md0 is therefore **never** the system root. It only exists to get the real
root filesystem mounted.

## 3. Advice: keep md0 a first-stage loader only

The md0 init should be treated strictly as a **first stage loader**, not as
a mini system:

* **It is a bootstrap, not a userland.** It is 768 KiB, statically linked,
  has no libc, no shell, no networking stack, no file system utilities and
  no service management. It only implements the syscalls required to
  decrypt and mount the PS4 /user partition, attach the real root image and
  hand over control.
* **Its only job is to reach the real root filesystem.**
  1. decrypt and mount the PS4 /user partition (`/dev/da*p27.ps4` → `/mnt`),
  2. locate the real rootfs image on it (`system.img`),
  3. attach it as md1 and mount it on `/newroot`,
  4. `chroot()` into it and `execve()` its `/sbin/init`.

  Everything else — sshd, package manager, Xorg, toolchain, user data —
  belongs to the real rootfs on the /user partition.
* **Never keep mutable state in md0.** The image is embedded in the kernel
  binary, so every change to it means rebuilding and re-flashing the kernel.
  State that has to survive a reboot belongs on the /user partition.
* **Keep it read-only and stateless.** The bootstrap is executed before
  anything else exists; it must not depend on services, configuration files
  or state that it itself would have to create.
* **Fail closed.** If the /user partition cannot be mounted or no root image
  is found, the bootstrap must stop with a clear diagnostic (the mini shell)
  instead of continuing with a half-initialized system.
* **Do not grow the bootstrap.** Every extra feature in md0 enlarges the
  kernel image and increases the amount of code that runs before the real
  system is verified. If a feature is needed, add it to the real rootfs.

## 4. Quick reference

```sh
# host dependencies (once)
sudo ./setup.sh

# kernel
KERNCONF=PS4 ./build_kernel.sh

# bootstrap image (md0 payload)
cd ../ps4-rootfs && make md_root.img

# loader side
cd ../freebsdloader && make
make test KERNEL_IMAGE=$HOME/freebsd-obj/sys/PS4/kernel.image
```
