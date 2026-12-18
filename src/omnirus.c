/* omnirus.c: live PC-98 / Motif desktop charts for dwm + picom.
 *
 * Copyright (C) 2026 Joao G. <joaovitorgdd@gmail.com>
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or (at
 * your option) any later version. See the LICENSE file for the full text.
 *
 * Panels: CPU, MEMORY, STORAGE, NETWORK, GPU, WEATHER (wttr.in), MUSIC
 * (MPRIS) and NEWS (scrollable RSS/Atom collection). Publishes the dwm bar
 * status through the root window name. Xlib + Xft + Xrender only.
 *
 * Usage: omnirus              canvas + bar status
 *        omnirus --no-status  canvas only
 *        omnirus --dump f.ppm one offscreen frame (PPM), for tuning
 *        omnirus --news       print the parsed RSS items and exit
 */
#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xft/Xft.h>
#include <X11/extensions/Xrender.h>
#include <X11/cursorfont.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <unistd.h>
#include <time.h>
#include <ctype.h>
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <arpa/inet.h>
#include <sys/utsname.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <sys/time.h>

/* ------------------------------------------------------------------ palette */
enum {
	C_BG0, C_BG1, C_BG2, C_BG3, C_BHI, C_BLO, C_BMID,
	C_FG, C_FGD, C_FGD2,
	C_RED, C_GREEN, C_YELLOW, C_BLUE, C_MAGENTA, C_CYAN, C_WHITE, C_BLACK,
	C_NPAL
};
static char palhex_buf[C_NPAL][8];
static const char *palhex[C_NPAL];

/* ------------------------------------------------------------------ config */
static struct {
	char city[64];
	char feeds_file[256];
	char palette_file[256];
	char lat_host[64];
	int lat_port;
	int weather_refresh, news_refresh;
	int news_scroll_step, news_autoscroll;
	char hide[8][64];      /* drop items whose title contains any of these */
	int nhide;
	char hide_ex[8][64];   /* ... unless the title also contains one of these */
	int nhide_ex;
	char cmd[7][256];   /* cpu, mem, storage, net, gpu, weather, system */
} cfg;
static struct sockaddr_in lat_addr;
static int lat_addr_ok;

static void cfg_defaults(void)
{
	snprintf(cfg.city, sizeof cfg.city, "Campinas");
	snprintf(cfg.feeds_file, sizeof cfg.feeds_file, "~/.config/omnirus/feeds");
	snprintf(cfg.palette_file, sizeof cfg.palette_file, "~/.Xresources");
	snprintf(cfg.lat_host, sizeof cfg.lat_host, "1.1.1.1");
	cfg.lat_port = 443;
	cfg.weather_refresh = 900;
	cfg.news_refresh = 300;
	cfg.news_scroll_step = 3;
	cfg.news_autoscroll = 0;
	cfg.nhide = 0;
	cfg.nhide_ex = 0;
	snprintf(cfg.cmd[0], sizeof cfg.cmd[0], "urxvt -e htop");
	snprintf(cfg.cmd[1], sizeof cfg.cmd[1], "urxvt -e htop");
	snprintf(cfg.cmd[2], sizeof cfg.cmd[2], "xdg-open \"$HOME/games\"");
	snprintf(cfg.cmd[3], sizeof cfg.cmd[3], "urxvt -e nmtui");
	snprintf(cfg.cmd[4], sizeof cfg.cmd[4], "urxvt -e sh -c 'watch -n1 sensors'");
	cfg.cmd[5][0] = 0;   /* built from city unless overridden */
	cfg.cmd[6][0] = 0;   /* SYSTEM panel display-only by default */
}

static void expand_path(const char *in, char *out, size_t n)
{
	if (in[0] == '~' && (in[1] == '/' || in[1] == '\0')) {
		const char *home = getenv("HOME");
		snprintf(out, n, "%s%s", home ? home : "", in + 1);
	} else {
		snprintf(out, n, "%s", in);
	}
}

static char *trimws(char *s)
{
	while (*s == ' ' || *s == '\t') s++;
	char *e = s + strlen(s);
	while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\r'))
		*--e = 0;
	return s;
}

static void parse_list(char *val, char dst[][64], int max, int *count)
{
	*count = 0;
	char *tok = val;
	while (tok && *tok && *count < max) {
		char *comma = strchr(tok, ',');
		if (comma) *comma = 0;
		char *t = trimws(tok);
		if (*t) snprintf(dst[(*count)++], 64, "%s", t);
		tok = comma ? comma + 1 : NULL;
	}
}

/*
 * Config file: $OMNIRUS_CONFIG or ~/.config/omnirus/config, "key = value".
 * Missing file or keys fall back to the built-in defaults.
 */
static void config_init(void)
{
	cfg_defaults();
	char path[512];
	const char *envp = getenv("OMNIRUS_CONFIG");
	if (envp && *envp) {
		expand_path(envp, path, sizeof path);
	} else {
		const char *home = getenv("HOME");
		snprintf(path, sizeof path, "%s/.config/omnirus/config", home ? home : "");
	}
	int weather_cmd_set = 0;
	FILE *f = fopen(path, "r");
	if (f) {
		char line[1024];
		while (fgets(line, sizeof line, f)) {
			char *h = line;
			while (*h == ' ' || *h == '\t') h++;
			if (*h == '#' || *h == '\n' || *h == '\0') continue;
			char *eq = strchr(line, '=');
			if (!eq) continue;
			*eq = 0;
			char *key = trimws(line);
			char *val = trimws(eq + 1);
			if (!strcmp(key, "city")) snprintf(cfg.city, sizeof cfg.city, "%s", val);
			else if (!strcmp(key, "feeds_file")) snprintf(cfg.feeds_file, sizeof cfg.feeds_file, "%s", val);
			else if (!strcmp(key, "palette")) snprintf(cfg.palette_file, sizeof cfg.palette_file, "%s", val);
			else if (!strcmp(key, "latency_host")) snprintf(cfg.lat_host, sizeof cfg.lat_host, "%s", val);
			else if (!strcmp(key, "latency_port")) cfg.lat_port = atoi(val);
			else if (!strcmp(key, "weather_refresh")) cfg.weather_refresh = atoi(val);
			else if (!strcmp(key, "news_refresh")) cfg.news_refresh = atoi(val);
			else if (!strcmp(key, "news_scroll_step")) cfg.news_scroll_step = atoi(val);
			else if (!strcmp(key, "news_autoscroll_sec")) cfg.news_autoscroll = atoi(val);
			else if (!strcmp(key, "news_hide_titles")) parse_list(val, cfg.hide, 8, &cfg.nhide);
			else if (!strcmp(key, "news_hide_except")) parse_list(val, cfg.hide_ex, 8, &cfg.nhide_ex);
			else if (!strcmp(key, "cmd_cpu")) snprintf(cfg.cmd[0], sizeof cfg.cmd[0], "%s", val);
			else if (!strcmp(key, "cmd_mem")) snprintf(cfg.cmd[1], sizeof cfg.cmd[1], "%s", val);
			else if (!strcmp(key, "cmd_storage")) snprintf(cfg.cmd[2], sizeof cfg.cmd[2], "%s", val);
			else if (!strcmp(key, "cmd_net")) snprintf(cfg.cmd[3], sizeof cfg.cmd[3], "%s", val);
			else if (!strcmp(key, "cmd_gpu")) snprintf(cfg.cmd[4], sizeof cfg.cmd[4], "%s", val);
			else if (!strcmp(key, "cmd_weather")) {
				snprintf(cfg.cmd[5], sizeof cfg.cmd[5], "%s", val);
				weather_cmd_set = 1;
			} else if (!strcmp(key, "cmd_system")) {
				snprintf(cfg.cmd[6], sizeof cfg.cmd[6], "%s", val);
			}
		}
		fclose(f);
	}
	if (!weather_cmd_set || !cfg.cmd[5][0])
		snprintf(cfg.cmd[5], sizeof cfg.cmd[5],
		         "xdg-open 'https://wttr.in/%s'", cfg.city);
	if (cfg.weather_refresh < 30) cfg.weather_refresh = 30;
	if (cfg.news_refresh < 30) cfg.news_refresh = 30;
	if (cfg.news_scroll_step < 1) cfg.news_scroll_step = 1;
	if (cfg.lat_port <= 0 || cfg.lat_port > 65535) cfg.lat_port = 443;

	/* resolve the latency probe target once */
	memset(&lat_addr, 0, sizeof lat_addr);
	lat_addr.sin_family = AF_INET;
	lat_addr.sin_port = htons((unsigned short)cfg.lat_port);
	if (inet_pton(AF_INET, cfg.lat_host, &lat_addr.sin_addr) != 1) {
		struct addrinfo hints = { 0 }, *res = NULL;
		hints.ai_family = AF_INET;
		hints.ai_socktype = SOCK_STREAM;
		if (getaddrinfo(cfg.lat_host, NULL, &hints, &res) == 0 && res) {
			memcpy(&lat_addr, res->ai_addr, sizeof(struct sockaddr_in));
			lat_addr.sin_port = htons((unsigned short)cfg.lat_port);
			freeaddrinfo(res);
		} else {
			inet_pton(AF_INET, "1.1.1.1", &lat_addr.sin_addr);
		}
	}
	lat_addr_ok = 1;
}

static int hex_rgb(const char *s, int *r, int *g, int *b)
{
	if (*s == '#') s++;
	if (strlen(s) < 6) return 0;
	unsigned v = 0;
	for (int i = 0; i < 6; i++) {
		char c = s[i];
		if (!isxdigit((unsigned char)c)) return 0;
		v = v * 16 + (unsigned)(isdigit((unsigned char)c)
		                        ? c - '0' : tolower((unsigned char)c) - 'a' + 10);
	}
	*r = (int)((v >> 16) & 0xff);
	*g = (int)((v >> 8) & 0xff);
	*b = (int)(v & 0xff);
	return 1;
}

static void set_hex(int ci, int r, int g, int b)
{
	if (r < 0) r = 0;
	if (r > 255) r = 255;
	if (g < 0) g = 0;
	if (g > 255) g = 255;
	if (b < 0) b = 0;
	if (b > 255) b = 255;
	snprintf(palhex_buf[ci], sizeof palhex_buf[ci], "#%02x%02x%02x", r, g, b);
	palhex[ci] = palhex_buf[ci];
}

/*
 * Palette source of truth is ~/.Xresources: *.background / *.foreground /
 * *.color0..15. The Motif chrome tones are derived from *.background (with a
 * warm bias when the background itself is warm, so Monokai keeps its brown
 * blacks, while a cool palette gets neutral greys).
 */
static void load_palette(void)
{
	static const char *defs[16] = {
		"#48483e", "#dc2566", "#8fc029", "#d4c96e",
		"#55bcce", "#9358fe", "#56b7a5", "#acada1",
		"#76715e", "#fa2772", "#a7e22e", "#e7db75",
		"#66d9ee", "#ae82ff", "#66efd5", "#cfd0c2",
	};
	int fg[3] = { 0xf1, 0xeb, 0xeb }, bg[3] = { 0x27, 0x28, 0x22 };
	int col[16][3];
	for (int i = 0; i < 16; i++)
		hex_rgb(defs[i], &col[i][0], &col[i][1], &col[i][2]);

	char path[512];
	expand_path(cfg.palette_file, path, sizeof path);
	FILE *f = fopen(path, "r");
	if (f) {
		char line[512];
		while (fgets(line, sizeof line, f)) {
			if (line[0] == '!' || (line[0] == '#' && !strchr(line, ':'))) continue;
			char *h = strchr(line, '#');
			char *colon = strchr(line, ':');
			if (!h || !colon || colon > h) continue;
			int r, g, b;
			if (!hex_rgb(h, &r, &g, &b)) continue;
			*colon = 0;
			char *key = line;
			while (*key == ' ' || *key == '\t') key++;
			if (strstr(key, "background")) {
				bg[0] = r; bg[1] = g; bg[2] = b;
			} else if (strstr(key, "foreground")) {
				fg[0] = r; fg[1] = g; fg[2] = b;
			} else {
				char *cp = strstr(key, "color");
				if (cp && isdigit((unsigned char)cp[5])) {
					int n = atoi(cp + 5);
					if (n >= 0 && n < 16) {
						col[n][0] = r; col[n][1] = g; col[n][2] = b;
					}
				}
			}
		}
		fclose(f);
	}

	set_hex(C_FG, fg[0], fg[1], fg[2]);
	set_hex(C_FGD, col[7][0], col[7][1], col[7][2]);
	set_hex(C_FGD2, col[8][0], col[8][1], col[8][2]);
	set_hex(C_BLACK, col[0][0], col[0][1], col[0][2]);
	set_hex(C_RED, col[9][0], col[9][1], col[9][2]);
	set_hex(C_GREEN, col[10][0], col[10][1], col[10][2]);
	set_hex(C_YELLOW, col[11][0], col[11][1], col[11][2]);
	set_hex(C_BLUE, col[12][0], col[12][1], col[12][2]);
	set_hex(C_MAGENTA, col[13][0], col[13][1], col[13][2]);
	set_hex(C_CYAN, col[14][0], col[14][1], col[14][2]);
	set_hex(C_WHITE, col[15][0], col[15][1], col[15][2]);

	/* warm bias only when the background is a warm tone */
	double gw = 0.88, bw = 0.90;
	if (bg[0] < bg[2]) { gw = 1.0; bw = 1.0; }
	static const double k[C_BMID + 1] = { 0 };
	struct { int ci; double k; } tones[] = {
		{ C_BG0, 0.62 }, { C_BG1, 0.85 }, { C_BG2, 1.077 }, { C_BG3, 1.36 },
		{ C_BHI, 2.36 }, { C_BLO, 0.28 }, { C_BMID, 1.615 },
	};
	for (unsigned i = 0; i < sizeof tones / sizeof tones[0]; i++) {
		double m = tones[i].k;
		set_hex(tones[i].ci, (int)(bg[0] * m + 0.5),
		        (int)(bg[1] * m * gw + 0.5), (int)(bg[2] * m * bw + 0.5));
	}
	(void)k;
}

/* ----------------------------------------------------------------- globals */
static Display *dpy;
static int screen, W, H;
static Window root, win;
static Visual *visual;
static Colormap cmap;
static Pixmap buf;
static GC gc;
static XftDraw *xft;
static unsigned long px[C_NPAL];
static XftColor xc[C_NPAL];
static Pixmap stipple[4];
static Picture bufpic, scanpat;
static int have_xrender;
static int need_redraw = 1;
static int publish_status = 1;

static XftFont *fS, *fN, *fB, *fH;   /* 12px, 14px, bold 14px, bold 24px */

/* layout */
static int MARGIN = 24, GAP = 16;
static int HDR_Y = 28, HDR_H = 34;
static int COLS_Y, COLS_BOT, LX[3], LXW;
static int col_h[3][3];   /* 3 panels per column; last one fills the rest */

typedef struct { int x, y, w, h; } Rect;

static Rect panel_outer(int col, int idx);
static Rect inner_rect(int x, int y, int w, int h);
static void music_controls(Rect c, Rect *prev, Rect *play, Rect *next, Rect *prog);
static int in_rect(int x, int y, const Rect *r);

