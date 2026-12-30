# gpuwatch

![gpuwatch — three GPU cards, each with a live GPU bar, memory bar, temperature, power, fan speed, sparklines, UUID, S/N, and PCI slot](docs/window.png)

A live per-GPU window for NVIDIA, Intel and AMD cards, built as an
Omarchy app. Once a second it polls the vendor's own CLI
(`nvidia-smi`, `intel_gpu_top -J`, or `rocm-smi -j`) and shows, for
every card in the machine:

- temperature, power draw, and fan speed on the header
- GPU utilization and memory usage as progress bars
- free, reserved, and memory-bus usage underneath
- UUID and serial number (a card that doesn't ship a serial shows
  "Not Reported")
- PCI slot in the bottom-right corner

The little GPU-card icon beside each row has two fans that spin at the
card's real fan speed, so an idle card crawls and one under load
sprints. gpuwatch also installs a tray indicator: hover for a per-GPU
tooltip, click to toggle the window, right-click for a menu to show,
pause, or quit.

## Remote hosts

gpuwatch can also show GPUs on other machines on your network,
grouped under one host per section. When you add a host, gpuwatch
probes it over the same SSH channel for which GPU vendors it has
usable tooling for, then polls each vendor's CLI once a second and
merges the rows with your local cards, so you see every card you
own in one window.

![Local GPUs plus two remote hosts, each grouped under its own section with live sparklines](docs/multihost.png)

Press **`H`** to open the hosts dialog and add a host by SSH alias,
hostname, or IP:

![Hosts dialog with per-host remove and an alias input](docs/hosts.png)

### What the remote host needs

gpuwatch uses stock OpenSSH client with `BatchMode=yes` — no VPN,
Tailscale, or homelab-specific setup is assumed. The usual
prerequisites are:

1. **A vendor CLI on the remote host**, reachable by the user you SSH
   as — `nvidia-smi` for NVIDIA, `intel_gpu_top` for Intel (needs
   `CAP_PERFMON` — see the Supported vendors table below),
   `rocm-smi` for AMD. gpuwatch autodetects which one(s) to run.
   `nvidia-smi` and `rocm-smi` need no `sudo`; `intel_gpu_top` uses
   `sudo -n` by default or runs capability-enabled if you set it.
2. **SSH key auth to the target**, non-interactive. Either:
   - your key is loaded in `ssh-agent` on the machine running gpuwatch,
     or
   - `~/.ssh/config` names an `IdentityFile` for the target.

   gpuwatch runs ssh with `BatchMode=yes`, so an unauthenticated host
   fails fast instead of prompting — it will never pop a password
   dialog.
3. **SSH reachability** — a route to port 22 of the target. A bare LAN
   IP works. A hostname works if your resolver can answer it (DNS,
   `/etc/hosts`, mDNS, Tailscale MagicDNS — whatever you already use).
   An alias from `~/.ssh/config` works too; gpuwatch stores only the
   target you typed plus a display name, so credentials and user
   mapping stay in your SSH config.

### Behavior

- Each host's section header shows a status dot: green for OK, red
  for offline, gray for polling or pending. The status is the
  worst across every vendor stream running on that host — so if
  NVIDIA is OK but Intel drops, the host turns red. An offline
  host keeps its last-known rows (if any) and freezes its alert
  state, so a lost connection doesn't flap the notifications.
- First-contact host keys are accepted automatically
  (`StrictHostKeyChecking=accept-new`) and pinned to your
  `known_hosts`, so adding a new hostname or IP just works. A
  later host-key *change* is still rejected, same as normal ssh.
- Thresholds are keyed by the card's UUID (NVIDIA's globally-unique
  one, AMD's `Unique ID`, or a synthesized per-host ID for Intel
  iGPUs), so a card you move from one host to another keeps
  whatever threshold you gave it.

## Temperature alerts

Each GPU has its own temperature threshold (default **80°C**, editable
30–110°C). When a card crosses its threshold gpuwatch:

