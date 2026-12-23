# PS4 Liverpool Radeon KMS on FreeBSD 15.2

This port targets the original Aeolia PS4 GPU (`1002:9920`). It brings the
Liverpool support from the local PS4 Linux Radeon tree into `freebsd/drm-kmod`:
chip identification, CIK register and firmware setup, VM contexts, the SDMA
ring workaround, and the Panasonic MN86471A DisplayPort to HDMI bridge. The
LinuxKPI firmware shim reads the firmware files written by `freebsdloader`.
The Radeon module uses only the loader's high GDDR5 reservation and rejects a
reservation that overlaps FreeBSD RAM.

## Build and install

From the workspace root:

```sh
JOBS=8 freebsd/ps4freebsd/build_kernel.sh
JOBS=8 freebsd/ps4freebsd/tools/ps4gpu/build_drm_modules.sh
make -C freebsd/ps4-rootfs-15 install.img
```

The module script stages eight matching kernel modules in
`freebsd/freebsd-obj-15/sys/PS4/modules`. The 15.2 installer image includes
them under `/boot/modules` and copies them into a new `system.img`. The
installer also copies firmware from `/host/data/freebsd/firmware/liverpool`
to the new system's `/boot/firmware/liverpool` when it is present. For an
existing installation, copy the eight staged modules to its `/boot/modules`
and the firmware files to `/boot/firmware/liverpool`.

The payload extracts eight firmware images from the running FW 12.00 Orbis
kernel into `/data/freebsd/firmware/liverpool`. To check the offline dump
against that extraction:

```sh
python3 freebsd/ps4freebsd/tools/ps4gpu/extract_fw1200.py \
    DUMPS/kernel_dump1200.bin freebsd/ps4freebsd/tools/ps4gpu/local-firmware
python3 freebsd/ps4freebsd/tools/ps4gpu/validate_firmware.py \
    freebsd/ps4freebsd/tools/ps4gpu/local-firmware
```

The eight images are `rlc`, `sdma`, `sdma1`, `ce`, `pfp`, `me`, `mec`, and
`mec2`. The Radeon driver currently uses six of them. The firmware remains
local and is ignored by Git.

## First boot and validation

Keep `ps4fb` as the boot console for the first test. On the running 15.2
system, with serial or SSH access, run `/usr/local/sbin/ps4gpu-kms`. It
detaches `ps4fb0`, loads `radeonkms.ko` and its dependencies, and lists
`/dev/dri`. A working probe should report successful GFX and SDMA ring tests
in `dmesg` and expose a DRM device. Verify actual acceleration with Mesa's
`glxinfo -B` or a comparable render test from Xorg; the renderer should be
Liverpool rather than llvmpipe. To boot directly into KMS after this passes,
set `hw.ps4fb.disabled=1` in the PS4 loader `env.txt` and arrange for the
module to load after the root filesystem is mounted.

A cross build verifies the code and module dependencies. It cannot verify
GPU initialization, HDMI mode setting, ring execution, or Mesa rendering;
those require a PS4 boot. This implementation targets FW 12.00 and the
original Liverpool GPU. Gladius and Starsha IDs need separate hardware
validation before enabling them in Radeon.
