# omnirus

A PC-98 / Motif live desktop chart wall for **dwm + picom**, driven by one
small X11 daemon written in C (Xlib + Xft + Xrender; no extra packages).

`omnirus` maps a full-screen override-redirect window underneath all clients
and paints framed chart panels with halftone fills, bevels and a 7-segment-free
look. It also publishes the **dwm bar status** through the root window name, so
a single process drives both the canvas and the bar. A matching dwm patch
(`dwm/omnirus-bar.patch`) restyles the bar itself: beveled tag buttons, a
sunken title field and multi-colour status segments.

Palette is read from your `~/.Xresources` (`*.background`, `*.foreground`,
`*.color0..15`); the Motif chrome tones are derived from the background with a
warm bias when the background is warm (Monokai keeps its brown blacks, a cool
background gets neutral greys).

## Panels

| panel | contents |
| --- | --- |
| **CPU** | 60 s utilization graph, load, temp, per-core bars |
| **MEMORY** | block bar, swap, cached/available |
| **STORAGE** | per-mount usage bars (`/` and `~/games` by default) + system disk read/write I/O graph |
| **NETWORK** | separate DOWN/s and UP/s charts, SSID/IP/wifi quality, totals, latency sparkline (TCP connect probe) |
| **GPU** | amdgpu utilization graph, VRAM bar, temp, power, current sclk |
| **WEATHER** | `wttr.in` current conditions + 3-day forecast strip with range bars and current-temp marker |
| **MUSIC** | MPRIS state/title/artist, elapsed/total, clickable progress bar and `|<` `>`/`||` `>|` transport buttons |
| **NEWS** | scrollable RSS/Atom collection with coloured source tags, per-item links and a scrollbar |
| **SYSTEM** | pixel logo + host/kernel/cpu/ram/display/wm/user |

## Interaction

Clickable when no tiled window covers the panel; hover shows a yellow frame and
a hand cursor.

| input | action |
| --- | --- |
| CPU / MEMORY | `cmd_cpu` / `cmd_mem` (default `urxvt -e htop`) |
| STORAGE | `cmd_storage` (default `xdg-open "$HOME/games"`) |
| NETWORK | `cmd_net` (default `urxvt -e nmtui`) |
| GPU | `cmd_gpu` (default `urxvt -e sh -c 'watch -n1 sensors'`) |
| WEATHER | `cmd_weather` (default opens `wttr.in/<city>`) |
| SYSTEM | `cmd_system` (unset: display only) |
| MUSIC title / play | MPRIS `PlayPause`; `|<` / `>|` prev/next; progress bar seeks |
| NEWS wheel up/down | scroll the feed by `news_scroll_step` rows |
| NEWS row | open the item link with `xdg-open` |
| NEWS footer / right-click | force an RSS refresh |

`news_autoscroll_sec = N` (0 = off) auto-advances one row every N seconds
while the pointer is not over NEWS and wraps at the end.

## Install

```sh
make
make install          # -> ~/.local/bin/omnirus
```

dwm bar (optional but recommended): see `dwm/README.md`: apply
`dwm/omnirus-bar.patch` to your dwm 6.8 tree and rebuild.

Session wiring used by the author:

```sh
# ~/.dwm/autostart.sh
pkill -x omnirus 2>/dev/null
~/.local/bin/omnirus >/dev/null 2>&1 &

# ~/.xinitrc: launch the patched dwm
dbus-run-session ~/dwm/dwm
```

`MOD+Shift+R` restarts the daemon (configurable in the dwm patch's `config.h`).

## Configuration

`~/.config/omnirus/config` (override path with `$OMNIRUS_CONFIG`), `key = value`,
lines starting with `#` ignored. All keys optional; see `examples/config`.

| key | default | meaning |
| --- | --- | --- |
| `city` | `Campinas` | wttr.in location |
| `feeds_file` | `~/.config/omnirus/feeds` | RSS/Atom list, `Name|URL` per line |
| `palette` | `~/.Xresources` | palette source file |
| `latency_host` | `1.1.1.1` | latency probe target (IPv4 or hostname) |
| `latency_port` | `443` | latency probe port |
| `weather_refresh` | `900` | seconds between weather fetches (min 30) |
| `news_refresh` | `300` | seconds between feed fetches (min 30) |
| `news_scroll_step` | `3` | rows per wheel tick |
| `news_autoscroll_sec` | `0` | auto-scroll interval in seconds, 0 = manual |
| `news_hide_titles` | (empty) | comma-separated terms; drop items whose title contains any (case-insensitive) |
| `news_hide_except` | (empty) | comma-separated terms; keep a would-be-hidden item if its title also matches one of these |
| `cmd_cpu` `cmd_mem` `cmd_storage` `cmd_net` `cmd_gpu` `cmd_weather` `cmd_system` | per panel | shell command run on click (`cmd_weather` defaults to opening `wttr.in/<city>`; empty value disables) |

### Feeds format

`~/.config/omnirus/feeds` reads `Name|URL` per line (max 8 feeds, up to 25 items each, RSS
2.0 `<item>` and Atom `<entry>` both supported). Feeds are fetched in parallel
into `.tmp` files with `--compressed`; a failed fetch never replaces the last
good copy. Example:

```
HN|https://hnrss.org/frontpage
Lobsters|https://lobste.rs/rss
arXiv-LG|https://export.arxiv.org/api/query?search_query=cat:cs.LG&sortBy=submittedDate&sortOrder=descending&max_results=25
```

## CLI

```sh
omnirus              # canvas + publish bar status
omnirus --no-status  # canvas only (leave root WM_NAME alone)
omnirus --dump f.ppm # render one frame to a PPM, for tuning
omnirus --news       # print the parsed RSS items (source, title, link)
```

## dwm bar status markup

Published every second as root `WM_NAME`, segments are `\001<code><text>`.
Codes map to colour schemes in the dwm patch: `y c g p m b w d` for ink,
`a A C G M` for inverted chips (yellow/pink/cyan/green/magenta). The status
line contains `NET`, `CPU` + sparkline, `RAM`, `GPU`, `TMP`, `VOL`, `WX`,
`MUS <title - artist>` and a clock chip + date.

## Caches

`/tmp/omnirus-weather`, `/tmp/omnirus-feed.*` (feed cache), `/tmp/omnirus-news.ready`,
`/tmp/omnirus-rss.sh` (generated fetch script).

## Repository layout

```
src/omnirus.c          daemon (canvas + status + click/scroll handling)
Makefile               make / make install
examples/config        annotated configuration
examples/feeds         starter feeds
dwm/omnirus-bar.patch  dwm 6.8 bar patch (dwm.c + config.h)
dwm/README.md          patch notes
LICENSE                AGPL-3.0
```

## License

AGPL-3.0-or-later. See [LICENSE](LICENSE).
