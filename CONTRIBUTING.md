# Contributing to gpuwatch

Patches, bug reports, and translations are welcome. The project is small on
purpose — one window, one tray icon, one job — so a change that keeps it
small is easier to land.

## Reporting a bug

Open an [issue](https://github.com/pmunos3/gpuwatch/issues) with:

- the OS and Qt version (`pacman -Q qt6-base qt6-declarative` on Arch),
- the output of `nvidia-smi --query-gpu=index,name,driver_version --format=csv`,
- what you expected and what you got, and a screenshot or `omarchy agent
  look app -- gpuwatch` output if the problem is visual.

## Building from source

```bash
git clone https://github.com/pmunos3/gpuwatch.git
cd gpuwatch
bin/build        # cmake + make into build/
bin/test         # builds, then runs ctest offscreen
bin/test -V      # verbose: every Qt test case as it runs
```

Prereqs: `cmake`, a C++17 compiler, Qt 6 (`qt6-base`, `qt6-declarative`,
`qt6-svg`, `qt6-wayland`), and `nvidia-smi` from the NVIDIA driver.

To preview in a different theme or language without changing your desktop:

```bash
omarchy agent look app -- ./build/gpuwatch
omarchy agent look app --theme catppuccin-latte -- ./build/gpuwatch
omarchy agent look app --language da -- ./build/gpuwatch
```

## Sending a change

- One concern per pull request. Smaller is easier to review.
- Keep the build warning-free (`-Wall -Wextra` is on for the whole project).
- Run `/usr/lib/qt6/bin/qmllint --unqualified disable src/*.qml` before
  pushing — fix anything it reports except the known
  `Member "layoutDirection" not found on type "QQmlApplication"` noise.
- `bin/test` must stay green. If a change affects the window, also run
  `omarchy agent look app` and check the screenshot on both the default
  theme and a light one.
- User-visible strings go through `qsTr()` in QML and `tr()` in C++, with
  `%1` placeholders filled by `.arg()`. Add new strings to
  `src/i18n/en.json`; the test suite will tell you if a catalog is out of
  step.
- Commit messages are short and imperative ("Trim from the keyboard"), with
  one blank line before a longer body if the change needs one.

## Versioning and releases

Every change users would notice earns a tag, bumped by the rule in
[CHANGELOG.md](CHANGELOG.md):

- **patch** (`0.1.1` → `0.1.2`) — fix or wording
- **minor** (`0.1.x` → `0.2.0`) — new feature or look change
- **major** (`0.x.y` → `1.0.0`) — reserved for 1.0

Add a CHANGELOG entry with the change, and the next tag is cut as part of
the merge.

## Translations

Catalogs live in `src/i18n/<code>.json`. `en.json` is the reference — every
visible string lives there. A catalog may lack a string (it falls back to
English meanwhile), but what it has must translate something in `en.json`,
with the same `%1` placeholders, and a counted string must have every
plural form the language uses. The test suite enforces this.

## Code of conduct

Be kind. Assume the best. This project is small and informal; disagreement
is fine, hostility isn't.
