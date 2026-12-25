#!/vendor/bin/sh
#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
# Bring mobile service back when ModemManager has lost a modem that still runs.
#
# ModemManager takes the modem over again after some events (a SIM refresh for example). If
# messages get lost at that moment it gives up, and may not find the modem again: no service until
# the next restart of the phone, although the modem works. The daemon for calls over LTE runs once
# per start and stays in "waiting" after such an event.
#
# Every INTERVAL seconds:
#   1. modem firmware runs (its IPCR channel is there), but ModemManager has no usable modem:
#      restart ModemManager and the radio service. If that doesn't help, reset the modem.
#   2. modem registered on LTE, but the call daemon still waits or has ended: start it again
# Failed repairs are repeated less and less often. "sleep" doesn't wake the phone, so this costs
# nothing in standby.

INTERVAL=${1:-15}
PCI=0002:01:00.0
LOCK=spartan-netwatch
export DBUS_SYSTEM_BUS_ADDRESS=unix:path=/data/vendor/dbus/system_bus_socket

log() { echo "netwatch: $*" > /dev/kmsg; }
now() { read -r u _ < /proc/uptime; echo "${u%%.*}"; }

# The firmware of the modem has started: only then there is an IPCR channel on its PCIe device
modem_runs() {
    for d in /sys/bus/mhi/devices/mhi*_IPCR; do
        case "$(readlink -f "$d")" in *"$PCI"*) return 0 ;; esac
    done
    return 1
}

# Sets N (number of the modem), STATE and TECH; STATE is "none" without a modem
ask_mm() {
    N=$(timeout 10 mmcli -L 2>/dev/null | sed -nE 's#.*/Modem/([0-9]+).*#\1#p' | tail -n 1)
    STATE=none
    TECH=
    [ -n "$N" ] || return
    kv=$(timeout 10 mmcli -m "$N" -K 2>/dev/null)
    STATE=$(echo "$kv" | sed -nE 's/^modem\.generic\.state +: *//p')
    TECH=$(echo "$kv" | sed -nE 's/^modem\.generic\.access-technologies\.value\[1\] +: *//p')
    # A missing SIM card is not a fault of ModemManager
    if [ "$STATE" = failed ]; then
        case "$(echo "$kv" | sed -nE 's/^modem\.generic\.state-failed-reason +: *//p')" in
            sim-missing | esim-without-profiles) STATE=no-sim ;;
        esac
    fi
}

# Waits up to $1 s for a usable modem. With a dead modem ModemManager hangs too, and every question
# to it takes 10 s.
wait_mm() {
    begin=$(now)
    while i=$(($(now) - begin)); [ $i -lt "$1" ]; do
        sleep 1
        ask_mm
        case "$STATE" in none | failed | unknown | "") ;; *) return 0 ;; esac
    done
    return 1
}

# The link goes down with it. The kernel brings the link back and starts the modem again (7 s).
reset_modem() {
    for d in /sys/bus/mhi/devices/mhi?; do
        case "$(readlink -f "$d")" in *"$PCI"*) echo 1 > "$d/soc_reset"; return ;; esac
    done
}

# Mobile data or calls use a QMAP interface; its number changes with every takeover
has_link() { set -- /sys/class/net/qmapmux*; [ -e "$1" ]; }

# Waiting time before the next repair of the same kind: 45 s, 3 min, then 15 min
pause() { case "$1" in 1 | 2) echo 45 ;; 3 | 4) echo 180 ;; *) echo 900 ;; esac; }

mm_tries=0
mm_next=0
ims_tries=0
ims_next=0
ims_since=0

while :; do
    sleep "$INTERVAL"
    t=$(now)
    ims=$(getprop vendor.spartan.ims.state)

    # The usual case costs next to nothing: data interface and calls are there
    if [ "$ims" = wwan_voice_available ] && has_link; then
        mm_tries=0
        ims_tries=0
        ims_since=0
        continue
    fi
    modem_runs || continue

    ask_mm
    case "$STATE" in
        none | failed | unknown | "")
            [ "$t" -ge "$mm_next" ] || continue
            # ModemManager may just be taking the modem over, which takes about 12 s: look again
            # before doing anything
            sleep 20
            ask_mm
            case "$STATE" in none | failed | unknown | "") ;; *) continue ;; esac
            mm_tries=$((mm_tries + 1))
            mm_next=$(($(now) + $(pause $mm_tries)))
            log "modem runs, but ModemManager has none (state $STATE): restart no. $mm_tries"
            echo $LOCK > /sys/power/wake_lock
            stop vendor.radio-hal
            stop vendor.modemmanager
            sleep 1
            start vendor.modemmanager
            start vendor.radio-hal
            if ! wait_mm 25; then
                # It hangs, or it has shut down and waits for somebody to reset it
                log "still no modem (state $STATE): resetting it"
                reset_modem
                wait_mm 40
            fi
            log "after $i s: modem ${N:-none}, state $STATE"
            echo $LOCK > /sys/power/wake_unlock
            ims_since=0
            ims_next=0
            continue
            ;;
    esac
    mm_tries=0

    # Calls: only with a modem on LTE or 5G, and only if the daemon has not moved for 40 s
    case "$STATE:$TECH" in
        registered:lte | connected:lte | registered:5gnr | connected:5gnr) ;;
        *) ims_since=0; continue ;;
    esac
    case "$ims" in
        waiting | waiting_modem | "") ;;
        *)
            # Ended by itself, not by vendor.spartan-ims-end
            if [ "$(getprop init.svc.vendor.spartan-imsdcm-auto)" != stopped ] ||
               [ "$(getprop vendor.spartan.ims.stop)" = 1 ]; then
                ims_since=0
                continue
            fi
            ;;
    esac
    [ "$ims_since" = 0 ] && ims_since=$t
    [ $((t - ims_since)) -ge 40 ] && [ "$t" -ge "$ims_next" ] || continue
    ims_tries=$((ims_tries + 1))
    ims_next=$((t + $(pause $ims_tries)))
    ims_since=0
    log "modem on $TECH, but the call daemon doesn't work ($ims): restart no. $ims_tries"
    stop vendor.spartan-imsdcm-auto
    sleep 1
    start vendor.spartan-imsdcm-auto
done