/* ------------------------------------------------------------------ helpers */
static unsigned long parse_px(const char *hex)
{
	XColor c;
	if (!XParseColor(dpy, cmap, hex, &c)) return 0;
	if (!XAllocColor(dpy, cmap, &c)) return 0;
	return c.pixel;
}

static void init_colors(void)
{
	int i;
	XRenderColor rc;
	for (i = 0; i < C_NPAL; i++)
		px[i] = parse_px(palhex[i]);
	for (i = 0; i < C_NPAL; i++) {
		unsigned long p = px[i];
		rc.red = (unsigned short)(((p >> 16) & 0xff) * 257);
		rc.green = (unsigned short)(((p >> 8) & 0xff) * 257);
		rc.blue = (unsigned short)((p & 0xff) * 257);
		rc.alpha = 0xffff;
		XftColorAllocValue(dpy, visual, cmap, &rc, &xc[i]);
	}
}

static void init_fonts(void)
{
	fS = XftFontOpenName(dpy, screen, "Terminus:pixelsize=12");
	fN = XftFontOpenName(dpy, screen, "Terminus:pixelsize=14");
	fB = XftFontOpenName(dpy, screen, "Terminus:style=Bold:pixelsize=14");
	fH = XftFontOpenName(dpy, screen, "Terminus:style=Bold:pixelsize=24");
	if (!fS || !fN || !fB || !fH) { fprintf(stderr, "omnirus: no Terminus\n"); exit(1); }
}

static void fill(int x, int y, int w, int h, int ci)
{
	if (w <= 0 || h <= 0) return;
	XSetForeground(dpy, gc, px[ci]);
	XFillRectangle(dpy, buf, gc, x, y, (unsigned)w, (unsigned)h);
}

static void rect(int x, int y, int w, int h, int ci)
{
	if (w <= 0 || h <= 0) return;
	XSetForeground(dpy, gc, px[ci]);
	XDrawRectangle(dpy, buf, gc, x, y, (unsigned)(w - 1), (unsigned)(h - 1));
}

static void hline(int x, int y, int w, int ci)
{
	if (w <= 0) return;
	XSetForeground(dpy, gc, px[ci]);
	XDrawLine(dpy, buf, gc, x, y, x + w - 1, y);
}

static void vline(int x, int y, int h, int ci)
{
	if (h <= 0) return;
	XSetForeground(dpy, gc, px[ci]);
	XDrawLine(dpy, buf, gc, x, y, x, y + h - 1);
}

static void line(int x0, int y0, int x1, int y1, int ci)
{
	XSetForeground(dpy, gc, px[ci]);
	XDrawLine(dpy, buf, gc, x0, y0, x1, y1);
}

static void stipple_fill(int x, int y, int w, int h, int ci, int lvl)
{
	if (w <= 0 || h <= 0) return;
	XSetFillStyle(dpy, gc, FillStippled);
	XSetStipple(dpy, gc, stipple[lvl]);
	XSetForeground(dpy, gc, px[ci]);
	XFillRectangle(dpy, buf, gc, x, y, (unsigned)w, (unsigned)h);
	XSetFillStyle(dpy, gc, FillSolid);
}

static void bevel_raise(int x, int y, int w, int h)
{
	hline(x, y, w, C_BHI);
	vline(x, y, h, C_BHI);
	hline(x, y + h - 1, w, C_BLO);
	vline(x + w - 1, y, h, C_BLO);
}

static void bevel_sink(int x, int y, int w, int h)
{
	hline(x, y, w, C_BLO);
	vline(x, y, h, C_BLO);
	hline(x, y + h - 1, w, C_BHI);
	vline(x + w - 1, y, h, C_BHI);
}

static void field(int x, int y, int w, int h, int bgci)
{
	fill(x, y, w, h, bgci);
	bevel_sink(x, y, w, h);
}

static void clip_set(int x, int y, int w, int h)
{
	XRectangle r;
	r.x = (short)x; r.y = (short)y;
	r.width = (unsigned short)w; r.height = (unsigned short)h;
	XSetClipRectangles(dpy, gc, 0, 0, &r, 1, Unsorted);
	XftDrawSetClipRectangles(xft, 0, 0, &r, 1);
}

static void clip_reset(void)
{
	XSetClipMask(dpy, gc, None);
	XftDrawSetClip(xft, None);
}

static int tw(XftFont *f, const char *s)
{
	XGlyphInfo gi;
	XftTextExtentsUtf8(dpy, f, (const FcChar8 *)s, (int)strlen(s), &gi);
	return gi.xOff;
}

static void text(XftFont *f, int x, int base, const char *s, int ci)
{
	XftDrawStringUtf8(xft, &xc[ci], f, x, base, (const FcChar8 *)s, (int)strlen(s));
}

static void text_right(XftFont *f, int right, int base, const char *s, int ci)
{
	text(f, right - tw(f, s), base, s, ci);
}

/* copy src into out, chopping to fit maxpx (UTF-8 aware), appending ".." */
static void fit_text(char *out, size_t outn, const char *src, int maxpx, XftFont *f)
{
	if (!outn) return;
	snprintf(out, outn, "%s", src);
	if (tw(f, out) <= maxpx) return;
	size_t len = strlen(out);
	while (len > 2) {
		len--;
		while (len > 0 && ((unsigned char)out[len] & 0xC0) == 0x80) len--;
		char save = out[len];
		out[len] = 0;
		char tmp[512];
		snprintf(tmp, sizeof tmp, "%s..", out);
		if (tw(f, tmp) <= maxpx) { snprintf(out, outn, "%s", tmp); return; }
		out[len] = save;
	}
	out[0] = 0;
}

/* ------------------------------------------------------------------ chrome */
/* Framed chart box: bevel + accent tick + label, no window decorations. */
static Rect box(int x, int y, int w, int h, const char *label, int accent)
{
	Rect r;
	fill(x, y, w, h, C_BG2);
	rect(x, y, w, h, C_BLO);
	bevel_raise(x + 1, y + 1, w - 2, h - 2);
	/* accent tick + label */
	fill(x + 6, y + 7, 3, 12, accent);
	text(fB, x + 16, y + 19, label, accent);
	hline(x + 6, y + 26, w - 12, C_BG3);
	r.x = x + 10; r.y = y + 34;
	r.w = w - 20; r.h = h - 34 - 8;
	return r;
}

/* ------------------------------------------------------------------- logo */
static const unsigned char glyph57[5][7] = {
	/* P */ { 0x1e,0x11,0x11,0x1e,0x10,0x10,0x10 },
	/* C */ { 0x0e,0x11,0x10,0x10,0x10,0x11,0x0e },
	/* - */ { 0x00,0x00,0x00,0x1f,0x00,0x00,0x00 },
	/* 9 */ { 0x0e,0x11,0x11,0x0f,0x01,0x11,0x0e },
	/* 8 */ { 0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e },
};

static void pixel_glyph(int x, int y, int scale, const unsigned char *rows, int ci)
{
	for (int r = 0; r < 7; r++)
		for (int c = 0; c < 5; c++)
			if (rows[r] & (1 << (4 - c)))
				fill(x + c * scale, y + r * scale, scale, scale, ci);
}

static void pixel_logo(int x, int y, int scale, int ci)
{
	int adv = 5 * scale + scale;
	for (int i = 0; i < 5; i++)
		pixel_glyph(x + i * adv, y, scale, glyph57[i], ci);
}

/* ------------------------------------------------------------------ data */
/* cpu */
static double cpu_pct, cpu_hist[200];
static double core_pct[64];
static int ncores;
static long long c_ptot[65], c_pidle[65];
static int cpu_have_prev;

/* mem */
static double mem_total, mem_used, mem_avail, mem_cache, swap_total, swap_used;

static double loadavg[3], uptime_sec;
static double temp_cpu, temp_gpu;

/* storage */
typedef struct {
	const char *label;
	char mount[160];
	char dev[32];
	int mounted;
	double total, used, pct;
} Disk;
static Disk disks[2];
static double rd_rate, wr_rate, rd_hist[200], wr_hist[200];
static double disk_prev_rd, disk_prev_wr, rd_tot, wr_tot;
static int disk_io_ok, disk_have_prev;
static char disk_dev[24] = "";

/* network */
static char net_iface[16] = "wlan0", net_ip[40] = "-", net_ssid[64] = "-";
static double rx_rate, tx_rate, rx_hist[200], tx_hist[200], rx_max, tx_max;
static unsigned long long rx_tot, tx_tot;
static int wifi_qual = -1, wifi_dbm = 0, wifi_has;

/* gpu */
static double gpu_busy, gpu_hist[200], gpu_vram_used, gpu_vram_total, gpu_power, gpu_sclk;
static char p_gpu_busy[128], p_gpu_vused[128], p_gpu_vtot[128], p_gpu_sclk[128], p_gpu_power[128];

/* weather (wttr.in) */
static struct {
	int valid;
	char cond[64], temp[16], feel[16], hum[16], wind[32];
	char precip[16], uv[8], press[16], loc[64], stamp[8];
	double t_num;
	struct { char date[12]; double tmax, tmin; int valid; } days[3];
} wx;
static time_t wx_last_try, wx_parsed_mtime;

/* network latency probe (non-blocking TCP connect) */
static int lat_fd = -1;
static double lat_t0_ms, lat_ms = 0;
static int lat_fail;
static double lat_hist[200];
static int lat_inflight;

/* input / interaction */
static Cursor cur_default, cur_hand;
static int hover_panel = -1;   /* col*10+idx, -1 = none */
static int hover_btn = -1;     /* 0 prev, 1 play, 2 next */
static int hover_row = -1;     /* news row */
static int need_music_resample;

static int json_string(const char *p, char *out, size_t n);
static const char *spark_blocks[8] = { "\u2581", "\u2582", "\u2583", "\u2584",
                                        "\u2585", "\u2586", "\u2587", "\u2588" };

/* music (MPRIS + audio spectrum) */
static struct {
	int valid, playing;
	char state[16];
	char title[160], artist[120];
	double len_s, pos_s;
	time_t pos_at;
} mus;
/* news (RSS/Atom) */
typedef struct { char name[16]; char url[256]; } Feed;
static Feed feeds[8];
static int nfeeds;
typedef struct { char src[16]; char title[160]; char link[256]; } NewsItem;
static NewsItem news[200];
static int news_scroll;
static int nnews;
static time_t news_ready_seen, news_last_try, news_updated;

/* static machine info */
static char temp_file_cpu[128], temp_file_gpu[128];
static char hostname[64], kern[64], cpuname[96];
static int nproc_sys;

static long long net_prev_rx, net_prev_tx;
static time_t last_sample_t;

/* volume */
static int vol_pct = -1, vol_mute;

/* ------------------------------------------------------------------ reading */
static int read_line_file(const char *path, char *out, size_t n)
{
	FILE *f = fopen(path, "r");
	if (!f) return 0;
	int ok = fgets(out, (int)n, f) != NULL;
	fclose(f);
	return ok;
}

static int read_int_file(const char *path, long long *out)
{
	char b[64];
	if (!path || !path[0] || !read_line_file(path, b, sizeof b)) return 0;
	*out = atoll(b);
	return 1;
}

static double read_temp_from(const char *path)
{
	char b[64];
	if (!path || !path[0] || !read_line_file(path, b, sizeof b)) return 0;
	return atof(b) / 1000.0;
}

static time_t file_mtime(const char *path)
{
	struct stat st;
	if (stat(path, &st) != 0) return 0;
	return st.st_mtime;
}

static double mono_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static void latency_push(double ms, int fail)
{
	lat_ms = ms;
	lat_fail = fail;
	memmove(lat_hist, lat_hist + 1, sizeof(double) * 199);
	lat_hist[199] = ms;
}

/* non-blocking TCP connect to 1.1.1.1:443, resolved from the main poll loop */
static void latency_start(void)
{
	if (lat_inflight) return;
	lat_inflight = 1;
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	if (fd < 0) {
		latency_push(800, 1);
		lat_inflight = 0;
		return;
	}
	if (!lat_addr_ok) {
		close(fd);
		latency_push(800, 1);
		lat_inflight = 0;
		return;
	}
	lat_t0_ms = mono_ms();
	int r = connect(fd, (struct sockaddr *)&lat_addr, sizeof lat_addr);
	if (r == 0) {
		latency_push(mono_ms() - lat_t0_ms, 0);
		close(fd);
		lat_inflight = 0;
		return;
	}
	if (errno == EINPROGRESS) {
		lat_fd = fd;
		return;
	}
	close(fd);
	latency_push(800, 1);
	lat_inflight = 0;
}

static void latency_poll(void)
{
	if (lat_fd < 0) return;
	double dt = mono_ms() - lat_t0_ms;
	struct pollfd p = { lat_fd, POLLOUT, 0 };
	int pr = poll(&p, 1, 0);
	if (pr > 0) {
		int err = 0;
		socklen_t l = sizeof err;
		getsockopt(lat_fd, SOL_SOCKET, SO_ERROR, (void *)&err, &l);
		close(lat_fd);
		lat_fd = -1;
		lat_inflight = 0;
		if (err == 0) latency_push(dt, 0);
		else latency_push(800, 1);
	} else if (dt > 800) {
		close(lat_fd);
		lat_fd = -1;
		lat_inflight = 0;
		latency_push(800, 1);
	}
}

/* used by --dump so a single frame has some sparkline samples */
static void latency_probe_sync(int samples)
{
	for (int i = 0; i < samples; i++) {
		latency_start();
		for (int k = 0; k < 40 && lat_fd >= 0; k++) {
			usleep(2000);
			latency_poll();
		}
		if (lat_fd >= 0) {
			close(lat_fd);
			lat_fd = -1;
			lat_inflight = 0;
			latency_push(800, 1);
		}
	}
}

static void find_temps(void)
{
	DIR *d = opendir("/sys/class/hwmon");
	struct dirent *de;
	char p[320], nm[128];
	if (!d) return;
	while ((de = readdir(d))) {
		if (strncmp(de->d_name, "hwmon", 5)) continue;
		snprintf(p, sizeof p, "/sys/class/hwmon/%.40s/name", de->d_name);
		if (!read_line_file(p, nm, sizeof nm)) continue;
		nm[strcspn(nm, "\n")] = 0;
		if (!strcmp(nm, "coretemp") && !temp_file_cpu[0])
			snprintf(temp_file_cpu, sizeof temp_file_cpu,
			         "/sys/class/hwmon/%.40s/temp1_input", de->d_name);
		if (!strcmp(nm, "amdgpu")) {
			if (!temp_file_gpu[0])
				snprintf(temp_file_gpu, sizeof temp_file_gpu,
				         "/sys/class/hwmon/%.40s/temp1_input", de->d_name);
			if (!p_gpu_power[0])
				snprintf(p_gpu_power, sizeof p_gpu_power,
				         "/sys/class/hwmon/%.40s/power1_average", de->d_name);
		}
	}
	closedir(d);
	if (!temp_file_cpu[0]) {
		DIR *t = opendir("/sys/class/thermal");
		if (t) {
			while ((de = readdir(t))) {
				if (strncmp(de->d_name, "thermal_zone", 12)) continue;
				snprintf(p, sizeof p, "/sys/class/thermal/%.40s/type", de->d_name);
				if (!read_line_file(p, nm, sizeof nm)) continue;
				nm[strcspn(nm, "\n")] = 0;
				if (!strncmp(nm, "x86_pkg_temp", 12)) {
					snprintf(temp_file_cpu, sizeof temp_file_cpu,
					         "/sys/class/thermal/%.40s/temp", de->d_name);
					break;
				}
			}
			closedir(t);
		}
	}
}

