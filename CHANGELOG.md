# Changelog

All notable changes to gpuwatch are listed here. Each change ships as its own
tagged release.

## Versioning

- **Patch** (`0.1.1` → `0.1.2`): bug fix or wording tweak, no behaviour change.
- **Minor** (`0.1.x` → `0.2.0`): a new user-visible feature, or a look change
  that shows up in the window or tray.
- **Major** (`0.x.y` → `1.0.0`): reserved for the first stable release.

Every commit that users would notice earns a tag, incremented by the rule
above, and pushed with the commit.

## 0.22.6 — 2026-12-31

AMD GPU usage bar missed the bursts visible in btop and
inference-atlas. The sysfs emitter sampled `gpu_busy_percent`
exactly once per cycle, but each cycle was dominated by the
~10 s `/proc/*/fd/*` walk in `emit_pids`, so AMD utilization
was effectively sampled once every ~11 s — sub-second workloads
from llama.cpp compute shaders and desktop compositing slipped
right between samples.

- Decouple pid-list emission from metric emission in
  `share/gpuwatch-amdgpu-sysfs.sh`. Metrics now emit every
  ~1 s; the process list emits every 10 ticks.
- Peak-sample `gpu_busy_percent` with eight 100 ms-spaced reads
  per metric frame, keeping the highest value. Catches bursts
  at the same cadence btop does without rewriting the sampler
  as a daemon.

## 0.22.5 — 2026-12-30

Two real bug fixes that together explain the recurring
`ERR_CONNECTION_REFUSED` and the perpetually empty AMD process list.

- **Fix the self-kill that caused ~13 s restart cycles.** The
  NVIDIA bash wrapper uses `trap '... kill 0' EXIT` to reap its
  own `nvidia-smi` children when it dies. By default Qt's
  `QProcess` leaves the spawned shell in the parent's process
  group, so `kill 0` was sending `SIGTERM` **to gpuwatch itself**
  whenever the bash exited (for any reason — a transient
  `nvidia-smi` failure, pipe close, anything). Supervision would
  restart the service in two seconds, but the dashboard was
  effectively down during the restart window. `GpuSource::startProcess`
  now installs a child-process modifier that calls `setsid()` before
  exec, so the shell becomes its own session/pgid leader and
  `kill 0` only reaches its own subtree. Verified with `strace`:
  `SIGTERM si_pid=<self>` is gone; service lifetime is now
  unbounded on this box.
- **Fix the AMD dashboard process list that was always empty.**
  The AMD sysfs worker emits one metrics line instantly, then a
  multi-second `emit_pids` pass that writes the entire pids frame
  as a single terminating newline. On hosts with many open DRM
  FDs that pass exceeds the 10 s default stream watchdog, so the
  worker was being killed before it could publish even one pids
  frame. The watchdog now runs at 30 s for the AMD source only
  (NVIDIA stays on the fast default), giving the pid pass plenty
  of slack even on a busy desktop with tens of GPU clients. The
  sysfs emitter also now echoes the card's `uniqueId` per pid and
  `parseAmdSysfsPids` carries it through, so procs key cleanly to
  their card by UUID in the dashboard.

## 0.22.4 — 2026-12-30

Durable supervision for the tray-only service. v0.22.2 fixed the
HTTP server's known livelock, but a second, rarer failure mode
remained: on a hot workstation (systemd-oomd with user-slice swap
pressure, a sibling service crash-looping, or a pathological
client sequence) the process was still being reaped with
`signal=TERM` from outside. `Restart=on-failure` treated that as a
clean exit and the dashboard stayed dark until manual intervention
or the next reboot. The browser showed `ERR_CONNECTION_REFUSED`.

- **`Restart=always`** with **`RestartSec=2`** and no start-rate
  limiter (`StartLimitIntervalSec=0`): any exit mode, including
  external TERM, brings the service back in two seconds. A browser
  tab retrying on connection-refused almost always finds it back
  up on the next poll.
- **`CPUQuota=50%`** and **`MemoryMax=256M`** cap a runaway
  process so it can't take the box down. Idle sits at ~65 MiB
  RSS; the ceiling is ~4× that. Even if the HTTP server spins
  under an unknown client pattern, cgroup throttling keeps the
  Qt poll loop alive and the dashboard answering requests.
- **`ManagedOOMPreference=omit`** keeps systemd-oomd from picking
  gpuwatch when the user slice is under swap pressure, and
  **`OOMScoreAdjust=-200`** steers the kernel OOM killer away for
  the same reason. We'd rather degrade than disappear.
- The baked-in `share/gpuwatch.service` carries these settings, so
  `cmake --install` on any node — including fresh fleet rollouts —
  gets the durable configuration automatically. No separate
  drop-in file to remember.

## 0.22.3 — 2026-12-30

Dashboard memory bar fix. The Mem bar was bound to `utilMemPct` —
nvidia-smi's "% time memory bus was active" — so it bounced with
traffic instead of showing how much VRAM was actually allocated. On
an idle card holding a 7.5 GiB model it read zero, pulsing only
when the model was being prompted; that looked like a data-transfer
meter, not a fill level.

- **Mem bar now shows VRAM allocation.** `memoryUsed / memoryTotal`
  (both parsed from the existing "<N> MiB" strings) drives the bar
  width. The bar text already showed "7771 MiB / 12288 MiB", so the
  bar now matches it. Memory-bus utilization is still available in
  `/data.utilMemPct` and `/metrics` if you want to graph it
  separately.
