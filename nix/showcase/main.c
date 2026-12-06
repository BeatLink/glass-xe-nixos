/*
 * glass-showcase: a card-based tour of the Google Glass hardware under
 * mainline Linux. Each card shows one feature live and can test it.
 *
 * Draws on /dev/fb0 with LVGL; reads the touchpad, camera button, power
 * button and glasshub directly from evdev. Glass-style navigation:
 *
 *   swipe forward/back  next/previous card (or action, inside a card)
 *   tap                 open the card's actions / run the selected action
 *   swipe down          leave the actions / a full-screen test
 *   camera button       home card (or leave a full-screen test)
 *
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#include "lvgl/lvgl.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <math.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define W 640
#define H 360
#define RUN_DIR "/run/glass-showcase"
#define BL "/sys/class/backlight/notle-display"
#define HUB "/sys/bus/i2c/drivers/glasshub/3-0035"
#define BLANKED "/run/glass-display/blanked"
#define HOLD "/run/glass-display/hold"

/* ---------- colours and fonts ---------- */

#define C_BG lv_color_hex(0x000000)
#define C_TEXT lv_color_hex(0xffffff)
#define C_DIM lv_color_hex(0x8a8a8a)
#define C_ACCENT lv_color_hex(0x34a7f2) /* Glass blue */
#define C_GREEN lv_color_hex(0x4cd964)
#define C_ORANGE lv_color_hex(0xff9f0a)
#define C_RED lv_color_hex(0xff453a)
#define C_PANEL lv_color_hex(0x1c1c1e)

/* Sized for the prism: the console uses a 16x32 font, so nothing smaller than
 * 24 px. Text is rendered from the TrueType font linked in (font.S), which has
 * all of Latin-1; LVGL's built-in Montserrat of the same size is the fallback
 * for its symbol glyphs. */
extern const uint8_t glass_font_ttf[], glass_font_ttf_end[];
static const lv_font_t *f_small, *f_body, *f_title, *f_big;
#define F_SMALL f_small
#define F_BODY f_body
#define F_TITLE f_title
#define F_BIG f_big

static const lv_font_t *ttf(int px, const lv_font_t *symbols)
{
	lv_font_t *f = lv_tiny_ttf_create_data(glass_font_ttf, (size_t)(glass_font_ttf_end - glass_font_ttf), px);
	if (!f)
		return symbols;
	f->fallback = symbols;
	return f;
}

/* ---------- small helpers ---------- */

static uint32_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static bool read_str(const char *path, char *buf, size_t len)
{
	FILE *f = fopen(path, "r");
	if (!f)
		return false;
	bool ok = fgets(buf, (int)len, f) != NULL;
	fclose(f);
	if (ok)
		buf[strcspn(buf, "\n")] = 0;
	return ok;
}

static bool read_long(const char *path, long *v)
{
	char b[64];
	if (!read_str(path, b, sizeof b))
		return false;
	char *end;
	errno = 0;
	*v = strtol(b, &end, 10);
	return errno == 0 && end != b;
}

static bool read_double(const char *path, double *v)
{
	char b[64];
	if (!read_str(path, b, sizeof b))
		return false;
	char *end;
	*v = strtod(b, &end);
	return end != b;
}

static void write_str(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0)
		return;
	ssize_t r = write(fd, s, strlen(s));
	(void)r;
	close(fd);
}

static void touch_file(const char *path, bool present)
{
	if (present) {
		mkdir("/run/glass-display", 0755);
		int fd = open(path, O_WRONLY | O_CREAT, 0644);
		if (fd >= 0)
			close(fd);
	} else {
		unlink(path);
	}
}

static bool exists(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0;
}

/* First IIO device with that name: "/sys/bus/iio/devices/iio:deviceN". */
static bool iio_find(const char *name, char *out, size_t len)
{
	DIR *d = opendir("/sys/bus/iio/devices");
	if (!d)
		return false;
	struct dirent *e;
	bool found = false;
	while (!found && (e = readdir(d))) {
		if (strncmp(e->d_name, "iio:device", 10))
			continue;
		char p[300], n[64];
		snprintf(p, sizeof p, "/sys/bus/iio/devices/%s/name", e->d_name);
		if (read_str(p, n, sizeof n) && !strcmp(n, name)) {
			snprintf(out, len, "/sys/bus/iio/devices/%s", e->d_name);
			found = true;
		}
	}
	closedir(d);
	return found;
}

static bool iio_read(const char *dev, const char *attr, double *v)
{
	char p[400];
	snprintf(p, sizeof p, "%s/%s", dev, attr);
	return read_double(p, v);
}

/* ---------- background jobs (commands whose output we collect) ---------- */

typedef void (*job_done_fn)(int status, const char *out, void *ctx);

typedef struct {
	pid_t pid;
	int fd;
	char *buf;
	size_t len, cap;
	job_done_fn done;
	void *ctx;
	bool stream; /* raw output handed to stream_fn instead of collected */
	void (*stream_fn)(const uint8_t *data, size_t n);
} job_t;

#define MAX_JOBS 6
static job_t jobs[MAX_JOBS];

/* Runs `sh -c cmd`; done() gets its exit status and stdout. */
static job_t *job_start(const char *cmd, job_done_fn done, void *ctx)
{
	job_t *j = NULL;
	for (int i = 0; i < MAX_JOBS; i++)
		if (!jobs[i].pid) {
			j = &jobs[i];
			break;
		}
	if (!j)
		return NULL;
	int p[2];
	if (pipe2(p, O_CLOEXEC))
		return NULL;
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, p[1], 1);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	posix_spawnattr_t at;
	posix_spawnattr_init(&at);
	posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
	posix_spawnattr_setpgroup(&at, 0);
	char *argv[] = {"sh", "-c", (char *)cmd, NULL};
	pid_t pid;
	int rc = posix_spawnp(&pid, "sh", &fa, &at, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	posix_spawnattr_destroy(&at);
	close(p[1]);
	if (rc) {
		close(p[0]);
		return NULL;
	}
	fcntl(p[0], F_SETFL, O_NONBLOCK);
	*j = (job_t){.pid = pid, .fd = p[0], .done = done, .ctx = ctx};
	return j;
}

static void job_kill(job_t *j)
{
	if (j && j->pid > 0)
		kill(-j->pid, SIGTERM);
}

static void job_read(job_t *j)
{
	for (;;) {
		uint8_t tmp[16384];
		ssize_t n = read(j->fd, tmp, sizeof tmp);
		if (n > 0) {
			if (j->stream) {
				j->stream_fn(tmp, (size_t)n);
				continue;
			}
			if (j->len + (size_t)n + 1 > j->cap) {
				j->cap = (j->len + (size_t)n + 1) * 2;
				j->buf = realloc(j->buf, j->cap);
			}
			memcpy(j->buf + j->len, tmp, (size_t)n);
			j->len += (size_t)n;
			j->buf[j->len] = 0;
			continue;
		}
		if (n < 0 && errno == EAGAIN)
			return;
		/* EOF or error: reap and report. */
		close(j->fd);
		int st = 0;
		waitpid(j->pid, &st, 0);
		job_t done = *j;
		*j = (job_t){0};
		if (done.done)
			done.done(WIFEXITED(st) ? WEXITSTATUS(st) : -1, done.buf ? done.buf : "", done.ctx);
		free(done.buf);
		return;
	}
}

/* ---------- WAV files for the audio card ---------- */

#define RATE 96000

static void wav_header(FILE *f, uint32_t frames)
{
	uint32_t data = frames * 2 * 4;
	uint32_t v32;
	uint16_t v16;
	fwrite("RIFF", 1, 4, f);
	v32 = 36 + data;
	fwrite(&v32, 4, 1, f);
	fwrite("WAVEfmt ", 1, 8, f);
	v32 = 16;
	fwrite(&v32, 4, 1, f);
	v16 = 1; /* PCM */
	fwrite(&v16, 2, 1, f);
	v16 = 2;
	fwrite(&v16, 2, 1, f);
	v32 = RATE;
	fwrite(&v32, 4, 1, f);
	v32 = RATE * 8;
	fwrite(&v32, 4, 1, f);
	v16 = 8;
	fwrite(&v16, 2, 1, f);
	v16 = 32;
	fwrite(&v16, 2, 1, f);
	fwrite("data", 1, 4, f);
	fwrite(&data, 4, 1, f);
}

/* Notes as (frequency Hz, length ms); 0 Hz is a rest. */
static void wav_notes(const char *path, const float (*notes)[2], int n)
{
	FILE *f = fopen(path, "wb");
	if (!f)
		return;
	uint32_t frames = 0;
	for (int i = 0; i < n; i++)
		frames += (uint32_t)(notes[i][1] * RATE / 1000);
	wav_header(f, frames);
	double phase = 0;
	for (int i = 0; i < n; i++) {
		uint32_t len = (uint32_t)(notes[i][1] * RATE / 1000);
		for (uint32_t s = 0; s < len; s++) {
			/* 5 ms attack, exponential decay: a soft bell rather than a beep. */
			double t = (double)s / RATE;
			double env = fmin(1.0, t / 0.005) * exp(-t * 3.0);
			double v = notes[i][0] > 0 ? sin(phase) * env * 0.6 : 0;
			phase += 2 * M_PI * notes[i][0] / RATE;
			int32_t sample = (int32_t)(v * 2147483647.0);
			fwrite(&sample, 4, 1, f);
			fwrite(&sample, 4, 1, f);
		}
	}
	fclose(f);
}

/* Scale a 32-bit stereo WAV so its peak sits at -3 dBFS (the mics are quiet). */
static double wav_normalise(const char *path)
{
	FILE *f = fopen(path, "r+b");
	if (!f)
		return 0;
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	if (size <= 44) {
		fclose(f);
		return 0;
	}
	size_t n = (size_t)(size - 44) / 4;
	int32_t *s = malloc(n * 4);
	fseek(f, 44, SEEK_SET);
	n = fread(s, 4, n, f);
	/* Drop the DC offset first, then find the peak. */
	double mean = 0;
	for (size_t i = 0; i < n; i++)
		mean += s[i];
	mean = n ? mean / (double)n : 0;
	double peak = 1;
	for (size_t i = 0; i < n; i++)
		peak = fmax(peak, fabs(s[i] - mean));
	double gain = fmin(0.7 * 2147483647.0 / peak, 2000.0);
	for (size_t i = 0; i < n; i++)
		s[i] = (int32_t)fmax(-2147483647.0, fmin(2147483647.0, (s[i] - mean) * gain));
	fseek(f, 44, SEEK_SET);
	fwrite(s, 4, n, f);
	free(s);
	fclose(f);
	return 20 * log10(gain);
}

/* ---------- cards ---------- */

typedef struct card card_t;
struct card {
	const char *title;
	const char *symbol;
	void (*build)(card_t *c, lv_obj_t *body);
	void (*update)(card_t *c);
	uint32_t period; /* update period in ms while shown */
	const char **actions;
	void (*action)(card_t *c, int idx);
	void (*enter)(card_t *c); /* card shown */
	void (*leave)(card_t *c); /* card hidden */
	/* runtime */
	lv_obj_t *scr, *hdr_title, *hdr_clock, *hdr_batt, *footer;
	uint32_t last_update;
};

