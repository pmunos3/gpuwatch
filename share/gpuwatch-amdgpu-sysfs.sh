#!/usr/bin/env bash
# gpuwatch AMD sysfs emitter — one JSON object per metric or process frame.
#
# Used by GpuSource when:
#   - rocm-smi is missing, or
#   - rocm-smi runs but reports no card* entries (Polaris/gfx803 and
#     anything else ROCm no longer supports).
#
# Mixed-vendor hosts (b550: 3× RTX 3060 + 1× RX 550 LP) reach here via
# the AMD source only; NVIDIA cards are owned by the NVIDIA source.
#
# JSON shapes emitted, one per line, framed by the brace-depth splitter
# in GpuSource::processJsonFrames:
#   {"gpuwatch_amdgpu_sysfs":{"cards":[...]}}
#   {"gpuwatch_amdgpu_sysfs_pids":{"pids":[...]}}
#
# No external dependencies beyond coreutils + awk. No sudo required —
# every file read lives under /sys and /proc and is world-readable by
# the amdgpu kernel driver's default permissions.

set +e
trap 'trap - EXIT INT TERM; kill 0' EXIT INT TERM

RSMI=$(command -v rocm-smi 2>/dev/null)
HAVE_ROCM=0
if [ -n "$RSMI" ]; then
    # rocm-smi exits 0 on unsupported cards too; grep for an actual
    # card* key before trusting it.
    if "$RSMI" --showid -j 2>/dev/null | grep -q '"card[0-9]'; then
        HAVE_ROCM=1
    fi
fi

if [ "$HAVE_ROCM" = "1" ]; then
    # ROCm path matches v0.13.1–v0.19.x behaviour. The sudo-n fallback
    # covers container contexts and locked-down kernels where sensors
    # moved behind root since the kernel shipped.
    if sudo -n true 2>/dev/null; then
        RSMI="sudo -n $RSMI"
    fi
    while :; do
        $RSMI --showid --showproductname --showtemp --showuse --showmemuse \
              --showmeminfo vram --showpower --showuniqueid -j 2>/dev/null
        $RSMI --showpids -j 2>/dev/null || true
        echo
        sleep 1
    done
    exit 0
fi

# --- sysfs path -------------------------------------------------------

# Escape a string for JSON: backslash and double-quote. Newlines are
# unlikely here (card names, render-node names, process comms), but
# also stripped so one bad comm won't break a frame.
json_str() {
    printf '%s' "$1" | awk '{
        gsub(/\\/, "\\\\")
        gsub(/"/, "\\\"")
        gsub(/[\r\n\t]/, " ")
        printf "%s", $0
    }'
}

# Print the number verbatim if it looks like one, otherwise `null`.
# Keeps the JSON valid when a sensor is missing or reads back as empty.
num_or_null() {
    case "$1" in
        ''|*[!0-9.-]*) printf 'null' ;;
        *)             printf '%s' "$1" ;;
    esac
}

