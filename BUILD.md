# realme GT Neo 3T (spartan, model RMX3371) on the ACK android18-7.3 kernel

One device tree for two ROMs, both Android 17: LineageOS 24.0 and AOSPA (Paranoid
Android) calcite.

## Where everything lives

| What | Repository | Branch |
|---|---|---|
| Kernel source | github.com/bibindasb/kernal_sm8250_ack | `calcite` |
| Device tree (this repo) | AOSPA-for-realme-GT-Neo-3T/device_realme_spartan | `calcite` |
| Vendor tree | AOSPA-for-realme-GT-Neo-3T/vendor_realme_spartan | `calcite` |
| Forked upstream repos (our changes on top) | AOSPA-for-realme-GT-Neo-3T/<upstream name> | `calcite` |

The kernel is prebuilt into `prebuilt/` of this tree, so the ROM build does not need the
kernel source.

Forked upstream repos, with what we changed:

| Path | Upstream | Our change |
|---|---|---|
| device/mainline/qcom-common | LineageOS/android_device_mainline_qcom-common | SM8250 SoC support (soc/sm8250), firmware mount points on AOSPA |
| hardware/mainline/common | LineageOS/android_hardware_mainline_common | audio HAL: hostless voice for calls; USB gadget HAL: own copy of the Pixel helper library |
| hardware/mainline/qcom | LineageOS/android_hardware_mainline_qcom | hexagonrpc, libssc sensor backend |
| hardware/linaro/libpm | LineageOS/android_hardware_linaro_libpm | thermal HAL |
| external/mainline-hw-deps/libssc | me-cafebabe-aosp-mainline/android_external_libssc | sensor fix |
| external/mainline-hw-deps/ModemManager | me-cafebabe-aosp-mainline/android_external_ModemManager | QMI/QRTR fixes for the SDX55M |
| hardware/mainline/mm-radio | me-cafebabe-aosp-mainline/android_hardware_mainline_mm-radio | calls, SMS, SIM (UIM) |

Every other repository is the plain ROM. Fixes that are useful to everyone should go
upstream (LineageOS Gerrit, the cafebabe GitHub org); once merged, point the manifest back
at upstream and drop the fork.

## Platform patches

These change the ROM itself, because nothing in our own repositories can do the job:

| Patch | ROM | Why |
|---|---|---|
| packages/modules/Connectivity | both | On kernels from 7.2 on, ClatCoordinator aborts system_server (a crash loop) when a BPF pin has a different SELinux context. LineageOS change 494663 by Yumi Yukimura (review.lineageos.org, not merged in lineage-24.0 yet) logs it instead. |
| bootable/recovery | AOSPA | Its recovery draws with Qualcomm's DRM code, which needs plane properties that only Qualcomm's downstream display driver has. On this kernel recovery and the offline charging screen would crash. The patch puts the AOSP files back. |
| frameworks/base | AOSPA | Its dim layer for optical fingerprint sensors is removed without a check whether it was ever shown. SystemUI crashed after unlocking with the password. The second patch keeps notifications on the lock screen above the texts, which our overlay places above the fingerprint icon. The third shows the light for the sensor and the dim layer around it in one frame. Before, the whole screen flashed at every touch. |
| external/drm_hwcomposer-upstream | both | LineageOS's display service, for the mainline display driver. It composed every screen with an SD video (BT.601) on it with the GPU, because the UI is BT.709. The primaries are almost the same, and the kernel converts each video with its own matrix. The second patch switches the panel's high brightness mode with the frame of the fingerprint light, through the kernel's CRTC property `panel_hbm`. |
| external/v4l2_codec2 | both | LineageOS's Codec2 service for the video block. Apps that read the pictures need the AIDL buffer pool, small input buffers must be allowed, Qualcomm's firmware only decodes HEVC when the headers come with the first picture, and seeking must not mix up old and new buffers. Two patches keep the service alive when an app dies in the middle of a video and when several apps create the first decoder at once. |

**A `repo sync` drops them.** Apply them again after every sync:

```bash
device/realme/spartan/tools/apply-patches.sh
```

The build stops with an error when one is missing.

## Build LineageOS

