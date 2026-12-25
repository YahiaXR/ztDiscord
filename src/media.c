#include "ztdiscord.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <curl/curl.h>
#include <gdk-pixbuf/gdk-pixbuf.h>

#define MAX_AVATAR_CACHE 256
#define MAX_AVATAR_QUEUE 128

struct avatar_entry {
	char key[160];
	cairo_surface_t *surf;
	bool pending;
	bool failed;
};

struct avatar_job {
	char kind[16];
	char id[32];
	char hash[96];
	char key[160];
};

static pthread_mutex_t g_media_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_media_cond = PTHREAD_COND_INITIALIZER;
static struct avatar_entry g_cache[MAX_AVATAR_CACHE];
static int g_cache_n = 0;
static struct avatar_job g_queue[MAX_AVATAR_QUEUE];
static int g_q_head = 0, g_q_tail = 0, g_q_count = 0;
static bool g_media_running = false;
static bool g_media_stop = false;
static pthread_t g_media_thread;
static uint64_t g_media_rev = 1;

static size_t file_write_cb(void *ptr, size_t size, size_t nmemb, void *ud) {
	return fwrite(ptr, size, nmemb, (FILE *)ud);
}

static bool download_file(const char *url, const char *dst) {
	char tmp[768];
	snprintf(tmp, sizeof(tmp), "%s.part", dst);
	FILE *f = fopen(tmp, "wb");
	if (!f) return false;
	CURL *c = curl_easy_init();
	if (!c) {
		fclose(f);
		unlink(tmp);
		return false;
	}
	curl_easy_setopt(c, CURLOPT_URL, url);
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, file_write_cb);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
	curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(c, CURLOPT_TIMEOUT, 15L);
	curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
	curl_easy_setopt(c, CURLOPT_USERAGENT, ZTD_WEB_UA);
	CURLcode rc = curl_easy_perform(c);
	long code = 0;
	curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
	curl_easy_cleanup(c);
	fclose(f);
	if (rc != CURLE_OK || code < 200 || code >= 300) {
		unlink(tmp);
		return false;
	}
	if (rename(tmp, dst) != 0) {
		unlink(tmp);
		return false;
	}
	return true;
}

static cairo_surface_t *decode_pixbuf_to_cairo(const char *path, int target_px) {
	GError *err = NULL;
	GdkPixbuf *pb = gdk_pixbuf_new_from_file_at_scale(path, target_px, target_px, TRUE, &err);
	if (!pb) {
		if (err) g_error_free(err);
		return NULL;
	}
	int w = gdk_pixbuf_get_width(pb);
	int h = gdk_pixbuf_get_height(pb);
	int ch = gdk_pixbuf_get_n_channels(pb);
	int rs = gdk_pixbuf_get_rowstride(pb);
	const guchar *src = gdk_pixbuf_get_pixels(pb);

	cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(surf);
		g_object_unref(pb);
		return NULL;
	}
	cairo_surface_flush(surf);
	unsigned char *dst = cairo_image_surface_get_data(surf);
	int drs = cairo_image_surface_get_stride(surf);
	for (int y = 0; y < h; y++) {
		const guchar *srow = src + y * rs;
		uint32_t *drow = (uint32_t *)(dst + y * drs);
		for (int x = 0; x < w; x++) {
			uint32_t r = srow[x * ch + 0];
			uint32_t g = srow[x * ch + 1];
			uint32_t b = srow[x * ch + 2];
			uint32_t a = (ch >= 4) ? srow[x * ch + 3] : 255u;
			if (a < 255u) {
				r = (r * a + 127u) / 255u;
				g = (g * a + 127u) / 255u;
				b = (b * a + 127u) / 255u;
			}
			drow[x] = (a << 24) | (r << 16) | (g << 8) | b;
		}
	}
	cairo_surface_mark_dirty(surf);
	g_object_unref(pb);
	return surf;
}

static void *media_worker(void *arg) {
	(void)arg;
	char dir[512];
	platform_avatar_dir(dir, sizeof(dir));
	for (;;) {
		struct avatar_job job;
		pthread_mutex_lock(&g_media_lock);
		while (g_q_count == 0 && !g_media_stop) {
			pthread_cond_wait(&g_media_cond, &g_media_lock);
		}
		if (g_media_stop && g_q_count == 0) {
			pthread_mutex_unlock(&g_media_lock);
			break;
		}
		job = g_queue[g_q_head];
		g_q_head = (g_q_head + 1) % MAX_AVATAR_QUEUE;
		g_q_count--;
		pthread_mutex_unlock(&g_media_lock);

		char path[720];
		snprintf(path, sizeof(path), "%s/%s_%s_%s.png", dir, job.kind, job.id, job.hash);
		bool ok = (access(path, R_OK) == 0);
		if (!ok) {
			char url[320];
			snprintf(url, sizeof(url), "https://cdn.discordapp.com/%s/%s/%s.png?size=128",
				job.kind, job.id, job.hash);
			ok = download_file(url, path);
		}
		cairo_surface_t *surf = ok ? decode_pixbuf_to_cairo(path, 96) : NULL;

		pthread_mutex_lock(&g_media_lock);
		for (int i = 0; i < g_cache_n; i++) {
			if (strcmp(g_cache[i].key, job.key) == 0) {
				g_cache[i].pending = false;
				if (surf) {
					g_cache[i].surf = surf;
					g_cache[i].failed = false;
					g_media_rev++;
					surf = NULL;
				} else {
					g_cache[i].failed = true;
				}
				break;
			}
		}
		pthread_mutex_unlock(&g_media_lock);
		if (surf) cairo_surface_destroy(surf);
		store_wake_ui();
	}
	return NULL;
}