static int cur;            /* shown card */
static int act = -1;       /* selected action, -1 = browsing cards */
static bool fullscreen;    /* a full-screen test owns the input */
static bool paused;        /* another program owns the display */
static uint32_t confirm_until;

static void footer_refresh(card_t *c);

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, lv_color_t col, const char *text)
{
	lv_obj_t *l = lv_label_create(parent);
	lv_obj_set_style_text_font(l, font, 0);
	lv_obj_set_style_text_color(l, col, 0);
	lv_label_set_text(l, text);
	return l;
}

/* A label at (x, y) that wraps at width w. */
static lv_obj_t *text(lv_obj_t *parent, const lv_font_t *font, lv_color_t col, int x, int y, int w, const char *t)
{
	lv_obj_t *l = label(parent, font, col, t);
	lv_obj_set_pos(l, x, y);
	lv_obj_set_width(l, w);
	lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
	return l;
}

static lv_obj_t *box(lv_obj_t *parent, int x, int y, int w, int h)
{
	lv_obj_t *o = lv_obj_create(parent);
	lv_obj_remove_style_all(o);
	lv_obj_set_pos(o, x, y);
	lv_obj_set_size(o, w, h);
	lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
	return o;
}

static lv_obj_t *bar(lv_obj_t *parent, int x, int y, int w, int h, int min, int max, lv_color_t col)
{
	lv_obj_t *b = lv_bar_create(parent);
	lv_obj_set_pos(b, x, y);
	lv_obj_set_size(b, w, h);
	lv_bar_set_range(b, min, max);
	lv_obj_set_style_bg_color(b, C_PANEL, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_bg_color(b, col, LV_PART_INDICATOR);
	lv_obj_set_style_radius(b, h / 2, LV_PART_MAIN);
	lv_obj_set_style_radius(b, h / 2, LV_PART_INDICATOR);
	return b;
}

static lv_obj_t *chart(lv_obj_t *parent, int x, int y, int w, int h, int points)
{
	lv_obj_t *ch = lv_chart_create(parent);
	lv_obj_set_pos(ch, x, y);
	lv_obj_set_size(ch, w, h);
	lv_chart_set_type(ch, LV_CHART_TYPE_LINE);
	lv_chart_set_point_count(ch, (uint32_t)points);
	lv_chart_set_div_line_count(ch, 3, 0);
	lv_chart_set_update_mode(ch, LV_CHART_UPDATE_MODE_SHIFT);
	lv_obj_set_style_bg_color(ch, C_PANEL, 0);
	lv_obj_set_style_bg_opa(ch, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(ch, 0, 0);
	lv_obj_set_style_line_color(ch, lv_color_hex(0x333336), 0);
	lv_obj_set_style_pad_all(ch, 4, 0);
	lv_obj_set_style_size(ch, 0, 0, LV_PART_INDICATOR); /* no point markers */
	lv_obj_set_style_line_width(ch, 3, LV_PART_ITEMS);
	return ch;
}

/* ===== Home ===== */

static lv_obj_t *home_time, *home_date, *home_info;

static void home_build(card_t *c, lv_obj_t *body)
{
	(void)c;
	home_time = label(body, F_BIG, C_TEXT, "");
	lv_obj_align(home_time, LV_ALIGN_CENTER, 0, -70);
	lv_obj_set_style_transform_scale(home_time, 512, 0); /* 2x */
	lv_obj_set_style_transform_pivot_x(home_time, LV_PCT(50), 0);
	lv_obj_set_style_transform_pivot_y(home_time, LV_PCT(50), 0);
	home_date = label(body, F_BODY, C_DIM, "");
	lv_obj_align(home_date, LV_ALIGN_CENTER, 0, 20);
	home_info = label(body, F_BODY, C_ACCENT, "Linux + NixOS");
	lv_obj_align(home_info, LV_ALIGN_CENTER, 0, 70);
}

static void home_update(card_t *c)
{
	(void)c;
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	char b[64];
	strftime(b, sizeof b, "%H:%M", &tm);
	lv_label_set_text(home_time, b);
	strftime(b, sizeof b, "%a %d %b %Y", &tm);
	lv_label_set_text(home_date, b);
}

/* ===== System ===== */

static lv_obj_t *sys_info, *sys_cpu, *sys_mem, *sys_chart, *sys_temp_lbl;
static lv_chart_series_t *sys_ser_load, *sys_ser_temp;
static unsigned long long cpu_prev_total, cpu_prev_idle;

static int cpu_load(void)
{
	FILE *f = fopen("/proc/stat", "r");
	if (!f)
		return 0;
	unsigned long long u, n, s, i, w, irq, sirq, st;
	int k = fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &u, &n, &s, &i, &w, &irq, &sirq, &st);
	fclose(f);
	if (k != 8)
		return 0;
	unsigned long long total = u + n + s + i + w + irq + sirq + st, idle = i + w;
	unsigned long long dt = total - cpu_prev_total, di = idle - cpu_prev_idle;
	cpu_prev_total = total;
	cpu_prev_idle = idle;
	return dt ? (int)(100 * (dt - di) / dt) : 0;
}

static void sys_build(card_t *c, lv_obj_t *body)
{
	(void)c;
	struct utsname u;
	uname(&u);
	char b[128];
	snprintf(b, sizeof b, "Linux %s", u.release);
	sys_info = text(body, F_SMALL, C_DIM, 24, 0, 330, b);
	sys_cpu = text(body, F_BODY, C_TEXT, 24, 44, 340, "");
	sys_mem = text(body, F_BODY, C_TEXT, 24, 124, 340, "");
	sys_temp_lbl = text(body, F_BODY, C_ORANGE, 24, 164, 340, "");
	sys_chart = chart(body, 380, 4, 236, 150, 40);
	lv_chart_set_range(sys_chart, LV_CHART_AXIS_PRIMARY_Y, 0, 100);
	sys_ser_load = lv_chart_add_series(sys_chart, C_ACCENT, LV_CHART_AXIS_PRIMARY_Y);
	sys_ser_temp = lv_chart_add_series(sys_chart, C_ORANGE, LV_CHART_AXIS_PRIMARY_Y);
	text(body, F_SMALL, C_ACCENT, 380, 162, 120, "CPU %");
	text(body, F_SMALL, C_ORANGE, 500, 162, 120, "temp");
	cpu_load();
}

static void sys_update(card_t *c)
{
	(void)c;
	int load = cpu_load();
	long f0 = 0, f1 = 0, t = 0;
	read_long("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", &f0);
	read_long("/sys/devices/system/cpu/cpu1/cpufreq/scaling_cur_freq", &f1);
	read_long("/sys/class/thermal/thermal_zone0/temp", &t);
	char b[128];
	snprintf(b, sizeof b, "CPU %d %%\n%ld + %ld MHz", load, f0 / 1000, f1 / 1000);
	lv_label_set_text(sys_cpu, b);
	long total = 0, avail = 0;
	FILE *m = fopen("/proc/meminfo", "r");
	if (m) {
		char line[128];
		while (fgets(line, sizeof line, m)) {
			sscanf(line, "MemTotal: %ld", &total);
			sscanf(line, "MemAvailable: %ld", &avail);
		}
		fclose(m);
	}
	snprintf(b, sizeof b, "RAM %ld / %ld MB", (total - avail) / 1024, total / 1024);
	lv_label_set_text(sys_mem, b);
	snprintf(b, sizeof b, "%.1f °C", t / 1000.0);
	lv_label_set_text(sys_temp_lbl, b);
	lv_chart_set_next_value(sys_chart, sys_ser_load, load);
	lv_chart_set_next_value(sys_chart, sys_ser_temp, (int32_t)(t / 1000));
}

/* ===== Battery ===== */

#define BAT "/sys/class/power_supply/bq27520-0"
static lv_obj_t *bat_arc, *bat_pct, *bat_state, *bat_detail, *bat_chart;
static lv_chart_series_t *bat_ser;

/* Any external supply (USB/AC charger) that reports online. */
static bool usb_online(void)
{
	DIR *d = opendir("/sys/class/power_supply");
	if (!d)
		return false;
	struct dirent *e;
	bool on = false;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		char p[300], type[32];
		long v;
		snprintf(p, sizeof p, "/sys/class/power_supply/%s/type", e->d_name);
		if (!read_str(p, type, sizeof type) || !strcmp(type, "Battery"))
			continue;
		snprintf(p, sizeof p, "/sys/class/power_supply/%s/online", e->d_name);
		if (read_long(p, &v) && v)
			on = true;
	}
	closedir(d);
	return on;
}

static void bat_build(card_t *c, lv_obj_t *body)
{
	(void)c;
	bat_arc = lv_arc_create(body);
	lv_obj_set_size(bat_arc, 200, 200);
	lv_obj_set_pos(bat_arc, 20, 4);
	lv_arc_set_rotation(bat_arc, 135);
	lv_arc_set_bg_angles(bat_arc, 0, 270);
	lv_arc_set_range(bat_arc, 0, 100);
	lv_obj_remove_style(bat_arc, NULL, LV_PART_KNOB);
	lv_obj_remove_flag(bat_arc, LV_OBJ_FLAG_CLICKABLE);
	lv_obj_set_style_arc_width(bat_arc, 18, LV_PART_MAIN);
	lv_obj_set_style_arc_width(bat_arc, 18, LV_PART_INDICATOR);
	lv_obj_set_style_arc_color(bat_arc, C_PANEL, LV_PART_MAIN);
	bat_pct = label(bat_arc, F_BIG, C_TEXT, "--");
	lv_obj_center(bat_pct);
	bat_state = text(body, F_BODY, C_TEXT, 240, 4, 380, "");
	bat_detail = text(body, F_SMALL, C_DIM, 240, 48, 380, "");
	bat_chart = chart(body, 240, 172, 376, 50, 120);
	lv_chart_set_range(bat_chart, LV_CHART_AXIS_PRIMARY_Y, 0, 100);
	bat_ser = lv_chart_add_series(bat_chart, C_GREEN, LV_CHART_AXIS_PRIMARY_Y);
}

static long bat_capacity = -1;
static char bat_status[32] = "";

static void bat_sample(void)
{
	long v;
	if (read_long(BAT "/capacity", &v))
		bat_capacity = v;
	read_str(BAT "/status", bat_status, sizeof bat_status);
}

