# dwm bar patch (omnirus-bar.patch)

`omnirus-bar.patch` is a unified diff for **dwm 6.8** (with the autostart patch
the author uses) that restyles the built-in bar as a Motif/PC-98 strip and adds
the colour status markup published by `omnirus`.

## What it changes

- `config.h`
  - `Terminus:pixelsize=14` for the bar and dmenu, `borderpx = 2`
  - Motif colour schemes (`CBg*`, `CHi`, `CLo`, `CFg`, `CDim*`, accent inks,
    button/title schemes, chip schemes `ChipYellow`..`ChipMag`)
  - dmenu colours, `restartcmd` (`MOD+Shift+R` restarts `omnirus`)
- `dwm.c`
  - `paint()` / `statuswidth()` / `status_scheme()` / `drawstatus()` helpers
  - `drawbar()` rewrite: beveled tag buttons, occupied underline, urgent pink
    face, sunken window-title field, right-aligned coloured status segments
  - `buttonpress()` hit-testing matches the new geometry and status markup
  - `bh = drw->fonts->h + 4`

## Status markup

`omnirus` sets root `WM_NAME` to `\001<code><text>` segments. Codes:

| code | ink / chip |
| --- | --- |
| `y c g p m b w` | yellow, cyan, green, pink, magenta, blue, white ink |
| `d` | dim ink |
| `a A C G M` | inverted chips: yellow, pink, cyan, green, magenta |
| (none) | dim ink |

A segment without a marker is drawn dim. `status_scheme()` in `dwm.c` is the
only mapping from code to scheme.

## Apply

```sh
cd /path/to/dwm-6.8
patch -p1 < /path/to/omnirus/dwm/omnirus-bar.patch
make
```

The patch was generated against `dwm.c` + `config.h` with the autostart patch
applied, so context lines in `dwm.c` around `runautostart` may need `-p1`
fuzz/rebase on a different tree. `config.h` changes are palette/scheme entries
plus the `restartcmd` block; if your config has diverged, port those blocks
manually (the scheme enum must be placed where `SchemeNorm` is declared).

## Notes

- Selected tag = yellow pressed button; occupied non-selected tag = green
  underline; urgent tag = pink face; focused window border = 2px yellow.
- Chips (`a A C G M`) paint their own background and draw a dark label; they
  use `invert = 0` because the chip scheme's background IS the ink colour.