void media_init(void) {
	pthread_mutex_lock(&g_media_lock);
	if (!g_media_running) {
		g_media_stop = false;
		if (pthread_create(&g_media_thread, NULL, media_worker, NULL) == 0) {
			g_media_running = true;
		}
	}
	pthread_mutex_unlock(&g_media_lock);
}

void media_shutdown(void) {
	pthread_mutex_lock(&g_media_lock);
	g_media_stop = true;
	pthread_cond_broadcast(&g_media_cond);
	bool running = g_media_running;
	g_media_running = false;
	pthread_mutex_unlock(&g_media_lock);
	if (running) pthread_join(g_media_thread, NULL);
	pthread_mutex_lock(&g_media_lock);
	for (int i = 0; i < g_cache_n; i++) {
		if (g_cache[i].surf) {
			cairo_surface_destroy(g_cache[i].surf);
			g_cache[i].surf = NULL;
		}
	}
	g_cache_n = 0;
	pthread_mutex_unlock(&g_media_lock);
}

cairo_surface_t *media_avatar_get(const char *kind, const char *id, const char *hash) {
	if (!kind || !id || !id[0] || !hash || !hash[0]) return NULL;
	char key[160];
	snprintf(key, sizeof(key), "%s:%s:%s", kind, id, hash);

	pthread_mutex_lock(&g_media_lock);
	for (int i = 0; i < g_cache_n; i++) {
		if (strcmp(g_cache[i].key, key) == 0) {
			cairo_surface_t *s = g_cache[i].surf;
			pthread_mutex_unlock(&g_media_lock);
			return s;
		}
	}
	if (g_cache_n < MAX_AVATAR_CACHE && g_q_count < MAX_AVATAR_QUEUE) {
		struct avatar_entry *e = &g_cache[g_cache_n++];
		snprintf(e->key, sizeof(e->key), "%s", key);
		e->surf = NULL;
		e->pending = true;
		e->failed = false;

		struct avatar_job *j = &g_queue[g_q_tail];
		snprintf(j->kind, sizeof(j->kind), "%s", kind);
		snprintf(j->id, sizeof(j->id), "%s", id);
		snprintf(j->hash, sizeof(j->hash), "%s", hash);
		snprintf(j->key, sizeof(j->key), "%s", key);
		g_q_tail = (g_q_tail + 1) % MAX_AVATAR_QUEUE;
		g_q_count++;
		pthread_cond_signal(&g_media_cond);
	}
	pthread_mutex_unlock(&g_media_lock);
	return NULL;
}

bool media_draw_avatar(cairo_t *cr, const char *kind, const char *id, const char *hash, double x, double y, double size) {
	if (!cr || !kind || !id || !id[0] || !hash || !hash[0]) return false;
	char key[160];
	snprintf(key, sizeof(key), "%s:%s:%s", kind, id, hash);

	pthread_mutex_lock(&g_media_lock);
	for (int i = 0; i < g_cache_n; i++) {
		if (strcmp(g_cache[i].key, key) == 0) {
			if (g_cache[i].surf) {
				zmc_picture(cr, g_cache[i].surf, x, y, size);
				pthread_mutex_unlock(&g_media_lock);
				return true;
			}
			pthread_mutex_unlock(&g_media_lock);
			return false;
		}
	}
	if (g_cache_n < MAX_AVATAR_CACHE && g_q_count < MAX_AVATAR_QUEUE) {
		struct avatar_entry *e = &g_cache[g_cache_n++];
		snprintf(e->key, sizeof(e->key), "%s", key);
		e->surf = NULL;
		e->pending = true;
		e->failed = false;

		struct avatar_job *j = &g_queue[g_q_tail];
		snprintf(j->kind, sizeof(j->kind), "%s", kind);
		snprintf(j->id, sizeof(j->id), "%s", id);
		snprintf(j->hash, sizeof(j->hash), "%s", hash);
		snprintf(j->key, sizeof(j->key), "%s", key);
		g_q_tail = (g_q_tail + 1) % MAX_AVATAR_QUEUE;
		g_q_count++;
		pthread_cond_signal(&g_media_cond);
	}
	pthread_mutex_unlock(&g_media_lock);
	return false;
}

uint64_t media_revision(void) {
	pthread_mutex_lock(&g_media_lock);
	uint64_t r = g_media_rev;
	pthread_mutex_unlock(&g_media_lock);
	return r;
}