- paints the card's border and temperature red
- shows **⚠ N GPUs over temp** in the status bar
- swaps the tray icon to the alert variant, prefixes `⚠` on each
  alerting GPU in the tooltip, and fires a desktop notification
- plays a short warning sound through `canberra-gtk-play` (falls back
  to `paplay` on the freedesktop `bell.oga`; silent if neither is
  installed)

To keep sensors bouncing on the line from spamming notifications, the
alert only clears once a card drops **3°C** below its threshold.

Press **`T`** to open the thresholds dialog — one spinbox per GPU, a
per-row **Reset**, and a **Reset all**. Values are keyed by UUID (not
slot or index), so they follow a card across reboots and reshuffles.
Settings live in `~/.config/gpuwatch/config.json`.

![Thresholds dialog with a spinbox per card and a Reset button each](docs/thresholds.png)

![Alert state — card border and temperature in red, status bar flagged](docs/alert.png)

## Install

### AppImage (any glibc-based Linux)

Each release attaches a single self-contained AppImage that runs on any
reasonably modern Linux distro — no Qt install, no package manager:

```sh
wget https://github.com/pmunos3/gpuwatch/releases/latest/download/gpuwatch-vX.Y.Z-x86_64.AppImage
chmod +x gpuwatch-*.AppImage
./gpuwatch-*.AppImage
```

The AppImage does **not** bundle `nvidia-smi` or `intel_gpu_top`
(both ship with their respective drivers / `intel-gpu-tools`
packages). gpuwatch auto-detects whichever vendor tools are on your
`PATH` and polls them.

### Supported GPU vendors