/* ------------------------------------------------------------------ samplers */
static void sample_cpu(void)
{
	FILE *f = fopen("/proc/stat", "r");
	char line[512];
	if (!f) return;
	while (fgets(line, sizeof line, f)) {
		if (strncmp(line, "cpu", 3)) break;
		int idx = 0;
		if (isdigit((unsigned char)line[3]))
			idx = atoi(line + 3) + 1;
		if (idx >= 65) continue;
		long long v[8] = {0};
		char *p = line;
		while (*p && *p != ' ') p++;
		int nf = sscanf(p, "%lld %lld %lld %lld %lld %lld %lld %lld",
		                &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
		if (nf < 4) continue;
		long long tot = v[0] + v[1] + v[2] + v[3] + v[4] + v[5] + v[6] + v[7];
		long long idle = v[3] + v[4];
		if (cpu_have_prev) {
			long long dt = tot - c_ptot[idx], di = idle - c_pidle[idx];
			double pct = dt > 0 ? 100.0 * (double)(dt - di) / (double)dt : 0;
			if (pct < 0) pct = 0;
			if (pct > 100) pct = 100;
			if (idx == 0) cpu_pct = pct;
			else if (idx - 1 < 64) {
				core_pct[idx - 1] = pct;
				if (idx > ncores) ncores = idx;
			}
		}
		c_ptot[idx] = tot;
		c_pidle[idx] = idle;
	}
	fclose(f);
	cpu_have_prev = 1;

	memmove(cpu_hist, cpu_hist + 1, sizeof(double) * 199);
	cpu_hist[199] = cpu_pct;

	getloadavg(loadavg, 3);
	{
		char b[64];
		if (read_line_file("/proc/uptime", b, sizeof b))
			uptime_sec = atof(b);
	}
	temp_cpu = read_temp_from(temp_file_cpu);
	temp_gpu = read_temp_from(temp_file_gpu);
}

static void sample_mem(void)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char k[64], unit[16];
	long long v;
	if (!f) return;
	long long total = 0, avail = 0, swap_t = 0, swap_f = 0, cached = 0;
	while (fscanf(f, "%63s %lld %15s", k, &v, unit) == 3) {
		if (!strcmp(k, "MemTotal:")) total = v;
		else if (!strcmp(k, "MemAvailable:")) avail = v;
		else if (!strcmp(k, "SwapTotal:")) swap_t = v;
		else if (!strcmp(k, "SwapFree:")) swap_f = v;
		else if (!strcmp(k, "Cached:")) cached = v;
	}
	fclose(f);
	if (total > 0) {
		mem_total = total / 1048576.0;
		mem_avail = avail / 1048576.0;
		mem_used = mem_total - mem_avail;
		mem_cache = cached / 1048576.0;
		swap_total = swap_t / 1048576.0;
		swap_used = (swap_t - swap_f) / 1048576.0;
	}
}

static int read_iface_bytes(const char *iface, unsigned long long *rx, unsigned long long *tx)
{
	FILE *f = fopen("/proc/net/dev", "r");
	char line[512], nm[32];
	if (!f) return 0;
	int ok = 0;
	while (fgets(line, sizeof line, f)) {
		char *colon = strchr(line, ':');
		if (!colon) continue;
		sscanf(line, " %31[^:]", nm);
		if (strcmp(nm, iface)) continue;
		unsigned long long r = 0, t = 0;
		sscanf(colon + 1,
		       "%llu %*u %*u %*u %*u %*u %*u %*u %llu", &r, &t);
		*rx = r; *tx = t;
		ok = 1;
		break;
	}
	fclose(f);
	return ok;
}

static void sample_net(void)
{
	unsigned long long rx = 0, tx = 0;
	if (read_iface_bytes(net_iface, &rx, &tx)) {
		if (last_sample_t) {
			long long drx = (long long)(rx - net_prev_rx);
			long long dtx = (long long)(tx - net_prev_tx);
			if (drx < 0) drx = 0;
			if (dtx < 0) dtx = 0;
			rx_rate = (double)drx;
			tx_rate = (double)dtx;
		}
		net_prev_rx = (long long)rx;
		net_prev_tx = (long long)tx;
		rx_tot = rx;
		tx_tot = tx;
		memmove(rx_hist, rx_hist + 1, sizeof(double) * 199);
		rx_hist[199] = rx_rate;
		memmove(tx_hist, tx_hist + 1, sizeof(double) * 199);
		tx_hist[199] = tx_rate;
		rx_max = 2048;
		tx_max = 1024;
		for (int i = 0; i < 200; i++) {
			if (rx_hist[i] > rx_max) rx_max = rx_hist[i];
			if (tx_hist[i] > tx_max) tx_max = tx_hist[i];
		}
	}

	char b[256];
	wifi_has = 0;
	if (read_line_file("/proc/net/wireless", b, sizeof b)) {
		FILE *f = fopen("/proc/net/wireless", "r");
		if (f) {
			char line[256];
			fgets(line, sizeof line, f);
			fgets(line, sizeof line, f);
			while (fgets(line, sizeof line, f)) {
				char nm[32];
				float q = 0, lvl = 0;
				if (sscanf(line, " %31[^:]: %*x %f %f", nm, &q, &lvl) >= 1) {
					if (!strncmp(nm, net_iface, strlen(net_iface))) {
						wifi_qual = (int)q;
						wifi_dbm = (int)lvl;
						wifi_has = 1;
					}
				}
			}
			fclose(f);
		}
	}
}

static void sample_ip(void)
{
	struct ifaddrs *ifa;
	net_ip[0] = 0;
	if (getifaddrs(&ifa) == 0) {
		for (struct ifaddrs *i = ifa; i; i = i->ifa_next) {
			if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
			if (strcmp(i->ifa_name, net_iface)) continue;
			struct sockaddr_in *sin = (struct sockaddr_in *)i->ifa_addr;
			inet_ntop(AF_INET, &sin->sin_addr, net_ip, sizeof net_ip);
			break;
		}
		freeifaddrs(ifa);
	}
	if (!net_ip[0]) snprintf(net_ip, sizeof net_ip, "-");
}

static void sample_ssid(void)
{
	char cmd[128];
	snprintf(cmd, sizeof cmd,
	         "nmcli -g GENERAL.CONNECTION dev show %.15s 2>/dev/null", net_iface);
	FILE *p = popen(cmd, "r");
	if (!p) return;
	char b[64];
	if (fgets(b, sizeof b, p)) {
		b[strcspn(b, "\n")] = 0;
		if (b[0]) snprintf(net_ssid, sizeof net_ssid, "%s", b);
	}
	pclose(p);
}

static void init_disks(void)
{
	const char *home = getenv("HOME");
	snprintf(disks[0].mount, sizeof disks[0].mount, "/");
	disks[0].label = "root";
	snprintf(disks[1].mount, sizeof disks[1].mount, "%s/games", home ? home : "/home");
	disks[1].label = "games";

	/* resolve device names from /proc/mounts */
	FILE *f = fopen("/proc/mounts", "r");
	if (f) {
		char dev[128], mnt[256], rest[512];
		while (fgets(rest, sizeof rest, f)) {
			if (sscanf(rest, "%127s %255s", dev, mnt) != 2) continue;
			for (int i = 0; i < 2; i++) {
				if (strcmp(mnt, disks[i].mount)) continue;
				const char *base = strrchr(dev, '/');
				base = base ? base + 1 : dev;
				snprintf(disks[i].dev, sizeof disks[i].dev, "%.20s", base);
				disks[i].mounted = 1;
			}
		}
		fclose(f);
	}
	if (!disks[0].dev[0]) snprintf(disks[0].dev, sizeof disks[0].dev, "rootfs");
	if (!disks[1].dev[0]) snprintf(disks[1].dev, sizeof disks[1].dev, "sda1");
}

static void sample_disks(void)
{
	for (int i = 0; i < 2; i++) {
		struct statvfs sv;
		if (statvfs(disks[i].mount, &sv) != 0) {
			disks[i].mounted = 0;
			continue;
		}
		double tot = (double)sv.f_blocks * sv.f_frsize;
		double freeb = (double)sv.f_bfree * sv.f_frsize;
		disks[i].total = tot / 1073741824.0;
		disks[i].used = (tot - freeb) / 1073741824.0;
		disks[i].pct = tot > 0 ? 100.0 * (tot - freeb) / tot : 0;
	}
	if (disk_io_ok) {
		FILE *f = fopen("/proc/diskstats", "r");
		char line[512];
		if (!f) return;
		while (fgets(line, sizeof line, f)) {
			char nm[32];
			unsigned long long a, b, sec_r = 0, sec_w = 0;
			if (sscanf(line, "%*u %*u %31s %llu %llu %llu %*u %llu %llu %llu",
			           nm, &a, &b, &sec_r, &a, &b, &sec_w) == 7) {
				if (strcmp(nm, disk_dev)) continue;
				double rdb = (double)sec_r * 512.0;
				double wrb = (double)sec_w * 512.0;
				if (disk_have_prev) {
					double d1 = rdb - disk_prev_rd;
					double d2 = wrb - disk_prev_wr;
					rd_rate = d1 > 0 ? d1 : 0;
					wr_rate = d2 > 0 ? d2 : 0;
				}
				disk_prev_rd = rdb;
				disk_prev_wr = wrb;
				disk_have_prev = 1;
				rd_tot = (unsigned long long)rdb;
				wr_tot = (unsigned long long)wrb;
				memmove(rd_hist, rd_hist + 1, sizeof(double) * 199);
				rd_hist[199] = rd_rate;
				memmove(wr_hist, wr_hist + 1, sizeof(double) * 199);
				wr_hist[199] = wr_rate;
				break;
			}
		}
		fclose(f);
	}
}

static void sample_gpu(void)
{
	long long v = 0;
	if (p_gpu_busy[0] && read_int_file(p_gpu_busy, &v))
		gpu_busy = (double)v;
	if (gpu_busy < 0) gpu_busy = 0;
	if (gpu_busy > 100) gpu_busy = 100;
	memmove(gpu_hist, gpu_hist + 1, sizeof(double) * 199);
	gpu_hist[199] = gpu_busy;

	if (p_gpu_vused[0] && read_int_file(p_gpu_vused, &v))
		gpu_vram_used = (double)v / 1073741824.0;
	if (p_gpu_vtot[0] && read_int_file(p_gpu_vtot, &v))
		gpu_vram_total = (double)v / 1073741824.0;
	if (p_gpu_power[0] && read_int_file(p_gpu_power, &v))
		gpu_power = (double)v / 1000000.0;

	/* current sclk: the line marked with '*' in pp_dpm_sclk */
	gpu_sclk = 0;
	if (p_gpu_sclk[0]) {
		FILE *f = fopen(p_gpu_sclk, "r");
		char b[128];
		if (f) {
			while (fgets(b, sizeof b, f)) {
				if (strchr(b, '*')) {
					double mhz = 0;
					if (sscanf(b, "%*d: %lf", &mhz) == 1)
						gpu_sclk = mhz;
					break;
				}
			}
			fclose(f);
		}
	}
}

static void sample_volume(void)
{
	FILE *p = popen("pactl get-sink-mute @DEFAULT_SINK@ 2>/dev/null; "
	                "pactl get-sink-volume @DEFAULT_SINK@ 2>/dev/null | "
	                "grep -m1 -o '[0-9][0-9]*%' | head -1", "r");
	if (!p) return;
	char l1[128] = "", l2[128] = "";
	if (fgets(l1, sizeof l1, p)) {
		vol_mute = strstr(l1, "yes") != NULL;
		if (fgets(l2, sizeof l2, p))
			vol_pct = atoi(l2);
	}
	pclose(p);
}

/* ---- weather ---- */
static void sanitize_ascii(const char *in, char *out, size_t n)
{
	size_t o = 0;
	for (const unsigned char *p = (const unsigned char *)in; *p && o + 1 < n; p++) {
		if (*p < 0x80) {
			if (*p == '\n' || *p == '\r' || *p == '\t') {
				if (o && out[o - 1] != ' ') out[o++] = ' ';
				continue;
			}
			if (*p == ' ' && o && out[o - 1] == ' ') continue;
			out[o++] = (char)*p;
		}
		/* drop UTF-8 multibyte (arrows, degree signs, emoji) */
	}
	while (o > 0 && out[o - 1] == ' ') o--;
	out[o] = 0;
}

static int json_num_after(const char *json, const char *key, double *out)
{
	char pat[72];
	snprintf(pat, sizeof pat, "\"%.48s\":", key);
	const char *p = strstr(json, pat);
	if (!p) return 0;
	p += strlen(pat);
	while (*p == ' ' || *p == '\n' || *p == '\t' || *p == '\r') p++;
	if (*p == '"') p++;
	*out = strtod(p, NULL);
	return 1;
}

static int json_str_after(const char *json, const char *key, char *out, size_t n)
{
	char pat[72];
	snprintf(pat, sizeof pat, "\"%.48s\":", key);
	const char *p = strstr(json, pat);
	if (!p) return 0;
	p += strlen(pat);
	while (*p == ' ' || *p == '\n' || *p == '\t' || *p == '\r') p++;
	if (*p != '"') return 0;
	return json_string(p, out, n);
}

/* {"value":"..."} nested right after "key": */
static int json_nested_value(const char *json, const char *key, char *out, size_t n)
{
	char pat[72];
	snprintf(pat, sizeof pat, "\"%.48s\":", key);
	const char *p = strstr(json, pat);
	if (!p) return 0;
	const char *v = strstr(p, "\"value\"");
	if (!v || v - p > 300) return 0;
	v = strchr(v, ':');
	if (!v) return 0;
	v++;
	while (*v == ' ' || *v == '\n' || *v == '\t') v++;
	if (*v != '"') return 0;
	return json_string(v, out, n);
}

