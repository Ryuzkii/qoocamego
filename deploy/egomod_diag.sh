#!/bin/sh
# QooCam EGO Hardware Power, Thermal & Pipeline Profiler (/customer/bin/egomod_diag.sh)
# Automatically writes a structured diagnostic report to /mnt/mmc/egomod_diag.txt
# Disable at any time by creating an empty file /mnt/mmc/egomod_nodiag on SD card.

OUT="/mnt/mmc/egomod_diag.txt"
PREV="/mnt/mmc/egomod_diag_prev.txt"

# Wait for SD card mount (up to 30s)
WAIT=0
while [ ! -d /mnt/mmc ] || ! grep -q " /mnt/mmc " /proc/mounts; do
    sleep 1
    WAIT=$((WAIT + 1))
    [ $WAIT -ge 30 ] && exit 0
done

# Respect disable flag
if [ -e /mnt/mmc/egomod_nodiag ] || [ -e /data/egomod_nodiag ]; then
    exit 0
fi

# Wait until camera boot has settled (~14s uptime)
UP=$(awk '{printf "%d", $1}' /proc/uptime 2>/dev/null)
[ -z "$UP" ] && UP=0
if [ "$UP" -lt 14 ]; then
    sleep $((14 - UP))
fi

# Rotate previous report
[ -e "$OUT" ] && mv -f "$OUT" "$PREV" 2>/dev/null

log() {
    printf "%s\n" "$*" >> "$OUT"
}

section() {
    printf "\n================================================================\n" >> "$OUT"
    printf "### %s (uptime=%ss)\n" "$1" "$(awk '{printf "%.1f", $1}' /proc/uptime 2>/dev/null)" >> "$OUT"
    printf "================================================================\n" >> "$OUT"
}

read_val() {
    if [ -r "$1" ]; then
        cat "$1" 2>/dev/null | tr '\n' ' ' | sed 's/[[:space:]]*$//'
    else
        printf "N/A"
    fi
}

sample_power_line() {
    TAG="$1"
    UP_S=$(awk '{printf "%.0f", $1}' /proc/uptime 2>/dev/null)
    V_UV=$(read_val /sys/class/power_supply/axp216_bat/voltage_now)
    I_UA=$(read_val /sys/class/power_supply/axp216_bat/current_now)
    CAP=$(read_val /sys/class/power_supply/axp216_bat/capacity)
    ST=$(read_val /sys/class/power_supply/axp216_bat/status)
    BTEMP=$(read_val /sys/class/power_supply/axp216_bat/temp)
    USB=$(read_val /sys/class/power_supply/axp216_usb/present)
    SOCT=$(read_val /sys/devices/virtual/mstar/msys/TEMP_R)
    FREQ=$(read_val /sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq)
    GOV=$(read_val /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor)

    # Compute mV, mA, mW safely using awk (handles uV/mV units robustly)
    PWR=$(awk -v v="$V_UV" -v i="$I_UA" 'BEGIN{
        vn = v + 0; inow = i + 0;
        if (vn > 100000) vmv = vn / 1000.0; else vmv = vn;
        if (inow > 10000 || inow < -10000) ima = inow / 1000.0; else ima = inow;
        pmw = (vmv * ima) / 1000.0;
        printf "V=%.0fmV(raw=%s) I=%.1fmA(raw=%s) P=%.0fmW", vmv, v, ima, i, pmw;
    }')

    # PWM backlight duty if available
    PWM_INFO=""
    for p in /sys/devices/soc0/soc/1f203200.pwm/pwm/pwmchip*/pwm*/duty_cycle /sys/class/pwm/pwmchip*/pwm*/duty_cycle; do
        if [ -r "$p" ]; then
            PWM_INFO="pwm=$(cat "$p" 2>/dev/null)"
            break
        fi
    done

    log "[$TAG t=${UP_S}s] $PWR | Cap=${CAP}% St=${ST} USB=${USB} | BatT=${BTEMP} SoCT=[${SOCT}] | CPUFreq=${FREQ}(${GOV}) ${PWM_INFO}"
}