static void bat_update(card_t *c)
{
	(void)c;
	bat_sample();
	long uv = 0, ua = 0, temp = 0, now = 0, full = 0, tte = 0;
	read_long(BAT "/voltage_now", &uv);
	read_long(BAT "/current_now", &ua);
	read_long(BAT "/temp", &temp);
	read_long(BAT "/charge_now", &now);
	read_long(BAT "/charge_full", &full);
	bool usb = usb_online();
	bool charging = !strcmp(bat_status, "Charging");
	lv_color_t col = bat_capacity < 15 ? C_RED : charging ? C_GREEN : C_ACCENT;
	lv_arc_set_value(bat_arc, (int)(bat_capacity < 0 ? 0 : bat_capacity));
	lv_obj_set_style_arc_color(bat_arc, col, LV_PART_INDICATOR);
	char b[256];
	snprintf(b, sizeof b, "%ld%%", bat_capacity);
	lv_label_set_text(bat_pct, b);
	snprintf(b, sizeof b, "%s %s", charging ? LV_SYMBOL_CHARGE : LV_SYMBOL_BATTERY_FULL,
		 bat_status[0] ? bat_status : "Unknown");
	lv_label_set_text(bat_state, b);
	lv_obj_set_style_text_color(bat_state, col, 0);
	char extra[64] = "";
	if (!charging && read_long(BAT "/time_to_empty_now", &tte) && tte > 0)
		snprintf(extra, sizeof extra, "  ·  %ldh%02ld left", tte / 3600, tte / 60 % 60);
	snprintf(b, sizeof b, "%.2f V  ·  %+ld mA\n%ld / %ld mAh  ·  %.0f °C\nUSB %s%s", uv / 1e6, ua / 1000,
		 now / 1000, full / 1000, temp / 10.0, usb ? "in" : "out", extra);
	lv_label_set_text(bat_detail, b);
}

/* Battery history is sampled every 30 s whether or not the card is shown. */
static void bat_history(lv_timer_t *t)
{
	(void)t;
	bat_sample();
	if (bat_capacity >= 0)
		lv_chart_set_next_value(bat_chart, bat_ser, (int32_t)bat_capacity);
}

/* ===== Display ===== */

static lv_obj_t *disp_bl;
static lv_obj_t *test_scr;
static int pattern = -1;
static lv_timer_t *sweep_timer;
static long saved_brightness = 255;

static const char *display_actions[] = {"Test patterns", NULL};

static void disp_build(card_t *c, lv_obj_t *body)
{
	(void)c;
	/* A preview strip of the colour bars. */
	static const uint32_t cols[] = {0xffffff, 0xffff00, 0x00ffff, 0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0x000000};
	for (int i = 0; i < 8; i++) {
		lv_obj_t *o = box(body, 24 + i * 74, 4, 74, 70);
		lv_obj_set_style_bg_color(o, lv_color_hex(cols[i]), 0);
		lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
	}
	lv_obj_t *g = box(body, 24, 78, 592, 22);
	lv_obj_set_style_bg_color(g, lv_color_black(), 0);
	lv_obj_set_style_bg_grad_color(g, lv_color_white(), 0);
	lv_obj_set_style_bg_grad_dir(g, LV_GRAD_DIR_HOR, 0);
	lv_obj_set_style_bg_opa(g, LV_OPA_COVER, 0);
	text(body, F_SMALL, C_DIM, 24, 112, 592, "640 x 360 LCoS, RGB LEDs");
	disp_bl = text(body, F_BODY, C_TEXT, 24, 150, 592, "");
}

static void disp_update(card_t *c)
{
	(void)c;
	long v = 0;
	read_long(BL "/brightness", &v);
	char b[64];
	snprintf(b, sizeof b, "Brightness %ld / 255", v);
	lv_label_set_text(disp_bl, b);
}

#define NPATTERNS 9
static const char *pattern_names[NPATTERNS] = {"Colour bars", "Red", "Green", "Blue", "White",
						"Black", "Gradient", "Grid", "Brightness sweep"};

static void sweep_cb(lv_timer_t *t)
{
	static int step;
	(void)t;
	/* 255 -> 8 -> 255 over ~5 s */
	int phase = step++ % 100;
	int v = phase < 50 ? 255 - phase * 5 : 8 + (phase - 50) * 5;
	char b[16];
	snprintf(b, sizeof b, "%d", v < 8 ? 8 : v > 255 ? 255 : v);
	write_str(BL "/brightness", b);
}

static void pattern_show(int p)
{
	pattern = p;
	lv_obj_clean(test_scr);
	lv_obj_set_style_bg_color(test_scr, lv_color_black(), 0);
	static const uint32_t bars[] = {0xffffff, 0xffff00, 0x00ffff, 0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0x000000};
	static const uint32_t solid[] = {0, 0xff0000, 0x00ff00, 0x0000ff, 0xffffff, 0x000000};
	if (sweep_timer) {
		lv_timer_delete(sweep_timer);
		sweep_timer = NULL;
		char b[16];
		snprintf(b, sizeof b, "%ld", saved_brightness);
		write_str(BL "/brightness", b);
	}
	switch (p) {
	case 0:
		for (int i = 0; i < 8; i++) {
			lv_obj_t *o = box(test_scr, i * 80, 0, 80, H);
			lv_obj_set_style_bg_color(o, lv_color_hex(bars[i]), 0);
			lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
		}
		break;
	case 1:
	case 2:
	case 3:
	case 4:
	case 5:
		lv_obj_set_style_bg_color(test_scr, lv_color_hex(solid[p]), 0);
		break;
	case 6:
		for (int i = 0; i < 4; i++) {
			static const uint32_t gc[] = {0xffffff, 0xff0000, 0x00ff00, 0x0000ff};
			lv_obj_t *o = box(test_scr, 0, i * 90, W, 90);
			lv_obj_set_style_bg_color(o, lv_color_black(), 0);
			lv_obj_set_style_bg_grad_color(o, lv_color_hex(gc[i]), 0);
			lv_obj_set_style_bg_grad_dir(o, LV_GRAD_DIR_HOR, 0);
			lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
		}
		break;
	case 7:
		for (int x = 0; x <= W; x += 40) {
			lv_obj_t *o = box(test_scr, x == W ? W - 1 : x, 0, 1, H);
			lv_obj_set_style_bg_color(o, lv_color_white(), 0);
			lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
		}
		for (int y = 0; y <= H; y += 40) {
			lv_obj_t *o = box(test_scr, 0, y == H ? H - 1 : y, W, 1);
			lv_obj_set_style_bg_color(o, lv_color_white(), 0);
			lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
		}
		break;
	case 8:
		lv_obj_set_style_bg_color(test_scr, lv_color_white(), 0);
		read_long(BL "/brightness", &saved_brightness);
		sweep_timer = lv_timer_create(sweep_cb, 50, NULL);
		break;
	}
	lv_obj_t *l = label(test_scr, F_SMALL, p == 4 || p == 8 ? lv_color_black() : C_DIM, "");
	lv_label_set_text_fmt(l, "%s  %d/%d", pattern_names[p], p + 1, NPATTERNS);
	lv_obj_set_style_bg_color(l, p == 4 || p == 8 ? lv_color_white() : lv_color_black(), 0);
	lv_obj_set_style_bg_opa(l, LV_OPA_70, 0);
	lv_obj_align(l, LV_ALIGN_BOTTOM_MID, 0, -6);
	/* The hint fades out so the pattern is clean. */
	lv_obj_fade_out(l, 600, 2500);
}

static void fullscreen_enter(void)
{
	fullscreen = true;
	touch_file(HOLD, true); /* no idle blanking during a test */
	lv_screen_load(test_scr);
}

static void fullscreen_leave(void);

static void disp_action(card_t *c, int idx)
{
	(void)c;
	(void)idx;
	fullscreen_enter();
	pattern_show(0);
}

/* ===== Touchpad ===== */

#define TP_MAXX 1366
#define TP_MAXY 187
#define TRAIL 48
static lv_obj_t *tp_area, *tp_fingers[3], *tp_trail[TRAIL], *tp_info, *tp_gesture;
static int tp_trail_i;
static const char *touch_actions[] = {"Draw on the touchpad", NULL};
static bool tp_drawing;