| Vendor | Needs on `PATH`             | Privilege                                                                  | Status |
|--------|-----------------------------|----------------------------------------------------------------------------|--------|
| NVIDIA | `nvidia-smi`                | none                                                                       | full   |
| Intel  | `intel_gpu_top`             | `CAP_PERFMON` — passwordless `sudo` or `setcap cap_perfmon,cap_sys_admin+ep /usr/bin/intel_gpu_top` | metrics only (no temp, no VRAM — Intel iGPU doesn't expose them via this tool) |
| AMD    | `rocm-smi` (from ROCm)      | none (sudo -n fallback for locked-down sensor paths)                        | metrics only (temp, power, util, VRAM bytes) — no process list |

A mixed host (e.g. NVIDIA dGPU + Intel iGPU, or NVIDIA dGPU +
multiple Radeon cards) shows every card as a separate row under its
host section. **SSH remote hosts** work the same way as of v0.14 —
gpuwatch probes the remote on first connect for which vendors it
has usable tooling for, caches the result in config, and spawns one
source per vendor. A remote with an NVIDIA dGPU and an Intel iGPU
shows both under one host header.

If autodetect misses a vendor on your box — e.g. inside a container
without `/sys` bind-mounted, or with an unusual DRM wiring — set
`GPUWATCH_FORCE_VENDORS=nvidia,intel,amd` (any subset) and gpuwatch
will spin up one source per listed vendor regardless of what
`/sys/class/drm` reports.

On some bleeding-edge Wayland compositors the bundled Qt Wayland
plugin may not match what your compositor speaks. If the AppImage
aborts on launch under Wayland, force the X11 plugin (runs through
Xwayland):

```sh
QT_QPA_PLATFORM=xcb ./gpuwatch-*.AppImage
```

### Arch / Omarchy

`gpuwatch` ships in `omarchy-pkgs` once released; until then, build and
install it into your user prefix:

```bash
git clone https://github.com/pmunos3/gpuwatch.git
cd gpuwatch
bin/build
cmake --install build --prefix ~/.local
```

It appears in the Omarchy app launcher (`Super + Space`) as **GPU Watch**.

Prereqs are what Omarchy already provides: `cmake`, a C++ compiler, and
Qt 6 (`qt6-base`, `qt6-declarative`, `qt6-svg`), plus `nvidia-smi` from
the NVIDIA driver.

## Keyboard

| Key     | Action                                  |
|---------|-----------------------------------------|
| `Space` | Pause or resume polling                 |
| `R`     | Refresh now                             |
| `T`     | Open the temperature thresholds dialog  |
| `H`     | Open the hosts dialog                   |
| `?`     | Show or hide the shortcuts              |
| `Q`     | Quit                                    |

![Keyboard shortcuts overlay](docs/help.png)

### Known glitch (tracked in [#3](https://github.com/pmunos3/gpuwatch/issues/3))

While polling is active, scrolling the GPU list past the viewport
bottom can snap back to the top, and the Name / Color text fields in
the per-GPU alert-threshold section can glitch while being typed.
**Workaround:** press `Space` to pause polling, scroll or edit, then
`Space` again to resume. A proper fix (migrating `backend.gpus` to a
`QAbstractListModel` with per-row `dataChanged` signals) is on the
backlog.

## Tray

The tray indicator uses `Qt.labs.platform SystemTrayIcon`, which rides
on the StatusNotifierItem protocol. Omarchy's Quickshell shell exposes
one, so the icon appears beside the other status items; on a desktop
without an SNI host the window keeps working on its own and the tray
item just stays hidden.

- Left-click: toggle the window.
- Right-click: **Show window**, **Pause polling** (checkable), **Quit**.
- Tooltip: one line per GPU with its name, utilization, memory,
  temperature, power, fan speed, UUID, S/N, and PCI slot.

## Run at login

Temperature alerts only fire while the app is running, so most people
want it started with the desktop session. Two ways, pick whichever
your desktop honors:

**systemd user unit** (recommended on most distros):

```sh
# One-time enable; the unit calls `gpuwatch --quiet` (tray + alerts, no window)
systemctl --user enable --now gpuwatch.service
# Check it's up
systemctl --user status gpuwatch.service
```

The unit ships at `/usr/lib/systemd/user/gpuwatch.service` (distro
package) or `~/.local/lib/systemd/user/gpuwatch.service` (user install).

**XDG autostart** (if your session doesn't run `systemctl --user`):

```sh
# Copy the autostart .desktop into your personal autostart directory
mkdir -p ~/.config/autostart
cp /usr/share/gpuwatch/gpuwatch-autostart.desktop ~/.config/autostart/
```

Either way, the window stays closed on login — the tray icon appears
and alerts pop as desktop notifications. Open the window from the
tray when you want to look at it.

## History popup

Press **G** or open the window and hit the keyboard-shortcuts overlay. A popup charts the last 15 minutes of temperature per card, with a dashed red line marking its alert threshold. Refreshes every second while open; closes with Esc or the Close button. Ring buffers are per-UUID in memory — nothing on disk, no cross-run history.

## CSV / JSON log

Launch with `--log <file>` to append one row per GPU per poll. The file's extension picks the format:

- `.csv` (anything else) → a header row is written on first open, then quoted CSV rows.
- `.json` or `.jsonl` → one JSON object per line (JSON Lines).

Columns/fields: `timestamp, host, uuid, name, temp_c, util_percent, mem_used_mib, mem_total_mib, power_w, fan_percent, status, threshold_c`. Appends across restarts.

```sh
gpuwatch --quiet --log ~/gpuwatch.csv
gpuwatch --quiet --log ~/gpuwatch.jsonl
```

## Web dashboard, Prometheus, and Grafana

The same off-by-default HTTP endpoint serves three paths from one
port, so there's one flag to set and one token to guard:

| Path | Returns | Use it for |
|------|---------|------------|
| `/`       | HTML dashboard (self-contained, JS polls `/data` every 1 s) | Watching GPUs from a phone, tablet, or any tailnet machine |
| `/data`   | JSON mirror of the current rows (same fields the Qt window shows) | Scripts, third-party front-ends, your own glue |
| `/metrics`| Prometheus text exposition | Prometheus / VictoriaMetrics scrape |
| `/healthz`| `gpuwatch prometheus exporter\n` | Container health checks |

The dashboard is read-only — thresholds, colours, pause, history,
and the tray all stay in the Qt window, which remains authoritative.
Point your phone at `http://<host>:<port>/` and you get the same
per-GPU cards with GPU/mem/temp/fan/power bars and the running
process list, updating once a second.

Turn the exporter on with `--prometheus-port`:

```sh
gpuwatch --quiet --prometheus-port 9877
```

`--quiet` runs the headless daemon without the window; the tray
and alerts still work. The port and listen address persist to
`config.json` on first use, so pairing with the `gpuwatch.service`
user unit from the previous section is a one-time setup — you
don't need to edit the unit or re-pass the flag:

```sh
gpuwatch --quiet --prometheus-port 9877    # once, writes to config
systemctl --user restart gpuwatch.service  # picks up the setting
```

**Bind address.** Defaults to `127.0.0.1` for safety — the
exporter has no authentication, so a world-exposed metrics port
would leak which GPUs you own and how hard they're working. Pass
`--prometheus-listen any` to listen on every interface (only safe
behind a firewall or reverse proxy), or `--prometheus-listen
10.0.0.5` for a specific one.

**Metrics.** Six gauges with the same label set — `host`, `vendor`
(`nvidia`/`intel`/`amd`), `index`, `name`, `uuid`:

| Metric | Unit |
|---|---|
| `gpuwatch_temperature_celsius` | °C |
| `gpuwatch_power_watts` | W |
| `gpuwatch_utilization_percent` | 0 – 100 |
| `gpuwatch_memory_used_bytes` | bytes |
| `gpuwatch_memory_total_bytes` | bytes |
| `gpuwatch_fan_percent` | 0 – 100 |

N/A fields are omitted from the scrape (Intel iGPU has no
temperature, AMD may report `N/A` on some sensors). Prometheus's
`rate()` and alerting stay honest when a sensor is absent instead
of pinned at zero.

**Prometheus scrape config.** Minimal example:

```yaml
scrape_configs:
  - job_name: gpuwatch
    static_configs:
      - targets: ['localhost:9877']
```

**Grafana dashboard.** A ready-made dashboard sits at `docs/grafana-gpuwatch-dashboard.json`:

1. In Grafana, **Dashboards → New → Import**.
2. Upload the file (or paste its contents).
3. Pick your Prometheus data source when prompted.

Five panels out of the box: temperature with 75 °C / 85 °C thresholds, utilization, power, VRAM-used percent, and fan speed. Host and GPU dropdowns at the top filter every panel.

## Develop

```bash
bin/build           # cmake into build/
bin/test            # builds then runs ctest offscreen
bin/test -V         # verbose: every Qt test case as it runs
```

Tests inject a fake `nvidia-smi` script so they run without a real GPU
or a display. The window test loads `qrc:/Main.qml` offscreen and
drives it with `QTest` keys, failing on any QML warning.

To preview the window on a different theme or in another language:

```bash
omarchy agent look app -- ./build/gpuwatch
omarchy agent look app --theme catppuccin-latte -- ./build/gpuwatch
omarchy agent look app --language da -- ./build/gpuwatch
omarchy agent look app --keys "?" -- ./build/gpuwatch
```

To take screenshots with made-up GPUs rather than your own cards, drop
a fake `nvidia-smi` script in a directory ahead of your `PATH`:

```bash
PATH=/path/to/fake-dir:$PATH ./build/gpuwatch
```

## Versioning

Every change that users would notice earns a tag:

- **patch** (`0.1.1` → `0.1.2`) — fix or wording
- **minor** (`0.1.x` → `0.2.0`) — new feature or look change
- **major** (`0.x.y` → `1.0.0`) — reserved for 1.0

See [CHANGELOG.md](CHANGELOG.md) for the history.

## License

MIT. See [LICENSE](LICENSE).