```bash
mkdir lineage && cd lineage
repo init -u https://github.com/LineageOS/android.git -b lineage-24.0 --git-lfs
mkdir -p .repo/local_manifests
M=https://raw.githubusercontent.com/AOSPA-for-realme-GT-Neo-3T/device_realme_spartan/calcite/manifest
curl -fL -o .repo/local_manifests/spartan.xml $M/spartan.xml
repo sync -c -j8 --no-tags
device/realme/spartan/tools/apply-patches.sh
source build/envsetup.sh
lunch lineage_spartan-cp2a-userdebug
m
```

## Build AOSPA

Two more manifests: one removes Qualcomm repositories that only build with Qualcomm's own
per-SoC HALs, the other adds the LineageOS IMS stack and video service.

```bash
mkdir aospa && cd aospa
repo init -u https://github.com/AOSPA/manifest -b calcite --git-lfs
mkdir -p .repo/local_manifests
M=https://raw.githubusercontent.com/AOSPA-for-realme-GT-Neo-3T/device_realme_spartan/calcite/manifest
curl -fL -o .repo/local_manifests/spartan.xml $M/spartan.xml
curl -fL -o .repo/local_manifests/spartan_aospa_remove.xml $M/aospa/spartan_aospa_remove.xml
curl -fL -o .repo/local_manifests/spartan_lineage_hw.xml $M/aospa/spartan_lineage_hw.xml
repo sync -c -j8 --no-tags
device/realme/spartan/tools/apply-patches.sh
source build/envsetup.sh
lunch aospa_spartan-userdebug
m otapackage superimage
```

Do not use plain `m` here. It also runs checks that AOSPA's own source does not pass (the
boot jar package list, and old HIDL names in a compatibility matrix), so it ends with an
error. AOSPA's build script makes the package only, too.

`lunch` prints "No beans found for the device". That is fine: beans are AOSPA's lists of
Qualcomm repositories, and this device uses none.

What to know about AOSPA:

- Its init refuses to start a service whose binary has no SELinux label, even in permissive
  mode. LineageOS only logs it. Every new service needs a line in
  `sepolicy/vendor/file_contexts`, or it never starts.
- Package names in `PRODUCT_PACKAGES` that do not exist are skipped without a message.
- The lights and USB HALs are our own copies (`light/`, `usb/`): AOSPA does not carry the
  LineageOS ones.
- It keeps ordinary phone settings per Qualcomm chip, in
  `device/qcom/common/vendor/overlay/<chip>`, and this device does not use those. What the
  phone needs (navigation bar, gestures, automatic brightness, camera hole) is in
  `overlay/SpartanFrameworkOverlay`.
- Double tap to wake is one of its off-screen gestures in Settings. It takes the switch
  from `TARGET_TAP_TO_WAKE_NODE` and the key from `config_doubleTapKeyCode`.
- Its SELinux rules use a few types of Qualcomm's own policy, which this device does not
  include. `sepolicy/aospa` defines them. When an update brings an "unknown type" error,
  add the type there.

## Hardware video

- H.264, HEVC and VP9 are decoded on the video block (kernel driver `iris`, service
  `external/v4l2_codec2`). VP8, AV1, 10-bit video and recording use Android's software codecs.
- The decoders are listed twice, in `media/media_codecs_c2.xml` and as
  `ro.vendor.v4l2_codec2.decoder.supported.*` in `device.mk`. Keep both lists the same.
- The kernel branch has fixes for `iris` that are not upstream: look at the commits that
  start with "media: iris".
- When the video service crashes, init only says "received SIGSYS": its seccomp policy stops
  the crash reporter as well. To get a tombstone, add these calls to a copy of
  `/vendor/etc/seccomp_policy/android.hardware.media.c2-extended-seccomp_policy`, mount it over
  the original and restart the service: socket, connect, sendto, sendmsg, recvfrom, fcntl,
  setsockopt, getsockopt, getsockname, clock_nanosleep, getpriority, wait4, uname, kill, getppid,
  sched_getscheduler, sched_getparam, execve.
- `drivers/gpu/drm/msm` converts every video with the matrix of its own color standard. The
  display service passes it on as `COLOR_ENCODING` and `COLOR_RANGE`.

