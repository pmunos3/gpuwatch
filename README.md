# gpuwatch

![gpuwatch — two GPU cards, each with live GPU and memory bars, temperature, power, fan speed, UUID, S/N, and PCI slot](docs/window.png)

A live per-GPU window for NVIDIA cards, built as an Omarchy app. Once a
second it polls `nvidia-smi` and shows, for every card in the machine:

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
| `?`     | Show or hide the shortcuts              |
| `Q`     | Quit                                    |

![Keyboard shortcuts overlay](docs/help.png)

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
