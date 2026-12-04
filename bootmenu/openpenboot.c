// SPDX-License-Identifier: GPL-2.0
/*
 * OpenPenBoot - Graphical DRM Dual-Boot Selector & kexec Loader for Youdao X3S
 *
 * Physical screen geometry:
 *   ST7701S controller scanout: 480x800 (XRGB8888)
 *   Visible window: 254x800 centered horizontally at x_offset = 113 (px = 113..366)
 *   Landscape grip (pen-tip LEFT, USB-C RIGHT): 800x254
 *     px = 113 + ly   (0 <= ly < 254)
 *     py = 799 - lx   (0 <= lx < 800)
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "font8x16.h"
#include "kexec_stock.h"

#define PANEL_W       480
#define PANEL_H       800
#define X_OFFSET      113
#define LAND_W        800
#define LAND_H        254

#define EXIT_OPENPENOS 0
#define EXIT_STOCK_OS  20

#define MAX_INPUT_FDS  12

struct opb_drm {
	int fd;
	uint32_t conn_id;
	uint32_t crtc_id;
	struct drm_mode_modeinfo mode;
	uint32_t fb_id;
	uint32_t handle;
	uint32_t pitch;
	uint64_t size;
	uint32_t *map;
};

struct input_slot {
	int fd;
	int cur_x;
	int cur_y;
	int touching;
	int pending_tap;
};

static uint32_t canvas[LAND_W * LAND_H];
static int g_left_hand_grip;

static uint64_t monotonic_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int read_int_file(const char *path, int fallback)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return fallback;
	char buf[64] = { 0 };
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return fallback;
	return atoi(buf);
}

static void set_backlight(int brightness)
{
	int fd = open("/sys/class/backlight/backlight/brightness", O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		dprintf(fd, "%d\n", brightness);
		close(fd);
	}
}

static int drm_init(struct opb_drm *d)
{
	memset(d, 0, sizeof(*d));
	d->fd = -1;

	struct drm_mode_card_res res;
	for (int card = 0; card < 4; card++) {
		char path[32];
		snprintf(path, sizeof(path), "/dev/dri/card%d", card);
		int fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		memset(&res, 0, sizeof(res));
		if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) == 0 &&
		    res.count_connectors > 0 && res.count_crtcs > 0) {
			d->fd = fd;
			ioctl(d->fd, DRM_IOCTL_SET_MASTER, 0);
			break;
		}
		close(fd);
	}
	if (d->fd < 0)
		return -1;

	uint32_t *conns = calloc(res.count_connectors, sizeof(uint32_t));
	uint32_t *crtcs = calloc(res.count_crtcs, sizeof(uint32_t));
	uint32_t *encs  = res.count_encoders ? calloc(res.count_encoders, sizeof(uint32_t)) : NULL;
	uint32_t *fbs   = res.count_fbs ? calloc(res.count_fbs, sizeof(uint32_t)) : NULL;

	res.connector_id_ptr = (uintptr_t)conns;
	res.crtc_id_ptr      = (uintptr_t)crtcs;
	res.encoder_id_ptr   = (uintptr_t)encs;
	res.fb_id_ptr        = (uintptr_t)fbs;

	if (ioctl(d->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0)
		goto fail;

	int found = 0;
	for (uint32_t i = 0; i < res.count_connectors; i++) {
		struct drm_mode_get_connector conn = { .connector_id = conns[i] };
		if (ioctl(d->fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0)
			continue;
		if (conn.connection != 1 || conn.count_modes == 0)
			continue;

		struct drm_mode_modeinfo *modes = calloc(conn.count_modes, sizeof(*modes));
		uint32_t *props = conn.count_props ? calloc(conn.count_props, sizeof(uint32_t)) : NULL;
		uint64_t *pvals = conn.count_props ? calloc(conn.count_props, sizeof(uint64_t)) : NULL;
		uint32_t *cencs = conn.count_encoders ? calloc(conn.count_encoders, sizeof(uint32_t)) : NULL;

		conn.modes_ptr = (uintptr_t)modes;
		conn.props_ptr = (uintptr_t)props;
		conn.prop_values_ptr = (uintptr_t)pvals;
		conn.encoders_ptr = (uintptr_t)cencs;

		if (ioctl(d->fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) == 0 && conn.count_modes > 0) {
			d->conn_id = conn.connector_id;
			d->mode = modes[0];
			d->crtc_id = crtcs[0];
			if (conn.encoder_id) {
				struct drm_mode_get_encoder enc = { .encoder_id = conn.encoder_id };
				if (ioctl(d->fd, DRM_IOCTL_MODE_GETENCODER, &enc) == 0 && enc.crtc_id)
					d->crtc_id = enc.crtc_id;
			}
			found = 1;
		}
		free(modes);
		free(props);
		free(pvals);
		free(cencs);
		if (found)
			break;
	}

	free(conns);
	free(crtcs);
	free(encs);
	free(fbs);

	if (!found)
		goto fail_closed;

	struct drm_mode_create_dumb creq = {
		.width  = d->mode.hdisplay,
		.height = d->mode.vdisplay,
		.bpp    = 32,
	};
	if (ioctl(d->fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0)
		goto fail_closed;

	d->handle = creq.handle;
	d->pitch  = creq.pitch;
	d->size   = creq.size;

	struct drm_mode_fb_cmd fbreq = {
		.width  = d->mode.hdisplay,
		.height = d->mode.vdisplay,
		.pitch  = d->pitch,
		.bpp    = 32,
		.depth  = 24,
		.handle = d->handle,
	};
	if (ioctl(d->fd, DRM_IOCTL_MODE_ADDFB, &fbreq) < 0)
		goto fail_closed;
	d->fb_id = fbreq.fb_id;

	struct drm_mode_map_dumb mreq = { .handle = d->handle };
	if (ioctl(d->fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0)
		goto fail_closed;

	d->map = mmap(NULL, d->size, PROT_READ | PROT_WRITE, MAP_SHARED, d->fd, mreq.offset);
	if (d->map == MAP_FAILED) {
		d->map = NULL;
		goto fail_closed;
	}

	memset(d->map, 0, d->size);

	struct drm_mode_crtc crtc = {
		.crtc_id = d->crtc_id,
		.fb_id = d->fb_id,
		.set_connectors_ptr = (uintptr_t)&d->conn_id,
		.count_connectors = 1,
		.mode = d->mode,
		.mode_valid = 1,
	};
	if (ioctl(d->fd, DRM_IOCTL_MODE_SETCRTC, &crtc) < 0)
		goto fail_closed;

	set_backlight(140);
	return 0;

fail:
	free(conns);
	free(crtcs);
	free(encs);
	free(fbs);
fail_closed:
	if (d->map)
		munmap(d->map, d->size);
	if (d->fd >= 0)
		close(d->fd);
	d->fd = -1;
	return -1;
}

static void drm_present(struct opb_drm *d)
{
	if (d->fd < 0 || !d->map)
		return;

	uint32_t stride_px = d->pitch / 4;
	for (int ly = 0; ly < LAND_H; ly++) {
		int px = X_OFFSET + (g_left_hand_grip ? (LAND_H - 1 - ly) : ly);
		if (px < 0 || px >= (int)d->mode.hdisplay)
			continue;
		const uint32_t *row = &canvas[ly * LAND_W];
		for (int lx = 0; lx < LAND_W; lx++) {
			int py = g_left_hand_grip ? lx : ((PANEL_H - 1) - lx);
			if (py >= 0 && py < (int)d->mode.vdisplay)
				d->map[py * stride_px + px] = row[lx];
		}
	}

	struct drm_mode_fb_dirty_cmd dirty = { .fb_id = d->fb_id };
	ioctl(d->fd, DRM_IOCTL_MODE_DIRTYFB, &dirty);
}

static void drm_cleanup(struct opb_drm *d, int blank_before_close)
{
	if (d->fd < 0)
		return;
	if (blank_before_close) {
		struct drm_mode_crtc crtc = { .crtc_id = d->crtc_id };
		ioctl(d->fd, DRM_IOCTL_MODE_SETCRTC, &crtc);
	}
	ioctl(d->fd, DRM_IOCTL_DROP_MASTER, 0);
	if (d->map)
		munmap(d->map, d->size);
	close(d->fd);
	d->fd = -1;
}

static void fill_rect(int x, int y, int w, int h, uint32_t color)
{
	int x0 = x < 0 ? 0 : x;
	int y0 = y < 0 ? 0 : y;
	int x1 = (x + w) > LAND_W ? LAND_W : (x + w);
	int y1 = (y + h) > LAND_H ? LAND_H : (y + h);

	for (int yy = y0; yy < y1; yy++) {
		uint32_t *dst = &canvas[yy * LAND_W + x0];
		for (int xx = x0; xx < x1; xx++)
			*dst++ = color;
	}
}

static void draw_border(int x, int y, int w, int h, int t, uint32_t color)
{
	fill_rect(x, y, w, t, color);
	fill_rect(x, y + h - t, w, t, color);
	fill_rect(x, y, t, h, color);
	fill_rect(x + w - t, y, t, h, color);
}

static void draw_char(int x, int y, char c, int scale, uint32_t color)
{
	uint8_t uc = (uint8_t)c;
	if (uc >= 128)
		uc = '?';
	const uint8_t *glyph = font8x16[uc];

	for (int row = 0; row < 16; row++) {
		uint8_t bits = glyph[row];
		if (!bits)
			continue;
		for (int col = 0; col < 8; col++) {
			if (bits & (0x80 >> col))
				fill_rect(x + col * scale, y + row * scale, scale, scale, color);
		}
	}
}

static void draw_text(int x, int y, const char *s, int scale, uint32_t color)
{
	int cx = x;
	while (*s) {
		draw_char(cx, y, *s++, scale, color);
		cx += 8 * scale;
	}
}

static void render_ui(struct opb_drm *d, int selected, int paused,
		      int64_t rem_ms, int64_t total_ms, const char *status_banner)
{
	/* Background */
	fill_rect(0, 0, LAND_W, LAND_H, 0x0D1117);

	/* Top status bar */
	fill_rect(0, 0, LAND_W, 40, 0x161B22);
	fill_rect(0, 40, LAND_W, 1, 0x30363D);
	draw_text(20, 12, "OpenPenBoot v0.1  |  Youdao X3S Dual-Boot", 1, 0xE6EDF3);

	int bat_cap = read_int_file("/sys/class/power_supply/battery/capacity", -1);
	int bat_uv  = read_int_file("/sys/class/power_supply/battery/voltage_now", -1);
	if (bat_cap >= 0 && bat_uv > 0) {
		char bstr[64];
		snprintf(bstr, sizeof(bstr), "BAT %3d%%  %d.%02dV",
			 bat_cap, bat_uv / 1000000, (bat_uv / 10000) % 100);
		draw_text(LAND_W - 20 - (int)strlen(bstr) * 8, 12, bstr, 1, 0x3FB950);
	}

	if (status_banner) {
		fill_rect(80, 82, LAND_W - 160, 96, 0x1F2937);
		draw_border(80, 82, LAND_W - 160, 96, 3, selected == 0 ? 0x58A6FF : 0xF0883E);
		int tw = (int)strlen(status_banner) * 16;
		draw_text((LAND_W - tw) / 2, 114, status_banner, 2, 0xFFFFFF);
		drm_present(d);
		return;
	}

	/* Card 0: OpenPenOS (Left) */
	int c0_sel = (selected == 0);
	fill_rect(20, 52, 370, 146, c0_sel ? 0x17243A : 0x161B22);
	draw_border(20, 52, 370, 146, c0_sel ? 3 : 1, c0_sel ? 0x58A6FF : 0x30363D);
	fill_rect(20, 52, 8, 146, c0_sel ? 0x58A6FF : 0x30363D);
	draw_text(44, 68, "OpenPenOS", 2, c0_sel ? 0xFFFFFF : 0xC9D1D9);
	draw_text(44, 112, "Debian 12 Bookworm (arm64)", 1, c0_sel ? 0x79C0FF : 0x8B949E);
	draw_text(44, 134, "Linux 6.1.172  |  Open Ecosystem", 1, 0x8B949E);
	if (c0_sel) {
		fill_rect(44, 162, 116, 22, 0x58A6FF);
		draw_text(54, 165, "> SELECTED <", 1, 0x0D1117);
	} else {
		draw_text(44, 165, "Tap to boot", 1, 0x6E7681);
	}

	/* Card 1: Stock Youdao OS (Right) */
	int c1_sel = (selected == 1);
	fill_rect(410, 52, 370, 146, c1_sel ? 0x2B1E12 : 0x161B22);
	draw_border(410, 52, 370, 146, c1_sel ? 3 : 1, c1_sel ? 0xF0883E : 0x30363D);
	fill_rect(410, 52, 8, 146, c1_sel ? 0xF0883E : 0x30363D);
	draw_text(434, 68, "Youdao OS", 2, c1_sel ? 0xFFFFFF : 0xC9D1D9);
	draw_text(434, 112, "Stock Dictionary Firmware", 1, c1_sel ? 0xFFA657 : 0x8B949E);
	draw_text(434, 134, "Linux 4.19.161  |  kexec Handoff", 1, 0x8B949E);
	if (c1_sel) {
		fill_rect(434, 162, 116, 22, 0xF0883E);
		draw_text(444, 165, "> SELECTED <", 1, 0x0D1117);
	} else {
		draw_text(434, 165, "Tap to boot", 1, 0x6E7681);
	}

	/* Bottom progress & controls bar */
	if (!paused && total_ms > 0) {
		fill_rect(20, 210, 760, 8, 0x21262D);
		int bar_w = (int)((rem_ms * 760) / total_ms);
		if (bar_w < 0)
			bar_w = 0;
		if (bar_w > 760)
			bar_w = 760;
		fill_rect(20, 210, bar_w, 8, selected == 0 ? 0x58A6FF : 0xF0883E);

		char msg[128];
		int secs = (int)((rem_ms + 999) / 1000);
		snprintf(msg, sizeof(msg),
			 "Auto-boot in %ds  |  Tap Card  |  Side/Tip Key: Switch  |  Power Key: Boot",
			 secs);
		draw_text(20, 228, msg, 1, 0xC9D1D9);
	} else {
		draw_text(20, 224,
			  "Paused  |  Tap Card to Boot  |  Side/Tip Key: Switch  |  Power Key: Boot",
			  1, 0xE6EDF3);
	}

	drm_present(d);
}