static void weather_parse(void)
{
	FILE *f = fopen("/tmp/omnirus-weather", "r");
	if (!f) return;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz <= 0 || sz > 400000) { fclose(f); return; }
	char *j = malloc((size_t)sz + 1);
	if (!j) { fclose(f); return; }
	size_t rd = fread(j, 1, (size_t)sz, f);
	j[rd] = 0;
	fclose(f);

	const char *cur = strstr(j, "\"current_condition\"");
	if (!cur) { free(j); return; }
	double temp = 0, feel = 0, hum = 0, windsp = 0, prec = 0, uv = 0, press = 0;
	if (!json_num_after(cur, "temp_C", &temp)) { free(j); return; }
	json_num_after(cur, "FeelsLikeC", &feel);
	json_num_after(cur, "humidity", &hum);
	json_num_after(cur, "windspeedKmph", &windsp);
	json_num_after(cur, "precipMM", &prec);
	json_num_after(cur, "uvIndex", &uv);
	json_num_after(cur, "pressure", &press);

	snprintf(wx.temp, sizeof wx.temp, "%+.0fC", temp);
	wx.t_num = temp;
	snprintf(wx.feel, sizeof wx.feel, "%+.0fC", feel);
	snprintf(wx.hum, sizeof wx.hum, "%.0f%%", hum);
	{
		char dir[24] = "";
		json_str_after(cur, "winddir16Point", dir, sizeof dir);
		snprintf(wx.wind, sizeof wx.wind, "%.0fkm/h %s", windsp, dir);
	}
	snprintf(wx.precip, sizeof wx.precip, "%.1fmm", prec);
	snprintf(wx.uv, sizeof wx.uv, "%.0f", uv);
	snprintf(wx.press, sizeof wx.press, "%.0fhPa", press);
	wx.cond[0] = 0;
	{
		char desc[64];
		if (json_nested_value(cur, "weatherDesc", desc, sizeof desc))
			sanitize_ascii(desc, wx.cond, sizeof wx.cond);
	}
	{
		char area[48] = "", region[48] = "";
		const char *na = strstr(j, "\"nearest_area\"");
		if (na) {
			json_nested_value(na, "areaName", area, sizeof area);
			json_nested_value(na, "region", region, sizeof region);
		}
		if (area[0] && region[0])
			snprintf(wx.loc, sizeof wx.loc, "%s, %s", area, region);
		else if (area[0])
			snprintf(wx.loc, sizeof wx.loc, "%s", area);
		else
			snprintf(wx.loc, sizeof wx.loc, "Campinas");
	}
	{
		const char *w = strstr(j, "\"weather\":");
		for (int i = 0; i < 3; i++) {
			wx.days[i].valid = 0;
			if (!w) break;
			const char *dpos = strstr(w, "\"date\"");
			if (!dpos) break;
			char date[16] = "";
			if (!json_str_after(dpos, "date", date, sizeof date)) break;
			const char *next = strstr(dpos + 1, "\"date\"");
			size_t span = next ? (size_t)(next - dpos) : strlen(dpos);
			if (span > 20000) span = 20000;
			char *block = malloc(span + 1);
			if (!block) break;
			memcpy(block, dpos, span);
			block[span] = 0;
			double tmax = 0, tmin = 0;
			int ok1 = json_num_after(block, "maxtempC", &tmax);
			int ok2 = json_num_after(block, "mintempC", &tmin);
			free(block);
			if (ok1 && ok2) {
				snprintf(wx.days[i].date, sizeof wx.days[i].date, "%s", date);
				wx.days[i].tmax = tmax;
				wx.days[i].tmin = tmin;
				wx.days[i].valid = 1;
			}
			w = next;
		}
	}

	wx.valid = 1;
	wx_parsed_mtime = file_mtime("/tmp/omnirus-weather");
	struct tm tm;
	time_t now = time(NULL);
	localtime_r(&now, &tm);
	snprintf(wx.stamp, sizeof wx.stamp, "%02d:%02d", tm.tm_hour, tm.tm_min);
	free(j);
}

static void weather_fetch(void)
{
	wx_last_try = time(NULL);
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		char shcmd[768];
		char city[64];
		snprintf(city, sizeof city, "%s", cfg.city);
		for (char *q = city; *q; q++)
			if (*q == '\'' || *q == '"' || *q == ';' || *q == '\n') *q = ' ';
		snprintf(shcmd, sizeof shcmd,
		         "curl -s --max-time 15 'https://wttr.in/%s?format=j1' "
		         "> /tmp/omnirus-weather.tmp 2>/dev/null && "
		         "[ -s /tmp/omnirus-weather.tmp ] && "
		         "mv /tmp/omnirus-weather.tmp /tmp/omnirus-weather", city);
		execl("/bin/sh", "sh", "-c", shcmd, (char *)NULL);
		_exit(127);
	}
}

/* ---- music ---- */
static int json_string(const char *p, char *out, size_t n)
{
	/* p points at the opening quote */
	if (*p != '"') return 0;
	p++;
	size_t o = 0;
	while (*p && *p != '"') {
		if (*p == '\\' && p[1]) {
			p++;
			char c = *p;
			if (c == 'n' || c == 't') c = ' ';
			if (c == 'u') {
				unsigned cp = 0;
				int k = 0;
				while (k < 4 && isxdigit((unsigned char)p[1])) {
					char h = p[1];
					cp = cp * 16 + (unsigned)(isdigit((unsigned char)h)
					     ? h - '0' : (tolower((unsigned char)h) - 'a' + 10));
					p++; k++;
				}
				if (o + 4 < n && cp) {
					if (cp < 0x80) out[o++] = (char)cp;
					else if (cp < 0x800) {
						out[o++] = (char)(0xC0 | (cp >> 6));
						out[o++] = (char)(0x80 | (cp & 0x3F));
					} else {
						out[o++] = (char)(0xE0 | (cp >> 12));
						out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
						out[o++] = (char)(0x80 | (cp & 0x3F));
					}
				}
				p++;
				continue;
			}
			if (o + 1 < n) out[o++] = c;
			p++;
			continue;
		}
		if (o + 1 < n) out[o++] = *p;
		p++;
	}
	out[o] = 0;
	return 1;
}

static void sample_music(void)
{
	FILE *p = popen(
		"B=$(busctl --user list --no-pager 2>/dev/null | "
		"awk '/org.mpris.MediaPlayer2/{print $1; exit}'); "
		"[ -n \"$B\" ] && timeout 2 busctl --json=short --user get-property \"$B\" "
		"/org/mpris/MediaPlayer2 org.mpris.MediaPlayer2.Player "
		"Metadata PlaybackStatus Position 2>/dev/null", "r");
	if (!p) return;
	char l1[2048] = "", l2[256] = "", l3[256] = "";
	int got = 0;
	if (fgets(l1, sizeof l1, p)) got++;
	if (fgets(l2, sizeof l2, p)) got++;
	if (fgets(l3, sizeof l3, p)) got++;
	pclose(p);
	if (got < 3) {
		mus.valid = 0;
		mus.playing = 0;
		snprintf(mus.state, sizeof mus.state, "NO MEDIA");
		mus.title[0] = mus.artist[0] = 0;
		return;
	}
	mus.valid = 1;
	/* metadata line */
	const char *q;
	q = strstr(l1, "\"xesam:title\"");
	if (q) {
		const char *d = strstr(q, "\"data\":");
		if (d) {
			const char *s = strchr(d + 7, '"');
			if (s) json_string(s, mus.title, sizeof mus.title);
		}
	}
	q = strstr(l1, "\"xesam:artist\"");
	mus.artist[0] = 0;
	if (q) {
		const char *d = strstr(q, "\"data\":");
		if (d) {
			const char *s = strchr(d + 7, '"');
			if (s) json_string(s, mus.artist, sizeof mus.artist);
		}
	}
	mus.len_s = 0;
	q = strstr(l1, "\"mpris:length\"");
	if (q) {
		const char *d = strstr(q, "\"data\":");
		if (d) mus.len_s = strtod(d + 7, NULL) / 1000000.0;
	}
	/* status line */
	{
		const char *d = strstr(l2, "\"data\":");
		if (d) {
			const char *s = strchr(d + 7, '"');
			if (s) json_string(s, mus.state, sizeof mus.state);
		}
		mus.playing = !strcmp(mus.state, "Playing");
	}
	/* position line */
	{
		const char *d = strstr(l3, "\"data\":");
		if (d) mus.pos_s = strtod(d + 7, NULL) / 1000000.0;
		mus.pos_at = time(NULL);
	}
}

/* ---- news (RSS/Atom) ---- */
static void load_feeds(void)
{
	char path[512];
	expand_path(cfg.feeds_file, path, sizeof path);
	FILE *f = fopen(path, "r");
	if (!f) return;
	char line[400];
	while (fgets(line, sizeof line, f)) {
		if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
		char *bar = strchr(line, '|');
		if (!bar) continue;
		*bar = 0;
		char *u = bar + 1;
		u[strcspn(u, "\r\n")] = 0;
		if (!*u) continue;
		snprintf(feeds[nfeeds].name, sizeof feeds[nfeeds].name, "%.14s", line);
		snprintf(feeds[nfeeds].url, sizeof feeds[nfeeds].url, "%s", u);
		if (++nfeeds >= 8) break;
	}
	fclose(f);
}

static void news_build_script(void)
{
	FILE *f = fopen("/tmp/omnirus-rss.sh", "w");
	if (!f) return;
	fprintf(f, "#!/bin/sh\n");
	/*
	 * Fetch in parallel into .tmp files and only replace the good copy when
	 * curl succeeded, so a timeout can never blank a feed for the next cycle.
	 */
	for (int i = 0; i < nfeeds; i++) {
		fprintf(f, "(curl -sL --compressed --connect-timeout 6 --max-time 25 '%s' "
		           "-o /tmp/omnirus-feed.%d.tmp >/dev/null 2>&1 "
		           "&& [ -s /tmp/omnirus-feed.%d.tmp ] "
		           "&& grep -q '<' /tmp/omnirus-feed.%d.tmp "
		           "&& mv /tmp/omnirus-feed.%d.tmp /tmp/omnirus-feed.%d) &\n",
		        feeds[i].url, i, i, i, i, i);
	}
	fprintf(f, "wait\n");
	fprintf(f, "date +%%s > /tmp/omnirus-news.ready\n");
	fclose(f);
}

static void news_fetch(void)
{
	news_last_try = time(NULL);
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		execl("/bin/sh", "sh", "/tmp/omnirus-rss.sh", (char *)NULL);
		_exit(127);
	}
}

static void clean_title(const char *in, size_t len, char *out, size_t n)
{
	char tmp[512];
	if (len >= sizeof tmp) len = sizeof tmp - 1;
	memcpy(tmp, in, len);
	tmp[len] = 0;
	char *s = tmp;
	while (*s == ' ' || *s == '\n' || *s == '\t' || *s == '\r') s++;
	if (!strncmp(s, "<![CDATA[", 9)) {
		s += 9;
		char *e = strstr(s, "]]>");
		if (e) *e = 0;
	} else {
		/* strip any XML tags */
		char *d = tmp, *p = tmp;
		int intag = 0;
		while (*p) {
			if (*p == '<') intag = 1;
			else if (*p == '>') intag = 0;
			else if (!intag) *d++ = *p;
			p++;
		}
		*d = 0;
		s = tmp;
	}
	/* unescape entities and squeeze whitespace */
	size_t o = 0;
	for (const char *p = s; *p && o + 1 < n; ) {
		if (*p == '&') {
			if (!strncmp(p, "&amp;", 5)) { out[o++] = '&'; p += 5; continue; }
			if (!strncmp(p, "&quot;", 6)) { out[o++] = '"'; p += 6; continue; }
			if (!strncmp(p, "&apos;", 6)) { out[o++] = '\''; p += 6; continue; }
			if (!strncmp(p, "&#39;", 5)) { out[o++] = '\''; p += 5; continue; }
			if (!strncmp(p, "&lt;", 4)) { out[o++] = '<'; p += 4; continue; }
			if (!strncmp(p, "&gt;", 4)) { out[o++] = '>'; p += 4; continue; }
			if (!strncmp(p, "&nbsp;", 6)) { if (o && out[o - 1] != ' ') out[o++] = ' '; p += 6; continue; }
		}
		if (*p == '\n' || *p == '\r' || *p == '\t' || *p == ' ') {
			if (o && out[o - 1] != ' ') out[o++] = ' ';
			p++;
			continue;
		}
		out[o++] = *p++;
	}
	while (o > 0 && out[o - 1] == ' ') o--;
	out[o] = 0;
}

/* drop an item when its title matches a hidden term and no exception term */
static int news_hidden(const char *title)
{
	int hit = 0;
	for (int i = 0; i < cfg.nhide; i++)
		if (strcasestr(title, cfg.hide[i])) { hit = 1; break; }
	if (!hit) return 0;
	for (int i = 0; i < cfg.nhide_ex; i++)
		if (strcasestr(title, cfg.hide_ex[i])) return 0;
	return 1;
}

static void news_parse_feed(int fi, int maxitems)
{
	char path[64], title[256];
	snprintf(path, sizeof path, "/tmp/omnirus-feed.%d", fi);
	FILE *f = fopen(path, "r");
	if (!f) return;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz <= 0) { fclose(f); return; }
	if (sz > 700000) sz = 700000;
	char *xml = malloc((size_t)sz + 1);
	if (!xml) { fclose(f); return; }
	size_t rd = fread(xml, 1, (size_t)sz, f);
	xml[rd] = 0;
	fclose(f);

	const char *p = xml;
	int count = 0;
	while (count < maxitems && nnews < 200) {
		const char *it = strstr(p, "<item");
		if (!it) it = strstr(p, "<entry");
		if (!it) break;
		const char *end = strstr(it, "</item>");
		const char *end2 = strstr(it, "</entry>");
		if (!end || (end2 && end2 < end)) end = end2;
		if (!end) break;
		const char *t = memmem(it, (size_t)(end - it), "<title", 6);
		if (t) {
			const char *gt = memchr(t, '>', (size_t)(end - t));
			const char *te = strstr(t, "</title>");
			if (gt && te && gt < te && te < end) {
				clean_title(gt + 1, (size_t)(te - gt - 1), title, sizeof title);
				if (title[0] && !news_hidden(title)) {
					/* extract item link (RSS <link>URL</link> or Atom <link href="URL">) */
					char link[256] = "";
					const char *l = memmem(it, (size_t)(end - it), "<link", 5);
					if (l) {
						const char *lgt = memchr(l, '>', (size_t)(end - l));
						if (lgt && lgt > it && lgt[-1] != '/') {
							const char *ue = strstr(l, "</link>");
							if (ue && ue < end) {
								const char *u = lgt + 1;
								while (u < ue && (*u == ' ' || *u == '\n' || *u == '\t')) u++;
								size_t len = (size_t)(ue - u);
								if (len >= sizeof link) len = sizeof link - 1;
								memcpy(link, u, len);
								link[len] = 0;
							}
						} else if (lgt) {
							const char *hr = memmem(l, (size_t)(end - l), "href=\"", 6);
							if (hr) {
								hr += 6;
								const char *qe = memchr(hr, '"', (size_t)(end - hr));
								if (qe) {
									size_t len = (size_t)(qe - hr);
									if (len >= sizeof link) len = sizeof link - 1;
									memcpy(link, hr, len);
									link[len] = 0;
								}
							}
						}
					}
					/* unescape &amp; in the URL */
					{
						char *amp;
						while ((amp = strstr(link, "&amp;")) != NULL) {
							memmove(amp + 1, amp + 5, strlen(amp + 5) + 1);
						}
					}
					/* skip duplicates */
					int dup = 0;
					for (int k = 0; k < nnews; k++)
						if (!strcmp(news[k].title, title)) dup = 1;
					if (!dup) {
						snprintf(news[nnews].src, sizeof news[nnews].src,
						         "%s", feeds[fi].name);
						snprintf(news[nnews].title, sizeof news[nnews].title,
						         "%s", title);
						snprintf(news[nnews].link, sizeof news[nnews].link,
						         "%s", link);
						nnews++;
						count++;
					} else {
						count++;
					}
				}
			}
		}
		p = end + 1;
	}
	free(xml);
}

#define NEWS_ROWS_MAX 28     /* matches draw_news() row capacity */
#define NEWS_PER_FEED 25

static void news_parse_all(void)
{
	nnews = 0;
	for (int i = 0; i < nfeeds; i++)
		news_parse_feed(i, NEWS_PER_FEED);
	news_updated = time(NULL);
}