static void tp_build(card_t *c, lv_obj_t *body)
{
	(void)c;
	/* The touchpad drawn to scale, 1366 x 187 -> 592 x 81. */
	tp_area = box(body, 24, 34, 592, 81);
	lv_obj_set_style_bg_color(tp_area, C_PANEL, 0);
	lv_obj_set_style_bg_opa(tp_area, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(tp_area, 12, 0);
	lv_obj_set_style_border_color(tp_area, lv_color_hex(0x3a3a3c), 0);
	lv_obj_set_style_border_width(tp_area, 2, 0);
	lv_obj_set_style_clip_corner(tp_area, true, 0);
	for (int i = 0; i < TRAIL; i++) {
		tp_trail[i] = box(tp_area, 0, 0, 8, 8);
		lv_obj_set_style_radius(tp_trail[i], 4, 0);
		lv_obj_set_style_bg_color(tp_trail[i], C_ACCENT, 0);
		lv_obj_set_style_bg_opa(tp_trail[i], LV_OPA_COVER, 0);
		lv_obj_add_flag(tp_trail[i], LV_OBJ_FLAG_HIDDEN);
	}
	static const uint32_t fc[] = {0xffffff, 0x4cd964, 0xff9f0a};
	for (int i = 0; i < 3; i++) {
		tp_fingers[i] = box(tp_area, 0, 0, 26, 26);
		lv_obj_set_style_radius(tp_fingers[i], 13, 0);
		lv_obj_set_style_bg_color(tp_fingers[i], lv_color_hex(fc[i]), 0);
		lv_obj_set_style_bg_opa(tp_fingers[i], LV_OPA_COVER, 0);
		lv_obj_add_flag(tp_fingers[i], LV_OBJ_FLAG_HIDDEN);
	}
	text(body, F_SMALL, C_DIM, 24, 0, 200, "back");
	lv_obj_t *f = text(body, F_SMALL, C_DIM, 416, 0, 200, "front");
	lv_obj_set_style_text_align(f, LV_TEXT_ALIGN_RIGHT, 0);
	tp_gesture = text(body, F_BODY, C_ACCENT, 24, 130, 592, "");
	tp_info = text(body, F_SMALL, C_DIM, 24, 176, 592, "Up to 3 fingers");
}

static void tp_show_touch(int slot, int x, int y, bool down)
{
	if (slot < 0 || slot > 2 || !tp_area)
		return;
	if (!down) {
		lv_obj_add_flag(tp_fingers[slot], LV_OBJ_FLAG_HIDDEN);
		return;
	}
	int px = x * 592 / TP_MAXX, py = y * 81 / TP_MAXY;
	lv_obj_remove_flag(tp_fingers[slot], LV_OBJ_FLAG_HIDDEN);
	lv_obj_set_pos(tp_fingers[slot], px - 13, py - 13);
	if (tp_drawing) {
		lv_obj_t *d = tp_trail[tp_trail_i++ % TRAIL];
		lv_obj_remove_flag(d, LV_OBJ_FLAG_HIDDEN);
		lv_obj_set_pos(d, px - 4, py - 4);
		lv_obj_set_style_opa(d, LV_OPA_COVER, 0);
		lv_obj_fade_out(d, 1500, 300);
	}
}

static void tp_action(card_t *c, int idx)
{
	(void)c;
	(void)idx;
	tp_drawing = true;
	fullscreen = true; /* swipes draw instead of navigating */
	touch_file(HOLD, true);
	lv_label_set_text(tp_gesture, "Draw!  Camera button stops");
}

static void tp_leave(card_t *c)
{
	(void)c;
	tp_drawing = false;
}

/* ===== Motion (IMU) ===== */

static char imu_dev[128];
/* The MPU-9150's mounting in the Glass (stock board file): device x = chip y,
 * device y (up) = chip z, device z (forward) = chip x. Used when the kernel's
 * device tree gives no mount-matrix (it then reports the identity). */
static double imu_m[9] = {0, 1, 0, 0, 0, 1, 1, 0, 0};
static lv_obj_t *imu_sky, *imu_ground_line, *imu_vals, *imu_compass, *imu_needle;
static lv_point_precise_t imu_pts[2], needle_pts[2];
static double heading_smooth = -1;
static bool imu_fallback = true;    /* kernel gave no mount-matrix: imu_m is ours */
static double magn_m[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
/* Hard-iron offset in raw magnetometer counts. It is learnt continuously:
 * readings spread over many head orientations are fitted with a sphere whose
 * centre is the offset (what phones do). Kept in /var/lib across restarts. */
#define MAGN_CAL "/var/lib/glass-showcase/magn-cal"
#define MAGN_N 200
static double magn_off[3];
static bool magn_have_off;
static double magn_buf[MAGN_N][3];
static int magn_n, magn_next;
static uint32_t magn_last_fit, magn_last_save;
static const char *motion_actions[] = {"Recalibrate compass", NULL};

/* Least-squares sphere through the buffered readings: |m - c|^2 = r^2 is
 * linear in (c, r^2 - |c|^2). Returns false unless the readings span enough
 * directions for the centre to be meaningful. */
static bool magn_fit(double *c)
{
	if (magn_n < 40)
		return false;
	double lo[3] = {1e9, 1e9, 1e9}, hi[3] = {-1e9, -1e9, -1e9};
	double ata[4][5] = {{0}};
	for (int k = 0; k < magn_n; k++) {
		double *m = magn_buf[k];
		double row[4] = {2 * m[0], 2 * m[1], 2 * m[2], 1};
		double y = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
		for (int i = 0; i < 4; i++) {
			for (int j = 0; j < 4; j++)
				ata[i][j] += row[i] * row[j];
			ata[i][4] += row[i] * y;
		}
		for (int i = 0; i < 3; i++) {
			lo[i] = fmin(lo[i], m[i]);
			hi[i] = fmax(hi[i], m[i]);
		}
	}
	/* Need a real spread on at least two axes (the field is ~130 counts). */
	int spread = 0;
	for (int i = 0; i < 3; i++)
		spread += hi[i] - lo[i] > 80;
	if (spread < 2)
		return false;
	for (int i = 0; i < 4; i++) { /* Gauss-Jordan on the 4x4 normal equations */
		int piv = i;
		for (int r = i + 1; r < 4; r++)
			if (fabs(ata[r][i]) > fabs(ata[piv][i]))
				piv = r;
		if (fabs(ata[piv][i]) < 1e-9)
			return false;
		for (int j = 0; j < 5; j++) {
			double t = ata[i][j];
			ata[i][j] = ata[piv][j];
			ata[piv][j] = t;
		}
		for (int r = 0; r < 4; r++)
			if (r != i) {
				double f = ata[r][i] / ata[i][i];
				for (int j = i; j < 5; j++)
					ata[r][j] -= f * ata[i][j];
			}
	}
	for (int i = 0; i < 3; i++)
		c[i] = ata[i][4] / ata[i][i];
	return true;
}

static void magn_learn(const double *raw)
{
	/* Only keep readings that differ from the last kept one, so holding still
	 * does not crowd out the other orientations. */
	if (magn_n) {
		double *last = magn_buf[(magn_next + MAGN_N - 1) % MAGN_N], d = 0;
		for (int i = 0; i < 3; i++)
			d += (raw[i] - last[i]) * (raw[i] - last[i]);
		if (d < 12 * 12)
			return;
	}
	memcpy(magn_buf[magn_next], raw, sizeof magn_buf[0]);
	magn_next = (magn_next + 1) % MAGN_N;
	if (magn_n < MAGN_N)
		magn_n++;
	if (now_ms() - magn_last_fit < 1000)
		return;
	magn_last_fit = now_ms();
	double c[3];
	if (!magn_fit(c))
		return;
	memcpy(magn_off, c, sizeof c);
	magn_have_off = true;
	if (now_ms() - magn_last_save > 30000) {
		magn_last_save = now_ms();
		mkdir("/var/lib/glass-showcase", 0755);
		FILE *f = fopen(MAGN_CAL, "w");
		if (f) {
			fprintf(f, "%f %f %f\n", magn_off[0], magn_off[1], magn_off[2]);
			fclose(f);
		}
	}
}

static void mat_mul_vec(const double *m, const double *v, double *out)
{
	for (int i = 0; i < 3; i++)
		out[i] = m[i * 3] * v[0] + m[i * 3 + 1] * v[1] + m[i * 3 + 2] * v[2];
}

static bool read_matrix(const char *path, double *m)
{
	char b[200];
	return read_str(path, b, sizeof b) && sscanf(b, "%lf, %lf, %lf; %lf, %lf, %lf; %lf, %lf, %lf", &m[0], &m[1],
						      &m[2], &m[3], &m[4], &m[5], &m[6], &m[7], &m[8]) == 9;
}

static void imu_build(card_t *c, lv_obj_t *body)
{
	(void)c;
	iio_find("mpu9150", imu_dev, sizeof imu_dev);
	if (imu_dev[0]) {
		char p[200], b[200];
		snprintf(p, sizeof p, "%s/in_accel_mount_matrix", imu_dev);
		double m[9];
		(void)b;
		if (read_matrix(p, m) && !(m[0] == 1 && m[4] == 1 && m[8] == 1)) {
			memcpy(imu_m, m, sizeof m);
			imu_fallback = false;
		}
		/* The magnetometer's matrix maps its axes to the device frame; with
		 * no device mount-matrix it only maps them to the chip's, so the
		 * Glass orientation goes on top. */
		snprintf(p, sizeof p, "%s/in_magn_mount_matrix", imu_dev);
		if (read_matrix(p, m)) {
			if (imu_fallback) {
				double r[9];
				for (int i = 0; i < 3; i++)
					for (int j = 0; j < 3; j++)
						r[i * 3 + j] = imu_m[i * 3] * m[j] + imu_m[i * 3 + 1] * m[3 + j] +
							       imu_m[i * 3 + 2] * m[6 + j];
				memcpy(magn_m, r, sizeof r);
			} else {
				memcpy(magn_m, m, sizeof m);
			}
		}
		FILE *f = fopen(MAGN_CAL, "r");
		if (f) {
			magn_have_off = fscanf(f, "%lf %lf %lf", &magn_off[0], &magn_off[1], &magn_off[2]) == 3;
			fclose(f);
		}
	}
	/* Artificial horizon in a rounded window. */
	imu_sky = box(body, 24, 0, 290, 226);
	lv_obj_set_style_bg_color(imu_sky, lv_color_hex(0x0a2a4a), 0);
	lv_obj_set_style_bg_opa(imu_sky, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(imu_sky, 16, 0);
	lv_obj_set_style_clip_corner(imu_sky, true, 0);
	imu_ground_line = lv_line_create(imu_sky);
	lv_obj_set_style_line_width(imu_ground_line, 200, 0); /* a thick line is the ground */
	lv_obj_set_style_line_color(imu_ground_line, lv_color_hex(0x5a3a1a), 0);
	lv_obj_t *mark = box(imu_sky, 105, 111, 80, 4);
	lv_obj_set_style_bg_color(mark, C_ORANGE, 0);
	lv_obj_set_style_bg_opa(mark, LV_OPA_COVER, 0);
	/* Compass */
	imu_compass = box(body, 500, 0, 116, 116);
	lv_obj_set_style_radius(imu_compass, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_border_color(imu_compass, lv_color_hex(0x3a3a3c), 0);
	lv_obj_set_style_border_width(imu_compass, 3, 0);
	lv_obj_t *n = label(imu_compass, F_SMALL, C_RED, "N");
	lv_obj_align(n, LV_ALIGN_TOP_MID, 0, 4);
	imu_needle = lv_line_create(imu_compass);
	lv_obj_set_style_line_width(imu_needle, 5, 0);
	lv_obj_set_style_line_color(imu_needle, C_ACCENT, 0);
	lv_obj_set_style_line_rounded(imu_needle, true, 0);
	imu_vals = text(body, F_SMALL, C_TEXT, 330, 0, 170, imu_dev[0] ? "" : "No IMU");
}

static void imu_update(card_t *c)
{
	(void)c;
	if (!imu_dev[0])
		return;
	double r[3], a[3], g[3], m[3], as = 0, gs = 0, ms[3] = {1, 1, 1};
	static const char *ax[] = {"x", "y", "z"};
	char attr[64];
	iio_read(imu_dev, "in_accel_scale", &as);
	iio_read(imu_dev, "in_anglvel_scale", &gs);
	for (int i = 0; i < 3; i++) {
		snprintf(attr, sizeof attr, "in_accel_%s_raw", ax[i]);
		r[i] = 0;
		iio_read(imu_dev, attr, &r[i]);
		r[i] *= as;
	}
	for (int i = 0; i < 3; i++)
		a[i] = imu_m[i * 3] * r[0] + imu_m[i * 3 + 1] * r[1] + imu_m[i * 3 + 2] * r[2];
	for (int i = 0; i < 3; i++) {
		snprintf(attr, sizeof attr, "in_anglvel_%s_raw", ax[i]);
		r[i] = 0;
		iio_read(imu_dev, attr, &r[i]);
		r[i] *= gs * 180 / M_PI;
	}
	for (int i = 0; i < 3; i++)
		g[i] = imu_m[i * 3] * r[0] + imu_m[i * 3 + 1] * r[1] + imu_m[i * 3 + 2] * r[2];
	double mr[3];
	for (int i = 0; i < 3; i++) {
		snprintf(attr, sizeof attr, "in_magn_%s_raw", ax[i]);
		mr[i] = 0;
		iio_read(imu_dev, attr, &mr[i]);
	}
	magn_learn(mr);
	/* The field comes out of the driver pointing the opposite way to what
	 * its mount matrix implies: with it negated, the tilt-compensated heading
	 * stays put while looking up, down and tilting (measured on a worn Glass
	 * facing south, west and north). */
	for (int i = 0; i < 3; i++)
		mr[i] = -(mr[i] - magn_off[i]);
	mat_mul_vec(magn_m, mr, m);
	(void)ms;
	/* Roll and pitch from gravity: the horizon tilts against the head. */
	double roll = atan2(a[0], a[1]);
	double pitch = atan2(a[2], sqrt(a[0] * a[0] + a[1] * a[1]));
	/* Looking down raises the horizon (more ground), as in a cockpit. */
	double cx = 145, cy = 113 - pitch * 180 / M_PI * 3;
	/* The horizon turns against the head: tilt right, it rotates left. */
	double rr = -roll;
	double dx = cos(rr) * 400, dy = -sin(rr) * 400;
	/* Ground: a line 200 px wide, offset 100 px below the horizon. */
	double ox = sin(rr) * 100, oy = cos(rr) * 100;
	imu_pts[0] = (lv_point_precise_t){(lv_value_precise_t)(cx - dx + ox), (lv_value_precise_t)(cy - dy + oy)};
	imu_pts[1] = (lv_point_precise_t){(lv_value_precise_t)(cx + dx + ox), (lv_value_precise_t)(cy + dy + oy)};
	lv_line_set_points(imu_ground_line, imu_pts, 2);
	/* Tilt-compensated heading of the forward axis (device z): east =
	 * field x up and north = up x east span the horizontal plane. */
	double up[3] = {a[0], a[1], a[2]};
	double e[3] = {m[1] * up[2] - m[2] * up[1], m[2] * up[0] - m[0] * up[2], m[0] * up[1] - m[1] * up[0]};
	double nn[3] = {up[1] * e[2] - up[2] * e[1], up[2] * e[0] - up[0] * e[2], up[0] * e[1] - up[1] * e[0]};
	double heading = atan2(e[2] / (sqrt(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]) + 1e-9),
			       nn[2] / (sqrt(nn[0] * nn[0] + nn[1] * nn[1] + nn[2] * nn[2]) + 1e-9)) *
			 180 / M_PI;
	if (heading < 0)
		heading += 360;
	if (heading_smooth < 0)
		heading_smooth = heading;
	double d = fmod(heading - heading_smooth + 540, 360) - 180;
	heading_smooth = fmod(heading_smooth + d * 0.2 + 360, 360);
	double hr = heading_smooth * M_PI / 180;
	needle_pts[0] = (lv_point_precise_t){55, 55};
	needle_pts[1] = (lv_point_precise_t){(lv_value_precise_t)(55 + sin(hr) * 42),
					     (lv_value_precise_t)(55 - cos(hr) * 42)};
	lv_line_set_points(imu_needle, needle_pts, 2);
	char b[256];
	if (!magn_have_off) {
		lv_label_set_text_fmt(imu_vals, "Roll %+.0f\nPitch %+.0f\nLook around\nto calibrate\nthe compass", roll * 180 / M_PI,
				      pitch * 180 / M_PI);
		return;
	}
	static const char *dirs[] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
	snprintf(b, sizeof b, "Roll %+.0f°\nPitch %+.0f°\n%s %.0f°\n%.2f g", roll * 180 / M_PI, pitch * 180 / M_PI,
		 dirs[(int)((heading_smooth + 22.5) / 45) % 8], heading_smooth,
		 sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]) / 9.80665);
	lv_label_set_text(imu_vals, b);
}

static void imu_action(card_t *c, int idx)
{
	(void)c;
	(void)idx;
	magn_n = magn_next = 0;
	magn_have_off = false;
	heading_smooth = -1;
	unlink(MAGN_CAL);
}

/* ===== Winks, detected in software from the eye sensor ===== */

/* The glasshub MCU has its own wink detector, but it never fires without the
 * stock per-user calibration, so winks are found here from the raw IR
 * reflection off the eye (what stock Glass mostly did, in libglassgaze).
 * Measured on a worn Glass at 50 Hz: a blink lifts the reading 20-45 counts
 * above its baseline, a deliberate wink of the eye behind the display 80-170
 * counts for 0.3-0.8 s (blinks reached 70-78 in use, winks 118-180). */
#define WINK_START 30   /* counts above baseline that open an event */
#define WINK_PEAK 95    /* an event that peaks this high is a wink */
static double wink_base = -1;
static bool wink_in;
static int wink_peak;
static uint32_t wink_t0;

static void on_wink(void);

static void wink_poll(void)
{
	long v;
	if (!read_long(HUB "/proximity", &v))
		return;
	if (wink_base < 0)
		wink_base = (double)v;
	double d = (double)v - wink_base;
	if (!wink_in) {
		if (d > WINK_START) {
			wink_in = true;
			wink_peak = (int)d;
			wink_t0 = now_ms();
		} else {
			wink_base += d * 0.03; /* follow slow drift (fit, light) */
		}
		return;
	}
	if (d > wink_peak)
		wink_peak = (int)d;
	uint32_t dur = now_ms() - wink_t0;
	if (d < WINK_START / 2 || dur > 2000) {
		wink_in = false;
		if (wink_peak >= WINK_PEAK && dur >= 150 && dur <= 1200)
			on_wink();
	}
}

/* ===== Sensors: on-head, light, proximity ===== */

static char als_dev[128];
static lv_obj_t *sen_worn, *sen_lux_bar, *sen_lux, *sen_prox_bar, *sen_prox, *sen_hub;
static int winks;

static void sen_build(card_t *c, lv_obj_t *body)
{
	(void)c;
	iio_find("ltr506", als_dev, sizeof als_dev);
	sen_worn = text(body, F_TITLE, C_GREEN, 24, 0, 592, "");
	sen_hub = text(body, F_SMALL, C_DIM, 24, 48, 592, "");
	text(body, F_BODY, C_TEXT, 24, 104, 170, "Light");
	sen_lux_bar = bar(body, 190, 108, 300, 26, 0, 160, lv_color_hex(0xffd60a));
	sen_lux = text(body, F_SMALL, C_DIM, 506, 106, 110, "");
	text(body, F_BODY, C_TEXT, 24, 160, 170, "Near");
	sen_prox_bar = bar(body, 190, 164, 300, 26, 0, 2047, C_ACCENT);
	sen_prox = text(body, F_SMALL, C_DIM, 506, 162, 110, "");
}

static void sen_update(card_t *c)
{
	(void)c;
	long worn = -1, hubprox = -1;
	read_long(HUB "/worn", &worn);
	read_long(HUB "/proximity", &hubprox);
	lv_label_set_text(sen_worn, worn == 1 ? LV_SYMBOL_EYE_OPEN "  On your head" : worn == 0 ? LV_SYMBOL_EYE_CLOSE "  Not worn" : "No head sensor");
	lv_obj_set_style_text_color(sen_worn, worn == 1 ? C_GREEN : C_ORANGE, 0);
	char b[128];
	snprintf(b, sizeof b, "Eye sensor %ld  ·  winks %d", hubprox, winks);
	lv_label_set_text(sen_hub, b);
	double lux = 0, prox = 0;
	if (als_dev[0]) {
		iio_read(als_dev, "in_illuminance_raw", &lux);
		iio_read(als_dev, "in_proximity_raw", &prox);
	}
	/* log scale: 1..65535 -> 0..160 */
	lv_bar_set_value(sen_lux_bar, lux > 0 ? (int)(log2(lux + 1) * 10) : 0, LV_ANIM_ON);
	snprintf(b, sizeof b, "%.0f", lux);
	lv_label_set_text(sen_lux, b);
	lv_bar_set_value(sen_prox_bar, (int)prox, LV_ANIM_ON);
	snprintf(b, sizeof b, "%.0f", prox);
	lv_label_set_text(sen_prox, b);
}

static void sen_enter(card_t *c)
{
	(void)c;
}

static void sen_leave(card_t *c)
{
	(void)c;
}

/* ===== Audio ===== */

static const char *audio_actions[] = {"Chime", "Test tone", "Mic level", "Record + play", NULL};
static lv_obj_t *au_status, *au_meter, *au_db, *au_peak;
static job_t *au_job;
static double mic_db = -90, mic_peak = -90;
static uint32_t mic_last;

static void au_build(card_t *c, lv_obj_t *body)
{
	(void)c;
	text(body, F_BODY, C_TEXT, 24, 0, 592, "Bone-conduction speaker");
	text(body, F_SMALL, C_DIM, 24, 38, 592, "and two microphones, 96 kHz");
	au_meter = bar(body, 24, 92, 470, 30, -70, 0, C_GREEN);
	lv_bar_set_value(au_meter, -70, LV_ANIM_OFF);
	au_peak = box(au_meter, 0, 0, 4, 30);
	lv_obj_set_style_bg_color(au_peak, C_ORANGE, 0);
	lv_obj_set_style_bg_opa(au_peak, LV_OPA_COVER, 0);
	au_db = text(body, F_SMALL, C_DIM, 506, 94, 110, "");
	au_status = text(body, F_BODY, C_ACCENT, 24, 146, 592, "");
}

static void mic_stream(const uint8_t *data, size_t n)
{
	const int32_t *s = (const int32_t *)data;
	size_t k = n / 4;
	if (!k)
		return;
	double mean = 0, sum = 0, peak = 0;
	for (size_t i = 0; i < k; i++)
		mean += s[i];
	mean /= (double)k;
	for (size_t i = 0; i < k; i++) {
		double v = (s[i] - mean) / 2147483648.0;
		sum += v * v;
		peak = fmax(peak, fabs(v));
	}
	double db = 10 * log10(sum / (double)k + 1e-12);
	mic_db = mic_db * 0.6 + db * 0.4;
	double pk = 20 * log10(peak + 1e-9);
	if (pk > mic_peak || now_ms() - mic_last > 1500) {
		mic_peak = pk;
		mic_last = now_ms();
	}
}

static void au_stop(void)
{
	if (au_job) {
		job_kill(au_job);
		au_job = NULL;
	}
	lv_bar_set_value(au_meter, -70, LV_ANIM_OFF);
	lv_label_set_text(au_db, "");
}

static void au_done(int st, const char *out, void *ctx)
{
	(void)out;
	(void)ctx;
	au_job = NULL;
	lv_label_set_text(au_status, st == 0 ? "Done." : "Audio failed");
	touch_file(HOLD, false);
}

static void au_played_back(int st, const char *out, void *ctx)
{
	au_done(st, out, ctx);
}

static void au_recorded(int st, const char *out, void *ctx)
{
	(void)out;
	(void)ctx;
	au_job = NULL;
	if (st) {
		lv_label_set_text(au_status, "Recording failed.");
		touch_file(HOLD, false);
		return;
	}
	double gain = wav_normalise(RUN_DIR "/rec.wav");
	lv_label_set_text_fmt(au_status, LV_SYMBOL_PLAY "  Playback +%.0f dB", gain);
	au_job = job_start("aplay -q -D hw:0,0 " RUN_DIR "/rec.wav", au_played_back, NULL);
}

static void au_action(card_t *c, int idx)
{
	(void)c;
	au_stop();
	mkdir(RUN_DIR, 0755);
	touch_file(HOLD, true);
	switch (idx) {
	case 0: {
		static const float chime[][2] = {{784, 180}, {988, 180}, {1175, 180}, {1568, 700}};
		wav_notes(RUN_DIR "/chime.wav", chime, 4);
		lv_label_set_text(au_status, LV_SYMBOL_PLAY "  Chime ...");
		au_job = job_start("aplay -q -D hw:0,0 " RUN_DIR "/chime.wav", au_done, NULL);
		break;
	}
	case 1: {
		static const float tone[][2] = {{440, 1500}};
		wav_notes(RUN_DIR "/tone.wav", tone, 1);
		lv_label_set_text(au_status, LV_SYMBOL_PLAY "  440 Hz ...");
		au_job = job_start("aplay -q -D hw:0,0 " RUN_DIR "/tone.wav", au_done, NULL);
		break;
	}
	case 2:
		lv_label_set_text(au_status, LV_SYMBOL_VOLUME_MAX "  Listening...");
		au_job = job_start("exec arecord -q -D hw:0,1 -f S32_LE -r 96000 -c 2 -t raw", au_done, NULL);
		if (au_job) {
			au_job->stream = true;
			au_job->stream_fn = mic_stream;
			mic_db = mic_peak = -90;
		}
		break;
	case 3:
		lv_label_set_text(au_status, LV_SYMBOL_STOP "  Recording, speak!");
		au_job = job_start("exec arecord -q -D hw:0,1 -f S32_LE -r 96000 -c 2 -d 3 " RUN_DIR "/rec.wav",
				   au_recorded, NULL);
		break;
	}
	if (!au_job)
		lv_label_set_text(au_status, "Could not start audio.");
}

static void au_update(card_t *c)
{
	(void)c;
	if (!au_job || !au_job->stream)
		return;
	int v = (int)fmax(-70, fmin(0, mic_db));
	lv_bar_set_value(au_meter, v, LV_ANIM_OFF);
	int px = (int)((fmax(-70, fmin(0, mic_peak)) + 70) * 466 / 70);
	lv_obj_set_x(au_peak, px);
	lv_label_set_text_fmt(au_db, "%.0f dB", mic_db);
}

static void au_leave(card_t *c)
{
	(void)c;
	au_stop();
	touch_file(HOLD, false);
}

/* ===== Buttons ===== */

static lv_obj_t *btn_ind[3], *btn_cnt[3];
static int btn_count[3];
static job_t *inhibit_job;

static void btn_build(card_t *c, lv_obj_t *body)
{
	(void)c;
	static const char *names[] = {LV_SYMBOL_IMAGE "\nCamera", LV_SYMBOL_POWER "\nPower", LV_SYMBOL_EYE_OPEN "\nWink"};
	for (int i = 0; i < 3; i++) {
		btn_ind[i] = box(body, 24 + i * 200, 4, 190, 170);
		lv_obj_set_style_radius(btn_ind[i], 16, 0);
		lv_obj_set_style_bg_color(btn_ind[i], C_PANEL, 0);
		lv_obj_set_style_bg_opa(btn_ind[i], LV_OPA_COVER, 0);
		lv_obj_t *l = label(btn_ind[i], F_TITLE, C_TEXT, names[i]);
		lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
		lv_obj_align(l, LV_ALIGN_CENTER, 0, -14);
		btn_cnt[i] = label(btn_ind[i], F_SMALL, C_DIM, "0");
		lv_obj_align(btn_cnt[i], LV_ALIGN_BOTTOM_MID, 0, -10);
	}
	text(body, F_SMALL, C_DIM, 24, 190, 592, "Power won't shut down here");
}

static void btn_flash(int i)
{
	btn_count[i]++;
	if (!btn_ind[i])
		return;
	lv_label_set_text_fmt(btn_cnt[i], "%d", btn_count[i]);
	lv_obj_set_style_bg_color(btn_ind[i], C_ACCENT, 0);
}

static void btn_update(card_t *c)
{
	(void)c;
	/* Fade lit buttons back. */
	for (int i = 0; i < 3; i++)
		lv_obj_set_style_bg_color(btn_ind[i], C_PANEL, 0);
}

static void btn_enter(card_t *c)
{
	(void)c;
	/* Hold logind's power-key handling while this card is shown. */
	if (!inhibit_job)
		inhibit_job = job_start("exec systemd-inhibit --what=handle-power-key --who=glass-showcase "
					"--why='Buttons card' --mode=block sleep infinity",
					NULL, NULL);
}

static void btn_leave(card_t *c)
{
	(void)c;
	job_kill(inhibit_job);
	inhibit_job = NULL;
}

/* ===== Wi-Fi ===== */

static const char *wifi_actions[] = {"Scan", "Show addresses", NULL};
static lv_obj_t *wifi_link, *wifi_ip, *wifi_scan;
static job_t *wifi_job, *wifi_scan_job;
static int wifi_signal = -100;

static void wifi_build(card_t *c, lv_obj_t *body)
{
	(void)c;
	wifi_link = text(body, F_BODY, C_TEXT, 24, 0, 592, "");
	wifi_ip = text(body, F_SMALL, C_DIM, 24, 76, 592, "");
	wifi_scan = text(body, F_SMALL, C_TEXT, 24, 76, 592, "");
	lv_obj_add_flag(wifi_scan, LV_OBJ_FLAG_HIDDEN);
}

static void ip_text(char *b, size_t len)
{
	struct ifaddrs *ifa, *i;
	b[0] = 0;
	if (getifaddrs(&ifa))
		return;
	for (i = ifa; i; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !strcmp(i->ifa_name, "lo"))
			continue;
		char a[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, a, sizeof a);
		size_t l = strlen(b);
		snprintf(b + l, len - l, "%s%s %s", l ? "\n" : "", i->ifa_name, a);
	}
	freeifaddrs(ifa);
}