snapshot_threads() {
    OUT_FILE="$1"
    : > "$OUT_FILE"
    for pdir in /proc/[0-9]*; do
        pid=${pdir#/proc/}
        [ -r "$pdir/comm" ] || continue
        pcomm=$(cat "$pdir/comm" 2>/dev/null | tr ' \t\n' '___')
        for tdir in "$pdir"/task/[0-9]*; do
            [ -r "$tdir/stat" ] || continue
            tid=${tdir##*/}
            tcomm=$(cat "$tdir/comm" 2>/dev/null | tr ' \t\n' '___')
            # Parse utime (field 14) and stime (field 15) safely after LAST ')'
            awk -v pid="$pid" -v tid="$tid" -v pc="$pcomm" -v tc="$tcomm" '{
                if (!sub(/^.*\) /, "")) next;
                if (NF >= 13) {
                    printf "%s %s %s %s %d %d\n", pid, tid, pc, tc, $12+0, $13+0;
                }
            }' "$tdir/stat" 2>/dev/null >> "$OUT_FILE"
        done
    done
}

delta_profile_5s() {
    PHASE="$1"
    section "5-SECOND DELTA PROFILE: $PHASE"
    sample_power_line "${PHASE}_START"

    cp /proc/stat /tmp/_diag_stat1 2>/dev/null
    cp /proc/interrupts /tmp/_diag_irq1 2>/dev/null
    snapshot_threads /tmp/_diag_thr1

    sleep 5

    cp /proc/stat /tmp/_diag_stat2 2>/dev/null
    cp /proc/interrupts /tmp/_diag_irq2 2>/dev/null
    snapshot_threads /tmp/_diag_thr2

    sample_power_line "${PHASE}_END"

    log ""
    log "--- CPU Utilization (5s delta from /proc/stat) ---"
    awk '
        FNR==NR {
            if ($1 ~ /^cpu/) {
                for (i=2; i<=NF; i++) s1[$1,i] = $i + 0;
                nf[$1] = NF;
                order[++cnt] = $1;
            }
            next;
        }
        $1 ~ /^cpu/ {
            k = $1;
            tot = 0;
            for (i=2; i<=NF; i++) {
                d[i] = ($i + 0) - s1[k,i];
                tot += d[i];
            }
            if (tot <= 0) tot = 1;
            usr = (d[2] + d[3]) * 100.0 / tot;
            sys = d[4] * 100.0 / tot;
            idl = d[5] * 100.0 / tot;
            iow = d[6] * 100.0 / tot;
            irq = d[7] * 100.0 / tot;
            sirq = d[8] * 100.0 / tot;
            busy = 100.0 - idl;
            printf "  %-5s busy=%5.1f%%  (usr=%4.1f%% sys=%4.1f%% irq=%4.1f%% sirq=%4.1f%% iow=%4.1f%% idle=%5.1f%%)\n",
                   k, busy, usr, sys, irq, sirq, iow, idl;
        }
    ' /tmp/_diag_stat1 /tmp/_diag_stat2 >> "$OUT"

    log ""
    log "--- Top 25 Threads by CPU% (5s delta, 100% = 1 core) ---"
    awk '
        FNR==NR {
            key = $1 ":" $2;
            u1[key] = $5 + 0;
            s1[key] = $6 + 0;
            next;
        }
        {
            key = $1 ":" $2;
            du = ($5 + 0) - u1[key];
            ds = ($6 + 0) - s1[key];
            dt = du + ds;
            if (dt > 0) {
                # Assuming HZ=100 -> 5s = 500 jiffies per core
                pct = dt * 100.0 / 500.0;
                printf "%6.2f%%  pid=%-5s tid=%-5s proc=%-14s thr=%-18s (u=%d s=%d jiff)\n",
                       pct, $1, $2, $3, $4, du, ds;
            }
        }
    ' /tmp/_diag_thr1 /tmp/_diag_thr2 | sort -rn | head -n 25 >> "$OUT"

    log ""
    log "--- Top 20 Interrupts/sec (5s delta from /proc/interrupts) ---"
    awk '
        FNR==NR {
            if ($1 ~ /:$/) {
                id = $1;
                sum = 0;
                for (i=2; i<=NF; i++) {
                    if ($i ~ /^[0-9]+$/) sum += $i;
                    else break;
                }
                irq1[id] = sum;
            }
            next;
        }
        $1 ~ /:$/ {
            id = $1;
            sum = 0;
            desc = "";
            for (i=2; i<=NF; i++) {
                if ($i ~ /^[0-9]+$/ && desc == "") sum += $i;
                else desc = (desc == "" ? $i : desc " " $i);
            }
            d = sum - irq1[id];
            if (d > 0) {
                printf "%8.1f/s  irq=%-6s %s (delta=%d)\n", d / 5.0, id, desc, d;
            }
        }
    ' /tmp/_diag_irq1 /tmp/_diag_irq2 | sort -rn | head -n 20 >> "$OUT"

    rm -f /tmp/_diag_stat1 /tmp/_diag_stat2 /tmp/_diag_irq1 /tmp/_diag_irq2 /tmp/_diag_thr1 /tmp/_diag_thr2
    sync
}