/* ---- combined snapshot ---- */
static void sample_all(void)
{
	sample_cpu();
	sample_mem();
	sample_net();
	sample_disks();
	sample_gpu();
	last_sample_t = time(NULL);
}

/* ------------------------------------------------------------------ graph */
static int pct_ci(double v)
{
	return v < 60 ? C_GREEN : (v < 85 ? C_YELLOW : C_RED);
}

static void graph(const double *h, int n, Rect r, double max, int ci, int fill_lvl)
{
	if (max <= 0) return;
	for (int g = 1; g < 4; g++)
		hline(r.x, r.y + r.h * g / 4, r.w, C_BG3);
	int prevx = r.x, prevy = r.y + r.h;
	for (int i = 0; i < n; i++) {
		int x = r.x + (int)((long long)(r.w - 1) * i / (n - 1));
		double v = h[i];
		if (v < 0) v = 0;
		if (v > max) v = max;
		int y = r.y + r.h - 1 - (int)(v / max * (r.h - 1));
		if (fill_lvl >= 0 && y < r.y + r.h - 1)
			stipple_fill(x, y, 1, r.y + r.h - y, ci, fill_lvl);
		if (i) line(prevx, prevy, x, y, ci);
		prevx = x; prevy = y;
	}
	hline(r.x, r.y + r.h - 1, r.w, C_BMID);
	rect(r.x, r.y, r.w, r.h, C_BMID);
}

static void fmt_rate(char *b, size_t n, double v)
{
	if (v < 1024.0) snprintf(b, n, "%.0f B/s", v);
	else if (v < 1048576.0) snprintf(b, n, "%.1f KB/s", v / 1024.0);
	else snprintf(b, n, "%.1f MB/s", v / 1048576.0);
}

static void fmt_size(char *b, size_t n, double gb)
{
	if (gb >= 1024.0) snprintf(b, n, "%.1fT", gb / 1024.0);
	else snprintf(b, n, "%.1fG", gb);
}

static void fmt_dur(char *b, size_t n, double s)
{
	int t = (int)(s > 0 ? s : 0);
	if (t >= 3600) snprintf(b, n, "%d:%02d:%02d", t / 3600, (t / 60) % 60, t % 60);
	else snprintf(b, n, "%d:%02d", t / 60, t % 60);
}

/* ------------------------------------------------------------------ panels */
static void draw_canvas_bg(void)
{
	fill(0, 0, W, H, C_BG0);
	for (int y = 0; y < H; y += 24) hline(0, y, W, C_BG1);
	for (int x = 0; x < W; x += 24) vline(x, 0, H, C_BG1);
}

static void draw_header(void)
{
	int x = MARGIN, y = HDR_Y, w = W - 2 * MARGIN, h = HDR_H;
	fill(x, y, w, h, C_BG2);
	rect(x, y, w, h, C_BLO);
	bevel_raise(x + 1, y + 1, w - 2, h - 2);

	fill(x + 4, y + 6, 20, 20, C_BG3);
	bevel_raise(x + 4, y + 6, 20, 20);
	fill(x + 8, y + 12, 12, 3, C_FGD);

	text(fB, x + 32, y + 23, "OMNIRUS SYSTEM MONITOR", C_YELLOW);

	int mx = x + 32 + tw(fB, "OMNIRUS SYSTEM MONITOR") + 24;
	text(fN, mx, y + 23, "[SYSTEM]", C_FGD2);
	mx += tw(fN, "[SYSTEM]") + 12;
	text(fN, mx, y + 23, "[VIEW]", C_FGD2);
	mx += tw(fN, "[VIEW]") + 12;
	text(fN, mx, y + 23, "[DATA]", C_FGD2);
	mx += tw(fN, "[DATA]") + 12;
	text(fN, mx, y + 23, "[HELP]", C_FGD2);

	int cw = tw(fB, " MONOKAI ") + 6;
	int rx = x + w - 10 - cw;
	fill(rx, y + 6, cw, 22, C_YELLOW);
	rect(rx, y + 6, cw, 22, C_BLO);
	text(fB, rx + 3, y + 22, " MONOKAI ", C_BG0);
}

/* ---------------------------------------------------------------- CPU */
static void draw_cpu(int x, int y, int w, int h)
{
	Rect c = box(x, y, w, h, "CPU", C_GREEN);
	int gw = c.w * 66 / 100, gh = c.h - 96;
	if (gh < 70) gh = c.h - 60;
	if (gh < 50) gh = 50;
	field(c.x, c.y, gw, gh, C_BG1);
	clip_set(c.x + 1, c.y + 1, gw - 2, gh - 2);
	graph(cpu_hist, 200, (Rect){ c.x + 1, c.y + 1, gw - 2, gh - 2 }, 100.0,
	      pct_ci(cpu_pct), 1);
	text_right(fS, c.x + gw - 6, c.y + gh - 6, "60s", C_FGD2);
	clip_reset();

	int sx = c.x + gw + 12;
	char b[64];
	text(fS, sx, c.y + 12, "UTILIZATION", C_FGD2);
	snprintf(b, sizeof b, "%5.1f%%", cpu_pct);
	text(fH, sx, c.y + 42, b, pct_ci(cpu_pct));
	snprintf(b, sizeof b, "LOAD  %.2f %.2f %.2f", loadavg[0], loadavg[1], loadavg[2]);
	text(fN, sx, c.y + 66, b, C_FG);
	snprintf(b, sizeof b, "TEMP  %4.0fC", temp_cpu);
	text(fN, sx, c.y + 88, b, temp_cpu < 70 ? C_CYAN : C_RED);
	snprintf(b, sizeof b, "CORES %d", ncores);
	text(fN, sx, c.y + 110, b, C_FGD);

	/* per-core bars */
	int by = c.y + gh + 18;
	int bh = c.y + c.h - by;
	if (bh < 6) return;
	int nb = ncores > 0 ? ncores : 1;
	int bw = c.w / nb;
	if (bw < 3) bw = 3;
	text_right(fS, c.x + c.w, by - 4, "PER-CORE", C_FGD2);
	for (int i = 0; i < ncores && i < 64; i++) {
		int bx = c.x + i * bw;
		int val = (int)(core_pct[i] / 100.0 * bh);
		if (val > bh) val = bh;
		fill(bx, by, bw - 2, bh, C_BG1);
		if (val > 0)
			stipple_fill(bx, by + bh - val, bw - 2, val, pct_ci(core_pct[i]), 2);
		if (core_pct[i] > 0)
			fill(bx, by + bh, bw - 2, 1, pct_ci(core_pct[i]));
	}
}

/* ---------------------------------------------------------------- MEM */
static void draw_mem(int x, int y, int w, int h)
{
	Rect c = box(x, y, w, h, "MEMORY", C_CYAN);
	double mp = mem_total > 0 ? 100.0 * mem_used / mem_total : 0;
	char b[64];

	snprintf(b, sizeof b, "%5.1f%%", mp);
	int base = c.y + 33;
	text(fS, c.x, c.y + 12, "USED", C_FGD2);
	text(fH, c.x + tw(fS, "USED") + 12, c.y + 34, b, pct_ci(mp));
	{
		char u[16], t[16], a[16];
		fmt_size(u, sizeof u, mem_used);
		fmt_size(t, sizeof t, mem_total);
		fmt_size(a, sizeof a, mem_avail);
		snprintf(b, sizeof b, "%s / %s   avail %s", u, t, a);
	}
	text_right(fN, c.x + c.w, base, b, C_FG);

	/* PC-98 block bar */
	int by = c.y + 44, bw = c.w, bh = 22;
	int nblk = bw / 9;
	if (nblk < 1) nblk = 1;
	double frac_used = mem_total > 0 ? mem_used / mem_total : 0;
	double frac_cache = mem_total > 0 ? mem_cache / mem_total : 0;
	field(c.x, by, bw, bh, C_BG1);
	for (int i = 0; i < nblk; i++) {
		double f = (double)i / nblk;
		int ci = f < frac_used ? (f < frac_used * 0.85 ? C_CYAN : C_BLUE)
		       : (f < frac_used + frac_cache ? C_BMID : C_BG2);
		fill(c.x + 3 + i * 9, by + 3, 7, bh - 6, ci);
	}

	/* swap */
	int sy = by + bh + 12;
	text(fS, c.x, sy + 9, "SWAP", C_FGD2);
	int swx = c.x + 44, sww = c.w - 110;
	field(swx, sy, sww, 12, C_BG1);
	double sp = swap_total > 0 ? swap_used / swap_total : 0;
	int swf = (int)((sww - 4) * sp);
	if (swf > 0) stipple_fill(swx + 2, sy + 2, swf, 8, C_MAGENTA, 2);
	{
		char su[16], st[16];
		fmt_size(su, sizeof su, swap_used);
		fmt_size(st, sizeof st, swap_total);
		snprintf(b, sizeof b, "%s / %s", su, st);
		text_right(fS, c.x + c.w, sy + 9, b, C_FGD2);
	}
	{
		char ca[16], a[16];
		fmt_size(ca, sizeof ca, mem_cache);
		fmt_size(a, sizeof a, mem_avail);
		snprintf(b, sizeof b, "CACHE %s    AVAIL %s", ca, a);
		text(fS, c.x, sy + 34, b, C_FGD);
	}
	if (c.y + c.h - 4 > sy + 44) {
		int lx = c.x, ly = c.y + c.h - 4;
		fill(lx, ly - 9, 8, 8, C_CYAN); text(fS, lx + 12, ly - 2, "used", C_FGD2);
		lx += 60; fill(lx, ly - 9, 8, 8, C_BMID); text(fS, lx + 12, ly - 2, "cached", C_FGD2);
		lx += 74; fill(lx, ly - 9, 8, 8, C_BG2); text(fS, lx + 12, ly - 2, "free", C_FGD2);
	}
}

/* ---------------------------------------------------------------- STORAGE */
static void draw_storage(int x, int y, int w, int h)
{
	Rect c = box(x, y, w, h, "STORAGE", C_YELLOW);
	char b[128];
	int ry = c.y;
	for (int i = 0; i < 2; i++) {
		Disk *d = &disks[i];
		if (!d->mounted) {
			snprintf(b, sizeof b, "%s  %.24s  (not mounted)", d->dev, d->mount);
			text(fN, c.x, ry + 14, b, C_FGD2);
			ry += 40;
			continue;
		}
		snprintf(b, sizeof b, "%-11s %s", d->dev, d->label);
		text(fB, c.x, ry + 14, b, C_FG);
		{
			char u[16], t[16];
			fmt_size(u, sizeof u, d->used);
			fmt_size(t, sizeof t, d->total);
			snprintf(b, sizeof b, "%s / %s  %4.1f%%", u, t, d->pct);
			text_right(fB, c.x + c.w, ry + 14, b, pct_ci(d->pct));
		}
		field(c.x, ry + 22, c.w, 14, C_BG1);
		int fw = (int)((c.w - 4) * d->pct / 100.0);
		if (fw > 0) stipple_fill(c.x + 2, ry + 24, fw, 10, pct_ci(d->pct), 3);
		ry += 46;
	}
	/* io graph of the system disk */
	ry += 6;
	int gh = c.y + c.h - ry - 16;
	if (gh < 30) return;
	if (disk_io_ok) {
		double mx = 262144;
		for (int i = 0; i < 200; i++) {
			if (rd_hist[i] > mx) mx = rd_hist[i];
			if (wr_hist[i] > mx) mx = wr_hist[i];
		}
		snprintf(b, sizeof b, "%s IO", disk_dev);
		text(fS, c.x, ry + 10, b, C_FGD2);
		text_right(fS, c.x + c.w, ry + 10, "60s", C_FGD2);
		int gy = ry + 16;
		gh = c.y + c.h - gy;
		if (gh < 20) return;
		field(c.x, gy, c.w, gh, C_BG1);
		clip_set(c.x + 1, gy + 1, c.w - 2, gh - 2);
		graph(rd_hist, 200, (Rect){ c.x + 1, gy + 1, c.w - 2, gh - 2 }, mx, C_CYAN, 1);
		graph(wr_hist, 200, (Rect){ c.x + 1, gy + 1, c.w - 2, gh - 2 }, mx, C_YELLOW, -1);
		clip_reset();
		{
			char r1[24], r2[24];
			fmt_rate(r1, sizeof r1, rd_rate);
			fmt_rate(r2, sizeof r2, wr_rate);
			snprintf(b, sizeof b, " read %s", r1);
			text(fS, c.x + 14, gy + 14, b, C_CYAN);
			text(fS, c.x + 6, gy + 14, "R", C_CYAN);
			snprintf(b, sizeof b, "write %s", r2);
			text_right(fS, c.x + c.w - 6, gy + 14, b, C_YELLOW);
		}
	}
}

/* ---------------------------------------------------------------- NETWORK */
static void draw_net(int x, int y, int w, int h)
{
	Rect c = box(x, y, w, h, "NETWORK", C_CYAN);
	char b[128], r1[24], r2[24];
	int gh = (c.h - 100) / 2;
	if (gh < 40) gh = 40;

	fmt_rate(r1, sizeof r1, rx_rate);
	fmt_rate(r2, sizeof r2, tx_rate);

	/* DOWN chart */
	field(c.x, c.y, c.w, gh, C_BG1);
	clip_set(c.x + 1, c.y + 1, c.w - 2, gh - 2);
	graph(rx_hist, 200, (Rect){ c.x + 1, c.y + 1, c.w - 2, gh - 2 }, rx_max, C_CYAN, 1);
	clip_reset();
	{
		char s[24];
		fmt_rate(s, sizeof s, rx_max);
		snprintf(b, sizeof b, "scale 0..%s", s);
		text(fS, c.x + 6, c.y + 14, b, C_FGD2);
		text(fS, c.x + 6, c.y + gh - 6, "DOWN", C_CYAN);
		text_right(fB, c.x + c.w - 8, c.y + gh - 6, r1, C_CYAN);
	}

	/* UP chart */
	int uy = c.y + gh + 8;
	field(c.x, uy, c.w, gh, C_BG1);
	clip_set(c.x + 1, uy + 1, c.w - 2, gh - 2);
	graph(tx_hist, 200, (Rect){ c.x + 1, uy + 1, c.w - 2, gh - 2 }, tx_max, C_RED, 1);
	clip_reset();
	{
		char s[24];
		fmt_rate(s, sizeof s, tx_max);
		snprintf(b, sizeof b, "scale 0..%s", s);
		text(fS, c.x + 6, uy + 14, b, C_FGD2);
		text(fS, c.x + 6, uy + gh - 6, "UP", C_RED);
		text_right(fB, c.x + c.w - 8, uy + gh - 6, r2, C_RED);
	}

	/* link info */
	int ty = uy + gh + 22;
	snprintf(b, sizeof b, "IF %s   IP %s", net_iface, net_ip);
	text(fN, c.x, ty, b, C_FG);
	ty += 22;
	snprintf(b, sizeof b, "SSID %s", net_ssid);
	text(fN, c.x, ty, b, C_YELLOW);
	if (wifi_has) {
		snprintf(b, sizeof b, "%d%% %ddBm", wifi_qual, wifi_dbm);
		text_right(fN, c.x + c.w, ty, b, wifi_qual > 40 ? C_GREEN : C_YELLOW);
		int scx = c.x + c.w - tw(fN, b) - 48;
		for (int i = 0; i < 5; i++) {
			int on = (wifi_qual * 5 / 70) > i;
			int bh2 = 4 + i * 3;
			fill(scx + i * 8, ty + 1 - bh2, 5, bh2, on ? C_GREEN : C_BG3);
		}
	}
	ty += 20;
	if (ty < c.y + c.h + 4) {
		char g1[16], g2[16];
		fmt_size(g1, sizeof g1, (double)rx_tot / 1073741824.0);
		fmt_size(g2, sizeof g2, (double)tx_tot / 1073741824.0);
		snprintf(b, sizeof b, "TOTAL rx %s   tx %s", g1, g2);
		text(fS, c.x, ty, b, C_FGD2);
	}
	/* latency sparkline */
	int ly = ty + 21;
	if (ly <= c.y + c.h + 4) {
		char lb[16];
		int lci = lat_fail ? C_RED : (lat_ms < 40 ? C_GREEN : (lat_ms < 100 ? C_YELLOW : C_RED));
		if (lat_fail) snprintf(lb, sizeof lb, "timeout");
		else snprintf(lb, sizeof lb, "%.0fms", lat_ms);
		text(fS, c.x, ly, "LAT", C_FGD2);
		text(fS, c.x + 30, ly, lb, lci);
		int sx = c.x + 30 + tw(fS, lb) + 10;
		double lmax = 60;
		for (int k = 0; k < 24; k++)
			if (lat_hist[199 - k] > lmax) lmax = lat_hist[199 - k];
		for (int k = 0; k < 24; k++) {
			double v = lat_hist[199 - 23 + k];
			if (v < 0) v = 0;
			int idx = (int)(v / lmax * 7.99);
			if (idx < 0) idx = 0;
			if (idx > 7) idx = 7;
			int ci = v < 40 ? C_GREEN : (v < 100 ? C_YELLOW : C_RED);
			if (sx + k * 8 + 8 < c.x + c.w)
				text(fS, sx + k * 8, ly, spark_blocks[idx], ci);
		}
	}
}

