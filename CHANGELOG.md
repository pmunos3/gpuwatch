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
