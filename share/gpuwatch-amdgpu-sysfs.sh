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
        # Peak-sample gpu_busy_percent over ~800ms. amdgpu workloads from
        # llama.cpp/ROCm compute shaders and desktop compositing are bursty
        # at sub-second scale; a single snapshot per emit cycle misses them
        # (btop/inference-atlas catch bursts because they poll every ~1 Hz).
        if [ -r "$cardpath/gpu_busy_percent" ]; then
            gpuBusy=0
            for _ in 1 2 3 4 5 6 7 8; do
                v=$(cat "$cardpath/gpu_busy_percent" 2>/dev/null)
                case "$v" in
                    ''|*[!0-9]*) ;;
                    *) [ "$v" -gt "$gpuBusy" ] 2>/dev/null && gpuBusy="$v" ;;
                esac
                sleep 0.1
            done
        fi

        # amdgpu `unique_id` is datacenter-only (MI100+, Instinct). Consumer
        # cards (Polaris, Navi, RDNA, RX series) don't have it. Fall back
        # to the PCI address so the UUID stays stable across reboots and
        # is honest about what identifies the card, instead of leaving an
        # empty string that the GpuSource layer would paper over with a
        # synthetic `amd-<sourceId>-<index>`.
        uniqueId=""
        [ -r "$cardpath/unique_id" ] && uniqueId=$(cat "$cardpath/unique_id" 2>/dev/null)
        if [ -z "$uniqueId" ] && [ -n "$pci" ]; then
            uniqueId="GPU-pci-$pci"
        fi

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

# Convert a kernel drm-* fdinfo size string ("520 KiB", "2 MiB", "1 GiB",
# a bare byte count) to a KiB integer. Returns empty on parse failure.
fdinfo_kib() {
    awk 'BEGIN{n=0}
         {
             v=$1; u=$2
             if (v !~ /^[0-9.]+$/) exit
             if      (u == "KiB") k = v
             else if (u == "MiB") k = v * 1024
             else if (u == "GiB") k = v * 1024 * 1024
             else if (u == "TiB") k = v * 1024 * 1024 * 1024
             else if (u == "")    k = v / 1024
             else exit
             printf "%d", k
         }' <<< "$1"
}