static void wifi_link_done(int st, const char *out, void *ctx)
{
	(void)st;
	(void)ctx;
	wifi_job = NULL;
	char ssid[64] = "", rate[32] = "";
	int sig = 0;
	const char *p;
	if ((p = strstr(out, "SSID: ")))
		sscanf(p + 6, "%63[^\n]", ssid);
	if ((p = strstr(out, "signal: ")))
		sscanf(p + 8, "%d", &sig);
	if ((p = strstr(out, "tx bitrate: ")))
		sscanf(p + 12, "%31s", rate);
	char b[256];
	if (ssid[0]) {
		wifi_signal = sig;
		snprintf(b, sizeof b, LV_SYMBOL_WIFI "  %s\n%d dBm%s%s%s", ssid, sig, rate[0] ? "  ·  " : "", rate,
			 rate[0] ? " Mbit/s" : "");
	} else {
		snprintf(b, sizeof b, LV_SYMBOL_WIFI "  Not connected");
	}
	lv_label_set_text(wifi_link, b);
	char ip[256];
	ip_text(ip, sizeof ip);
	lv_label_set_text(wifi_ip, ip[0] ? ip : "no IP address");
}

static void wifi_update(card_t *c)
{
	(void)c;
	if (!wifi_job)
		wifi_job = job_start("iw dev wlan0 link", wifi_link_done, NULL);
}

