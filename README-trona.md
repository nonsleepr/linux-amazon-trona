# Amazon Fire HD 10 (11th gen, 2021, "trona") bring-up

Mainline Linux port for the Amazon Fire HD 10 (2021), codename **trona**,
MediaTek MT8183. See the KiwiFS wiki
(`~/Documents/wiki/personal/devices/fire-hd10-trona/`) and
`/tmp/opencode/fire/research/*.md` for full narrative history, evidence, and
bring-up war stories. This file is the terse "how do I build and flash this"
reference.

## Building

```sh
cp arch/arm64/configs/trona_defconfig .config   # or: make ARCH=arm64 trona_defconfig
nix shell nixpkgs#pkgsCross.aarch64-multiplatform.stdenv.cc \
	nixpkgs#pkgsCross.aarch64-multiplatform.binutils \
	nixpkgs#flex nixpkgs#bison nixpkgs#bc nixpkgs#perl nixpkgs#pahole \
	nixpkgs#elfutils nixpkgs#cpio \
	-c bash -c '
	export CROSS_COMPILE=aarch64-unknown-linux-gnu-
	export CPATH="$(nix build nixpkgs#openssl.dev --no-link --print-out-paths)/include"
	export LIBRARY_PATH="$(nix build nixpkgs#openssl.out --no-link --print-out-paths)/lib"
	make -j$(nproc) ARCH=arm64 Image.gz dtbs modules'
```

`trona_defconfig` is a minimal (`savedefconfig`) snapshot of a `.config` that
has been built, flashed, and live-tested on real hardware (Wi-Fi scanning
real APs, buttons registering input events, battery/charger reporting real
telemetry, audio machine driver compiled clean). `.config` itself is
gitignored — always regenerate it from this defconfig, don't hand-edit a
stale one.

## Packaging and flashing a boot image

The board boots a tiny custom initramfs (`diag/root-v9` in the bring-up
scratch space, not part of this repo) that `switch_root`s into the real
rootfs on `mmcblk0p21` — see `nura-install.md` in the wiki for the full
boot-chain story (watchdog, initramfs size ceiling, etc.) and
`/tmp/opencode/fire/diag/build-diag.sh` for the packaging script. Flash with
`fastboot flash boot <img>` after forcing fastboot via the misc-partition
`bootonce-bootloader` trick (see wiki) — **sudo is required** for `fastboot`
to see the device (Amazon's USB vendor ID `1949` has no udev rule on the dev
host, so unprivileged `fastboot devices` silently finds nothing).

**Deploy the full `modules_install` output together, never individual
`.ko` files onto a running kernel built from a different `.config`.** Mixing
a rebuilt module with an unrelated running `vmlinux` caused a real
`kernel BUG at net/wireless/core.h:150!` crash once (an ABI/struct-layout
mismatch, not a driver bug) — see `wifi-consys-driver.md`.

```sh
make ARCH=arm64 INSTALL_MOD_PATH=/path/to/staging modules_install   # (inside the same nix shell/env as the build)
# then wholesale-replace /lib/modules/<release>/ on the device with the staging output
```

## Firmware (proprietary, not redistributable — extract from this unit's own stock partition)

WiFi/Bluetooth (MediaTek combo chip, MT6630+MT6631) needs **three** files in
`/lib/firmware/` on the device, not just the two originally assumed — see
the "UPDATE" section at the top of `wifi.md`/`wifi-consys-driver.md` for how
this was discovered:

```sh
mkdir -p /mnt/stock_vendor && mount -o ro /dev/mmcblk0p20 /mnt/stock_vendor
cp /mnt/stock_vendor/firmware/ROMv4_be_patch_1_0_hdr.bin /lib/firmware/
cp /mnt/stock_vendor/firmware/ROMv4_be_patch_1_1_hdr.bin /lib/firmware/
cp /mnt/stock_vendor/firmware/WMT_SOC.cfg                /lib/firmware/
cp /mnt/stock_vendor/firmware/WIFI_RAM_CODE_6759         /lib/firmware/
umount /mnt/stock_vendor
modprobe wlan_drv_gen3   # pulls in btif, wmt_drv, wmt_chrdev_wifi, cfg80211 automatically
```

These are proprietary MediaTek/Amazon binaries already legitimately present
on this specific unit's eMMC from the factory — legal to copy for personal
use on this device, **not legal to redistribute** (do not commit them here,
do not upload to pmaports/linux-firmware/any public repo).

## Hardware support status

See `~/Documents/wiki/personal/devices/fire-hd10-trona/index.md` for the
authoritative, up-to-date table (and per-feature notes with live evidence).
Snapshot as of this writing (2026-12-01), everything on the currently
flashed kernel unless noted:

| Hardware | Status |
|---|---|
| Display, touchscreen (FT8201), GPU (Panfrost, GLES 3.1), eMMC, backlight, RTC, watchdog | **Working**; glmark2 smooth, Firefox WebGL on the GPU, touch confirmed on real cold boots |
| USB (gadget/peripheral only, no OTG) | **Working** (NCM + ACM, the device's main recovery/debug path -- deliberately kept, see wiki) |
| microSD (`mmc1`) | **Working**: real card identifies/formats/mounts/round-trips I/O, auto-appears on cold boot. `cd-gpios` doesn't work on this unit's slot; shipped with `broken-cd` (poll) instead |
| Wi-Fi (MT6630/MT6631 CONSYS) | **Working**, scans/connects real APs via NetworkManager, including WPA3/SAE (a strict-AP association bug -- unneeded RSNXE rejected with `WLAN_STATUS_INVALID_RSNIE` -- fixed and kexec-verified on hardware 2026-12-02, see `wifi-wpa3-rsnxe-fix-2026-12-02.md`) |
| Bluetooth (`btmtk_stp`) | **Working** (owner-confirmed); receive-sensitivity/eLNA question not fully re-checked across devices/distance |
| Buttons (power + volume) | **Working**, bound in Hyprland (short press = lock, hold = power menu) |
| Battery/charger (MT6358 gauge + MT6370 charger) | **Working**; AC-aware low-battery policy; a 32-bit `div_s64()` truncation bug in the coulomb-counter conversion is fixed (64-bit divisor) |
| Audio (MT6358 ADDA + 2-GPIO speaker amp) | **Working**, audible output confirmed (an AFE clock-gate resume bug was fixed) |
| Accelerometer (STK8BA50) + light sensor (Lite-On LTR-F216A) | **Working**, mount matrix measured, auto-rotation confirmed correct |
| Type-C (MT6370 TCPC, sink-only) | **Working**: PD contracts negotiated (5 V/2 A+). OTG/data-role switching deliberately not implemented (this port is the only recovery transport) |
| Cameras (rear HI556, front OV02B) | **Working**, out-of-tree (no mainline MT8183 camera/ISP support exists anywhere to build on): up to 2592x1944@30 / 640x480@120 rear, 1600x1200@30 / 1280x720@49.7 front, libcamera software ISP |
| CPU idle (cpu-sleep, MCDI) | **On**, with a late-enable gate + panic/reboot safety net (one unexplained hang was caught in ~100 hunt boots; mechanism unproven, net ships instead of a fix) |
| Thermal sensors | **Working**, 8 zones |
| True suspend-to-RAM (deep suspend via SPM) | **Not shipped**: `CONFIG_MT8183_SPM_SUSPEND=y` and the driver are in-tree (inert until `deep_suspend=1` at runtime) but deep suspend itself hangs with no wake path and was never made to work reliably; screen-off + cpu idle is used instead, `mem_sleep` forced to `s2idel` as a safety net |
| NFC, GPS/GNSS, vibration motor | **Not present on this hardware** (confirmed via the public spec sheet) -- do not chase these |

## Branches

**`device-amazon-trona`** (the fork's default/main branch) and **`microsd`**
(where new feature work continues, fast-forwarded from `device-amazon-trona`
at each stable checkpoint) plus **`wifi-wpa3-rsnx-fix`** (the WPA3/SAE
association fix below, cherry-picked onto `microsd` 2026-12-02 and kept as
its own branch too since it's independently useful/reviewable). Every other
branch that used to exist here
(`accel-buttons`, `audio-adda`, `audio-fix`, `bt-wmt-hci`, `camera-q`,
`combined-bringup`, `fix-boot-errors`, `mcdi-hang-fix`, `nixos-kernel`,
`panfrost-js-fault`, `power-idle`, `suspend-spm`, `suspend-svs`,
`thermal-gauge`, `touch-safe-panel`, `touch-safe-panel-q`, `trona-release`,
`typec-mt6370-tcpc`, `wifi-consys`) was deleted 2026-12-01 after verifying
every one is either a pure ancestor of `microsd` (so its commits remain
permanently reachable through it) or fully superseded by equivalent content
already on `microsd` (confirmed by diffing the actual files, not just commit
ancestry -- e.g. `suspend-svs`'s SPM driver, sysirq fix and SVS resume fix
are byte-identical to what's already on `microsd`). The one branch that held
real unmerged content (`panfrost-js-fault`, a GPU-fault debug aid) was
cherry-picked onto `microsd` first. If you ever need an old named branch's
exact commit, every SHA referenced above or in the wiki still works with
`git checkout <sha>` as long as `microsd`/`device-amazon-trona` exist.
`nix-config`'s kernel pin (`hosts/trona/boot/kernel/src.nix`) is unaffected
by any of this: it pins an exact commit hash, not a branch tip.