# Emit one process-list frame. Builds a renderDN → cardIndex map from
# sysfs, then walks /proc/*/fd/* for links into /dev/dri/renderD*,
# attributes each FD to its card, and reads VRAM usage from the
# corresponding fdinfo (drm-total-vram). Multiple FDs for the same
# drm-client-id share one GPU context, so the walker sums VRAM per
# (pid, client-id) once and then totals per pid for the frame.
# Non-amdgpu render nodes (e.g. NVIDIA Prime-offload) are skipped by
# the vendor filter.
emit_pids() {
    printf '{"gpuwatch_amdgpu_sysfs_pids":{"pids":['
    first=1
    rmap_names=""
    rmap_idx=""
    rmap_uuid=""
    for rpath in /sys/class/drm/renderD*/device; do
        [ -e "$rpath" ] || continue
        rvendor=$(cat "$rpath/vendor" 2>/dev/null)
        [ "$rvendor" = "0x1002" ] || continue
        rname=$(basename "$(dirname "$rpath")")
        rdev=$(readlink -f "$rpath")
        # Reconstruct the same uniqueId the metrics frame uses so the
        # Qt side can key processes to their card by UUID. Prefer the
        # datacenter unique_id when present; otherwise fall back to
        # the PCI slug "GPU-pci-<domain:bus:dev.fn>" — this exact
        # format is what parseAmdSysfs sets for consumer cards, and
        # GpuSource::emitWithProcs matches rows to procs on it.
        uniq=""
        [ -r "$rpath/unique_id" ] && uniq=$(cat "$rpath/unique_id" 2>/dev/null)
        if [ -z "$uniq" ]; then
            pci_slug=$(basename "$(readlink -f "$rpath")")
            [ -n "$pci_slug" ] && uniq="GPU-pci-$pci_slug"
        fi
        # Shell field lists must stay space-separated; placeholder "-"
        # when uniq is somehow empty keeps columns aligned.
        [ -n "$uniq" ] || uniq="-"
        for cpath in /sys/class/drm/card*/device; do
            [ "$(readlink -f "$cpath" 2>/dev/null)" = "$rdev" ] || continue
            cidx=$(basename "$(dirname "$cpath")")
            cidx=${cidx#card}
            rmap_names="$rmap_names $rname"
            rmap_idx="$rmap_idx $cidx"
            rmap_uuid="$rmap_uuid $uniq"
            break
        done
    done

    # Two passes: first accumulate per (pid, renderNode, client-id) VRAM
    # into a flat list; then emit one JSON object per (pid, renderNode)
    # with summed VRAM over its unique client-ids.
    seen_pair=" "   # dedupe: pid:renderNode
    seen_ctx=" "    # dedupe: pid:renderNode:client-id
    # Lines: "pid cidx rname vram_kib comm"
    acc=""
    for fd in /proc/*/fd/*; do
        tgt=$(readlink "$fd" 2>/dev/null) || continue
        case "$tgt" in
            /dev/dri/renderD*) ;;
            *) continue ;;
        esac
        rname=$(basename "$tgt")
        cidx=""
        uniq=""
        i=0
        for n in $rmap_names; do
            i=$((i + 1))
            if [ "$n" = "$rname" ]; then
                cidx=$(echo "$rmap_idx" | awk -v k="$i" '{print $k}')
                uniq=$(echo "$rmap_uuid" | awk -v k="$i" '{print $k}')
                break
            fi
        done
        [ -n "$cidx" ] || continue
        pid=$(echo "$fd" | awk -F/ '{print $3}')
        fdnum=$(basename "$fd")
        fi_path="/proc/$pid/fdinfo/$fdnum"
        [ -r "$fi_path" ] || continue
        cid=$(awk -F':[ \t]+' '$1=="drm-client-id"{print $2; exit}' "$fi_path" 2>/dev/null)
        [ -n "$cid" ] || cid="fd${fdnum}"
        ctxkey=" ${pid}:${rname}:${cid} "
        case "$seen_ctx" in *"$ctxkey"*) continue;; esac
        seen_ctx="${seen_ctx}${pid}:${rname}:${cid} "
        vram_line=$(awk -F':[ \t]+' '$1=="drm-total-vram"{print $2; exit}' "$fi_path" 2>/dev/null)
        vram_kib=""
        [ -n "$vram_line" ] && vram_kib=$(fdinfo_kib "$vram_line")
        acc="${acc}${pid} ${cidx} ${rname} ${vram_kib:-0} ${uniq:--}"$'\n'
    done 2>/dev/null

    # Sum per (pid, renderNode) across unique client-ids.
    while IFS=' ' read -r pid cidx rname vk uniq; do
        [ -n "$pid" ] || continue
        key=" ${pid}:${rname} "
        case "$seen_pair" in *"$key"*) continue;; esac
        seen_pair="${seen_pair}${pid}:${rname} "
        total_kib=$(echo "$acc" | awk -v p="$pid" -v r="$rname" '
            $1==p && $3==r { s += $4 } END { print s+0 }')
        pname=""
        [ -r "/proc/$pid/comm" ] && pname=$(cat "/proc/$pid/comm" 2>/dev/null)
        [ "$first" = "1" ] || printf ','
        first=0
        # Emit the card's uniqueId per pid so the Qt side (which keys
        # processes-by-UUID in GpuSource::emitWithProcs) can attach
        # them to the right AMD row. Omit "-" placeholders.
        if [ -n "$uniq" ] && [ "$uniq" != "-" ]; then
            printf '{"pid":%s,"name":"%s","cardIndex":%s,"renderNode":"%s","uuid":"%s","vramKiB":%s}' \
                "$pid" "$(json_str "$pname")" "$cidx" "$rname" \
                "$(json_str "$uniq")" "${total_kib:-0}"
        else
            printf '{"pid":%s,"name":"%s","cardIndex":%s,"renderNode":"%s","vramKiB":%s}' \
                "$pid" "$(json_str "$pname")" "$cidx" "$rname" "${total_kib:-0}"
        fi
    done <<< "$acc"
    printf ']}}\n'
}

# emit_pids walks /proc/*/fd/* and costs ~10s on busy hosts; running it
# every iteration pins the metric cadence to ~11s and hides AMD bursts.
# Decouple: metrics every tick (~1s cycle plus peak-sample overhead),
# pid list every PIDS_EVERY ticks.
PIDS_EVERY=10
iter=0
while :; do
    emit_metrics
    if [ $((iter % PIDS_EVERY)) -eq 0 ]; then
        emit_pids
    fi
    iter=$((iter + 1))
    sleep 1
done