static void wifi_scan_done(int st, const char *out, void *ctx)
{
	(void)ctx;
	wifi_scan_job = NULL;
	touch_file(HOLD, false);
	if (st) {
		lv_label_set_text(wifi_scan, "Scan failed.");
		return;
	}
	/* "signal: -50.00 dBm" precedes "SSID: name" in each BSS block. */
	struct {
		char ssid[33];
		double sig;
	} n[32];
	int k = 0;
	double sig = -100;
	for (const char *p = out; *p && k < 32;) {
		const char *e = strchr(p, '\n');
		size_t len = e ? (size_t)(e - p) : strlen(p);
		char line[256];
		snprintf(line, sizeof line, "%.*s", (int)(len < 255 ? len : 255), p);
		char *t = line + strspn(line, " \t");
		if (!strncmp(t, "signal: ", 8))
			sig = atof(t + 8);
		else if (!strncmp(t, "SSID: ", 6) && t[6]) {
			bool dup = false;
			for (int i = 0; i < k; i++)
				if (!strcmp(n[i].ssid, t + 6)) {
					dup = true;
					n[i].sig = fmax(n[i].sig, sig);
				}
			if (!dup) {
				snprintf(n[k].ssid, sizeof n[k].ssid, "%s", t + 6);
				n[k++].sig = sig;
			}
		}
		p += len + (e ? 1 : 0);
	}
	for (int i = 0; i < k; i++)
		for (int j = i + 1; j < k; j++)
			if (n[j].sig > n[i].sig) {
				typeof(n[0]) tmp = n[i];
				n[i] = n[j];
				n[j] = tmp;
			}
	char b[512];
	int l = snprintf(b, sizeof b, "%d networks found\n", k);
	for (int i = 0; i < k && i < 3; i++)
		l += snprintf(b + l, sizeof b - (size_t)l, "%.0f  %s\n", n[i].sig, n[i].ssid);
	lv_label_set_text(wifi_scan, b);
}

static void wifi_action(card_t *c, int idx)
{
	(void)c;
	if (idx == 1) {
		lv_obj_add_flag(wifi_scan, LV_OBJ_FLAG_HIDDEN);
		lv_obj_remove_flag(wifi_ip, LV_OBJ_FLAG_HIDDEN);
		return;
	}
	if (wifi_scan_job)
		return;
	touch_file(HOLD, true);
	lv_obj_add_flag(wifi_ip, LV_OBJ_FLAG_HIDDEN);
	lv_obj_remove_flag(wifi_scan, LV_OBJ_FLAG_HIDDEN);
	lv_label_set_text(wifi_scan, LV_SYMBOL_REFRESH "  Scanning...");
	wifi_scan_job = job_start("iw dev wlan0 scan", wifi_scan_done, NULL);
}

/* ===== Bluetooth ===== */

static const char *bt_actions[] = {"Scan 10 s", NULL};
static lv_obj_t *bt_state, *bt_list;
static job_t *bt_job, *bt_scan_job;

static void bt_build(card_t *c, lv_obj_t *body)
{
	(void)c;
	bt_state = text(body, F_BODY, C_TEXT, 24, 0, 592, "");
	bt_list = text(body, F_SMALL, C_DIM, 24, 80, 592, "BCM4330, Bluetooth 4.0");
}

static void bt_show_done(int st, const char *out, void *ctx)
{
	(void)st;
	(void)ctx;
	bt_job = NULL;
	char addr[32] = "", name[64] = "";
	const char *p;
	if ((p = strstr(out, "Controller ")))
		sscanf(p + 11, "%31s", addr);
	if ((p = strstr(out, "Name: ")))
		sscanf(p + 6, "%63[^\n]", name);
	bool on = strstr(out, "Powered: yes") != NULL;
	if (addr[0])
		lv_label_set_text_fmt(bt_state, LV_SYMBOL_BLUETOOTH "  %s, %s\n%s", name, on ? "on" : "off", addr);
	else
		lv_label_set_text(bt_state, LV_SYMBOL_BLUETOOTH "  No controller");
}

static void bt_update(card_t *c)
{
	(void)c;
	if (!bt_job)
		bt_job = job_start("bluetoothctl show", bt_show_done, NULL);
}

static void bt_scan_done(int st, const char *out, void *ctx)
{
	(void)st;
	(void)ctx;
	bt_scan_job = NULL;
	touch_file(HOLD, false);
	char b[512];
	int k = 0, l = 0;
	char tail[400] = "";
	for (const char *p = out; (p = strstr(p, "Device ")); p++) {
		char mac[24], name[64] = "";
		if (sscanf(p, "Device %23s %63[^\n]", mac, name) >= 1) {
			k++;
			if (k <= 3)
				l += snprintf(tail + l, sizeof tail - (size_t)l, "%s\n", name[0] ? name : mac);
		}
	}
	snprintf(b, sizeof b, "%d devices found\n%s", k, tail);
	lv_label_set_text(bt_list, b);
}