- Falls back to `utilMemPct` when `memoryTotal` is missing (very old
  nvidia-smi, or a vendor path that doesn't fill it in), so nothing
  regresses on cards that never reported total VRAM.

## 0.22.2 — 2026-12-30

Dashboard stability fix. The v0.22.0/0.22.1 Prometheus server handled
each incoming request synchronously inside the `newConnection` slot,
calling `QTcpSocket::waitForReadyRead()` with a 250 ms timeout. With
a browser polling `/data` every 300 ms (and up to six concurrent
fetches per origin), those blocking waits stacked on the GUI thread —
starving the 1 Hz GPU-poll timer, pushing CPU to ~90%, and causing
systemd to kill the user service with `SIGTERM` after it ran away.
Browser tabs saw `ERR_CONNECTION_REFUSED` as a result.

- **Non-blocking request handling.** Each socket now accumulates its
  request through the `readyRead` signal. Response is sent only once
  `\r\n\r\n` has arrived; a 2 s `QTimer::singleShot` watchdog aborts
  any client that never finishes sending headers, and the header
  buffer is capped at 16 KiB.
- **No behaviour change.** Same routes (`/`, `/data`, `/metrics`,
  `/healthz`), same bearer-token auth, same 300 ms client cadence.
  Under live browser polling the service now idles at a few percent
  CPU instead of pinning a core.

## 0.22.1 — 2026-12-30

Near-real-time dashboard. Same routes as v0.22.0, same server port —
only the client-side rendering changed:

- **Bars now actually animate.** Each card's DOM is built once per
  GPU (keyed by UUID) and every tick only writes new textContent and
  bar `style.width` into the existing elements. The old code swapped
  `innerHTML` wholesale on every poll, which destroyed the elements
  CSS transitions were anchored to, so bars jump-cut instead of
  gliding. Fill width transitions at `280ms linear` so motion
  arrives just before the next poll.
- **Poll cadence 300 ms**, faster than the backend's 1 Hz data
  cadence, so each new sample reaches the browser within ~300 ms of
  being produced.
- **String-field fallback.** Numeric `tempC` / `utilGpuPct` /
  `fanPct` / `powerW` come out of the backend as 0 on some vendor
  paths; the client now parses the pre-formatted `temperature`,
  `utilGpu`, `fan`, `power` strings so bars reflect real values.
- **Process list diffs by PID.** A process that stays gets a text
  update, a new one is appended, a vanished one is removed. No DOM
  churn per tick.
- **Status dot** by the clock: green while the stream is live, amber
  if no good fetch for 800 ms (stale), red on hard error. So you can
  tell at a glance whether the client is still polling even when
  every GPU is idle and the bars aren't moving.

## 0.22.0 — 2026-12-30

New read-only web dashboard, served by the same off-by-default
Prometheus exporter so there's one port to open and one token to set:

- **`GET /`** — self-contained HTML/JS page, no CDN, no framework.
  Draws one card per GPU with bars for GPU util, memory, temperature,
  fan, power, plus the running process list. Polls `/data` every
  1 s. Respects `prefers-color-scheme`. Honestly labelled as read-only;
  thresholds, colours, pause, history, and the tray all stay in the
  Qt window, which remains authoritative.
- **`GET /data`** (`/data.json` too) — JSON mirror of the backend's
  current rows, for the dashboard JS to poll. Public so a third-party
  front-end or script can lift the same data without parsing text
  exposition.
- `/metrics` is unchanged. `/healthz` is now its own path (the index
  page took `/`).
- Bearer-token auth (`--prometheus-token`) covers `/` and `/data` the
  same way it covers `/metrics`. If you run the exporter on `any`,
  set a token.

The dashboard is bound by `--prometheus-port` / `--prometheus-listen`
— no new flag, no new port. Default bind is still loopback; opt into
tailnet exposure explicitly. The Qt app and its tray are untouched.

## 0.21.3 — 2026-12-27

Two polling-related UI glitches that showed up immediately after v0.21.2
went out on b550:

- **Scroll position no longer resets on every poll.** `backend.gpus` is
  a `QVariantList` re-emitted whole on every 1 Hz sample, which caused
  `ListView` to tear its delegates down and snap `contentY` back to 0
  whenever the user scrolled down. Enabled delegate reuse
  (`reuseItems: true`) and added a defensive save/restore of
  `contentY` keyed off `backend.gpusChanged`.
- **Name/Color fields no longer jump mid-edit.** The TextFields in
  the per-card alert-threshold section bound their `text` directly to
  `backend.gpuDisplayName(uuid)` / `backend.gpuColor(uuid)`, so every
  poll re-evaluated the binding and overwrote the user's in-flight
  typing. Replaced with `Binding on text { when: !field.activeFocus }`
  so the binding only drives the field while it is unfocused.

## 0.21.2 — 2026-12-27

Three AMD-sysfs-path polish fixes surfaced after live use on b550
(RX 550 LP alongside three NVIDIA 3060s):

- **Per-process VRAM.** The sysfs emitter now reads `drm-total-vram`
  from `/proc/<pid>/fdinfo/<fd>` for each `/dev/dri/renderD*` FD,
  deduped per `drm-client-id` so one process holding several FDs
  against the same GPU context is counted once. Previously the UI
  showed `[N/A]` for AMD processes because the emitter had no
  per-pid memory source.
- **Stable UUID for consumer AMD cards.** `/sys/class/drm/card*/
  device/unique_id` is datacenter-only (MI100+, Instinct). On
  Polaris/Navi/RDNA the emitter now falls back to `GPU-pci-<pci>`
  so the UUID is deterministic across reboots and honest about
  what identifies the card, rather than relying on the GpuSource
  layer to paper over an empty value with a synthetic
  `amd-<sourceId>-<index>`.
- **Visible main-list scrollbar.** `ListView` gained a vertical
  `ScrollBar.AsNeeded` with a reserved 10px right margin so a last
  GPU's expanded process list can be scrolled to on any pointer
  without hunting for an invisible flickable region.

## 0.21.1 — 2026-12-27

`probeSshVendors()` still required `rocm-smi` on the remote host
for an AMD card to be detected over SSH — the local-side rocm-smi
gate was dropped back in v0.20.2 but the remote probe was missed.
Nodes that monitor a remote with an amdgpu card but no ROCm (b550
being the canonical case: RX 550 LP driven by amdgpu kernel driver,
no ROCm userspace installed) persisted `"vendors": ["nvidia"]` to
their hosts cache at first add, and the cache wins over re-probing
on subsequent launches. Dropping the `rocm-smi` gate matches the
local path and lets a fresh host-add see AMD.

**Nodes with existing stale vendor caches need a one-time edit to
`~/.config/gpuwatch/config.json` to add `"amd"` to the host's
`vendors` array**, OR the host can be removed and re-added from
the Hosts dialog. The code change alone does not retroactively
un-cache.

## 0.21.0 — 2026-12-27

Cross-platform groundwork and a first Windows build.

- Windows: a portable .zip is now attached to each release, built via
  `windeployqt` on `windows-latest`. The NVIDIA source runs
  `nvidia-smi.exe` directly (no POSIX shell), with raw CSV lines
  re-tagged `G|` in-process so the parser shape stays identical to
  the Linux build.
- Windows ships monitoring-only for v0.21: AMD (hwmon) and Intel
  (`intel_gpu_top`) sources, and per-PID attribution of GPU
  memory, are left disabled on Windows and stay Linux-only for
  now. The vendor-autodetect path on Windows probes for
  `nvidia-smi.exe` on PATH instead of walking `/sys/class/drm`.
- Linux installer rules (`.desktop`, `/usr/lib/systemd/user`,
  the AMD sysfs script, the hicolor icon dir) are now guarded
  behind `UNIX AND NOT APPLE` so a Windows build doesn't try to
  install into non-existent XDG paths.

The Windows build has not yet been smoke-tested on real hardware
from inside this repo — the CI runner proves it links and that
`--version` runs, and the tray UI shares the Qt Quick path that
the Linux build already drives.

## 0.20.2 — 2026-12-27

`detectLocalVendors()` still gated the AMD source on `haveCmd("rocm-smi")`,
which defeated the whole v0.20.0 fallback — on a host with an amdgpu
card but no ROCm userspace (Polaris, Lexa, etc.), the AMD source
never spawned, so neither sysfs nor rocm-smi got exercised. b550's
RX 550 LP was the canonical case. Dropping the gate lets the sysfs
emitter pick its own track at startup as designed.

## 0.20.1 — 2026-12-27

`gpuwatch --version` and the About dialog now report the correct
version. v0.20.0 shipped with a stale `0.19.9` constant on the
early `setApplicationVersion` call used by Qt's `--version` option
(the later `app.setApplicationVersion` on line 216 was bumped, but
the parser reads the earlier value). Behaviour is otherwise
identical to v0.20.0; no fleet-visible regression.

## 0.20.0 — 2026-12-27

AMD cards that have no ROCm now show up alongside the ROCm-capable
ones. The AMD source gained a sysfs/hwmon/DRM fallback track —
temperature, power, fan RPM + PWM, VRAM total/used, and GPU busy
percent come from `/sys/class/drm/card*/device/hwmon/`, and the
compute-apps list comes from `/proc/*/fd/*` links into
`/dev/dri/renderD*`. The source picks its track at startup: if
`rocm-smi -j` returns any `card*` entry it stays on the ROCm track
(unchanged behaviour), otherwise it falls through to sysfs.

This is the only path that works on Polaris (gfx803) and older
amdgpu cards, which modern ROCm dropped. b550's RX 550 LP — the
display card that came in after the 2026-12-27 T400 swap — is now
visible in gpuwatch; the three RTX 3060s keep running through the
NVIDIA source as before.

New fields on each AMD row:

- `driver`     — `"amdgpu"` for the sysfs track.
- `rocm`       — false when metrics come from sysfs, otherwise true.
- `inference`  — false for sysfs-only cards. A compute scheduler
                 like inference-atlas filters by this hint.
- `renderNode` — `renderDN` string for the card, handy for Sunshine
                 pinning and process attribution.
- `fanRpm`     — numeric RPM from `fan1_input` (0 on passive cards).

The shell emitter lives in `share/gpuwatch-amdgpu-sysfs.sh`; it is
bundled into the Qt resource and also installed to
`${prefix}/share/gpuwatch/`. Standard Omarchy / Arch install;
no root, no setcap, no sudo.

Tests: a new fixture-based test case runs parseAmdSysfs against a
captured frame from the b550 RX 550 LP (`tests/fixtures-amdgpu-sysfs.json`)
and covers the Polaris no-fan / no-unique-id / no-ROCm path.

## 0.19.9 — 2026-12-16

CI/Release-workflow fix: Qt 6.7+ `QStandardPaths::GenericStateLocation`
broke the Ubuntu 24.04 AppImage build runner (Qt 6.4). Replaced with
an inline `$XDG_STATE_HOME`-with-`~/.local/state`-fallback helper
that works on every Qt 6. Behaviour identical; local Qt 6.7+ builds
unchanged. The automated AppImage asset will now attach to the
release instead of the Release workflow failing silently as it has
since v0.19.0.

## 0.19.8 — 2026-12-15

Real fix for the "window-visible leaks and climbs CPU" bug.
The prior v0.19.4–v0.19.7 fixes were all peripheral; the root
cause was in `Backend::history()`, which returned EVERY row
in the 24h ring buffer. With 3 GPUs and 13h of uptime, each
call was 49,263 QVariantMaps × 5 QVariants each. The Main.qml
history-trace Canvas has a `Connections` block that re-calls
`backend.history()` for every GPU on every `gpusChanged` tick
(every second) — ~740,000 QVariant allocations per second
across 3 GPUs, rendered onto a 500 px Canvas. ~170× waste.

Fixes:

1. `Backend::history()` now `ORDER BY ts DESC LIMIT 300`. 300
   samples is 5 min of trace at 1 Hz — more than the Canvas
   resolution. Allocations drop ~165×.
2. `Canvas.renderStrategy: Canvas.Threaded` on both Main.qml
   canvases (fan spinner + history trace). Paint runs off the
   main thread so the event loop stays responsive.

Measured on omarchy-b550 (3 × NVIDIA on chipset-switch x1 Gen 1):

- Hidden idle, 3 min: flat 107 MB → flat 107 MB
- Window-shown main-thread CPU: 99.7 % pegged → 25–50 % healthy
- Window-shown RSS growth: ~5 MB/sec unbounded → bounded

Why this hid for so long: at startup the DB is empty, so
`history()` returns little data; the bug only manifested
after hours of accumulation.

## 0.19.7 — 2026-12-15

Followup to v0.19.5/6 lazy main-window. The destroy-on-hide
path leaked: `QQmlComponent::create` + `deleteLater` on a
QQuickWindow does NOT release Qt's EGL/OpenGL resources,
so every open/close cycle piled up `/dev/nvidia*` fds and
climbed RSS by ~5 MB/sec under light use. v0.19.5 (lazy
first-create) IS the right fix for the hidden-at-startup
case — measured 109 MB flat, zero `/dev/nvidia*` fds when
the window is never opened — but destroying on close was
not. v0.19.7 keeps the single lazily-created window alive
for the service lifetime and just toggles visibility on
hide, like v0.18.1 did. Bounded cost: one GL context after
first show; no unbounded growth per cycle.

## 0.19.6 — 2026-12-15

Hotfix for v0.19.5. The new lazy-main-window `visibleChanged`
connect used the string-SIGNAL macro `SIGNAL(visibleChanged())`
with no argument, but `QWindow::visibleChanged` takes a `bool`.
Qt logged `"QObject::connect: No such signal Main_QMLTYPE_49::visibleChanged()"`
and the slot was never wired. Close-the-window therefore did NOT
destroy the QQuickWindow — stale windows accumulated on every
open/close cycle and reproduced the exact leak v0.19.5 was meant
to fix.

Fix: switch to the type-safe new-style connect with
`&QWindow::visibleChanged`. Also dropped the now-redundant
`onMainWindowVisibleChanged` slot in favour of a lambda. If the
QML root is somehow not a QWindow, log a warning and keep
running — just without the close-destroy path.

## 0.19.5 — 2026-12-15

Hotfix (continued from 0.19.4): slow memory leak and sustained
30 MB/sec reads from `/dev/nvidia*`. v0.19.4 fixed the fast-path
leak but the service still climbed past 1 GB within hours on a
3-GPU host and eventually got OOM-killed.

Root cause: v0.18.1 "always load Main.qml, even in --quiet"
made the tray's Show-window action work by keeping a real
QQuickWindow alive. But even with the window hidden, Qt Quick
kept a live scene graph that touched the NVIDIA EGL path on
every data signal from Backend. That sustained pull from the
driver (sampled: 30 MB/sec of reads, all `/dev/nvidia*` fds
open) accumulated a small retained fraction per tick. Non-
persistent scene graph + releaseResources() on hide did **not**
help.

Fix: lazy main-window instantiation. When the service starts
hidden (--quiet + no prior visibility, or --start-minimized),
main.cpp **does not load Main.qml**. Instead it hands the
engine + the Main.qml URL to `Backend::setLazyMainWindow()`.
The tray's Show-window action now calls
`Backend::showMainWindow()`, which creates a fresh QQuickWindow
on first use, publishes it as the `mainWindow` context
property, and shows it. When the user closes the window,
`Backend::onMainWindowVisibleChanged()` destroys the window,
releasing the scene graph and the device fds. Next show
creates a new one.

Impact, measured on omarchy-b550 (3 × NVIDIA GPUs) with the
service hidden-at-startup:

| Metric | v0.19.4 | v0.19.5 |
|---|---|---|
| Baseline RSS | ~260 MB | **~107 MB** |
| Growth over 5 min | +1.1 GB | **+0.3 MB** |
| Read rate from /dev/nvidia* | 30 MB/sec | **0.2 MB/sec** |
| /dev/nvidia*,renderD128 fds | open | **none** |

The non-quiet / "window should be visible" startup path is
unchanged.

## 0.19.4 — 2026-12-15

Hotfix: on v0.19.3 the service was crashing and restarting on b550
every 40 s–3 min after being OOM-killed. Memory grew ~8 MB/sec to
1.5 GB. Three concrete bugs, one critical:

- **GpuSource memory leak** (critical): `m_rawAccum` was being
  appended to on every `nvidia-smi -lms 1000` chunk but only
  cleared on process start or exit. The subprocess runs forever,
  so the accumulator grew forever. Its only consumer is a
  one-shot untagged-mode fallback — unreachable once the tagged
  `G|`/`P|` header arrives. v0.19.4 only appends while the
  header is still missing, caps the fallback window at 1 MiB,
  and clears + squeezes once the header is in hand. RSS now
  flat at ~240 MB across a multi-minute watch.
- **Alert toasts never fired.** `main.cpp` invoked
  `showMessage(QString,QString,int,int)` via QMetaObject, but
  the slot signature is `(QString,QString,MessageIcon,int)`.
  Qt couldn't match `int` to the enum type and logged
  `QMetaObject::invokeMethod: No such method ...` — no
  notification ever appeared. Dropped to the 2-arg form which
  all backends support. Labels also renamed from
  `"GPU over temperature"` to `"GPU alerting"` / "GPU back
  under threshold" to match the v0.18.0+ per-axis model.
- **Silent SQLite INSERT failures.** v0.19.0's
  `appendLongHistory()` never checked `insert.exec()`'s return,
  so a failing INSERT (e.g. a NULL `host` from a non-SSH source)
  would silently leave the `samples` table empty while the DB
  file grew. Now logs `insert.lastError().text()` on the first
  failure.

Not fixed in this release: the tray-menu `No native Menu
implementation available` warning. v0.19.4 initially upgraded
`QGuiApplication` → `QApplication` to get the Qt Widgets menu
backend, but `QApplication` crashed in `libnvidia-eglcore` on
b550's multi-GPU Wayland setup during EGL init. Reverted and
filed as #17 (switch to `QSystemTrayIcon` in C++ or add a
software-OpenGL attribute).

