#!/vendor/bin/sh
#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
# Boot the external SDX55M modem (PCIe 0002:01:00.0, flashless) on the mainline kernel.
#
# The modem has no flash: the host loads its SBL over MHI BHI (mhi_pci_generic, qcom,flashless
# in the DT) and then serves every image it asks for over Sahara (mhi_sahara). Both look the
# images up as qcom/sdx55m/<name>; /vendor/firmware/qcom/sdx55m is a symlink to $FW, which this
# script fills with:
#   - symlinks to the firmware images of the modem partition (/vendor/firmware_mnt/image/sdx55m),
#   - copies of the private per-device inputs (EFS, NV backup, DDR training), the same partitions
#     the stock mdm_helper/ks used (libmdmimgload.so map: 16 mdm1m9kefs1, 17 mdm1m9kefs2,
#     20 mdm1oemnvbktmp (oplus NV backup), 34 mdmddr). They live in a RAM tmpfs only, root 0600,
#     and are never written back to the partitions.
# Then it loads the two modules and logs every step to the kernel log (tag "sdx55:").

FW=/mnt/vendor/sdx55fw
MOD=/vendor/lib/modules
PCI=/sys/bus/pci/devices/0002:01:00.0
STATE=/data/vendor/sdx55/state

log() {
    echo "sdx55: $*" > /dev/kmsg
    echo "$(date +%H:%M:%S) $*" >> $STATE 2>/dev/null
}

mkdir -p /data/vendor/sdx55
: > $STATE

if [ ! -d $PCI ]; then
    log "no modem on PCIe ($PCI missing), stopping"
    exit 1
fi
log "PCIe endpoint $(cat $PCI/vendor):$(cat $PCI/device), driver: $(basename "$(readlink $PCI/driver)" 2>/dev/null)"

# Firmware images from the modem partition (mounted by fstab at /vendor/firmware_mnt)
IMG=/vendor/firmware_mnt/image/sdx55m
missing=0
for f in sbl1.mbn apps.mbn qdsp6sw.mbn aop.mbn tz.mbn acdb.mbn hyp.mbn multi_image_qti.mbn \
         multi_image.mbn xbl_cfg.elf apdp.mbn devcfg.mbn sec.elf; do
    if [ -f $IMG/$f ]; then
        ln -sf $IMG/$f $FW/$f
    else
        log "missing image $IMG/$f"
        missing=1
    fi
done

# Private inputs: copied (the firmware loader only reads regular files)
copy_part() {
    if [ -e /dev/block/by-name/$2 ]; then
        if cat /dev/block/by-name/$2 > $FW/$1 && chmod 0600 $FW/$1; then
            log "$1 <- $2 ($(wc -c < $FW/$1) bytes)"
        else
            log "copy of $2 failed (tmpfs full?)"
            missing=1
        fi
    else
        log "missing partition $2"
        missing=1
    fi
}
copy_part efs1.bin mdm1m9kefs1
copy_part efs2.bin mdm1m9kefs2
copy_part efs3.bin mdm1oemnvbktmp
copy_part mdmddr.mbn mdmddr

if [ $missing = 1 ]; then
    log "inputs incomplete, not starting the modem"
    exit 1
fi
log "firmware set ready in $FW ($(ls $FW | wc -l) files)"

# The external modem can request MCFG files as soon as IPCR comes up.
# Allow the post-fs reader a bounded startup interval. Never block boot on it.
attempt=0
while [ "$(getprop vendor.rmx.mcfg.ready)" != 1 ] && [ "$attempt" -lt 20 ]; do
    sleep 0.1
    attempt=$((attempt + 1))
done
if [ "$(getprop vendor.rmx.mcfg.ready)" = 1 ]; then
    log "MCFG reader published before MHI"
else
    log "MCFG reader unavailable, continuing with normal Sahara startup"
fi

# Keep the link in M0: runtime PM M3 resume failures killed the link on the OnePlus 8 Pro
# (same modem). mhi_pci_generic re-allows runtime PM at Mission Mode, so set it again below.
echo on > $PCI/power/control

# recovery_mode=2: when the modem drops off the link (it resets itself after it handed out a
# crash dump of an earlier session, Sahara mode 2), reset the PCIe controller, hold PERST#
# for sbr_hold_ms and retrain the link, then boot the modem again (pci_generic.c).
for m in "mhi_sahara" "mhi_pci_generic recovery_mode=2 sbr_hold_ms=200"; do
    mod=${m%% *}
    args=""
    [ "$mod" != "$m" ] && args=${m#* }
    if insmod $MOD/$mod.ko $args; then
        log "loaded $m"
    else
        log "insmod $m failed"
        exit 1
    fi
done

# Wait for Mission Mode. There is no exec_env attribute in sysfs: the MHI channel
# devices of the modem controller tell the stage (SBL: SAHARA, EFS; Mission Mode: IPCR, QMI,
# IP_HW0, ...). Log every change of that list.
chans() {
    for d in /sys/bus/mhi/devices/mhi*_*; do
        n=${d##*/}
        case "$(readlink -f $d)" in *0002:01:00.0*) echo "${n#*_}" ;; esac
    done | sort | tr '\n' ' '
}
# Up to 150 s: a dump of an earlier session plus link recovery plus a full boot fit in.
# Recovery runs at most 3 times: after that recovery_mode goes back to 0, so a modem that
# keeps failing cannot loop forever.
RPARAM=/sys/module/mhi_pci_generic/parameters/recovery_mode
last=""
lastrec=""
recoveries=0
mm=0
i=0
while [ $i -lt 150 ]; do
    c=$(chans)
    if [ "$c" != "$last" ]; then
        log "t=${i}s modem channels: ${c:-<none>}"
        last="$c"
    fi
    r=$(cat $PCI/mhi_recovery_state 2>/dev/null)
    if [ -n "$r" ] && [ "$r" != "$lastrec" ]; then
        log "t=${i}s recovery state: $r ($(cat $PCI/mhi_last_error 2>/dev/null))"
        case "$r" in recovering*) recoveries=$((recoveries + 1)) ;; esac
        if [ $recoveries -ge 3 ] && [ "$(cat $RPARAM)" != 0 ]; then
            echo 0 > $RPARAM
            log "recovered $recoveries times: link recovery switched off"
        fi
        lastrec="$r"
    fi
    case " $c " in *" IPCR "*) mm=1; break ;; esac
    sleep 1
    i=$((i + 1))
done

echo on > $PCI/power/control
log "runtime PM: $(cat $PCI/power/control) $(cat $PCI/power/runtime_status)"
log "mhi devices: $(ls /sys/bus/mhi/devices | tr '\n' ' ')"
log "wwan: $(ls /dev/wwan* 2>/dev/null | tr '\n' ' ') net: $(ls /sys/class/net | tr '\n' ' ')"
[ $mm = 1 ] && log "Mission Mode reached (IPCR channel up)" || log "modem did NOT reach Mission Mode in 150 s"
exit 0
