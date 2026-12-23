# realme GT Neo 3T (RMX3371) – LineageOS 24.0 on the ACK android18-7.3 kernel

## Where everything lives

| What | Repository | Branch |
|---|---|---|
| Kernel source | github.com/mainline-spartan/Kernel_sm8250_ack | `spartan` |
| Device tree (this repo) | AOSPA-for-realme-GT-Neo-3T/device_realme_rmx3371 | `spartan` |
| Vendor tree | AOSPA-for-realme-GT-Neo-3T/vendor_realme_rmx3371 | `lineage-24.0-mainline` |
| Forked upstream repos (our changes on top) | AOSPA-for-realme-GT-Neo-3T/<upstream name> | `lineage-24.0-rmx3371`; `spartan` for hardware/mainline/common and hardware/mainline/mm-radio |

The kernel is prebuilt into `prebuilt/` of this tree, so the ROM build does not need the
kernel source.

Forked upstream repos, with what we changed:

| Path | Upstream | Our change |
|---|---|---|
| device/mainline/qcom-common | LineageOS/android_device_mainline_qcom-common | SM8250 SoC support (soc/sm8250) |
| hardware/mainline/common | LineageOS/android_hardware_mainline_common | audio HAL: hostless voice for calls |
| hardware/mainline/qcom | LineageOS/android_hardware_mainline_qcom | hexagonrpc, libssc sensor backend |
| hardware/linaro/libpm | LineageOS/android_hardware_linaro_libpm | thermal HAL |
| external/mainline-hw-deps/libssc | me-cafebabe-aosp-mainline/android_external_libssc | sensor fix |
| external/mainline-hw-deps/ModemManager | me-cafebabe-aosp-mainline/android_external_ModemManager | QMI/QRTR fixes for the SDX55M |
| hardware/mainline/mm-radio | me-cafebabe-aosp-mainline/android_hardware_mainline_mm-radio | calls, SMS, SIM (UIM) |

Every other repository is plain LineageOS. Fixes that are useful to everyone should go
upstream (LineageOS Gerrit, the cafebabe GitHub org); once merged, point the manifest back
at upstream and drop the fork.

## Required platform patch

On kernels from 7.2 on, ClatCoordinator in packages/modules/Connectivity aborts
system_server (a crash loop) when a BPF pin has a different SELinux context. LineageOS
change 494663 by Yumi Yukimura (review.lineageos.org, not merged in lineage-24.0 yet)
logs the mismatch instead. Apply it after every sync until the ROM carries it:

```bash
git -C packages/modules/Connectivity am \
  "$PWD"/device/realme/spartan_mainline/patches/packages/modules/Connectivity/*.patch
```

This is the only change the device needs outside its own and forked repositories.

## Build

```bash
mkdir lineage && cd lineage
repo init -u https://github.com/LineageOS/android.git -b lineage-24.0 --git-lfs
mkdir -p .repo/local_manifests
curl -L -o .repo/local_manifests/spartan_mainline.xml \
  https://raw.githubusercontent.com/AOSPA-for-realme-GT-Neo-3T/device_realme_rmx3371/spartan/manifest/spartan_mainline.xml
repo sync -c -j8 --no-tags
git -C packages/modules/Connectivity am \
  "$PWD"/device/realme/spartan_mainline/patches/packages/modules/Connectivity/*.patch
source build/envsetup.sh
lunch lineage_spartan_mainline-cp2a-userdebug
m
```

## Before every repo sync: find local changes

`repo sync` can drop uncommitted work. From the top of the checkout:

```bash
device/realme/spartan_mainline/tools/rom-changes.sh               # list
device/realme/spartan_mainline/tools/rom-changes.sh --save ~/rc   # list and save patches
```

`OURS` means one of our repositories (manifest remote `rmx`): commit there and push.
`ROM/UPSTREAM` means a change to plain LineageOS: it does not belong there. Move it into
the device or vendor tree (overlay, sepolicy, props, our own HAL), fork it, or send it
upstream.

## Updating a fork from upstream

```bash
cd hardware/mainline/qcom                      # any forked path
git fetch https://github.com/LineageOS/android_hardware_mainline_qcom lineage-24.0
git merge FETCH_HEAD                           # our commits stay on top
git push rmx HEAD:lineage-24.0-rmx3371         # HEAD:spartan for common and mm-radio
```