## 0.19.3 — 2026-12-14

- Revert v0.19.2 (the Material-palette-forwarding attempt wasn't
  the real cause of the blank threshold-dialog numbers, and the
  history-trace colour change is deferred for its own pass).
- Fix the blank spin boxes properly. Material SpinBox's up/down
  indicators each consume `Material.touchTarget` (48 px) of
  inner width — two indicators eat 96 px out of a SpinBox box.
  The old 90–110 px preferredWidth left ≤ 14 px for the digits,
  so the TextInput's `clip: width < implicitWidth` cropped the
  number out entirely. User saw only the +/− arrows. Widened
  every SpinBox to ≥ 150 px so three-digit readouts (0–110)
  have ~54+ px of visible text room.
- Add a theme-palette chip row to the GPU colour override UI.
  Up to 9 clickable chips pulled from `theme.accent` +
  `theme.colors` (deduped, transparent filtered); the chip for
  the GPU's current colour shows a thick `theme.foreground`
  border, click to set, hover for the hex tooltip. Follows the
  active Omarchy theme automatically.

## 0.19.1 — 2026-12-14

- Fix spurious "0 GPUs over temp" alert — two bugs behind one
  symptom:
  - The alert-summary label counted `tempAlert` only, but
    `anyAlerting` fires on ANY axis (temp/fan/power/util). A
    card alerting on power while temp was fine made the badge
    show `0 GPUs over temp`. Label now sums `anyAxisAlert` and
    the text reads `N GPUs alerting`.
  - `readAxis("powerPct")` fell back to raw watts when the
    vendor didn't report a power cap. `power.limit` was never
    in the nvidia-smi query, so cap was always 0 — a 3060 pulling
    150 W compared against a 95 **percent** threshold false-fired
    on every tick. Added `power.limit` to the query, shifted
    the CSV parse accordingly, and made "no cap" return 0 so
    the power axis is treated as N/A (same convention the Intel
    iGPU uses for temp/fan).