# Emit one metrics frame with one object per amdgpu card.
emit_metrics() {
    printf '{"gpuwatch_amdgpu_sysfs":{"cards":['
    first=1
    for cardpath in /sys/class/drm/card*/device; do
        [ -r "$cardpath/vendor" ] || continue
        vendor=$(cat "$cardpath/vendor" 2>/dev/null)
        [ "$vendor" = "0x1002" ] || continue

        cardname=$(basename "$(dirname "$cardpath")")
        idx=${cardname#card}
        devpath=$(readlink -f "$cardpath")
        pci=$(basename "$devpath")

        # lspci -mm quotes each field; the device description is field 6.
        # On Polaris this looks like: Lexa PRO [Radeon 540/540X/.../RX 550...]
        name=$(LC_ALL=C lspci -mm -s "$pci" 2>/dev/null | awk -F'"' '{print $6}')
        [ -z "$name" ] && name="AMD GPU"

        # amdgpu drops exactly one hwmon subdir per card.
        hwmon=""
        for h in "$cardpath"/hwmon/hwmon*; do
            [ -d "$h" ] && hwmon="$h" && break
        done

        tempC=""; powerW=""; fanRpm=""; pwmVal=""; pwmMax=255
        if [ -n "$hwmon" ]; then
            if [ -r "$hwmon/temp1_input" ]; then
                t=$(cat "$hwmon/temp1_input")
                tempC=$(awk -v t="$t" 'BEGIN{printf "%.2f", t/1000}')
            fi
            # Prefer power1_average (continuous), fall back to power1_input.
            p=""
            [ -r "$hwmon/power1_average" ] && p=$(cat "$hwmon/power1_average")
            if [ -z "$p" ] && [ -r "$hwmon/power1_input" ]; then
                p=$(cat "$hwmon/power1_input")
            fi
            if [ -n "$p" ]; then
                powerW=$(awk -v p="$p" 'BEGIN{printf "%.2f", p/1000000}')
            fi
            # fan1_input returns -EINVAL when the fan has stopped
            # (passive-cooled cards and spin-down idle states). Swallow
            # stderr and let fanRpm stay unset so JSON emits `null`.
            [ -r "$hwmon/fan1_input" ] && fanRpm=$(cat "$hwmon/fan1_input" 2>/dev/null)
            [ -r "$hwmon/pwm1"       ] && pwmVal=$(cat "$hwmon/pwm1" 2>/dev/null)
            [ -r "$hwmon/pwm1_max"   ] && pwmMax=$(cat "$hwmon/pwm1_max" 2>/dev/null)
        fi
        pwmPct=""
        if [ -n "$pwmVal" ] && [ "${pwmMax:-0}" -gt 0 ] 2>/dev/null; then
            pwmPct=$(awk -v v="$pwmVal" -v m="$pwmMax" 'BEGIN{printf "%d", (v*100)/m}')
        fi

        vramTotal=0; vramUsed=0; gpuBusy=""
        [ -r "$cardpath/mem_info_vram_total" ] && vramTotal=$(cat "$cardpath/mem_info_vram_total")
        [ -r "$cardpath/mem_info_vram_used"  ] && vramUsed=$(cat "$cardpath/mem_info_vram_used")
        [ -r "$cardpath/gpu_busy_percent"    ] && gpuBusy=$(cat "$cardpath/gpu_busy_percent")

        uniqueId=""
        [ -r "$cardpath/unique_id" ] && uniqueId=$(cat "$cardpath/unique_id" 2>/dev/null)

        # Walk /sys/class/drm/renderD*/device looking for the symlink that
        # resolves to the same device path; that's the card's render node.
        renderN=""
        for r in /sys/class/drm/renderD*/device; do
            [ -e "$r" ] || continue
            if [ "$(readlink -f "$r")" = "$devpath" ]; then
                renderN=$(basename "$(dirname "$r")")
                break
            fi
        done

        [ "$first" = "1" ] || printf ','
        first=0
        printf '{"index":%s,"pci":"%s","name":"%s","driver":"amdgpu","rocm":false' \
            "$idx" "$pci" "$(json_str "$name")"
        printf ',"tempC":%s,"powerW":%s,"fanRpm":%s,"pwmPct":%s,"pwmMax":%s' \
            "$(num_or_null "$tempC")" "$(num_or_null "$powerW")" \
            "$(num_or_null "$fanRpm")" "$(num_or_null "$pwmPct")" \
            "$(num_or_null "$pwmMax")"
        printf ',"vramTotalB":%s,"vramUsedB":%s,"gpuBusyPct":%s' \
            "$(num_or_null "$vramTotal")" "$(num_or_null "$vramUsed")" \
            "$(num_or_null "$gpuBusy")"
        printf ',"uniqueId":"%s","renderNode":"%s"}' \
            "$(json_str "$uniqueId")" "$(json_str "$renderN")"
    done
    printf ']}}\n'
}

# Emit one process-list frame. Builds a renderDN → cardIndex map from
# sysfs, then walks /proc/*/fd/* for links into /dev/dri/renderD* and
# attributes each hit to its card. Non-amdgpu render nodes (e.g. an
# NVIDIA Prime-render-offload node) are skipped by the vendor filter
# on the map; a client holding only such a node will not appear.
emit_pids() {
    printf '{"gpuwatch_amdgpu_sysfs_pids":{"pids":['
    first=1
    rmap_names=""
    rmap_idx=""
    for rpath in /sys/class/drm/renderD*/device; do
        [ -e "$rpath" ] || continue
        rvendor=$(cat "$rpath/vendor" 2>/dev/null)
        [ "$rvendor" = "0x1002" ] || continue
        rname=$(basename "$(dirname "$rpath")")
        rdev=$(readlink -f "$rpath")
        for cpath in /sys/class/drm/card*/device; do
            [ "$(readlink -f "$cpath" 2>/dev/null)" = "$rdev" ] || continue
            cidx=$(basename "$(dirname "$cpath")")
            cidx=${cidx#card}
            rmap_names="$rmap_names $rname"
            rmap_idx="$rmap_idx $cidx"
            break
        done
    done

    # Dedupe on (pid,renderNode): one process holds one FD per EGL
    # surface and compositor swapchain, so the raw /proc walk will
    # list each Hyprland/Xwayland/electron several times. Tracking the
    # seen pairs in a space-separated string keeps POSIX-portable.
    seen=" "
    for fd in /proc/*/fd/*; do
        tgt=$(readlink "$fd" 2>/dev/null) || continue
        case "$tgt" in
            /dev/dri/renderD*) ;;
            *) continue ;;
        esac
        rname=$(basename "$tgt")
        cidx=""
        i=0
        for n in $rmap_names; do
            i=$((i + 1))
            if [ "$n" = "$rname" ]; then
                cidx=$(echo "$rmap_idx" | awk -v k="$i" '{print $k}')
                break
            fi
        done
        [ -n "$cidx" ] || continue
        pid=$(echo "$fd" | awk -F/ '{print $3}')
        key=" ${pid}:${rname} "
        case "$seen" in *"$key"*) continue;; esac
        seen="${seen}${pid}:${rname} "
        pname=""
        [ -r "/proc/$pid/comm" ] && pname=$(cat "/proc/$pid/comm" 2>/dev/null)
        [ "$first" = "1" ] || printf ','
        first=0
        printf '{"pid":%s,"name":"%s","cardIndex":%s,"renderNode":"%s"}' \
            "$pid" "$(json_str "$pname")" "$cidx" "$rname"
    done 2>/dev/null
    printf ']}}\n'
}

while :; do
    emit_metrics
    emit_pids
    sleep 1
done