## Mobile network

ModemManager talks to the modem over QRTR, and `mm-radio` connects it to Android. What brings
the network back after a failure, from the inside out:

- The kernel resets the link when the modem resets itself, and `mhi_pci_generic` starts the modem
  again. That takes about 7 s. The state is in `mhi_recovery_state` of the PCI device 0002:01:00.0.
- ModemManager tries again when the modem doesn't answer, `mm-radio` lets go of the modem when
  ModemManager ends, and `spartan-imsdcm` (calls over LTE) waits for the modem.
- `netwatch/init.spartan.netwatch.sh` looks every 15 s. If there is no modem in ModemManager
  although it runs, it restarts the services and then resets the modem. It logs to dmesg.

`echo 1 > /sys/bus/mhi/devices/mhi1/soc_reset` resets only the modem.

## GPS

`gnss/` is an open GNSS HAL. The receiver is in the modem, and the HAL uses its location service
(QMI service 16) over QRTR. The modem refuses every session until somebody unlocks the receiver;
the HAL does that whenever the modem starts. Android downloads orbit data from the servers in
`gnss/gps_debug.conf`. With it, the first position after a cold start indoors takes 31 instead of
98 s.

## Heat control

- The limits are in the kernel's device tree, zone `skin-msm-thermal`: one fixed limit per
  temperature step, from 44 C on the board. The CPU and GPU zones (90 and 85 C) stay as they are.
- `thermal/thermal-spartan.json` only tells Android how warm the phone is. Every value for
  `skin-msm-thermal` there must also be a trip in that zone, because the service only looks at
  the sensor when a trip is crossed.
- `chg_temp` (PM8150B) reads 377 C as soon as USB is unplugged. Never use it for a limit.

## Rebuild the kernel

Use the toolchain of the ROM tree, so that the result matches the prebuilt one:

```bash
git clone --depth 1 -b calcite https://github.com/bibindasb/kernal_sm8250_ack kernel
cd kernel
export PATH=<ROM tree>/prebuilts/clang/host/linux-x86/clang-r596125/bin:$PATH
export KBUILD_BUILD_USER=bibindasb KBUILD_BUILD_HOST=spartan
make ARCH=arm64 LLVM=1 O=out spartan_defconfig
make ARCH=arm64 LLVM=1 O=out -j$(nproc) DTC_FLAGS=-@ Image modules qcom/sm8250-realme-spartan.dtb
```

Then copy the results into `prebuilt/`:

| From `out/` | To `prebuilt/` |
|---|---|
| `arch/arm64/boot/Image` | `Image` |
| `arch/arm64/boot/dts/qcom/sm8250-realme-spartan.dtb` | `dtb/` |
| the 9 modules listed in `prebuilt/modules`, stripped and then signed (below) | `modules/` |
| `.config` | `kernel.config` |

For each module, in this order, because stripping removes the signature:

```bash
llvm-strip --strip-debug module.ko
out/scripts/sign-file sha256 out/certs/signing_key.pem out/certs/signing_key.x509 module.ko
```

Every kernel build makes a new signing key, so Image and modules belong together: always
replace both. For the same reason a rebuilt Image is not byte-identical to the prebuilt one.
Compare the symbol names (`System.map` against `/proc/kallsyms` on the phone) instead.
`dtbo.img` does not come from the kernel build and stays as it is.

## Before every repo sync: find local changes

`repo sync` can drop uncommitted work. From the top of the checkout:

```bash
device/realme/spartan/tools/rom-changes.sh               # list
device/realme/spartan/tools/rom-changes.sh --save ~/rc   # list and save patches
```

`OURS` means one of our repositories (manifest remote `spartan`): commit there and push.
`ROM/UPSTREAM` means a change to the plain ROM: apart from the platform patches above it
does not belong there. Move it into the device or vendor tree (overlay, sepolicy, props,
our own HAL), fork it, or send it upstream.

## Updating a fork from upstream

```bash
cd hardware/mainline/qcom                      # any forked path
git fetch https://github.com/LineageOS/android_hardware_mainline_qcom lineage-24.0
git merge FETCH_HEAD                           # our commits stay on top
git push spartan HEAD:calcite
```