static void scan_input_devices(struct input_slot *slots, int *count)
{
	DIR *dir = opendir("/dev/input");
	if (!dir)
		return;

	struct dirent *de;
	while ((de = readdir(dir)) != NULL && *count < MAX_INPUT_FDS) {
		if (strncmp(de->d_name, "event", 5) != 0)
			continue;

		char path[300];
		snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);

		/* Skip if already opened (check by stat rdev) */
		int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;

		slots[*count].fd = fd;
		slots[*count].cur_x = -1;
		slots[*count].cur_y = -1;
		slots[*count].touching = 0;
		slots[*count].pending_tap = 0;
		(*count)++;
	}
	closedir(dir);
}

static void close_input_devices(struct input_slot *slots, int count)
{
	for (int i = 0; i < count; i++) {
		if (slots[i].fd >= 0)
			close(slots[i].fd);
	}
}

static int check_oneshot_files(int *default_sel)
{
	const char *stock_once_paths[] = {
		"/mnt/userdisk/.openpenos_boot_stock_once",
		"/userdisk/.openpenos_boot_stock_once",
	};
	for (size_t i = 0; i < 2; i++) {
		if (access(stock_once_paths[i], F_OK) == 0) {
			unlink(stock_once_paths[i]);
			sync();
			return EXIT_STOCK_OS;
		}
	}

	const char *open_once_paths[] = {
		"/mnt/userdisk/.openpenos_boot_openpenos_once",
		"/userdisk/.openpenos_boot_openpenos_once",
	};
	for (size_t i = 0; i < 2; i++) {
		if (access(open_once_paths[i], F_OK) == 0) {
			unlink(open_once_paths[i]);
			sync();
			return EXIT_OPENPENOS;
		}
	}

	const char *def_paths[] = {
		"/mnt/userdisk/.openpenos_default_os",
		"/userdisk/.openpenos_default_os",
	};
	for (size_t i = 0; i < 2; i++) {
		int fd = open(def_paths[i], O_RDONLY | O_CLOEXEC);
		if (fd >= 0) {
			char buf[32] = { 0 };
			if (read(fd, buf, sizeof(buf) - 1) > 0 && strncmp(buf, "stock", 5) == 0)
				*default_sel = 1;
			close(fd);
			break;
		}
	}

	return -1;
}