static void bt_action(card_t *c, int idx)
{
	(void)c;
	(void)idx;
	if (bt_scan_job)
		return;
	touch_file(HOLD, true);
	lv_label_set_text(bt_list, LV_SYMBOL_REFRESH "  Scanning...");
	bt_scan_job = job_start("bluetoothctl --timeout 10 scan on >/dev/null; bluetoothctl devices", bt_scan_done, NULL);
}

/* ===== GPU ===== */

static const char *gpu_actions[] = {"Spinning cube", NULL};
static lv_obj_t *gpu_status;

static void gpu_build(card_t *c, lv_obj_t *body)
{
	(void)c;
	text(body, F_BODY, C_TEXT, 24, 0, 592, "PowerVR SGX540");
	text(body, F_SMALL, C_DIM, 24, 40, 592, "OpenGL ES 2.0 on DRM/KMS");
	gpu_status = text(body, F_BODY, C_ACCENT, 24, 100, 592, "");
}

static void gpu_done(int st, const char *out, void *ctx)
{
	(void)ctx;
	paused = false;
	touch_file(HOLD, false);
	/* kmscube prints its frame rate on stdout. */
	const char *p = strstr(out, "fps");
	char fps[64] = "";
	if (p) {
		const char *s = p;
		while (s > out && s[-1] != '\n' && s[-1] != '(')
			s--;
		snprintf(fps, sizeof fps, "%.*s", (int)(p - s + 3), s);
	}
	lv_label_set_text_fmt(gpu_status, st == 0 ? "Done. %s" : "kmscube failed%s", st == 0 ? fps : "");
	lv_obj_invalidate(lv_screen_active());
}

static void gpu_action(card_t *c, int idx)
{
	(void)c;
	(void)idx;
	touch_file(HOLD, true);
	lv_label_set_text(gpu_status, "Running ...");
	lv_refr_now(NULL);
	paused = true; /* kmscube takes over the display (DRM master) */
	/* kmscube quits when stdin closes. */
	if (!job_start("sleep 10 | kmscube 2>&1 | tail -n 3", gpu_done, NULL)) {
		paused = false;
		lv_label_set_text(gpu_status, "Could not start kmscube.");
	}
}

/* ===== Power ===== */

static const char *power_actions[] = {"Reboot", "Power off", "Fastboot", NULL};
static lv_obj_t *pw_status;

static void pw_build(card_t *c, lv_obj_t *body)
{
	(void)c;
	pw_status = text(body, F_BODY, C_TEXT, 24, 0, 592, "");
	text(body, F_SMALL, C_DIM, 24, 50, 592, "Shell: ssh root@172.16.42.1");
}

static void pw_update(card_t *c)
{
	(void)c;
	double secs = 0;
	read_double("/proc/uptime", &secs);
	if (confirm_until && now_ms() < confirm_until)
		return;
	lv_obj_set_style_text_color(pw_status, C_TEXT, 0);
	lv_label_set_text_fmt(pw_status, "Up %dh %02dm", (int)secs / 3600, (int)secs / 60 % 60);
}

static void pw_action(card_t *c, int idx)
{
	(void)c;
	static int armed = -1;
	if (armed != idx || now_ms() > confirm_until) {
		armed = idx;
		confirm_until = now_ms() + 3000;
		lv_label_set_text_fmt(pw_status, "Tap again: %s", power_actions[idx]);
		lv_obj_set_style_text_color(pw_status, C_ORANGE, 0);
		return;
	}
	static const char *cmds[] = {"systemctl reboot", "systemctl poweroff",
				     "systemctl reboot --reboot-argument=bootloader"};
	lv_label_set_text(pw_status, "Bye.");
	job_start(cmds[idx], NULL, NULL);
}

/* ===== About ===== */

static void about_build(card_t *c, lv_obj_t *body)
{
	(void)c;
	text(body, F_BODY, C_TEXT, 24, 0, 592, "Glass Explorer Edition");
	text(body, F_BODY, C_ACCENT, 24, 38, 592, "on mainline Linux + NixOS");
	text(body, F_SMALL, C_DIM, 24, 100, 592, "No Android, upstream drivers");
	text(body, F_SMALL, C_DIM, 24, 150, 592, "github.com/BeatLink/glass-xe-nixos");
}

/* ---------- the card list ---------- */

static card_t cards[] = {
	{.title = "Glass", .symbol = LV_SYMBOL_HOME, .build = home_build, .update = home_update, .period = 1000},
	{.title = "System", .symbol = LV_SYMBOL_SETTINGS, .build = sys_build, .update = sys_update, .period = 1000},
	{.title = "Battery", .symbol = LV_SYMBOL_BATTERY_FULL, .build = bat_build, .update = bat_update, .period = 2000},
	{.title = "Display", .symbol = LV_SYMBOL_IMAGE, .build = disp_build, .update = disp_update, .period = 1000,
	 .actions = display_actions, .action = disp_action},
	{.title = "Touchpad", .symbol = LV_SYMBOL_KEYBOARD, .build = tp_build, .actions = touch_actions,
	 .action = tp_action, .leave = tp_leave},
	{.title = "Motion", .symbol = LV_SYMBOL_GPS, .build = imu_build, .update = imu_update, .period = 50,
	 .actions = motion_actions, .action = imu_action},
	{.title = "Sensors", .symbol = LV_SYMBOL_EYE_OPEN, .build = sen_build, .update = sen_update, .period = 200,
	 .enter = sen_enter, .leave = sen_leave},
	{.title = "Audio", .symbol = LV_SYMBOL_AUDIO, .build = au_build, .update = au_update, .period = 50,
	 .actions = audio_actions, .action = au_action, .leave = au_leave},
	{.title = "Buttons", .symbol = LV_SYMBOL_POWER, .build = btn_build, .update = btn_update, .period = 400,
	 .enter = btn_enter, .leave = btn_leave},
	{.title = "Wi-Fi", .symbol = LV_SYMBOL_WIFI, .build = wifi_build, .update = wifi_update, .period = 3000,
	 .actions = wifi_actions, .action = wifi_action},
	{.title = "Bluetooth", .symbol = LV_SYMBOL_BLUETOOTH, .build = bt_build, .update = bt_update, .period = 5000,
	 .actions = bt_actions, .action = bt_action},
	{.title = "Graphics", .symbol = LV_SYMBOL_VIDEO, .build = gpu_build, .actions = gpu_actions,
	 .action = gpu_action},
	{.title = "Power", .symbol = LV_SYMBOL_POWER, .build = pw_build, .update = pw_update, .period = 1000,
	 .actions = power_actions, .action = pw_action},
	{.title = "About", .symbol = LV_SYMBOL_LIST, .build = about_build},
};
static int ncards = sizeof cards / sizeof cards[0];

static void footer_refresh(card_t *c)
{
	if (!c->footer)
		return;
	if (act < 0 || c != &cards[cur]) {
		lv_label_set_text(c->footer, c->actions ? "tap for more" : "");
		lv_obj_set_style_text_color(c->footer, C_DIM, 0);
		return;
	}
	int n = 0;
	while (c->actions[n])
		n++;
	lv_label_set_text_fmt(c->footer, "%s  %s  %s", act > 0 ? LV_SYMBOL_LEFT : " ", c->actions[act],
			      act < n - 1 ? LV_SYMBOL_RIGHT : " ");
	lv_obj_set_style_text_color(c->footer, C_ACCENT, 0);
}

static void header_refresh(card_t *c)
{
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	char b[32];
	strftime(b, sizeof b, "%H:%M", &tm);
	lv_label_set_text(c->hdr_clock, b);
	bat_sample();
	bool chg = !strcmp(bat_status, "Charging");
	lv_label_set_text_fmt(c->hdr_batt, "%s %ld%%", chg ? LV_SYMBOL_CHARGE : LV_SYMBOL_BATTERY_FULL, bat_capacity);
}

static void card_build(card_t *c, int idx)
{
	c->scr = lv_obj_create(NULL);
	lv_obj_set_style_bg_color(c->scr, C_BG, 0);
	lv_obj_set_style_bg_opa(c->scr, LV_OPA_COVER, 0);
	lv_obj_remove_flag(c->scr, LV_OBJ_FLAG_SCROLLABLE);
	if (idx > 0) {
		c->hdr_title = label(c->scr, F_TITLE, C_TEXT, "");
		lv_label_set_text_fmt(c->hdr_title, "%s  %s", c->symbol, c->title);
		lv_obj_set_pos(c->hdr_title, 24, 10);
	}
	c->hdr_clock = label(c->scr, F_SMALL, C_DIM, "");
	lv_obj_align(c->hdr_clock, LV_ALIGN_TOP_RIGHT, -24, 16);
	c->hdr_batt = label(c->scr, F_SMALL, C_DIM, "");
	lv_obj_align(c->hdr_batt, LV_ALIGN_TOP_RIGHT, -110, 16);
	lv_obj_t *body = box(c->scr, 0, 64, W, 232);
	if (idx == 0) {
		lv_obj_set_pos(body, 0, 0);
		lv_obj_set_size(body, W, 320);
	}
	c->build(c, body);
	/* Page dots */
	int dw = ncards * 14;
	for (int i = 0; i < ncards; i++) {
		lv_obj_t *d = box(c->scr, (W - dw) / 2 + i * 14, H - 16, 8, 8);
		lv_obj_set_style_radius(d, 4, 0);
		lv_obj_set_style_bg_color(d, i == idx ? C_TEXT : lv_color_hex(0x48484a), 0);
		lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
	}
	c->footer = label(c->scr, F_SMALL, C_DIM, "");
	lv_obj_align(c->footer, LV_ALIGN_BOTTOM_MID, 0, -24);
	footer_refresh(c);
}

static void card_show(int idx, int dir)
{
	card_t *old = &cards[cur];
	if (old->leave && idx != cur)
		old->leave(old);
	act = -1;
	footer_refresh(old);
	cur = (idx + ncards) % ncards;
	card_t *c = &cards[cur];
	header_refresh(c);
	if (c->update)
		c->update(c);
	c->last_update = now_ms();
	footer_refresh(c);
	if (c->enter)
		c->enter(c);
	lv_screen_load_anim(c->scr, dir > 0 ? LV_SCR_LOAD_ANIM_MOVE_LEFT : dir < 0 ? LV_SCR_LOAD_ANIM_MOVE_RIGHT : LV_SCR_LOAD_ANIM_NONE,
			    dir ? 220 : 0, 0, false);
}

static void fullscreen_leave(void)
{
	fullscreen = false;
	touch_file(HOLD, false);
	if (pattern >= 0) {
		pattern_show(5); /* stops a running brightness sweep */
		pattern = -1;
		lv_screen_load(cards[cur].scr);
	}
	if (tp_drawing) {
		tp_drawing = false;
		lv_label_set_text(tp_gesture, "");
	}
}

/* ---------- input ---------- */

enum gesture { G_NONE, G_NEXT, G_PREV, G_TAP, G_DOWN, G_CAMERA, G_POWER, G_WINK };