dump_mi_pipelines() {
    TAG="$1"
    section "MI_MODULES PIPELINE SNAPSHOT: $TAG"
    for f in \
        /proc/mi_modules/mi_sensor/mi_sensor0 \
        /proc/mi_modules/mi_vif/mi_vif0 \
        /proc/mi_modules/mi_vif/mi_vif8 \
        /proc/mi_modules/mi_isp/mi_isp0 \
        /proc/mi_modules/mi_scl/mi_scl0 \
        /proc/mi_modules/mi_scl/mi_scl3 \
        /proc/mi_modules/mi_venc/mi_venc0 \
        /proc/mi_modules/mi_venc/mi_venc8 \
        /proc/mi_modules/mi_vdisp/mi_vdisp1 \
        /proc/mi_modules/mi_disp/mi_disp0 \
        /proc/mi_modules/mi_ai/mi_ai0 \
        /proc/mi_modules/mi_sys/mi_sys0; do
        [ -r "$f" ] || continue
        log "--- $f ---"
        head -n 65 "$f" 2>/dev/null >> "$OUT"
    done
    sync
}

# ==============================================================================
# MAIN DIAGNOSTIC EXECUTION
# ==============================================================================
cat <<EOF > "$OUT"
########################################################################
# QooCam EGO Power, Thermal & Pipeline Diagnostic Report
# Generated by egomod_diag.sh
# Tip: Keep idle in Shooting Preview for ~30s, then switch to Album
#      Playback around 35s-55s to compare both modes in one report!
########################################################################
EOF

section "1. SYSTEM, CPUFREQ, THERMAL & PMIC INVENTORY"
log "Kernel: $(cat /proc/version 2>/dev/null)"
log "Cmdline: $(cat /proc/cmdline 2>/dev/null)"
log "Uptime: $(cat /proc/uptime 2>/dev/null)"
log ""
log "--- /proc/cpuinfo ---"
cat /proc/cpuinfo 2>/dev/null >> "$OUT"
log ""
log "--- Memory (free + /proc/meminfo) ---"
free 2>/dev/null >> "$OUT"
head -n 16 /proc/meminfo 2>/dev/null >> "$OUT"