static void load_grip_hand_config(void)
{
	const char *cfg_paths[] = {
		"/mnt/userdisk/.openpenos_root/userdata/cfg/sys_config.conf",
		"/userdisk/.openpenos_root/userdata/cfg/sys_config.conf",
		"/userdata/cfg/sys_config.conf",
	};
	for (size_t i = 0; i < 3; i++) {
		FILE *fp = fopen(cfg_paths[i], "r");
		if (!fp)
			continue;
		char line[128];
		while (fgets(line, sizeof(line), fp)) {
			if (strncmp(line, "grip_hand=", 10) == 0 || strncmp(line, "hand_mode=", 10) == 0) {
				const char *v = line + 10;
				while (*v == ' ' || *v == '\t')
					v++;
				if (strncmp(v, "left", 4) == 0 || *v == '0')
					g_left_hand_grip = 1;
				else if (strncmp(v, "right", 5) == 0 || *v == '1')
					g_left_hand_grip = 0;
			}
		}
		fclose(fp);
		break;
	}
}

int main(int argc, char **argv)
{
	const char *prog = strrchr(argv[0], '/');
	prog = prog ? (prog + 1) : argv[0];

	if (strcmp(prog, "openpenos-kexec-stock") == 0)
		return openpen_kexec_to_stock(argc > 1 ? argv[1] : NULL, 0) == 0 ? 0 : 1;

	int timeout_sec = 4;
	int demo_mode = 0;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--kexec-stock") == 0) {
			int dry = (i + 1 < argc && strcmp(argv[i + 1], "--dry-run") == 0);
			return openpen_kexec_to_stock(NULL, dry) == 0 ? 0 : 1;
		} else if (strcmp(argv[i], "--kexec-openpenos") == 0) {
			int dry = (i + 1 < argc && strcmp(argv[i + 1], "--dry-run") == 0);
			return openpen_kexec_to_openpenos(NULL, dry) == 0 ? 0 : 1;
		} else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
			timeout_sec = atoi(argv[++i]);
		} else if (strcmp(argv[i], "--demo") == 0) {
			demo_mode = 1;
		}
	}

	int selected = 0;
	if (!demo_mode) {
		int oneshot = check_oneshot_files(&selected);
		if (oneshot >= 0)
			return oneshot;
	}

	load_grip_hand_config();

	struct opb_drm drm;
	if (drm_init(&drm) < 0) {
		fprintf(stderr, "[openpenboot] WARN: DRM init failed; defaulting to OpenPenOS\n");
		return EXIT_OPENPENOS;
	}

	struct input_slot slots[MAX_INPUT_FDS];
	int num_slots = 0;
	scan_input_devices(slots, &num_slots);

	int paused = (timeout_sec <= 0);
	int64_t total_ms = (int64_t)timeout_sec * 1000LL;
	uint64_t start_ms = monotonic_ms();
	int confirmed = 0;
	int rescanned = 0;

	while (!confirmed) {
		uint64_t now = monotonic_ms();
		int64_t elapsed = (int64_t)(now - start_ms);
		int64_t rem_ms = total_ms - elapsed;

		if (!paused && total_ms > 0 && rem_ms <= 0) {
			confirmed = 1;
			break;
		}

		/* Re-scan once at +350ms in case sitronix_cf1216 just finished 150ms reset */
		if (!rescanned && elapsed > 350) {
			close_input_devices(slots, num_slots);
			num_slots = 0;
			scan_input_devices(slots, &num_slots);
			rescanned = 1;
		}

		render_ui(&drm, selected, paused, rem_ms, total_ms, NULL);

		struct pollfd pfds[MAX_INPUT_FDS];
		for (int i = 0; i < num_slots; i++) {
			pfds[i].fd = slots[i].fd;
			pfds[i].events = POLLIN;
			pfds[i].revents = 0;
		}

		if (poll(pfds, (nfds_t)num_slots, 50) <= 0)
			continue;

		for (int i = 0; i < num_slots && !confirmed; i++) {
			if (!(pfds[i].revents & POLLIN))
				continue;

			struct input_event ev;
			while (read(slots[i].fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
				if (ev.type == EV_KEY && ev.value == 1) {
					switch (ev.code) {
					case KEY_VOLUMEUP:
					case KEY_VOLUMEDOWN:
					case KEY_F13:
					case KEY_F14:
					case KEY_LEFT:
					case KEY_RIGHT:
					case KEY_UP:
					case KEY_DOWN:
					case KEY_TAB:
						selected ^= 1;
						paused = 1;
						break;
					case KEY_POWER:
					case KEY_ENTER:
						confirmed = 1;
						break;
					case BTN_TOUCH:
						slots[i].touching = 1;
						slots[i].pending_tap = 1;
						break;
					default:
						break;
					}
				} else if (ev.type == EV_ABS) {
					if (ev.code == ABS_MT_POSITION_X || ev.code == ABS_X)
						slots[i].cur_x = ev.value;
					else if (ev.code == ABS_MT_POSITION_Y || ev.code == ABS_Y)
						slots[i].cur_y = ev.value;
					else if (ev.code == ABS_MT_TRACKING_ID && ev.value >= 0) {
						slots[i].touching = 1;
						slots[i].pending_tap = 1;
					}
				} else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
					if (slots[i].pending_tap && slots[i].cur_x >= 0 && slots[i].cur_y >= 0) {
						slots[i].pending_tap = 0;
						int lx = g_left_hand_grip ? slots[i].cur_y : ((PANEL_H - 1) - slots[i].cur_y);
						int ly = g_left_hand_grip
							? ((LAND_H - 1) - (slots[i].cur_x - X_OFFSET))
							: (slots[i].cur_x - X_OFFSET);
						if (ly >= 45 && ly <= 215) {
							if (lx >= 15 && lx <= 395) {
								selected = 0;
								confirmed = 1;
							} else if (lx >= 405 && lx <= 785) {
								selected = 1;
								confirmed = 1;
							}
						}
					}
				}
			}
		}
	}

	render_ui(&drm, selected, 1, 0, 0,
		  selected == 0 ? "Booting OpenPenOS..." : "Booting Youdao OS...");
	usleep(150000);

	close_input_devices(slots, num_slots);
	/* Blank CRTC before kexec handoff to stop VOP2 AXI DMA cleanly */
	drm_cleanup(&drm, !demo_mode ? 1 : 0);

	if (demo_mode) {
		printf("SELECTED=%s\n", selected == 0 ? "openpenos" : "stock");
		return selected == 0 ? EXIT_OPENPENOS : EXIT_STOCK_OS;
	}

	return selected == 0 ? EXIT_OPENPENOS : EXIT_STOCK_OS;
}