/* Swipe down on the home card: sleep. glass-display blanks the display and
 * suspends; a touch, putting the Glass on or the power button wakes it, and
 * the touch that wakes it is not passed on (see touch start). Without
 * glass-display (another image), just turn the display off. */
static void display_off(void)
{
	mkdir("/run/glass-display", 0755);
	touch_file(BLANKED, true);
	write_str("/sys/class/graphics/fb0/blank", "4");
	job_start("glass-display sleep", NULL, NULL);
}

static void on_gesture(enum gesture g)
{
	card_t *c = &cards[cur];
	if (g == G_CAMERA)
		btn_flash(0);
	if (g == G_POWER)
		btn_flash(1);
	if (g == G_WINK) {
		btn_flash(2);
		winks++;
	}
	if (g == G_POWER || g == G_WINK)
		return;
	if (fullscreen) {
		if (pattern >= 0 && (g == G_TAP || g == G_NEXT))
			pattern_show((pattern + 1) % NPATTERNS);
		else if (pattern >= 0 && g == G_PREV)
			pattern_show((pattern + NPATTERNS - 1) % NPATTERNS);
		else if (g == G_DOWN || g == G_CAMERA)
			fullscreen_leave();
		return;
	}
	if (g == G_CAMERA) {
		if (c == &cards[8]) /* the Buttons card just counts it */
			return;
		if (cur != 0)
			card_show(0, -1);
		return;
	}
	if (act >= 0) {
		int n = 0;
		while (c->actions[n])
			n++;
		switch (g) {
		case G_NEXT:
			if (act < n - 1)
				act++;
			break;
		case G_PREV:
			if (act > 0)
				act--;
			break;
		case G_TAP:
			c->action(c, act);
			break;
		case G_DOWN:
			act = -1;
			if (c->leave == au_leave)
				au_stop();
			break;
		default:
			break;
		}
		footer_refresh(c);
		return;
	}
	switch (g) {
	case G_NEXT:
		card_show(cur + 1, 1);
		break;
	case G_PREV:
		card_show(cur - 1, -1);
		break;
	case G_TAP:
		if (c->actions) {
			act = 0;
			footer_refresh(c);
		}
		break;
	case G_DOWN:
		if (cur != 0)
			card_show(0, -1);
		else
			display_off();
		break;
	default:
		break;
	}
}

static void on_wink(void)
{
	on_gesture(G_WINK);
}

typedef struct {
	int fd;
	char name[64];
	char path[32];
} indev_t;

static indev_t indevs[8];
static int nindevs;

/* Touch state: single-touch position for gestures, MT slots for the drawing. */
static struct {
	bool down, starting, ending, waking;
	int x, y, x0, y0, slot;
	uint32_t t0;
	int mt_x[3], mt_y[3];
	bool mt_on[3];
} tp;

static void open_inputs(void)
{
	DIR *d = opendir("/dev/input");
	if (!d)
		return;
	struct dirent *e;
	while ((e = readdir(d)) && nindevs < 8) {
		if (strncmp(e->d_name, "event", 5))
			continue;
		char p[300];
		snprintf(p, sizeof p, "/dev/input/%s", e->d_name);
		bool known = false;
		for (int i = 0; i < nindevs; i++)
			if (!strcmp(indevs[i].path, p))
				known = true;
		if (known)
			continue;
		int fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		indev_t *in = &indevs[nindevs++];
		in->fd = fd;
		snprintf(in->path, sizeof in->path, "%s", p);
		ioctl(fd, EVIOCGNAME(sizeof in->name), in->name);
	}
	closedir(d);
}

static void touch_release(void)
{
	if (tp.waking) {
		tp.waking = false;
		return;
	}
	int dx = tp.x - tp.x0, dy = tp.y - tp.y0;
	uint32_t dt = now_ms() - tp.t0;
	enum gesture g = G_NONE;
	/* The pad is 1366 x 187: a swipe down covers most of its height
	 * (dy 110-170) but drifts forward too (dx up to ~250), while forward
	 * and back swipes travel 700+ with dy under ~50. */
	if (dy > 80 && abs(dx) < 400)
		g = G_DOWN;
	else if (abs(dx) > 110 && abs(dx) > abs(dy) * 3 / 2)
		g = dx > 0 ? G_NEXT : G_PREV;
	else if (abs(dx) < 90 && abs(dy) < 60 && dt < 400)
		g = G_TAP;
	if (tp_gesture && cur == 4 && !tp_drawing) {
		static const char *n[] = {"", "Swipe forward", "Swipe back", "Tap", "Swipe down"};
		lv_label_set_text_fmt(tp_gesture, "%s", n[g]);
	}
	if (tp_drawing)
		return;
	on_gesture(g);
}

static void handle_input(indev_t *in)
{
	struct input_event ev[64];
	ssize_t n;
	while ((n = read(in->fd, ev, sizeof ev)) > 0) {
		for (int i = 0; i < (int)(n / (ssize_t)sizeof ev[0]); i++) {
			struct input_event *e = &ev[i];
			if (e->type == EV_KEY) {
				if (e->code == BTN_TOUCH) {
					/* The coordinates of this report may follow BTN_TOUCH,
					 * so start and end are taken at its SYN_REPORT. */
					/* A touch on a dark display only wakes it. */
					if (e->value)
						tp.starting = true, tp.waking = exists(BLANKED);
					else if (tp.down)
						tp.ending = true;
				} else if (e->value == 1) {
					if (e->code == KEY_CAMERA)
						on_gesture(G_CAMERA);
					else if (e->code == KEY_POWER)
						on_gesture(G_POWER);
					else if (e->code == KEY_PROG1)
						on_gesture(G_WINK);
				}
			} else if (e->type == EV_ABS) {
				switch (e->code) {
				case ABS_X:
					tp.x = e->value;
					break;
				case ABS_Y:
					tp.y = e->value;
					break;
				case ABS_MT_SLOT:
					tp.slot = e->value;
					break;
				case ABS_MT_TRACKING_ID:
					if (tp.slot >= 0 && tp.slot < 3) {
						tp.mt_on[tp.slot] = e->value >= 0;
						if (e->value < 0 && cur == 4)
							tp_show_touch(tp.slot, 0, 0, false);
					}
					break;
				case ABS_MT_POSITION_X:
					if (tp.slot >= 0 && tp.slot < 3)
						tp.mt_x[tp.slot] = e->value;
					break;
				case ABS_MT_POSITION_Y:
					if (tp.slot >= 0 && tp.slot < 3)
						tp.mt_y[tp.slot] = e->value;
					break;
				}
			} else if (e->type == EV_SYN && e->code == SYN_REPORT) {
				if (tp.starting) {
					tp.starting = false;
					tp.down = true;
					tp.x0 = tp.x;
					tp.y0 = tp.y;
					tp.t0 = now_ms();
				}
				if (tp.ending) {
					tp.ending = false;
					tp.down = false;
					touch_release();
				}
				if (cur == 4)
					for (int s = 0; s < 3; s++)
						if (tp.mt_on[s])
							tp_show_touch(s, tp.mt_x[s], tp.mt_y[s], true);
			}
		}
	}
}

/* ---------- main ---------- */

static volatile sig_atomic_t quit;
static void on_signal(int s)
{
	(void)s;
	quit = 1;
}

static int tty_fd = -1;

int main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	signal(SIGPIPE, SIG_IGN);
	mkdir(RUN_DIR, 0755);

	/* Keep fbcon (login prompt, kernel messages, cursor) off the screen. */
	tty_fd = open("/dev/tty1", O_RDWR | O_CLOEXEC);
	if (tty_fd >= 0)
		ioctl(tty_fd, KDSETMODE, KD_GRAPHICS);

	lv_init();
	lv_tick_set_cb(now_ms);
	f_small = ttf(24, &lv_font_montserrat_24);
	f_body = ttf(28, &lv_font_montserrat_28);
	f_title = ttf(36, &lv_font_montserrat_36);
	f_big = ttf(48, &lv_font_montserrat_48);
	lv_display_t *disp = lv_linux_fbdev_create();
	lv_linux_fbdev_set_file(disp, "/dev/fb0");

	test_scr = lv_obj_create(NULL);
	lv_obj_remove_flag(test_scr, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_style_bg_opa(test_scr, LV_OPA_COVER, 0);

	for (int i = 0; i < ncards; i++)
		card_build(&cards[i], i);
	cur = 0;
	card_show(0, 0);
	lv_timer_create(bat_history, 30000, NULL);
	bat_history(NULL);

	open_inputs();

	bool was_blanked = false;
	uint32_t last_hdr = 0, last_scan = now_ms();
	while (!quit) {
		/* Input drivers that are modules (glasshub) may load after us. */
		if (nindevs < 4 && now_ms() - last_scan > 3000) {
			open_inputs();
			last_scan = now_ms();
		}
		struct pollfd pf[8 + MAX_JOBS];
		int np = 0;
		for (int i = 0; i < nindevs; i++)
			pf[np++] = (struct pollfd){.fd = indevs[i].fd, .events = POLLIN};
		int jobidx[MAX_JOBS];
		for (int i = 0; i < MAX_JOBS; i++)
			if (jobs[i].pid) {
				jobidx[np - nindevs] = i;
				pf[np++] = (struct pollfd){.fd = jobs[i].fd, .events = POLLIN};
			}

		bool blanked = exists(BLANKED);
		int timeout = 1000;
		if (!blanked && !paused) {
			if (was_blanked)
				lv_obj_invalidate(lv_screen_active());
			card_t *c = &cards[cur];
			uint32_t t = now_ms();
			if (c->update && c->period && t - c->last_update >= c->period && !fullscreen) {
				c->update(c);
				c->last_update = t;
			}
			/* Sensors and Buttons cards: sample the eye sensor for winks. */
			static uint32_t last_wink;
			bool winking = cur == 6 || cur == 8;
			if (winking && t - last_wink >= 20) {
				wink_poll();
				last_wink = t;
			}
			if (t - last_hdr >= 1000) {
				header_refresh(c);
				last_hdr = t;
			}
			uint32_t next = lv_timer_handler();
			timeout = (int)(next < 1000 ? next : 1000);
			if (c->period && !fullscreen) {
				uint32_t due = c->last_update + c->period - now_ms();
				if ((int)due < timeout)
					timeout = (int)due < 1 ? 1 : (int)due;
			}
			if (winking && timeout > 20)
				timeout = 20;
			if (timeout < 5)
				timeout = 5;
		}
		was_blanked = blanked;

		if (poll(pf, (nfds_t)np, timeout) < 0 && errno != EINTR)
			break;
		for (int i = 0; i < np; i++) {
			if (!(pf[i].revents & (POLLIN | POLLHUP | POLLERR)))
				continue;
			if (i < nindevs)
				handle_input(&indevs[i]);
			else
				job_read(&jobs[jobidx[i - nindevs]]);
		}
	}

	for (int i = 0; i < MAX_JOBS; i++)
		job_kill(&jobs[i]);
	if (cards[cur].leave)
		cards[cur].leave(&cards[cur]);
	touch_file(HOLD, false);
	if (tty_fd >= 0)
		ioctl(tty_fd, KDSETMODE, KD_TEXT);
	return 0;
}
