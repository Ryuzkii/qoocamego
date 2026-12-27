#!/bin/sh
# QooCam EGO System-Level Power & Thermal Optimizer (/customer/bin/egomod_power.sh)
# Reads /data/egomod.conf and applies safe kernel/DVFS/module power savings after boot settles.

CFG="/data/egomod.conf"

get_cfg() {
    KEY="$1"
    DEF="$2"
    if [ -r "$CFG" ]; then
        VAL=$(awk -F= -v k="$KEY" '
            /^[[:space:]]*#/ { next }
            {
                kk = $1; gsub(/^[[:space:]]+|[[:space:]]+$/, "", kk);
                if (kk == k) {
                    vv = $2; sub(/#.*/, "", vv); gsub(/^[[:space:]]+|[[:space:]]+$/, "", vv);
                    print vv; exit;
                }
            }
        ' "$CFG" 2>/dev/null)
        [ -n "$VAL" ] && { echo "$VAL"; return; }
    fi
    echo "$DEF"
}

ENABLE_DVFS=$(get_cfg enable_cpu_dvfs 1)
CPU_MIN=$(get_cfg cpu_min_khz 400000)
CPU_MAX=$(get_cfg cpu_max_khz 800000)
ENABLE_CLEANUP=$(get_cfg enable_sys_cleanup 1)
UNLOAD_WIFI=$(get_cfg unload_unused_wifi 0)

# Wait until boot finishes initializing (~9s uptime) so we never interfere with cardv/eagle bringup
UP=$(awk '{printf "%d", $1}' /proc/uptime 2>/dev/null)
[ -z "$UP" ] && UP=0
if [ "$UP" -lt 9 ]; then
    sleep $((9 - UP))
fi

# 1. Unlock CPU DVFS (stock firmware locks scaling_min_freq=scaling_max_freq=800000!)
if [ "$ENABLE_DVFS" = "1" ] && [ -d /sys/devices/system/cpu/cpu0/cpufreq ]; then
    for cpu in /sys/devices/system/cpu/cpu[0-9]*/cpufreq; do
        [ -w "$cpu/scaling_min_freq" ] && echo "$CPU_MIN" > "$cpu/scaling_min_freq" 2>/dev/null
        [ -w "$cpu/scaling_max_freq" ] && echo "$CPU_MAX" > "$cpu/scaling_max_freq" 2>/dev/null
        [ -w "$cpu/scaling_governor" ] && echo "ondemand" > "$cpu/scaling_governor" 2>/dev/null
    done
    # Tune ondemand governor for smooth low-power scaling
    OD="/sys/devices/system/cpu/cpufreq/ondemand"
    if [ -d "$OD" ]; then
        [ -w "$OD/up_threshold" ]         && echo 80     > "$OD/up_threshold" 2>/dev/null
        [ -w "$OD/sampling_rate" ]        && echo 100000 > "$OD/sampling_rate" 2>/dev/null
        [ -w "$OD/sampling_down_factor" ] && echo 1      > "$OD/sampling_down_factor" 2>/dev/null
    fi
fi

# 2. Silence kernel & MI debug spam + shut down phantom hardware/unused modules
if [ "$ENABLE_CLEANUP" = "1" ]; then
    # Silence UART printk & MI module debug logs (eliminates ~600/s ms_serial IRQ spam)
    echo "1 1 1 1" > /proc/sys/kernel/printk 2>/dev/null
    for dl in /proc/mi_modules/*/debug_level; do
        [ -w "$dl" ] && echo 0 > "$dl" 2>/dev/null
    done

    # Shut down phantom Ethernet controllers (camera has no RJ45 ports!)
    ifconfig eth0 down 2>/dev/null
    ifconfig eth1 down 2>/dev/null

    # Unload strictly unused standard Linux FS modules (NEVER rmmod SigmaStar mi_* modules — mi_ipu leaks IRQ -> Kernel Oops!)
    for mod in nfsv3 nfsv2 nfs lockd sunrpc grace ntfs; do
        rmmod "$mod" 2>/dev/null
    done
fi

# 3. Optional extreme Wi-Fi unload if wlan0 is DOWN and user explicitly enabled unload_unused_wifi=1
if [ "$UNLOAD_WIFI" = "1" ]; then
    if ! ifconfig wlan0 2>/dev/null | grep -q "UP "; then
        rmmod bcmdhd 2>/dev/null
    fi
fi

exit 0