/* ---------------------------------------------------------------- GPU */
static void draw_gpu(int x, int y, int w, int h)
{
	Rect c = box(x, y, w, h, "GPU", C_MAGENTA);
	int gw = c.w * 62 / 100, gh = c.h - 54;
	if (gh < 80) gh = 80;
	if (gh > c.h - 20) gh = c.h - 20;
	field(c.x, c.y, gw, gh, C_BG1);
	clip_set(c.x + 1, c.y + 1, gw - 2, gh - 2);
	graph(gpu_hist, 200, (Rect){ c.x + 1, c.y + 1, gw - 2, gh - 2 }, 100.0,
	      pct_ci(gpu_busy), 1);
	text_right(fS, c.x + gw - 6, c.y + gh - 6, "60s", C_FGD2);
	clip_reset();

	int sx = c.x + gw + 12;
	char b[96];
	text(fS, sx, c.y + 12, "UTILIZATION", C_FGD2);
	snprintf(b, sizeof b, "%5.1f%%", gpu_busy);
	text(fH, sx, c.y + 42, b, pct_ci(gpu_busy));

	double vp = gpu_vram_total > 0 ? 100.0 * gpu_vram_used / gpu_vram_total : 0;
	snprintf(b, sizeof b, "VRAM %.1f/%.1fG %3.0f%%", gpu_vram_used, gpu_vram_total, vp);
	text(fN, sx, c.y + 64, b, C_FG);
	int barw = c.x + c.w - sx;
	field(sx, c.y + 72, barw, 12, C_BG1);
	int fw = (int)((barw - 4) * vp / 100.0);
	if (fw > 0) stipple_fill(sx + 2, c.y + 74, fw, 8, vp < 80 ? C_MAGENTA : C_RED, 2);

	snprintf(b, sizeof b, "TEMP %4.0fC   %.0fW", temp_gpu, gpu_power);
	text(fN, sx, c.y + 102, b, temp_gpu < 75 ? C_CYAN : C_RED);
	snprintf(b, sizeof b, "SCLK %.0fMHz", gpu_sclk);
	text(fN, sx, c.y + 124, b, C_FGD);

	/* footer line under the graph */
	int fy = c.y + gh + 18;
	if (fy < c.y + c.h + 2) {
		snprintf(b, sizeof b, "VRAM %s / %s   clock %.0fMHz",
		         "", "", gpu_sclk);
		char u[16], t[16];
		fmt_size(u, sizeof u, gpu_vram_used);
		fmt_size(t, sizeof t, gpu_vram_total);
		snprintf(b, sizeof b, "vram %s / %s   power %.0fW   60s history", u, t, gpu_power);
		text(fS, c.x, fy, b, C_FGD2);
	}
}

/* ---------------------------------------------------------------- WEATHER */
static void draw_weather(int x, int y, int w, int h)
{
	Rect c = box(x, y, w, h, "WEATHER", C_BLUE);
	char b[128];
	if (!wx.valid) {
		text(fN, c.x, c.y + 24, "fetching weather from wttr.in ...", C_FGD2);
		return;
	}
	text(fH, c.x, c.y + 42, wx.temp, C_YELLOW);
	int condx = c.x + tw(fH, wx.temp) + 18;
	int condci = C_FG;
	if (strstr(wx.cond, "Rain") || strstr(wx.cond, "Drizzle") ||
	    strstr(wx.cond, "Shower") || strstr(wx.cond, "Mist")) condci = C_BLUE;
	else if (strstr(wx.cond, "Sun") || strstr(wx.cond, "Clear")) condci = C_YELLOW;
	if (strstr(wx.cond, "Snow")) condci = C_CYAN;
	text(fB, condx, c.y + 26, wx.cond, condci);
	snprintf(b, sizeof b, "feels %s", wx.feel);
	text(fN, condx, c.y + 46, b, C_FGD);

	int row = 22;
	int ly = c.y + 76, ry = c.y + 76;
	int lx = c.x, rx = c.x + c.w / 2;
	snprintf(b, sizeof b, "HUMIDITY   %s", wx.hum);
	text(fN, lx, ly, b, C_FG); ly += row;
	snprintf(b, sizeof b, "WIND       %s", wx.wind);
	text(fN, lx, ly, b, C_FG); ly += row;
	snprintf(b, sizeof b, "PRECIP     %s", wx.precip);
	text(fN, lx, ly, b, C_FG); ly += row;
	snprintf(b, sizeof b, "UV INDEX   %s", wx.uv);
	text(fN, rx, ry, b, C_FG); ry += row;
	snprintf(b, sizeof b, "PRESSURE   %s", wx.press);
	text(fN, rx, ry, b, C_FG); ry += row;

	/* 3-day forecast */
	int fy = ly + 26;
	if (fy + 46 < c.y + c.h - 16) {
		double gmin = 0, gmax = 0;
		int any = 0;
		for (int i = 0; i < 3; i++) {
			if (!wx.days[i].valid) continue;
			if (!any || wx.days[i].tmin < gmin) gmin = wx.days[i].tmin;
			if (!any || wx.days[i].tmax > gmax) gmax = wx.days[i].tmax;
			any = 1;
		}
		hline(c.x, fy - 8, c.w, C_BG3);
		static const char *wdays[] = { "SUN","MON","TUE","WED","THU","FRI","SAT" };
		int cellw = c.w / 3;
		double span = gmax - gmin;
		if (span < 1) span = 1;
		for (int i = 0; i < 3; i++) {
			if (!wx.days[i].valid) continue;
			int cx = c.x + i * cellw;
			const char *wd = "---";
			int D = 0, Y = 0, M = 0;
			struct tm tm = {0};
			if (sscanf(wx.days[i].date, "%d-%d-%d", &Y, &M, &D) == 3) {
				tm.tm_year = Y - 1900;
				tm.tm_mon = M - 1;
				tm.tm_mday = D;
				tm.tm_hour = 12;
				mktime(&tm);
				wd = wdays[tm.tm_wday];
			}
			snprintf(b, sizeof b, "%s %02d", wd, D);
			text(fB, cx, fy + 8, b, C_FG);
			char hi[16], lo[16];
			snprintf(hi, sizeof hi, "%.0f", wx.days[i].tmax);
			snprintf(lo, sizeof lo, "%.0f", wx.days[i].tmin);
			text_right(fB, cx + cellw - 10, fy + 8, hi, C_YELLOW);
			int hiw = tw(fB, hi);
			text_right(fS, cx + cellw - 10 - hiw - 6, fy + 8, lo, C_CYAN);
			int bw = cellw - 14, by = fy + 14;
			field(cx, by, bw, 12, C_BG1);
			int x0 = (int)((wx.days[i].tmin - gmin) / span * (bw - 4));
			int x1 = (int)((wx.days[i].tmax - gmin) / span * (bw - 4));
			if (x1 > x0)
				stipple_fill(cx + 2 + x0, by + 2, x1 - x0, 8, C_YELLOW, 3);
			if (i == 0 && wx.t_num >= gmin && wx.t_num <= gmax) {
				int mxp = cx + 2 + (int)((wx.t_num - gmin) / span * (bw - 4));
				fill(mxp, by - 2, 2, 6, C_RED);
			}
		}
	}

	text(fS, c.x, c.y + c.h - 8, wx.loc, C_FGD2);
	if (wx.stamp[0]) {
		snprintf(b, sizeof b, "updated %s via wttr.in", wx.stamp);
		text_right(fS, c.x + c.w, c.y + c.h - 8, b, C_FGD2);
	}
}

/* ---------------------------------------------------------------- MUSIC */
static void draw_music(int x, int y, int w, int h)
{
	Rect c = box(x, y, w, h, "MUSIC", C_MAGENTA);
	char b[128];
	int ty = c.y + 16;

	int stci = C_FGD2;
	if (mus.valid && mus.playing) stci = C_GREEN;
	else if (mus.valid) stci = C_YELLOW;
	text(fB, c.x, ty, mus.valid ? mus.state : "NO MEDIA", stci);
	double pos = 0;
	if (mus.valid && mus.len_s > 0) {
		pos = mus.pos_s + (mus.playing ? (double)(time(NULL) - mus.pos_at) : 0);
		if (pos < 0) pos = 0;
		if (pos > mus.len_s) pos = mus.len_s;
		char e1[24], e2[24];
		fmt_dur(e1, sizeof e1, pos);
		fmt_dur(e2, sizeof e2, mus.len_s);
		snprintf(b, sizeof b, "%s / %s", e1, e2);
		text_right(fN, c.x + c.w, ty, b, C_FGD);
	}

	/* title (marquee if too wide) */
	if (mus.valid && mus.title[0]) {
		int titlepx = tw(fB, mus.title);
		clip_set(c.x, c.y + 26, c.w, 20);
		if (titlepx <= c.w) {
			text(fB, c.x, c.y + 42, mus.title, C_YELLOW);
		} else {
			int off = (int)((time(NULL) * 28) % (titlepx + 80));
			text(fB, c.x + c.w - off, c.y + 42, mus.title, C_YELLOW);
			text(fB, c.x + c.w - off + titlepx + 80, c.y + 42, mus.title, C_YELLOW);
		}
		clip_reset();
	} else {
		text(fB, c.x, c.y + 42, "-", C_FGD2);
	}

	/* artist */
	text(fN, c.x, c.y + 62, mus.valid && mus.artist[0] ? mus.artist : "", C_FGD);

	/* progress (click to seek) */
	Rect pv, pl, nx, pr;
	music_controls(c, &pv, &pl, &nx, &pr);
	field(pr.x, pr.y, pr.w, pr.h, C_BG1);
	if (mus.valid && mus.len_s > 0) {
		int fw = (int)((pr.w - 4) * (pos / mus.len_s));
		if (fw > 0) stipple_fill(pr.x + 2, pr.y + 2, fw, pr.h - 4, C_MAGENTA, 3);
	}

	/* transport buttons */
	Rect btns[3] = { pv, pl, nx };
	const char *labs[3] = { "|<", mus.playing ? "||" : ">", ">|" };
	for (int i = 0; i < 3; i++) {
		Rect r = btns[i];
		int hovered = (hover_panel == 20 && hover_btn == i);
		fill(r.x, r.y, r.w, r.h, hovered ? C_YELLOW : C_BG3);
		bevel_raise(r.x, r.y, r.w, r.h);
		int lw = tw(fB, labs[i]);
		int base = r.y + (r.h + fB->ascent - fB->descent) / 2;
		text(fB, r.x + (r.w - lw) / 2, base, labs[i], hovered ? C_BG0 : C_FGD);
	}
	text_right(fS, c.x + c.w, pv.y + 15, "click title to play/pause", C_FGD2);
}

/* ---------------------------------------------------------------- NEWS */
static int feed_color(int fi)
{
	static const int cols[] = { C_GREEN, C_YELLOW, C_CYAN, C_MAGENTA, C_RED, C_BLUE, C_WHITE };
	return cols[fi % 7];
}

static int news_view_rows(void)
{
	Rect o = panel_outer(2, 1);
	Rect c = inner_rect(o.x, o.y, o.w, o.h);
	int rows = (c.h - 16) / 18;
	if (rows > NEWS_ROWS_MAX) rows = NEWS_ROWS_MAX;
	if (rows < 1) rows = 1;
	return rows;
}

static void news_scroll_by(int delta)
{
	int rows = news_view_rows();
	int maxs = nnews > rows ? nnews - rows : 0;
	int ns = news_scroll + delta;
	if (ns > maxs) ns = maxs;
	if (ns < 0) ns = 0;
	if (ns != news_scroll) {
		news_scroll = ns;
		hover_row = -1;
		need_redraw = 1;
	}
}

static void draw_news(int x, int y, int w, int h)
{
	Rect c = box(x, y, w, h, "NEWS", C_GREEN);
	int row = 18;
	int footer = 16;
	int rows = (c.h - footer) / row;
	if (rows > NEWS_ROWS_MAX) rows = NEWS_ROWS_MAX;
	if (rows < 1) rows = 1;
	int maxs = nnews > rows ? nnews - rows : 0;
	if (news_scroll > maxs) news_scroll = maxs;
	if (news_scroll < 0) news_scroll = 0;

	if (nnews == 0) {
		text(fN, c.x, c.y + 18, "fetching rss feeds ...", C_FGD2);
	} else {
		int sbw = nnews > rows ? 10 : 0;
		for (int i = 0; i < rows; i++) {
			int ni = news_scroll + i;
			if (ni >= nnews) break;
			int yy = c.y + i * row + 13;
			if (hover_row == i)
				fill(c.x - 4, yy - 12, c.w + 8 - sbw, row, C_BG3);
			int ci = C_FGD;
			for (int k = 0; k < nfeeds; k++)
				if (!strcmp(feeds[k].name, news[ni].src)) ci = feed_color(k);
			text(fS, c.x, yy, news[ni].src, ci);
			char t[160];
			int maxpx = c.w - 58 - sbw;
			fit_text(t, sizeof t, news[ni].title, maxpx, fN);
			text(fN, c.x + 54, yy, t, C_FG);
		}
		/* scrollbar */
		if (nnews > rows && maxs > 0) {
			int tx = c.x + c.w - 5;
			int ty = c.y + 2;
			int th = rows * row - 4;
			fill(tx, ty, 4, th, C_BG1);
			int thumb = (int)((long long)th * rows / nnews);
			if (thumb < 14) thumb = 14;
			if (thumb > th) thumb = th;
			int tyy = ty + (int)((long long)(th - thumb) * news_scroll / maxs);
			fill(tx, tyy, 4, thumb, C_CYAN);
		}
	}
	/* footer */
	int fy = c.y + c.h - 2;
	if (news_updated) {
		struct tm tm;
		localtime_r(&news_updated, &tm);
		char b[128];
		if (nnews > rows) {
			int last = news_scroll + rows;
			if (last > nnews) last = nnews;
			snprintf(b, sizeof b, "rss %02d:%02d  %d feeds  %d items  %d-%d  wheel",
			         tm.tm_hour, tm.tm_min, nfeeds, nnews,
			         news_scroll + 1, last);
		} else {
			snprintf(b, sizeof b, "rss %02d:%02d  %d feeds  %d items",
			         tm.tm_hour, tm.tm_min, nfeeds, nnews);
		}
		text(fS, c.x, fy, b, C_FGD2);
	} else {
		text(fS, c.x, fy, "rss collecting ...", C_FGD2);
	}
}

