// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef ZTLIVETILE_H
#define ZTLIVETILE_H

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct zt_live_tile {
	const char *title;
	const char *value;
	const char *lines[3];
	const char *image;
	const char *image2;
	const char *mosaic;
	const char *badge;
	const char *style;     /* "", "calendar", "weather", "clock", "gallery" */
	const char *anim;      /* "", "flip", "slide" */
	const char *icon;      /* weather icon: sun, moon, partly, cloud, fog, rain, storm, snow */
	const char *sub;       /* front subtitle (weekday, H/L, date) */
	const char *extra[3];  /* 3-day forecast items "Sun|rain|19°/11°" or extra lines */
	const char *clock_hm;  /* 24h "HH:MM" for live analog clock hands */
	int count;
	int progress; /* 0..100, or < 0 for none */
};

static inline int zt_ensure_dir(const char *path) {
	char tmp[512];
	size_t len;
	if (!path || !*path) return -1;
	len = strlen(path);
	if (len >= sizeof(tmp)) return -1;
	memcpy(tmp, path, len + 1);
	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return -1;
			*p = '/';
		}
	}
	if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return -1;
	return 0;
}

static inline const char *zt_runtime_dir(void) {
	const char *rt = getenv("XDG_RUNTIME_DIR");
	return (rt && rt[0]) ? rt : "/tmp";
}

static inline int zt_data_dir(const char *app, char *out, size_t size) {
	const char *xdg = getenv("XDG_DATA_HOME");
	const char *home = getenv("HOME");
	int n;
	if (xdg && xdg[0]) {
		n = snprintf(out, size, "%s/%s", xdg, app);
	} else if (home && home[0]) {
		n = snprintf(out, size, "%s/.local/share/%s", home, app);
	} else {
		n = snprintf(out, size, "/tmp/%s", app);
	}
	if (n < 0 || (size_t)n >= size) return -1;
	return zt_ensure_dir(out);
}

static inline void zt_live_fprint_kv(FILE *f, const char *k, const char *v) {
	if (!v || !v[0]) return;
	fprintf(f, "%s=", k);
	for (const char *p = v; *p; p++) {
		char c = (*p == '\n' || *p == '\r') ? ' ' : *p;
		fputc(c, f);
	}
	fputc('\n', f);
}

static inline int zt_live_tile_write(const char *key, const struct zt_live_tile *t) {
	if (!key || !key[0] || !t) return -1;
	char dir[384], tmp[512], dst[512];
	snprintf(dir, sizeof(dir), "%s/ztos-live", zt_runtime_dir());
	if (mkdir(dir, 0700) != 0 && errno != EEXIST) return -1;
	snprintf(tmp, sizeof(tmp), "%s/%s.new.%d", dir, key, (int)getpid());
	snprintf(dst, sizeof(dst), "%s/%s", dir, key);

	FILE *f = fopen(tmp, "w");
	if (!f) return -1;
	zt_live_fprint_kv(f, "title", t->title);
	zt_live_fprint_kv(f, "value", t->value);
	for (int i = 0; i < 3; i++) {
		zt_live_fprint_kv(f, "line", t->lines[i]);
	}
	zt_live_fprint_kv(f, "image", t->image);
	zt_live_fprint_kv(f, "image2", t->image2);
	zt_live_fprint_kv(f, "mosaic", t->mosaic);
	zt_live_fprint_kv(f, "badge", t->badge);
	zt_live_fprint_kv(f, "style", t->style);
	zt_live_fprint_kv(f, "anim", t->anim);
	zt_live_fprint_kv(f, "icon", t->icon);
	zt_live_fprint_kv(f, "sub", t->sub);
	zt_live_fprint_kv(f, "extra0", t->extra[0]);
	zt_live_fprint_kv(f, "extra1", t->extra[1]);
	zt_live_fprint_kv(f, "extra2", t->extra[2]);
	zt_live_fprint_kv(f, "time", t->clock_hm);
	if (t->count > 0) {
		fprintf(f, "count=%d\n", t->count);
	}
	if (t->progress >= 0 && t->progress <= 100) {
		fprintf(f, "progress=%d\n", t->progress);
	}
	fflush(f);
	fsync(fileno(f));
	fclose(f);
	chmod(tmp, 0600);
	if (rename(tmp, dst) != 0) {
		unlink(tmp);
		return -1;
	}
	return 0;
}

static inline void zt_live_tile_clear(const char *key) {
	if (!key || !key[0]) return;
	char dst[512];
	snprintf(dst, sizeof(dst), "%s/ztos-live/%s", zt_runtime_dir(), key);
	unlink(dst);
}

#endif
