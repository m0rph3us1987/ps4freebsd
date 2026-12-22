# PS4 (Aeolia) FreeBSD kernel

This tree is the PS4 port of the FreeBSD kernel. The repository holds two
independent kernels:

| branch     | kernel            | build system                        |
|------------|-------------------|-------------------------------------|
| `main`     | FreeBSD 15.2      | `tools/build/make.py` + LLVM        |
| `stable/9` | FreeBSD 9.2/9.3   | classic `config(8)` + `bmake`       |

`main` is the current branch and contains the Aeolia (PS4) support that was
re-added on top of the 15.2 import. `stable/9` is the older, already working
9.2-based kernel; it is kept as a fallback and still builds.

Everything in this document refers to `main` (15.2) unless stated otherwise.
The md0/boot-chain description is valid for both branches; only the build
chapter differs.

## 1. Building the kernel

### 1.1 Prerequisites

* LLVM 21 (clang, ld.lld, llvm-ar/ranlib/objcopy/nm/size/strings/strip).
  A self contained installation script lives next to this tree:

  ```sh
  ./../install-llvm-21.sh          # installs into ~/.local/opt/llvm-21.1.8
  ```

  The script downloads the official LLVM 21.1.8 release tarball and verifies
  its SHA-256 before unpacking it.

* `python3` (drives `tools/build/make.py`; it also bootstraps `bmake` from
  `contrib/bmake`, so a system `bmake` is *not* required).
* `bison` and `flex` for the host tools that are built from source, plus
  `gawk` and `byacc` if a host tool complains about a missing yacc/awk
  variant.
* A C/C++ capable host compiler for those host tools (`cc`/`gcc`).
* ~3 GB of free disk space in the object directory.

### 1.2 Build

```sh
cd ps4freebsd
KERNCONF=PS4 ./build_kernel.sh
```

`build_kernel.sh` performs two steps:

1. `make.py ... kernel-toolchain` — bootstraps `bmake` and builds the
   FreeBSD host tools / compiler-rt needed by the kernel build.
2. `make.py ... KERNCONF=PS4 buildkernel` — configures and builds the kernel
   with `sys/amd64/conf/PS4` and links it.

### 1.3 Environment variables

| variable          | default                              | meaning                                                |
|-------------------|--------------------------------------|--------------------------------------------------------|
| `KERNCONF`        | `PS4`                                | kernel configuration (`PS4` or `GENERIC`)                |
| `LLVM_BIN`        | `$HOME/.local/opt/llvm-21.1.8/bin`   | toolchain directory                                     |
| `MAKEOBJDIRPREFIX`| `../freebsd-obj-15`                  | object tree root                                        |
| `JOBS`            | `nproc`                              | parallel jobs                                           |
| `MFS_IMAGE`       | `../ps4-rootfs/md_root.img`          | bootstrap image embedded into the kernel (`none` = off)  |

Example: build a plain GENERIC kernel without the embedded bootstrap:

```sh
KERNCONF=GENERIC MFS_IMAGE=none ./build_kernel.sh
```

### 1.4 Output

```
../freebsd-obj-15/media/<abs-path>/amd64.amd64/sys/PS4/kernel.full   # linked, with symbols
../freebsd-obj-15/media/<abs-path>/amd64.amd64/sys/PS4/kernel.debug  # debug info only
../freebsd-obj-15/media/<abs-path>/amd64.amd64/sys/PS4/kernel        # stripped debug info
../freebsd-obj-15/media/<abs-path>/amd64.amd64/sys/PS4/kernel.image  # copy of kernel (device image)
../freebsd-obj-15/sys/PS4/{kernel,kernel.image}                     # staged copies
```

`kernel.image` is what the loader consumes; the loader parses it as a plain
ELF image and takes the entry point from the ELF header, so no separate
manifest is required (unlike the 9.2 branch, which also writes
`kernel.manifest`).

Sanity check the image with the loader's own test suite:

```sh
cd ../freebsdloader
make test KERNEL_IMAGE=../freebsd-obj-15/sys/PS4/kernel.image
```

### 1.5 Building the bootstrap image (md0 content)

The kernel embeds a small ext2 filesystem that contains the bootstrap
`/sbin/init`. It is built in the sibling directory:

```sh
cd ../ps4-rootfs
make md_root.img          # 768 KiB ext2 image, contains /sbin/init (bootstrap init)
```

`ps4-rootfs/Makefile` also builds `rootfs.img` and `install.img` (the
installer environment). The FreeBSD 15.2 userland installer lives in
`../ps4-rootfs-15` (`make install.img`).

### 1.6 Deploying

Copy `kernel.image` (and optionally `env.txt`) to `/data/freebsd/` on the PS4
HDD and boot through the `freebsdloader` payload. The loader recovers the
EAP HDD key from the running Orbis firmware and injects it, together with
the root mount directive, into the kernel environment.

## 2. How the md0 boot chain works

### 2.1 Kernel side: creating md0

`sys/amd64/conf/PS4` enables `options MD_ROOT`. `sys/dev/md/md.c` implements
the embedded root device:

* `sys/dev/md/embedfs.S` places the bootstrap image into the kernel with
  `.incbin MFS_IMAGE` in the `mfs` section, exporting `mfs_root` and
  `mfs_root_end`.
* In `g_md_init()` (`sys/dev/md/md.c`) the weak `mfs_root` symbol is handed
  to `md_preloaded()`, which creates the first memory disk as **md0**.

The console shows:

```
md0: Embedded image 786432 bytes at 0x...
```

`md_preloaded()` also sets `rootdevnames[0] = "ufs:/dev/md0"` (the
`MD_ROOT_FSTYPE` default). The embedded image is ext2, so the actual root
mount has to be redirected — see 2.2.

On the 9.2 branch the same effect is achieved differently: `MD_ROOT_SIZE=1024`
reserves a 1 MB slot in the kernel filled with the marker strings
`"MFS Filesystem goes here"` / `"MFS Filesystem had better STOP here"`, and
`build_kernel.sh` overwrites that slot with the bytes of `md_root.img`
after linking.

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
   (`sys/geom/ps4crypt/g_ps4crypt.c`): it takes the GPT partition, decrypts it
   with AES-128-XTS using the EAP HDD key (`ps4.eap_hdd_key` in the kernel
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
* **Remember the compatibility layer.** The 15.2 kernel runs the bootstrap
  init, which is a FreeBSD 9.3 binary, through `COMPAT_FREEBSD9` (the PS4
  configuration enables `COMPAT_FREEBSD9` … `COMPAT_FREEBSD14`). A
  bootstrap written for a newer ABI can drop those compat layers and the
  associated kernel size.

## 4. Quick reference

```sh
# kernel (15.2, this branch)
cd ps4freebsd && KERNCONF=PS4 ./build_kernel.sh

# bootstrap image (md0 payload)
cd ../ps4-rootfs && make md_root.img

# loader side
cd ../freebsdloader && make            # builds the payload/module
make test KERNEL_IMAGE=../freebsd-obj-15/sys/PS4/kernel.image
```