/* ---------------------------------------------------------------- SYSTEM */
static void draw_system(int x, int y, int w, int h)
{
	Rect c = box(x, y, w, h, "SYSTEM", C_YELLOW);
	int scale = 4;
	pixel_logo(c.x, c.y + 2, scale, C_YELLOW);
	text(fS, c.x, c.y + 2 + 7 * scale + 14, "OMNIRUS MONITOR", C_CYAN);

	char up[32];
	{
		int d = (int)(uptime_sec / 86400), hh = ((int)uptime_sec % 86400) / 3600;
		snprintf(up, sizeof up, "%dd %02dh", d, hh);
	}
	char ram[16], disp[32];
	fmt_size(ram, sizeof ram, mem_total);
	snprintf(disp, sizeof disp, "%dx%d", W, H);

	char vals[8][96];
	snprintf(vals[0], sizeof vals[0], "%.22s", hostname);
	snprintf(vals[1], sizeof vals[1], "%.26s", kern);
	snprintf(vals[2], sizeof vals[2], "%.26s", cpuname);
	snprintf(vals[3], sizeof vals[3], "%d cores   %s ram", nproc_sys, ram);
	snprintf(vals[4], sizeof vals[4], "%s   uptime %s", disp, up);
	snprintf(vals[5], sizeof vals[5], "dwm 6.8 + picom");
	snprintf(vals[6], sizeof vals[6], "monokai palette");
	snprintf(vals[7], sizeof vals[7], "user splattedbrain");
	static const char *lbl[8] = { "HOST", "KERNEL", "CPU", "", "", "WM", "PAL", "USER" };

	int tx = c.x + 5 * scale * 6 + 18;
	int ty = c.y + 14;
	int row = 17;
	for (int i = 0; i < 8; i++) {
		int yy = ty + i * row;
		if (yy > c.y + c.h) break;
		if (lbl[i][0]) text(fS, tx, yy, lbl[i], C_FGD2);
		text(fN, tx + 64, yy, vals[i], C_FG);
	}
}

/* ---------------------------------------------------------------- interaction */
static void spawn_shell(const char *cmd)
{
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		int dn = open("/dev/null", O_RDWR);
		if (dn >= 0) {
			dup2(dn, 0);
			dup2(dn, 1);
			dup2(dn, 2);
			if (dn > 2) close(dn);
		}
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
}

static void mpris_cmd(const char *method, long long seek_us)
{
	char cmd[512];
	if (!strcmp(method, "Seek"))
		snprintf(cmd, sizeof cmd,
		  "B=$(busctl --user list --no-pager 2>/dev/null | awk '/org.mpris.MediaPlayer2/{print $1; exit}'); "
		  "[ -n \"$B\" ] && busctl --user call \"$B\" /org/mpris/MediaPlayer2 "
		  "org.mpris.MediaPlayer2.Player Seek x %lld >/dev/null 2>&1", seek_us);
	else
		snprintf(cmd, sizeof cmd,
		  "B=$(busctl --user list --no-pager 2>/dev/null | awk '/org.mpris.MediaPlayer2/{print $1; exit}'); "
		  "[ -n \"$B\" ] && busctl --user call \"$B\" /org/mpris/MediaPlayer2 "
		  "org.mpris.MediaPlayer2.Player %s >/dev/null 2>&1", method);
	spawn_shell(cmd);
	need_music_resample = 1;
}

static int panel_at(int mx, int my, int *col, int *idx)
{
	for (int cc = 0; cc < 3; cc++) {
		if (mx < LX[cc] || mx >= LX[cc] + LXW) continue;
		int y = COLS_Y;
		for (int i = 0; i < 3; i++) {
			if (my >= y && my < y + col_h[cc][i]) {
				*col = cc;
				*idx = i;
				return 1;
			}
			y += col_h[cc][i] + GAP;
		}
	}
	return 0;
}

static Rect panel_outer(int col, int idx)
{
	int y = COLS_Y;
	for (int i = 0; i < idx; i++) y += col_h[col][i] + GAP;
	return (Rect){ LX[col], y, LXW, col_h[col][idx] };
}

static int in_rect(int x, int y, const Rect *r)
{
	return x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h;
}

/* must match the rectangle box() returns */
static Rect inner_rect(int x, int y, int w, int h)
{
	return (Rect){ x + 10, y + 34, w - 20, h - 42 };
}

/* MUSIC controls geometry, shared by draw_music() and the click handler */
static void music_controls(Rect c, Rect *prev, Rect *play, Rect *next, Rect *prog)
{
	int bw = 54, gap = 6;
	int by = c.y + 100;
	*prev = (Rect){ c.x, by, bw, 22 };
	*play = (Rect){ c.x + bw + gap, by, bw, 22 };
	*next = (Rect){ c.x + 2 * (bw + gap), by, bw, 22 };
	*prog = (Rect){ c.x, c.y + 72, c.w, 14 };
}

static int panel_cmd_index(int id)
{
	switch (id) {
	case 0: return 0;    /* cpu */
	case 1: return 1;    /* mem */
	case 2: return 2;    /* storage */
	case 10: return 3;   /* net */
	case 11: return 4;   /* gpu */
	case 12: return 5;   /* weather */
	case 22: return 6;   /* system */
	default: return -1;
	}
}

static int is_clickable(int id)
{
	if (id == 20 || id == 21) return 1;   /* music controls, news */
	int ci = panel_cmd_index(id);
	return ci >= 0 && cfg.cmd[ci][0];
}

static void news_refresh(void)
{
	unlink("/tmp/omnirus-news.ready");
	news_ready_seen = 0;
	news_last_try = 0;
	news_fetch();
}

static void handle_press(int mx, int my)
{
	int col, idx;
	if (!panel_at(mx, my, &col, &idx)) return;
	int id = col * 10 + idx;
	Rect o = panel_outer(col, idx);
	Rect c = inner_rect(o.x, o.y, o.w, o.h);
	switch (id) {
	case 20: {
		Rect pv, pl, nx, pr;
		music_controls(c, &pv, &pl, &nx, &pr);
		if (in_rect(mx, my, &pv)) {
			mpris_cmd("Previous", 0);
		} else if (in_rect(mx, my, &nx)) {
			mpris_cmd("Next", 0);
		} else if (in_rect(mx, my, &pl)) {
			mpris_cmd("PlayPause", 0);
		} else if (in_rect(mx, my, &pr) && mus.len_s > 0) {
			double frac = (double)(mx - (c.x + 2)) / (double)(c.w - 4);
			if (frac < 0) frac = 0;
			if (frac > 1) frac = 1;
			double cur = mus.pos_s + (mus.playing ? (double)(time(NULL) - mus.pos_at) : 0);
			double target = frac * mus.len_s;
			mpris_cmd("Seek", (long long)((target - cur) * 1000000.0));
		} else {
			mpris_cmd("PlayPause", 0);
		}
		break;
	}
	case 21: {
		if (my >= c.y + c.h - 18) {
			news_refresh();
			break;
		}
		int row = 18, footer = 16;
		int rows = (c.h - footer) / row;
		if (rows > NEWS_ROWS_MAX) rows = NEWS_ROWS_MAX;
		int i = (my - c.y) / row;
		int ni = news_scroll + i;
		if (i >= 0 && i < rows && ni < nnews && news[ni].link[0]) {
			char cmd[420];
			snprintf(cmd, sizeof cmd, "xdg-open '%s'", news[ni].link);
			spawn_shell(cmd);
		}
		break;
	}
	default: {
		int ci = panel_cmd_index(id);
		if (ci >= 0 && cfg.cmd[ci][0])
			spawn_shell(cfg.cmd[ci]);
		break;
	}
	}
}

static void handle_motion(int mx, int my)
{
	int col, idx;
	int np = -1, nb = -1, nr = -1;
	if (panel_at(mx, my, &col, &idx)) {
		np = col * 10 + idx;
		Rect o = panel_outer(col, idx);
		Rect c = inner_rect(o.x, o.y, o.w, o.h);
		if (np == 20) {
			Rect pv, pl, nx, pr;
			music_controls(c, &pv, &pl, &nx, &pr);
			if (in_rect(mx, my, &pv)) nb = 0;
			else if (in_rect(mx, my, &pl)) nb = 1;
			else if (in_rect(mx, my, &nx)) nb = 2;
		} else if (np == 21) {
			int row = 18, footer = 16;
			int rows = (c.h - footer) / row;
			if (rows > NEWS_ROWS_MAX) rows = NEWS_ROWS_MAX;
			if (my < c.y + c.h - 18) {
				int i = (my - c.y) / row;
				if (i >= 0 && i < rows && news_scroll + i < nnews) nr = i;
			}
		}
	}
	if (np != hover_panel || nb != hover_btn || nr != hover_row) {
		hover_panel = np;
		hover_btn = nb;
		hover_row = nr;
		need_redraw = 1;
		int hand = (np >= 0 && is_clickable(np));
		XDefineCursor(dpy, win, hand ? cur_hand : cur_default);
	}
}

/* ---------------------------------------------------------------- frame */
static void draw_scanlines(void)
{
	if (!have_xrender || !scanpat) return;
	XRenderComposite(dpy, PictOpOver, scanpat, None, bufpic,
	                 0, 0, 0, 0, 0, 0, (unsigned)W, (unsigned)H);
}

static void draw_frame(void)
{
	int y;
	draw_canvas_bg();
	draw_header();

	/* left column */
	y = COLS_Y;
	draw_cpu(LX[0], y, LXW, col_h[0][0]); y += col_h[0][0] + GAP;
	draw_mem(LX[0], y, LXW, col_h[0][1]); y += col_h[0][1] + GAP;
	draw_storage(LX[0], y, LXW, col_h[0][2]);

	/* middle column */
	y = COLS_Y;
	draw_net(LX[1], y, LXW, col_h[1][0]); y += col_h[1][0] + GAP;
	draw_gpu(LX[1], y, LXW, col_h[1][1]); y += col_h[1][1] + GAP;
	draw_weather(LX[1], y, LXW, col_h[1][2]);

	/* right column */
	y = COLS_Y;
	draw_music(LX[2], y, LXW, col_h[2][0]); y += col_h[2][0] + GAP;
	draw_news(LX[2], y, LXW, col_h[2][1]); y += col_h[2][1] + GAP;
	draw_system(LX[2], y, LXW, col_h[2][2]);

	if (hover_panel >= 0) {
		int hc = hover_panel / 10, hi = hover_panel % 10;
		if (hc >= 0 && hc < 3 && hi >= 0 && hi < 3) {
			Rect o = panel_outer(hc, hi);
			rect(o.x, o.y, o.w, o.h, C_YELLOW);
			rect(o.x + 1, o.y + 1, o.w - 2, o.h - 2, C_YELLOW);
		}
	}

	draw_scanlines();
	if (win)
		XCopyArea(dpy, buf, win, gc, 0, 0, (unsigned)W, (unsigned)H, 0, 0);
}

/* ------------------------------------------------------------------ layout */
static void layout_init(void)
{
	LXW = (W - 2 * MARGIN - 2 * GAP) / 3;
	LX[0] = MARGIN;
	LX[1] = LX[0] + LXW + GAP;
	LX[2] = LX[1] + LXW + GAP;
	COLS_Y = HDR_Y + HDR_H + 12;
	COLS_BOT = H - MARGIN;
	int avail = COLS_BOT - COLS_Y;
	double f = avail / 982.0;
	if (f < 0.55) f = 0.55;
	static const int base[3][3] = { { 340, 250, -1 }, { 360, 280, -1 }, { 196, 574, -1 } };
	for (int col = 0; col < 3; col++) {
		int sum = 0;
		for (int i = 0; i < 2; i++) {
			col_h[col][i] = (int)(base[col][i] * f + 0.5);
			sum += col_h[col][i] + GAP;
		}
		col_h[col][2] = avail - sum - GAP;
		if (col_h[col][2] < 60) col_h[col][2] = 60;
	}
}

/* ------------------------------------------------------------------ init */
static void make_stipples(void)
{
	static const char d12[] = { 0x08,0x00,0x00,0x00 };
	static const char d25[] = { 0x09,0x00,0x09,0x00 };
	static const char d50[] = { 0x0a,0x05,0x0a,0x05 };
	static const char d75[] = { 0x06,0x0f,0x06,0x0f };
	stipple[0] = XCreateBitmapFromData(dpy, root, d12, 4, 4);
	stipple[1] = XCreateBitmapFromData(dpy, root, d25, 4, 4);
	stipple[2] = XCreateBitmapFromData(dpy, root, d50, 4, 4);
	stipple[3] = XCreateBitmapFromData(dpy, root, d75, 4, 4);
}

static void init_scanlines(void)
{
	if (!XRenderQueryExtension(dpy, &(int){0}, &(int){0})) return;
	XRenderPictFormat *fmt = XRenderFindStandardFormat(dpy, PictStandardARGB32);
	XRenderPictFormat *vfmt = XRenderFindVisualFormat(dpy, visual);
	if (!fmt || !vfmt) return;
	Pixmap pm = XCreatePixmap(dpy, root, 1, 2, 32);
	XRenderPictureAttributes pa;
	pa.repeat = RepeatNormal;
	scanpat = XRenderCreatePicture(dpy, pm, fmt, CPRepeat, &pa);
	XRenderColor clear = { 0, 0, 0, 0 };
	XRenderFillRectangle(dpy, PictOpSrc, scanpat, &clear, 0, 0, 1, 2);
	XRenderColor dark = { 0, 0, 0, 0x2626 };
	XRenderFillRectangle(dpy, PictOpSrc, scanpat, &dark, 0, 0, 1, 1);
	bufpic = XRenderCreatePicture(dpy, buf, vfmt, 0, NULL);
	have_xrender = 1;
}

static void create_buf(void)
{
	buf = XCreatePixmap(dpy, root, (unsigned)W, (unsigned)H,
	                    (unsigned)DefaultDepth(dpy, screen));
	xft = XftDrawCreate(dpy, buf, visual, cmap);
}