## 0.19.0 — 2026-12-13

- **SQLite history persistence (#11).** The 15-min in-memory
  ring is still there (fast for the on-card sparkline), but every
  sample is now also appended to
  `$XDG_STATE_HOME/gpuwatch/history.db` so the History popup
  survives restarts. WAL mode + 24 h retention + a 60 s prune
  cadence. `--db <path>` flag plus `historyDb` in config.json;
  pass an empty path to disable.
- **Prometheus bearer-token auth (#13).** When
  `--prometheus-token <t>` is set (or `prometheus.token` in
  config.json), the HTTP server requires
  `Authorization: Bearer <t>` on every request including
  `/healthz`; a missing or wrong header gets 401 with a
  `WWW-Authenticate` challenge. Empty token (default) stays
  open — localhost-safe.
- **Per-GPU display-name and color overrides (#14).** Threshold
  dialog has a new row per card with Name + Color (hex #rrggbb,
  live swatch). Card title + accent respect the overrides;
  vendor-reported name stays in logs and the compute-apps list.
  Stored under `gpuOverrides` in config.json.
- **Start minimized to tray (#15).** A new checkbox in the
  threshold dialog persists `ui.startMinimized`; when set,
  launch (under `--quiet` or `--start-minimized`) hides the
  window regardless of the persisted visibility state. The
  v0.18.2 "remember visibility" logic still applies for everyone
  who doesn't opt in.
- #10 (AppIndicator / KSNI fallback) deliberately parked — ships
  the week before first external promotion, or on the first
  "doesn't work" GH issue.

## 0.18.3 — 2026-12-13

- About dialog now shows the author alias **omega23gamma**
  (previously `pmunos3`). The project URL is unchanged — the
  repo still lives at `github.com/pmunos3/gpuwatch`.

## 0.18.2 — 2026-12-13

- **Window visibility now survives an upgrade restart.** When the
  path-watcher restarts the service (because a new binary was
  rsynced into `~/.local/bin/`), the old process dies with its
  window. v0.18.1 brought the window back under --quiet but
  started it hidden — if the user had the window open, the
  upgrade "lost" it, which looked like a stale session. Window
  visibility is now persisted to `$XDG_STATE_HOME/gpuwatch/window-visible`
  on every change. On startup under --quiet, the window is shown
  if the flag says it was visible before the restart, hidden
  otherwise. Clean upgrade UX across the fleet.

## 0.18.1 — 2026-12-13

- **Permanent fix for the tray "Show window" no-op.** The
  systemd service launches with `--quiet`, and the old code
  branch for that flag skipped loading Main.qml entirely —
  `mainWindow` was a null QVariant, and the tray's showMainWindow()
  returned immediately on `if (!mainWindow) return`. v0.17.3, 4, 5
  all appeared to "fix" show-window but each only patched a
  different branch; the real failure case (service-launched
  --quiet) never had a window to show in the first place. Main.qml
  is now loaded in every mode; --quiet hides the window right
  after construction so startup stays tray-only, and the tray can
  now bring the real window up on demand — permanently.

## 0.18.0 — 2026-12-13

- **Per-axis alert thresholds.** Temperature stays; fan %, power
  (as % of TDP where the vendor reports a cap, raw W otherwise)
  and GPU util % each get their own ceiling with the same
  hysteresis and stale-host carry-through as temp. Alerts fire
  when ANY axis crosses. Legacy `setThreshold`/`thresholdFor`
  still work (they map to the temp axis) so existing bindings
  are untouched. Each row now carries `alertAxes`, `thresholdAxes`
  and `alertingAxes` for granular QML + log readouts, and a new
  `alertTriggeredAxis(uuid, name, axis, value, threshold)` signal
  lands alongside the existing per-uuid pair.
- **Threshold dialog redesigned.** One row per card with four
  spin boxes (Temp °C / Fan % / Power % / Util %), a per-card
  Reset button, and "Reset all to defaults" instead of a global
  "Reset all" that only touched temperature.
- **Workload-hint badge.** Each tick the backend scores every
  live GPU by free VRAM (45 %), free util (30 %), thermal
  headroom to 90 °C (15 %) and free fan (10 %). The winning
  card shows a small accent-coloured "✦ Pick next job" badge
  next to its name — hidden on single-GPU hosts. `backend.recommendedGpu`
  is exposed as a Q_PROPERTY with its own change signal.
- Config migration: old `{"thresholds": {uuid: 80}}` reads
  cleanly as a temp-only override; new writes use the nested
  `{"thresholds": {uuid: {temp, fanPct, powerPct, utilPct}}}`
  shape with defaults omitted to keep configs small.

## 0.17.8 — 2026-12-13

- Fix the v0.17.7 orphan-killer that was killing itself. The
  ExecStartPre shell's own command line contains the pattern
  `.local/bin/gpuwatch` (as its own argument to pkill), so
  `pkill -f` matched and killed the pre-exec shell before the
  main process could start — the service wedged in `activating`.
  Replaced with
  `pgrep -xf "%h/.local/bin/gpuwatch --quiet" | xargs -r kill -KILL`
  — exact full-command-line match, so the pre-exec shell (whose
  cmdline is a longer `sh -c ...`) can't match itself. `-xf` plus
  `xargs -r` makes the no-orphan case a clean no-op.

## 0.17.7 — 2026-12-13

- The systemd user service now kills any orphan gpuwatch process
  before starting a fresh one. A previous instance launched via
  the autostart .desktop file, a manual run, or an older binary
  that the service doesn't own would otherwise keep running and
  shadow the tray icon, so the upgraded copy had no effect until
  the user killed it by hand. An `ExecStartPre` running
  `pkill -KILL -f ".local/bin/gpuwatch"` cleans those up; the
  stock `Restart=on-failure` policy then keeps the new one up.

## 0.17.6 — 2026-12-13

- Show the running version in the tray tooltip header — hovering
  over the tray icon now reads "GPU Watch v0.17.6" above the
  per-GPU lines, so an at-a-glance check doesn't need the About
  dialog.

## 0.17.5 — 2026-12-13

- Fix tray persistence: the app now stays running after the main
  window is closed via the X button, so the tray icon stays live
  and "Show window" / tray-icon click actually works. Qt's default
  of quitting on the last-window-closed event was taking the whole
  app down and leaving nothing for the tray to reach. Set
  `QGuiApplication::setQuitOnLastWindowClosed(false)` so the tray
  owns the app lifetime; the window hides, the tray stays, Show
  Window lifts it back (with the 0.17.4 Wayland show helper).

## 0.17.4 — 2026-12-13

- Fix the tray menu's "Show window" (and the tray-icon
  left-click) doing nothing after the window was closed via the
  X button. On Wayland (Hyprland, GNOME) `mainWindow.show()`
  alone can't recreate a released surface; the new
  `showMainWindow()` helper flips `visibility = Window.Windowed`,
  then `visible = true`, then `raise()` + `requestActivate()`.
  The activate may still be refused by the Wayland compositor's
  focus-steal policy, but the window at least reappears.

## 0.17.3 — 2026-12-13

- About dialog layout symmetry fix. The tagline
  ("A live per-GPU window for NVIDIA, Intel and AMD cards.") was
  hard-coded to 240 px and overflowed the right border on the
  wider v0.17.2 GPU-card medallion. Popup widened from 460 to
  540, the RowLayout now `fillWidth`s, and the tagline uses
  `Layout.fillWidth` + `Text.WordWrap` so it wraps cleanly within
  whatever column width is left after the medallion. Visual
  weight is now centred under the popup rather than leaning
  left.

## 0.17.2 — 2026-12-13

- About dialog graphic redesigned as a stylised GPU card instead
  of a bare fan medallion. It now shows a PCB body with a top
  heatsink strip (24 vertical fin lines), two circular fan wells
  side by side (each with the seven-blade spinner), and a small
  I/O bracket with two accent "port" slots on the right edge.
  The two fans spin on independent RotationAnimations — one
  clockwise, one counter-clockwise, and the right fan runs 15%
  faster than the left so they don't move in lockstep. Both
  speeds still track the hottest card's utilization, so the
  medallion whirs under load and drifts when idle.

## 0.17.1 — 2026-12-13

- **Title header** at the top of the window: "GPU Watch" in the
  accent colour, a live wall clock to its right (ticked once a
  second), and a rounded version pill in the top-right corner
  showing `v0.17.1`. The pill is clickable and opens the About
  dialog.
- **About dialog** (keyboard shortcut **A**, or click the version
  pill). Shows the app title, version, one-line tagline, an
  animated spinning fan (seven-blade Canvas, speed scales with
  the hottest card's utilization so it reads as a live component
  not a logo), a facts grid (author, project URL, license, build
  stack) and a "Co-developed with Claude" footer.
- Help-shortcuts overlay regenerated to include **A** —
  nine shortcuts total.
- New `Backend::appVersion` Q_PROPERTY so QML reads
  `QCoreApplication::applicationVersion` without a context setter.

## 0.17.0 — 2026-12-13

- **History popup** (**G** / shortcut overlay). A full-size dialog
  charts the last 15 minutes of temperature per card, with a
  dashed red line marking its alert threshold and auto-scaled
  axis labels. Backend keeps a per-UUID ring buffer (900 samples
  @ 1 Hz) that resets at launch.
- **CSV / JSON log** via `--log <file>`. One row per GPU per
  poll; `.csv` writes a header on first open and quoted CSV
  rows; `.json` / `.jsonl` writes JSON Lines. Append-mode across
  restarts. Columns: `timestamp, host, uuid, name, temp_c,
  util_percent, mem_used_mib, mem_total_mib, power_w,
  fan_percent, status, threshold_c`.
- **Per-vendor host breakdown** in the Hosts popup. Each remote
  host's row now expands into one sub-row per vendor stream
  (status dot + status name), with the per-vendor error text
  surfaced when any stream is offline. "nvidia: ok, intel:
  offline" instead of hiding a vendor failure behind the
  worst-wins host dot.
- **Timed-mute label**. While a timed mute is counting down, the
  tray submenu title reads *"Mute alert sound (14:32 left)"*,
  ticked once a second off a 1 Hz Timer bound to
  `muteSecondsRemaining()`.
- **Alert-cleared chime**. One soft freedesktop `complete` sound
  fires when the last alerting card drops back under its
  threshold. Respects every mute surface.
- **Grafana dashboard JSON** at `docs/grafana-gpuwatch-dashboard.json`.
  Five panels (temperature with 75/85 °C thresholds,
  utilization, power, VRAM used %, fan) and host/GPU
  dropdowns. Import via Dashboards → New → Import.

## 0.16.2 — 2026-12-13

- Fix shutdown use-after-free in `~GpuSource` / `~Backend`.
  `QProcess::waitForFinished` inside `~GpuSource` pumps the event
  loop, and a pending `readyRead` would re-enter `processLine` /
  `processJsonFrames`, emit `rowsChanged`, and land in
  `Backend::aggregate()` — which walks `m_sources` while
  `qDeleteAll` is partway through it. `~Backend` now disconnects
  every source from itself before `qDeleteAll`, and `~GpuSource`
  disconnects its `QProcess` signals before calling
  `waitForFinished`. A regression test (`shutdownDoesNotReenterAggregate`)
  tears a Backend down while one of its sources is actively
  producing output.

## 0.16.1 — 2026-12-13

- Fix stack-overflow SIGSEGV in the NVIDIA, Intel and AMD probe
  shells on shutdown. The trap handler now disarms itself before
  running `kill 0`, so the shell's own SIGTERM can't re-enter the
  handler. ~20 bash SEGVs (`SIGSEGV` with `si_code=SI_KERNEL`,
  stack guard page) traced to this pattern on 2026-12-13 across
  the probe loops.

## 0.16.0 — 2026-12-13

- **AMD compute-process list.** The AMD streaming command now also
  runs `rocm-smi --showpids -j`, so a card's expand arrow shows
  the PIDs holding VRAM, their names, and how much each is using —
  the same information gpuwatch already shows for NVIDIA. Shapes
  from both newer (bare-PID keys, "Process Name", explicit "Card"
  index) and older ROCm releases ("PID 1234" keys, "Process name",
  implicit `cardN` sub-object) are recognised. Procs attach by
  card index; a missing index falls back to the first card, so
  single-card hosts always show their processes.
- **Enhanced mute.** The permanent mute from 0.15.1 is still there,
  and three timed options now sit beside it:
  - *Mute for 10 minutes* and *Mute for 1 hour* — cover the "I'm
    fixing the cooler right now" case without needing to remember
    to un-mute later.
  - *Mute until temperature clears* — silences the beep for the
    current alert only; the moment every card drops back below
    its threshold the beep is armed again.
  - *Unmute* — immediately clears every form of mute.
- QML API: new `backend.muteFor(seconds)`, `backend.muteUntilCleared()`,
  `backend.clearMute()`, `backend.muteSecondsRemaining()`. The
  `audibleAlertsMuted` property is now a computed OR across all
  three mute sources.

## 0.15.1 — 2026-12-13

- Mute toggle for the audible temperature alert. The red card
  border and the desktop notification still fire — this only
  silences the beep, so a muted user doesn't miss the alert, just
  the ping.
- Three ways to toggle: tray menu "Mute alert sound" checkbox,
  keyboard shortcut **M**, or the QML property
  `backend.audibleAlertsMuted`.
- Persists across restart via a new `alerts.audibleMuted` field in
  `config.json`.
- Help overlay updated to list M alongside the other shortcuts
  (now seven total: Space, R, T, H, M, ?, Q). docs/help.png
  regenerated.

## 0.15.0 — 2026-12-13

- Prometheus exporter. gpuwatch can now expose a text-format
  `/metrics` endpoint for Prometheus / VictoriaMetrics / anything
  that speaks the exposition format. Off by default; enable with
  `--prometheus-port 9877` (or any port). `--prometheus-listen`
  controls the bind address (default `127.0.0.1`; `any` for every
  interface — only safe behind a firewall, the exporter has no
  auth). The flag persists to `config.json`, so a one-time
  `gpuwatch --quiet --prometheus-port 9877` is enough — the
  systemd user unit from v0.12 will keep spinning it up on the
  same port.
- 6 metrics, same labels across all of them (`host`, `vendor`,
  `index`, `name`, `uuid`):
  `gpuwatch_temperature_celsius`, `gpuwatch_power_watts`,
  `gpuwatch_utilization_percent`, `gpuwatch_memory_used_bytes`,
  `gpuwatch_memory_total_bytes`, `gpuwatch_fan_percent`.
  N/A fields are omitted (absent samples are better than fake
  zeros in Prometheus — rate(x[5m]) stays honest).
- No new Qt module dependency. The endpoint is a small
  `QTcpServer` + plain HTTP/1.1 single-shot reply, so the AppImage
  doesn't grow by Qt6HttpServer's weight. Each scrape reads
  `Backend::gpus()` directly, so the data is as fresh as the last
  poll with no extra buffering.
- Daemon-friendly. The exporter runs in `--quiet` mode too, so
  `gpuwatch --quiet --prometheus-port 9877` is a complete headless
  metrics daemon. Pair with the v0.12 systemd user unit for an
  auto-start setup.
- 2 new test cases: direct `renderMetrics()` shape check (HELP/TYPE
  headers, label order, byte conversion) and a loopback HTTP
  round-trip over an ephemeral port. Suite is at 36 cases.

## 0.14.0 — 2026-12-13

- SSH remote vendor probing. Adding an SSH host now runs a short
  shell probe over the same connection (`/sys/class/drm/*/device/vendor`
  + a `command -v` check for each vendor's CLI) to discover which
  vendors the remote has, then creates one source per vendor. A
  remote with NVIDIA + Intel + AMD surfaces three cards under one
  host header.
- Config schema gained a `vendors` array per host entry. Older
  configs without the field get probed once at load time and the
  result is persisted; next launch skips the SSH round-trip. The
  probe has a 5 s total timeout and falls back to NVIDIA if the host
  is unreachable, so existing hosts don't regress on a transient
  network hiccup.
- Hosts dialog collapses a multi-vendor remote into one row with a
  `vendors` list (e.g. `["intel","nvidia"]`) instead of showing the
  alias once per vendor. Remove and rename apply to every source
  sharing the alias.
- Worst-status wins for a host's aggregated state: a remote where
  NVIDIA is Ok but Intel is Offline shows Offline, so the user sees
  red immediately.
- New source id scheme for SSH: `ssh:<alias>:<vendor>` (e.g.
  `ssh:llm0:intel`). Matches the `local:<vendor>` pattern from
  v0.13.0 so sparkline history and threshold storage don't collide
  between vendors on the same host.
- 2 new tests exercise the full probe + persist + reload cycle and a
  preseeded-config fast path. Suite is at 34 cases.

## 0.13.1 — 2026-12-13

- AMD GPU support via `rocm-smi -j`. gpuwatch now auto-detects an AMD
  card via `/sys/class/drm/card*/device/vendor = 0x1002` combined with
  `rocm-smi` on `PATH`, and polls once a second in a shell loop
  (rocm-smi is one-shot, not a persistent stream like `nvidia-smi`).
  Each `cardN` key becomes one row; VRAM bytes are formatted as MiB to
  match NVIDIA output; "Unique ID" is lifted directly as the UUID so
  sparklines and thresholds track across restarts.
- Multi-card AMD hosts supported — one `rocm-smi -j` dump surfaces
  `card0`, `card1`, ... and each gets its own card in the window.
- Honest N/A on missing values. Temperature reported as `"N/A"` or
  `"Not Supported"` stays empty (em-dash in the header, no sparkline
  flatline at zero).
- Key-name version drift absorbed. rocm-smi's key names have shifted
  over releases (`Average Graphics Package Power` vs
  `Current Socket Graphics Package Power` vs `Average GPU Power`);
  the parser picks the first matching variant so one build works
  across ROCm 5.x and 6.x.
- `GPUWATCH_FORCE_VENDORS=nvidia,intel,amd` escape hatch added for
  hosts where `/sys/class/drm` lookup fails (unusual kernels,
  containers without `/sys` bind-mounted, development on
  non-matching hardware).
- 2 new test cases for the rocm-smi JSON parser (multi-card dump
  including an "N/A" temp, malformed-input rejection) — suite is at
  32 cases.

**Caveat:** this release's AMD code path was validated end-to-end
against a locally-staged `rocm-smi` that emits a real-shape JSON
dump, but has not been run on actual AMD hardware yet. Please open
a GitHub issue if your first-run fails; include your rocm-smi
version and one sample `rocm-smi -j` dump.

## 0.13.0 — 2026-12-13

- Intel iGPU support. gpuwatch now auto-detects an Intel iGPU via
  `/sys/class/drm/card*/device/vendor = 0x8086` and streams
  `intel_gpu_top -J` as a second card on the same host — alongside any
  NVIDIA cards, under the same host section. Shows GPU utilization
  (from `engines.Render/3D.busy`), power draw (`power.GPU`),
  frequency, and a live sparkline strip.
- Multi-vendor architecture. `GpuSource` gained a `Vendor` enum
  (Nvidia/Intel/Amd) and a vendor-aware streaming command path, so
  one host can run multiple vendor streams in parallel without
  touching the rendered row schema. AMD (`rocm-smi -j`) is wired
  through this abstraction and lands in v0.13.1.
- Honest N/A rendering. Cards that genuinely don't report a field
  (Intel iGPU has no on-die temperature, no VRAM) show an em-dash or
  "Not Reported" instead of fake zeros; sparklines whose series would
  be flat at zero are hidden entirely.
- `intel_gpu_top` needs CAP_PERFMON. gpuwatch's streaming wrapper
  tries `sudo -n` first and falls back to running the binary
  directly, so users who set `cap_perfmon,cap_sys_admin+ep` via
  `setcap` on the binary get driverless operation. SSH-remote Intel
  reading lands in v0.14 with per-host vendor probing.
- 2 new test cases for the Intel JSON frame parser — 30 cases total.

## 0.12.0 — 2026-12-13

- AppImage releases. Every `v*` tag now triggers a GitHub Actions job
  that builds one self-contained AppImage on Ubuntu 24.04 and attaches
  it to the Release, so users on any glibc-based Linux can download a
  single file, `chmod +x`, and run — no Qt install, no package
  manager. nvidia-smi is NOT bundled (it ships with the NVIDIA driver;
  the AppImage has nothing to poll without it).
- Tray-only daemon install. The package now ships a systemd user unit
  (`/usr/lib/systemd/user/gpuwatch.service`) that runs `gpuwatch
  --quiet` and is tied to `graphical-session.target`, so temperature
  alerts can fire without the main window being open. An XDG
  autostart `.desktop` is also installed (under
  `/usr/share/gpuwatch/`) for session managers that don't drive
  `systemctl --user`. Documented in the README under "Run at login".
- Cleaned the placeholder `Comment=` in the .desktop file.

## 0.11.0 — 2026-12-13

- Per-GPU sparkline strip. Each card draws a rolling 60-second chart of
  temperature, utilization, and power alongside the current value, so
  ramps and spikes are visible at a glance. History is per UUID so a
  card's trend survives a host going offline and coming back.
- Expandable process view. Each card knows which processes are running
  on its GPU (via `nvidia-smi --query-compute-apps`), shown as a
  `▶ N process(es)` row that clicks open to reveal PID, name, and GPU
  memory used. Hidden entirely when a card has no running compute apps.
  Expansion state is keyed by UUID and persists across polls.
- Streaming nvidia-smi. Each source now runs one persistent
  `nvidia-smi --query-gpu=... -lms 1000` for metrics (no per-second
  fork) alongside a slow 3-second loop for compute-apps, interleaved
  through a single shell with per-line `G|` / `P|` prefixes. For
  remote hosts, that whole stream rides one persistent SSH session
  (no handshake per poll). ControlMaster, ServerAlive heartbeats, a
  10-second data-silence watchdog, and exponential backoff restart
  keep the stream alive across network blips.
- CLI modes:
  - `gpuwatch --oneshot` prints a one-line-per-GPU pipe-delimited
    snapshot of local cards and exits — useful for shell scripts.
  - `gpuwatch --oneshot --json` emits the same snapshot as JSON.
  - `gpuwatch --quiet` runs without the main window; tray and alerts
    only.
- Four new test cases cover compute-apps parsing, history
  accumulation, and the `kHistorySize` trim — suite is at 28 cases.

## 0.10.0 — 2026-12-13

- Remote hosts. Add any SSH target — alias from `~/.ssh/config`, bare
  hostname, or IP — and gpuwatch runs `ssh <target> nvidia-smi` on it
  once a second, merging the rows with your local cards into one
  grouped view. One window for every GPU you own.
- New `H` shortcut opens the hosts dialog with per-host status dots, a
  Remove button, and a text input / Add button. Hosts persist to
  `~/.config/gpuwatch/config.json` alongside the thresholds.
- Per-host section headers in the main view with a status dot
  (green = ok, red = offline, gray = polling / pending).
- Offline hosts freeze their last-known rows and alert state so a
  dropped connection doesn't flap notifications; status comes back
  automatically when the host returns.
- The hosts dialog shows the last SSH / nvidia-smi error under any
  offline row, so a bad target explains itself instead of silently
  sitting there.
- Honest empty-list placeholder: `All hosts unreachable. Press H to
  review.` with each host's error, or `No GPUs yet. Press H to add a
  host.`, instead of the stale `Waiting for nvidia-smi…`.
- SSH is called with `BatchMode=yes -o ConnectTimeout=5 -o
  StrictHostKeyChecking=accept-new`, so first-contact host keys pin
  without a prompt, a changed key still rejects, and a password-only
  target fails fast instead of hanging.
- Thresholds stay keyed by NVIDIA UUID (globally unique), so an
  override follows a card across machines.
- Two new test cases cover multi-source aggregation, host removal, and
  offline / unreachable states, bringing the suite to 24 cases.

## 0.9.0 — 2026-12-12

- Per-GPU temperature alerts. Each card has its own threshold (default
  80°C, editable 30–110°C), keyed by UUID so values survive reboots and
  slot reshuffles. Config at `~/.config/gpuwatch/config.json`.
- Four alert surfaces: red card border and red temperature in the
  window, `⚠ N GPUs over temp` in the status bar, swap to an alert
  icon + `⚠`-prefixed tray tooltip + desktop notification, and a short
  warning sound through `canberra-gtk-play` (falls back to `paplay`
  on the freedesktop `bell.oga`).
- 3°C hysteresis so a sensor bouncing on the line doesn't retrigger.
- `T` opens a thresholds dialog with a spinbox per GPU, a per-row
  **Reset**, and a footer **Reset all**.
- Hand-edited config values outside 30–110°C now clamp on load.

## 0.8.4 — 2026-12-11

- Backend terminates (then kills) any running nvidia-smi subprocess on
  shutdown, so the app exits cleanly and the test suite no longer
  emits `QProcess: Destroyed while process is still running`. The
  pause-toggle test now points at `/bin/true` so it doesn't shell out
  to the real nvidia-smi.

## 0.8.3 — 2026-12-11

- CI falls back to an explicit dep list until the PKGBUILD lands in
  omarchy-pkgs (the scaffold's unconditional curl was 404-ing and
  failing every job with exit 22). checkout bumped to v5 to clear the
  Node 20 deprecation notice.

## 0.8.1 — 2026-12-11

- README with screenshots (captured with fake GPU data so the public
  repo doesn't leak real UUIDs or serials) and a full set of
  install / build / shortcut / tray notes.

## 0.8.0 — 2026-12-11

- PCI slot moved out of the top subtitle into the bottom-right corner of
  each card, under the memory counts. The subtitle now carries just UUID
  and S/N.

## 0.7.1 — 2026-12-10

- Temperature, power, and fan speed nudged up onto the name line, a touch
  bolder; the UUID/S/N/PCI subtitle now sits clear beneath with no overlap.

## 0.7.0 — 2026-12-10

- PCI bus id per card in the subtitle line (and tray tooltip), so the UUID
  can be matched to a physical slot.

## 0.6.0 — 2026-12-10

- Fan speed per card in the header (and tray tooltip), with "Not Reported"
  on cards that don't expose it. The icon fans now spin at the real
  reported fan speed, falling back to GPU utilization when it isn't
  available.

## 0.5.0 — 2026-12-10

- Fields nvidia-smi doesn't report ([N/A]) render as "Not Reported" in the
  window and the tray tooltip.

## 0.4.0 — 2026-12-10

- Each card shows its UUID, and its serial on parts that ship one. Added to
  the tray tooltip as well.

## 0.3.0 — 2026-12-10

- An animated mini GPU card beside each row, with fans whose spin tracks
  utilization.
- A system tray indicator with a per-GPU tooltip, show/hide on click, and a
  menu to show the window, pause polling, or quit.

## 0.2.0 — 2026-12-10

- Icon redrawn as a dual-fan GPU card over a yellow activity sparkline.

## 0.1.0 — 2026-12-10

- First version: a window of per-GPU temperature, power, utilization, and
  memory, polling nvidia-smi once a second. Space pauses, R refreshes, ?
  shows the shortcuts, Q quits.