log ""
log "--- CPUFreq / CPUIdle Nodes ---"
for c in /sys/devices/system/cpu/cpu[0-9]*; do
    log "CPU dir: $c online=$(read_val "$c/online")"
    if [ -d "$c/cpufreq" ]; then
        for f in "$c"/cpufreq/*; do
            [ -r "$f" ] && log "  $(basename "$f") = $(read_val "$f")"
        done
    else
        log "  (no cpufreq directory)"
    fi
    if [ -d "$c/cpuidle" ]; then
        for st in "$c"/cpuidle/state*; do
            [ -d "$st" ] && log "  cpuidle/$(basename "$st"): name=$(read_val "$st/name") usage=$(read_val "$st/usage") time=$(read_val "$st/time")"
        done
    fi
done

log ""
log "--- MStar/SigmaStar /sys/devices/virtual/mstar/msys ---"
ls -la /sys/devices/virtual/mstar/msys/ 2>/dev/null >> "$OUT"
for f in /sys/devices/virtual/mstar/msys/*; do
    [ -f "$f" ] && [ -r "$f" ] || continue
    bn=$(basename "$f")
    case "$bn" in
        TEMP_R|booting_time|*freq*|*clk*|*volt*|*power*|*dmem*|*miu*|*bw*)
            log "  $bn = $(head -n 5 "$f" 2>/dev/null | tr '\n' ' ')"
            ;;
    esac
done

log ""
log "--- Power Supply (AXP216 PMIC) ---"
for psdir in /sys/class/power_supply/*; do
    [ -d "$psdir" ] || continue
    log "Supply: $psdir"
    for f in "$psdir"/*; do
        [ -f "$f" ] && [ -r "$f" ] || continue
        bn=$(basename "$f")
        [ "$bn" = "uevent" ] && continue
        log "  $bn = $(read_val "$f")"
    done
done

log ""
log "--- PWM / Backlight ---"
find /sys/devices/soc0/soc/1f203200.pwm /sys/class/backlight /sys/class/pwm -maxdepth 4 2>/dev/null >> "$OUT"
for p in /sys/devices/soc0/soc/1f203200.pwm/pwm/pwmchip*/pwm*/* /sys/class/backlight/*/*; do
    [ -f "$p" ] && [ -r "$p" ] && log "  $p = $(read_val "$p")"
done

log ""
log "--- Network & Listening Ports (Wi-Fi / RTSP / Telnet) ---"
ifconfig -a 2>/dev/null >> "$OUT"
log ""
netstat -tulnp 2>/dev/null >> "$OUT"

log ""
log "--- Loaded Kernel Modules (lsmod sorted by size) ---"
lsmod 2>/dev/null | sort -k2 -rn >> "$OUT"

log ""
log "--- Running Processes (ps -w) ---"
ps -w 2>/dev/null >> "$OUT"

log ""
log "--- All /proc/mi_modules entries ---"
find /proc/mi_modules -maxdepth 2 2>/dev/null | sort >> "$OUT"
sync

# PHASE 1: Shooting Preview Baseline (T ~ +15s..+20s)
delta_profile_5s "PHASE1_SHOOTING_PREVIEW"
dump_mi_pipelines "PHASE1_SHOOTING_PREVIEW"

# Continuous timeline ticks (T ~ +25s..+40s)
section "POWER & THERMAL TIMELINE (Phase 1 -> Phase 2)"
for i in 1 2 3; do
    sleep 5
    sample_power_line "TICK_1_$i"
    sync
done

# PHASE 2: Second Full Snapshot (T ~ +45s..+50s, e.g. Album Playback or Video)
delta_profile_5s "PHASE2_MID_RUN"
dump_mi_pipelines "PHASE2_MID_RUN"

# Continuous timeline ticks (T ~ +55s..+70s)
section "POWER & THERMAL TIMELINE (Phase 2 -> Phase 3)"
for i in 1 2 3; do
    sleep 5
    sample_power_line "TICK_2_$i"
    sync
done

# PHASE 3: Third Snapshot (T ~ +75s..+80s)
delta_profile_5s "PHASE3_LATE_RUN"

section "EGOMOD LOGS & DMESG TAIL"
log "--- /tmp/egomod_eagle.log (last 40 lines) ---"
tail -n 40 /tmp/egomod_eagle.log 2>/dev/null >> "$OUT"
log ""
log "--- /tmp/egomod_cardv.log (last 40 lines) ---"
tail -n 40 /tmp/egomod_cardv.log 2>/dev/null >> "$OUT"
log ""
log "--- dmesg (last 60 lines) ---"
dmesg 2>/dev/null | tail -n 60 >> "$OUT"

log ""
log "=== EGOMOD DIAGNOSTIC COMPLETE ==="
sync
exit 0