static void create_window(void)
{
	XSetWindowAttributes a;
	a.override_redirect = True;
	a.background_pixel = px[C_BG0];
	a.event_mask = ExposureMask | StructureNotifyMask |
	               ButtonPressMask | ButtonReleaseMask | PointerMotionMask;
	win = XCreateWindow(dpy, root, 0, 0, (unsigned)W, (unsigned)H, 0,
	                    CopyFromParent, InputOutput, CopyFromParent,
	                    CWOverrideRedirect | CWBackPixel | CWEventMask, &a);
	XStoreName(dpy, win, "omnirus");
	cur_default = XCreateFontCursor(dpy, XC_left_ptr);
	cur_hand = XCreateFontCursor(dpy, XC_hand2);
	XDefineCursor(dpy, win, cur_default);
	XMapWindow(dpy, win);
	XLowerWindow(dpy, win);
}

static void init_static_data(void)
{
	struct utsname u;

	gethostname(hostname, sizeof hostname - 1);
	if (uname(&u) == 0)
		snprintf(kern, sizeof kern, "%.32s %.24s", u.sysname, u.release);
	nproc_sys = (int)sysconf(_SC_NPROCESSORS_ONLN);
	{
		FILE *f = fopen("/proc/cpuinfo", "r");
		char line[256];
		if (f) {
			while (fgets(line, sizeof line, f)) {
				if (!strncmp(line, "model name", 10)) {
					char *c = strchr(line, ':');
					if (c) {
						c++;
						while (*c == ' ') c++;
						c[strcspn(c, "\n")] = 0;
						snprintf(cpuname, sizeof cpuname, "%s", c);
					}
					break;
				}
			}
			fclose(f);
		}
	}
	/* network iface */
	{
		FILE *f = fopen("/proc/net/dev", "r");
		char line[512], nm[32];
		int found = 0;
		if (f) {
			fgets(line, sizeof line, f);
			fgets(line, sizeof line, f);
			while (fgets(line, sizeof line, f)) {
				if (sscanf(line, " %31[^:]", nm) != 1) continue;
				if (!strcmp(nm, "lo")) continue;
				if (!strcmp(nm, "wlan0")) {
					snprintf(net_iface, sizeof net_iface, "wlan0");
					found = 1;
					break;
				}
				if (!found) {
					snprintf(net_iface, sizeof net_iface, "%.15s", nm);
					found = 1;
				}
			}
			fclose(f);
		}
	}
	/* block device for the io graph */
	{
		FILE *f = fopen("/proc/diskstats", "r");
		char line[512], nm[32];
		static const char *pref[] = { "nvme0n1", "sda", "vda", "mmcblk0", "sdb", NULL };
		if (f) {
			char names[64][32];
			int nn = 0;
			while (fgets(line, sizeof line, f)) {
				unsigned ma, mi;
				if (sscanf(line, "%u %u %31s", &ma, &mi, nm) == 3 && nn < 64)
					snprintf(names[nn++], 32, "%.31s", nm);
			}
			fclose(f);
			for (int p = 0; pref[p] && !disk_dev[0]; p++)
				for (int i = 0; i < nn; i++)
					if (!strcmp(names[i], pref[p])) {
						snprintf(disk_dev, sizeof disk_dev, "%s", names[i]);
						disk_io_ok = 1;
						break;
					}
		}
	}
	init_disks();
	find_temps();

	/* gpu sysfs paths (card0) */
	snprintf(p_gpu_busy, sizeof p_gpu_busy, "/sys/class/drm/card0/device/gpu_busy_percent");
	snprintf(p_gpu_vused, sizeof p_gpu_vused, "/sys/class/drm/card0/device/mem_info_vram_used");
	snprintf(p_gpu_vtot, sizeof p_gpu_vtot, "/sys/class/drm/card0/device/mem_info_vram_total");
	snprintf(p_gpu_sclk, sizeof p_gpu_sclk, "/sys/class/drm/card0/device/pp_dpm_sclk");
	if (access(p_gpu_busy, R_OK) != 0) p_gpu_busy[0] = 0;

	load_feeds();
	news_build_script();
}

/* ------------------------------------------------------------------ dump */
static void save_ppm(const char *path)
{
	XImage *im = XGetImage(dpy, buf, 0, 0, (unsigned)W, (unsigned)H, ~0UL, ZPixmap);
	if (!im) { fprintf(stderr, "omnirus: XGetImage failed\n"); return; }
	FILE *f = fopen(path, "wb");
	if (!f) { fprintf(stderr, "omnirus: cannot write %s\n", path); return; }
	fprintf(f, "P6\n%d %d\n255\n", W, H);
	for (int y = 0; y < H; y++) {
		for (int x = 0; x < W; x++) {
			unsigned long p = XGetPixel(im, x, y);
			unsigned char rgb[3] = { (unsigned char)((p >> 16) & 0xff),
			                         (unsigned char)((p >> 8) & 0xff),
			                         (unsigned char)(p & 0xff) };
			fwrite(rgb, 1, 3, f);
		}
	}
	fclose(f);
	XDestroyImage(im);
}

/* ------------------------------------------------------------------ bar status */
static void spark_append(char *out, size_t n, const double *hist, int samples)
{
	for (int k = samples - 1; k >= 0; k--) {
		double v = hist[199 - k];
		if (v < 0) v = 0;
		if (v > 100) v = 100;
		int idx = (int)(v / 100.0 * 7.999);
		if (idx < 0) idx = 0;
		if (idx > 7) idx = 7;
		strncat(out, spark_blocks[idx], n - strlen(out) - 1);
	}
}

static void utf8_clip(char *s, size_t maxbytes)
{
	if (strlen(s) <= maxbytes) return;
	s[maxbytes] = 0;
	while (maxbytes > 0 && ((unsigned char)s[maxbytes] & 0xC0) == 0x80) {
		s[maxbytes] = 0;
		maxbytes--;
	}
}

static void fmt_status(char *out, size_t n)
{
	char tmp[512];
	struct tm tm;
	time_t now = time(NULL);
	localtime_r(&now, &tm);
	out[0] = 0;

	/* NET */
	char sig[32] = "";
	if (wifi_has) {
		int lvl = wifi_qual * 4 / 70;
		if (lvl > 4) lvl = 4;
		if (lvl == 0 && wifi_qual > 0) lvl = 1;
		static const char *bars[5] = { "", "\u2582", "\u2584", "\u2586", "\u2588" };
		snprintf(sig, sizeof sig, " %s", bars[lvl]);
	}
	snprintf(tmp, sizeof tmp,
	         "\001d \001pNET \001c%.10s %.15s\001%s%s",
	         net_ssid[0] ? net_ssid : net_iface, net_ip,
	         wifi_has && wifi_qual > 40 ? "g" : (wifi_has ? "y" : "d"), sig);
	strncat(out, tmp, n - strlen(out) - 1);

	/* CPU + sparkline */
	snprintf(tmp, sizeof tmp, "  \001dCPU \001%s%2.0f%%",
	         cpu_pct < 60 ? "g" : (cpu_pct < 85 ? "y" : "p"), cpu_pct);
	strncat(out, tmp, n - strlen(out) - 1);
	strcat(out, "\001g");
	spark_append(out, n, cpu_hist, 8);

	/* RAM */
	double mp = mem_total > 0 ? 100.0 * mem_used / mem_total : 0;
	snprintf(tmp, sizeof tmp, "  \001dRAM \001%s%2.0f%%", mp < 75 ? "c" : (mp < 90 ? "y" : "p"), mp);
	strncat(out, tmp, n - strlen(out) - 1);

	/* GPU */
	snprintf(tmp, sizeof tmp, "  \001dGPU \001%s%2.0f%%",
	         gpu_busy < 60 ? "m" : (gpu_busy < 85 ? "y" : "p"), gpu_busy);
	strncat(out, tmp, n - strlen(out) - 1);

	/* TEMP */
	snprintf(tmp, sizeof tmp, "  \001dTMP \001%s%2.0fC", temp_cpu < 70 ? "y" : "p", temp_cpu);
	strncat(out, tmp, n - strlen(out) - 1);

	/* VOL */
	if (vol_pct >= 0) {
		if (vol_mute)
			snprintf(tmp, sizeof tmp, "  \001A MUTE\001 ");
		else
			snprintf(tmp, sizeof tmp, "  \001dVOL \001y%2d%%", vol_pct);
		strncat(out, tmp, n - strlen(out) - 1);
	}

	/* WEATHER */
	if (wx.valid) {
		char cond[14];
		snprintf(cond, sizeof cond, "%.8s", wx.cond);
		snprintf(tmp, sizeof tmp, "  \001dWX \001c%s %s", wx.temp, cond);
		strncat(out, tmp, n - strlen(out) - 1);
	}

	/* MUSIC: "title - artist", clipped to 26 chars */
	if (mus.valid && (mus.title[0] || mus.artist[0])) {
		char mt[96];
		if (mus.title[0] && mus.artist[0])
			snprintf(mt, sizeof mt, "%s - %s", mus.title, mus.artist);
		else
			snprintf(mt, sizeof mt, "%s", mus.title[0] ? mus.title : mus.artist);
		utf8_clip(mt, 20);
		snprintf(tmp, sizeof tmp, "  \001dMUS \001%s%s%.20s",
		         mus.playing ? "m" : "d", mus.playing ? "" : "|| ", mt);
		strncat(out, tmp, n - strlen(out) - 1);
	}

	/* clock chip + date */
	static const char *wdays[] = { "SUN","MON","TUE","WED","THU","FRI","SAT" };
	static const char *mons[] = { "JAN","FEB","MAR","APR","MAY","JUN",
	                              "JUL","AUG","SEP","OCT","NOV","DEC" };
	snprintf(tmp, sizeof tmp, "  \001a%02d:%02d:%02d\001d %s %02d %s",
	         tm.tm_hour, tm.tm_min, tm.tm_sec,
	         wdays[tm.tm_wday], tm.tm_mday, mons[tm.tm_mon]);
	strncat(out, tmp, n - strlen(out) - 1);
}

/* ------------------------------------------------------------------ main */
static volatile int running = 1;
static void on_sig(int s) { (void)s; running = 0; }

int main(int argc, char **argv)
{
	const char *dump = NULL;
	int show_news = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--no-status")) publish_status = 0;
		else if (!strcmp(argv[i], "--news")) show_news = 1;
		else if (!strcmp(argv[i], "--dump") && i + 1 < argc) dump = argv[++i];
	}

	signal(SIGCHLD, SIG_IGN);   /* auto-reap helper children */
	dpy = XOpenDisplay(NULL);
	if (!dpy) { fprintf(stderr, "omnirus: no display\n"); return 1; }
	screen = DefaultScreen(dpy);
	root = RootWindow(dpy, screen);
	visual = DefaultVisual(dpy, screen);
	cmap = DefaultColormap(dpy, screen);
	W = DisplayWidth(dpy, screen);
	H = DisplayHeight(dpy, screen);

	config_init();
	gc = XCreateGC(dpy, root, 0, NULL);
	load_palette();
	init_colors();
	init_fonts();
	layout_init();
	make_stipples();
	create_buf();
	init_scanlines();
	init_static_data();

	/* cached weather / news if we have them */
	if (file_mtime("/tmp/omnirus-weather") > 0) weather_parse();
	if (file_mtime("/tmp/omnirus-news.ready") > 0) {
		news_ready_seen = file_mtime("/tmp/omnirus-news.ready");
		news_parse_all();
	}

	sample_ip();
	sample_cpu();
	sample_mem();
	sample_net();
	sample_disks();
	sample_gpu();
	sample_all();
	sample_ssid();
	sample_volume();
	sample_music();

	if (show_news) {
		printf("feeds=%d items=%d\n", nfeeds, nnews);
		for (int i = 0; i < nnews; i++) {
			int link_ok = news[i].link[0] != 0;
			printf("  %-12s %c %-52.52s %s\n", news[i].src,
			       link_ok ? 'L' : '-', news[i].title,
			       link_ok ? news[i].link : "(no link)");
		}
		return 0;
	}

	if (dump) {
		latency_probe_sync(6);
		sample_cpu();
		draw_frame();
		XSync(dpy, False);
		save_ppm(dump);
		return 0;
	}

	create_window();
	draw_frame();

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	time_t last_sec = time(NULL);
	long long last_frame = 0, last_music = 0, last_ssid = 0, last_ip = 0, last_vol = 0;
	struct timespec ts0;
	clock_gettime(CLOCK_MONOTONIC, &ts0);

	while (running) {
		while (XPending(dpy)) {
			XEvent e;
			XNextEvent(dpy, &e);
			if (e.type == Expose) {
				need_redraw = 1;
			} else if (e.type == ButtonPress) {
				unsigned b = e.xbutton.button;
				if (b == Button4 || b == Button5) {
					int col, idx;
					if (panel_at(e.xbutton.x, e.xbutton.y, &col, &idx) &&
					    col == 2 && idx == 1)
						news_scroll_by(b == Button4 ? -cfg.news_scroll_step
						                            : cfg.news_scroll_step);
				} else if (b == Button1) {
					handle_press(e.xbutton.x, e.xbutton.y);
				} else if (b == Button3) {
					news_refresh();
				}
			} else if (e.type == MotionNotify) {
				handle_motion(e.xmotion.x, e.xmotion.y);
			}
		}
		struct timespec nowts;
		clock_gettime(CLOCK_MONOTONIC, &nowts);
		long long ms = (nowts.tv_sec - ts0.tv_sec) * 1000LL +
		               (nowts.tv_nsec - ts0.tv_nsec) / 1000000LL;

		latency_poll();
		time_t t = time(NULL);
		if (t != last_sec) {
			sample_all();
			if (!lat_inflight) latency_start();
			/* refresh cached external data when its file changes */
			if (file_mtime("/tmp/omnirus-weather") > wx_parsed_mtime) weather_parse();
			time_t rdy = file_mtime("/tmp/omnirus-news.ready");
			if (rdy > news_ready_seen) { news_ready_seen = rdy; news_parse_all(); }
			/* schedule fetches */
			if (!wx_last_try || t - wx_last_try > cfg.weather_refresh) weather_fetch();
			if (!news_last_try || t - news_last_try > cfg.news_refresh) news_fetch();
			if (cfg.news_autoscroll > 0 && hover_panel != 21) {
				static time_t last_auto;
				if (t - last_auto >= cfg.news_autoscroll) {
					last_auto = t;
					int rows = news_view_rows();
					int maxs = nnews > rows ? nnews - rows : 0;
					news_scroll = (news_scroll >= maxs) ? 0 : news_scroll + 1;
					need_redraw = 1;
				}
			}
			last_sec = t;
			need_redraw = 1;
			if (publish_status) {
				char st[1400];
				fmt_status(st, sizeof st);
				XStoreName(dpy, root, st);
				XFlush(dpy);
			}
		}
		if (need_music_resample || ms - last_music > 2000) {
			sample_music();
			need_music_resample = 0;
			last_music = ms;
			need_redraw = 1;
		}
		if (ms - last_ssid > 20000) {
			sample_ssid();
			last_ssid = ms;
		}
		if (ms - last_ip > 5000) {
			sample_ip();
			last_ip = ms;
		}
		if (ms - last_vol > 2000) {
			sample_volume();
			last_vol = ms;
		}
		if (ms - last_frame >= 500) {
			draw_frame();
			last_frame = ms;
			need_redraw = 0;
		}
		if (need_redraw) {
			draw_frame();
			need_redraw = 0;
		}
		struct pollfd pfd;
		pfd.fd = ConnectionNumber(dpy);
		pfd.events = POLLIN;
		poll(&pfd, 1, 100);
	}
	XCloseDisplay(dpy);
	return 0;
}
