#include "ztdiscord.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <curl/curl.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <webp/decode.h>
#include <webp/demux.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#ifdef HAVE_RLOTTIE
#include <rlottie_capi.h>
#endif

#define MAX_AVATAR_CACHE 256
#define MAX_IMG_CACHE 48
#define MAX_ANIM_CACHE 24
#define MAX_THUMB_CACHE 48
#define MAX_JOB_QUEUE 192
#define MAX_MEM_BYTES (36u * 1024u * 1024u)
#define MAX_DISK_BYTES (120ULL * 1024ULL * 1024ULL)
#define MAX_ATLAS_DIM 4096

enum media_job_kind {
	JOB_AVATAR = 1,
	JOB_IMAGE,
	JOB_ANIM,
	JOB_STICKER_ANIM,
	JOB_LOCAL_THUMB,
};

struct avatar_entry {
	char key[160];
	cairo_surface_t *surf;
	bool pending;
	bool failed;
};

struct img_entry {
	char key[544];
	char url[512];
	char path[720];
	int max_px;
	cairo_surface_t *surf;
	unsigned rev;
	size_t mem_bytes;
	uint64_t last_used;
	bool pending;
	bool failed;
};

struct anim_entry {
	char key[544];
	struct ztd_anim anim;
	size_t mem_bytes;
	uint64_t last_used;
	bool pending;
	bool failed;
};

struct media_job {
	enum media_job_kind kind;
	char a[160];
	char b[512];
	char c[96];
	char key[544];
	int target_px;
	int max_frames;
	int format_type;
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;

static struct avatar_entry g_avatars[MAX_AVATAR_CACHE];
static int g_n_avatars = 0;
static struct img_entry g_imgs[MAX_IMG_CACHE];
static int g_n_imgs = 0;
static struct anim_entry g_anims[MAX_ANIM_CACHE];
static int g_n_anims = 0;
static struct img_entry g_thumbs[MAX_THUMB_CACHE];
static int g_n_thumbs = 0;

static struct media_job g_queue[MAX_JOB_QUEUE];
static int g_q_head = 0, g_q_tail = 0, g_q_count = 0;
static bool g_running = false;
static bool g_stop = false;
static pthread_t g_workers[2];
static uint64_t g_rev = 1;
static uint64_t g_tick = 1;
static size_t g_mem_bytes = 0;
static unsigned g_next_surf_rev = 1;
static uint64_t g_last_prune_ms = 0;

int media_viewport_max_px(void) {
	int scale = zmc.scale > 0 ? zmc.scale : 1;
	int px = zmc.width * scale;
	if (px <= 0) px = 720;
	if (px > 1080) px = 1080;
	return px;
}

static uint64_t fnv1a64(const char *s) {
	uint64_t h = 14695981039346656037ULL;
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		h ^= *p;
		h *= 1099511628211ULL;
	}
	return h;
}

static void url_ext(const char *url, char *out, size_t n) {
	const char *q = strchr(url, '?');
	size_t len = q ? (size_t)(q - url) : strlen(url);
	const char *dot = NULL;
	for (size_t i = len; i > 0; i--) {
		if (url[i - 1] == '.') { dot = url + i - 1; break; }
		if (url[i - 1] == '/') break;
	}
	if (dot) {
		size_t elen = (size_t)((url + len) - dot);
		if (elen > 1 && elen <= 6) {
			if (elen >= n) elen = n - 1;
			memcpy(out, dot, elen);
			out[elen] = '\0';
			return;
		}
	}
	snprintf(out, n, ".bin");
}

static void cache_path_for_url(const char *url, char *out, size_t n) {
	char dir[480], ext[12];
	platform_media_dir(dir, sizeof(dir));
	url_ext(url, ext, sizeof(ext));
	snprintf(out, n, "%s/%016llx%s", dir, (unsigned long long)fnv1a64(url), ext);
}

static size_t file_write_cb(void *ptr, size_t size, size_t nmemb, void *ud) {
	return fwrite(ptr, size, nmemb, (FILE *)ud);
}

static bool download_file(const char *url, const char *dst) {
	if (!url || !url[0] || !dst || !dst[0]) return false;
	char tmp[768];
	snprintf(tmp, sizeof(tmp), "%s.%lu.part", dst, (unsigned long)pthread_self());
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
	curl_easy_setopt(c, CURLOPT_TIMEOUT, 25L);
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

bool media_download_to_cache(const char *url, char *path_out, size_t path_n) {
	if (!url || !url[0]) return false;
	char dst[720];
	cache_path_for_url(url, dst, sizeof(dst));
	struct stat st;
	if (stat(dst, &st) == 0 && st.st_size > 0) {
		if (path_out) snprintf(path_out, path_n, "%s", dst);
		return true;
	}
	if (!download_file(url, dst)) return false;
	if (path_out) snprintf(path_out, path_n, "%s", dst);
	return true;
}

struct disk_file {
	char path[720];
	time_t mtime;
	off_t size;
};

static int cmp_disk_file(const void *a, const void *b) {
	const struct disk_file *fa = a, *fb = b;
	if (fa->mtime < fb->mtime) return -1;
	if (fa->mtime > fb->mtime) return 1;
	return 0;
}

static void prune_disk_cache(void) {
	uint64_t now = platform_now_ms();
	if (now - g_last_prune_ms < 60000) return;
	g_last_prune_ms = now;
	char dir[480];
	platform_media_dir(dir, sizeof(dir));
	DIR *d = opendir(dir);
	if (!d) return;
	int cap = 128, n = 0;
	struct disk_file *files = malloc((size_t)cap * sizeof(*files));
	if (!files) { closedir(d); return; }
	unsigned long long total = 0;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.') continue;
		if (strstr(de->d_name, ".part")) continue;
		char p[720];
		snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
		struct stat st;
		if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
		if (n >= cap) {
			cap *= 2;
			struct disk_file *nf = realloc(files, (size_t)cap * sizeof(*files));
			if (!nf) break;
			files = nf;
		}
		snprintf(files[n].path, sizeof(files[n].path), "%s", p);
		files[n].mtime = st.st_mtime;
		files[n].size = st.st_size;
		total += (unsigned long long)st.st_size;
		n++;
	}
	closedir(d);
	if (total > MAX_DISK_BYTES && n > 0) {
		qsort(files, (size_t)n, sizeof(*files), cmp_disk_file);
		for (int i = 0; i < n && total > (MAX_DISK_BYTES * 3) / 4; i++) {
			unlink(files[i].path);
			total -= (unsigned long long)files[i].size;
		}
	}
	free(files);
}

static void evict_mem_locked(size_t need) {
	while (g_mem_bytes + need > MAX_MEM_BYTES) {
		int best_kind = 0, best_idx = -1;
		uint64_t best_t = UINT64_MAX;
		for (int i = 0; i < g_n_imgs; i++) {
			if (g_imgs[i].surf && g_imgs[i].last_used < best_t) {
				best_t = g_imgs[i].last_used;
				best_kind = 1;
				best_idx = i;
			}
		}
		for (int i = 0; i < g_n_anims; i++) {
			if (g_anims[i].anim.atlas && g_anims[i].last_used < best_t) {
				best_t = g_anims[i].last_used;
				best_kind = 2;
				best_idx = i;
			}
		}
		for (int i = 0; i < g_n_thumbs; i++) {
			if (g_thumbs[i].surf && g_thumbs[i].last_used < best_t) {
				best_t = g_thumbs[i].last_used;
				best_kind = 3;
				best_idx = i;
			}
		}
		if (best_idx < 0) break;
		if (best_kind == 1) {
			cairo_surface_destroy(g_imgs[best_idx].surf);
			g_imgs[best_idx].surf = NULL;
			g_mem_bytes -= g_imgs[best_idx].mem_bytes;
			g_imgs[best_idx].mem_bytes = 0;
			g_imgs[best_idx].failed = false;
			g_imgs[best_idx].key[0] = '\0';
		} else if (best_kind == 2) {
			cairo_surface_destroy(g_anims[best_idx].anim.atlas);
			memset(&g_anims[best_idx].anim, 0, sizeof(g_anims[best_idx].anim));
			g_mem_bytes -= g_anims[best_idx].mem_bytes;
			g_anims[best_idx].mem_bytes = 0;
			g_anims[best_idx].failed = false;
			g_anims[best_idx].key[0] = '\0';
		} else if (best_kind == 3) {
			cairo_surface_destroy(g_thumbs[best_idx].surf);
			g_thumbs[best_idx].surf = NULL;
			g_mem_bytes -= g_thumbs[best_idx].mem_bytes;
			g_thumbs[best_idx].mem_bytes = 0;
			g_thumbs[best_idx].failed = false;
			g_thumbs[best_idx].key[0] = '\0';
		}
	}
}

static uint8_t *read_all_file(const char *path, size_t *len_out) {
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	if (sz <= 0 || sz > 24 * 1024 * 1024) { fclose(f); return NULL; }
	fseek(f, 0, SEEK_SET);
	uint8_t *buf = malloc((size_t)sz + 1);
	if (!buf) { fclose(f); return NULL; }
	size_t n = fread(buf, 1, (size_t)sz, f);
	fclose(f);
	if (n == 0) { free(buf); return NULL; }
	buf[n] = '\0';
	*len_out = n;
	return buf;
}

static void rgba_to_premul_argb(const uint8_t *src, int sw, int sh, int sstride, uint32_t *dst, int dstride_px, int dw, int dh) {
	for (int y = 0; y < dh; y++) {
		int sy = (int)((int64_t)y * sh / dh);
		const uint8_t *srow = src + sy * sstride;
		uint32_t *drow = dst + y * dstride_px;
		for (int x = 0; x < dw; x++) {
			int sx = (int)((int64_t)x * sw / dw);
			uint32_t r = srow[sx * 4 + 0];
			uint32_t g = srow[sx * 4 + 1];
			uint32_t b = srow[sx * 4 + 2];
			uint32_t a = srow[sx * 4 + 3];
			if (a < 255u) {
				r = (r * a + 127u) / 255u;
				g = (g * a + 127u) / 255u;
				b = (b * a + 127u) / 255u;
			}
			drow[x] = (a << 24) | (r << 16) | (g << 8) | b;
		}
	}
}

static cairo_surface_t *decode_static_webp(const char *path, int max_px) {
	size_t len = 0;
	uint8_t *buf = read_all_file(path, &len);
	if (!buf) return NULL;
	int w = 0, h = 0;
	if (!WebPGetInfo(buf, len, &w, &h) || w <= 0 || h <= 0) {
		free(buf);
		return NULL;
	}
	uint8_t *rgba = WebPDecodeRGBA(buf, len, &w, &h);
	free(buf);
	if (!rgba) return NULL;
	int dw = w, dh = h;
	if (max_px > 0 && (dw > max_px || dh > max_px)) {
		if (dw >= dh) { dh = (int)((int64_t)h * max_px / w); dw = max_px; }
		else { dw = (int)((int64_t)w * max_px / h); dh = max_px; }
	}
	if (dw < 1) dw = 1;
	if (dh < 1) dh = 1;
	cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, dw, dh);
	if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(surf);
		WebPFree(rgba);
		return NULL;
	}
	cairo_surface_flush(surf);
	uint32_t *dst = (uint32_t *)cairo_image_surface_get_data(surf);
	int dstride = cairo_image_surface_get_stride(surf) / 4;
	rgba_to_premul_argb(rgba, w, h, w * 4, dst, dstride, dw, dh);
	cairo_surface_mark_dirty(surf);
	WebPFree(rgba);
	return surf;
}

static cairo_surface_t *decode_pixbuf_to_cairo(const char *path, int max_px) {
	GError *err = NULL;
	int iw = 0, ih = 0;
	if (!gdk_pixbuf_get_file_info(path, &iw, &ih) || iw <= 0 || ih <= 0) {
		return decode_static_webp(path, max_px);
	}
	int tw = iw, th = ih;
	if (max_px > 0 && (tw > max_px || th > max_px)) {
		if (tw >= th) { th = (int)((int64_t)ih * max_px / iw); tw = max_px; }
		else { tw = (int)((int64_t)iw * max_px / ih); th = max_px; }
	}
	if (tw < 1) tw = 1;
	if (th < 1) th = 1;
	GdkPixbuf *pb = gdk_pixbuf_new_from_file_at_scale(path, tw, th, TRUE, &err);
	if (!pb) {
		if (err) g_error_free(err);
		return decode_static_webp(path, max_px);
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

static bool anim_atlas_alloc(struct ztd_anim *a, int fw, int fh, int n_frames) {
	if (fw <= 0 || fh <= 0 || n_frames <= 0) return false;
	if (n_frames > 64) n_frames = 64;
	int cols = (int)ceil(sqrt((double)n_frames));
	if (cols < 1) cols = 1;
	while (cols * fw > MAX_ATLAS_DIM && cols > 1) cols--;
	int rows = (n_frames + cols - 1) / cols;
	if (cols * fw > MAX_ATLAS_DIM || rows * fh > MAX_ATLAS_DIM) {
		double s = fmin((double)MAX_ATLAS_DIM / (cols * fw), (double)MAX_ATLAS_DIM / (rows * fh));
		fw = (int)fmax(16, fw * s);
		fh = (int)fmax(16, fh * s);
	}
	cairo_surface_t *atlas = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, cols * fw, rows * fh);
	if (cairo_surface_status(atlas) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(atlas);
		return false;
	}
	a->atlas = atlas;
	a->frame_w = fw;
	a->frame_h = fh;
	a->cols = cols;
	a->rows = rows;
	a->n_frames = n_frames;
	a->total_ms = 0;
	return true;
}

static bool decode_anim_webp(const char *path, int target_px, int max_frames, struct ztd_anim *out) {
	size_t len = 0;
	uint8_t *buf = read_all_file(path, &len);
	if (!buf) return false;
	WebPData data = { buf, len };
	WebPAnimDecoderOptions opt;
	WebPAnimDecoderOptionsInit(&opt);
	opt.color_mode = MODE_rgbA;
	WebPAnimDecoder *dec = WebPAnimDecoderNew(&data, &opt);
	if (!dec) { free(buf); return false; }
	WebPAnimInfo info;
	if (!WebPAnimDecoderGetInfo(dec, &info) || info.canvas_width == 0 || info.canvas_height == 0 || info.frame_count == 0) {
		WebPAnimDecoderDelete(dec);
		free(buf);
		return false;
	}
	int sw = (int)info.canvas_width, sh = (int)info.canvas_height;
	int fw = sw, fh = sh;
	if (target_px > 0 && (fw > target_px || fh > target_px)) {
		if (fw >= fh) { fh = (int)((int64_t)sh * target_px / sw); fw = target_px; }
		else { fw = (int)((int64_t)sw * target_px / sh); fh = target_px; }
	}
	if (max_frames <= 0 || max_frames > 24) max_frames = 24;
	int total = (int)info.frame_count;
	int step = (total > max_frames) ? (total + max_frames - 1) / max_frames : 1;
	int take = (total + step - 1) / step;
	if (take > max_frames) take = max_frames;

	memset(out, 0, sizeof(*out));
	if (!anim_atlas_alloc(out, fw, fh, take)) {
		WebPAnimDecoderDelete(dec);
		free(buf);
		return false;
	}
	cairo_surface_flush(out->atlas);
	uint32_t *adst = (uint32_t *)cairo_image_surface_get_data(out->atlas);
	int astride = cairo_image_surface_get_stride(out->atlas) / 4;

	int idx = 0, out_idx = 0, prev_ts = 0;
	while (WebPAnimDecoderHasMoreFrames(dec) && out_idx < take) {
		uint8_t *rgba = NULL;
		int ts = 0;
		if (!WebPAnimDecoderGetNext(dec, &rgba, &ts)) break;
		int dur = ts - prev_ts;
		prev_ts = ts;
		if (dur < 20) dur = 100;
		if (idx % step == 0) {
			int cx = (out_idx % out->cols) * out->frame_w;
			int cy = (out_idx / out->cols) * out->frame_h;
			uint32_t *fdst = adst + cy * astride + cx;
			for (int y = 0; y < out->frame_h; y++) {
				int sy = (int)((int64_t)y * sh / out->frame_h);
				const uint8_t *srow = rgba + sy * sw * 4;
				uint32_t *drow = fdst + y * astride;
				for (int x = 0; x < out->frame_w; x++) {
					int sx = (int)((int64_t)x * sw / out->frame_w);
					uint32_t r = srow[sx * 4 + 0];
					uint32_t g = srow[sx * 4 + 1];
					uint32_t b = srow[sx * 4 + 2];
					uint32_t a = srow[sx * 4 + 3];
					drow[x] = (a << 24) | (r << 16) | (g << 8) | b;
				}
			}
			out->frame_ms[out_idx] = dur * step;
			out->total_ms += out->frame_ms[out_idx];
			out_idx++;
		}
		idx++;
	}
	cairo_surface_mark_dirty(out->atlas);
	out->n_frames = out_idx;
	WebPAnimDecoderDelete(dec);
	free(buf);
	if (out_idx <= 0) {
		cairo_surface_destroy(out->atlas);
		memset(out, 0, sizeof(*out));
		return false;
	}
	return true;
}

static bool decode_anim_ffmpeg(const char *path, int target_px, int max_frames, struct ztd_anim *out) {
	AVFormatContext *fmt = NULL;
	if (avformat_open_input(&fmt, path, NULL, NULL) < 0) return false;
	if (avformat_find_stream_info(fmt, NULL) < 0) { avformat_close_input(&fmt); return false; }
	int vidx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	if (vidx < 0) { avformat_close_input(&fmt); return false; }
	AVStream *st = fmt->streams[vidx];
	const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
	if (!codec) { avformat_close_input(&fmt); return false; }
	AVCodecContext *ctx = avcodec_alloc_context3(codec);
	if (!ctx) { avformat_close_input(&fmt); return false; }
	avcodec_parameters_to_context(ctx, st->codecpar);
	if (avcodec_open2(ctx, codec, NULL) < 0) {
		avcodec_free_context(&ctx);
		avformat_close_input(&fmt);
		return false;
	}
	int sw = ctx->width, sh = ctx->height;
	if (sw <= 0 || sh <= 0) {
		avcodec_free_context(&ctx);
		avformat_close_input(&fmt);
		return false;
	}
	int fw = sw, fh = sh;
	if (target_px > 0 && (fw > target_px || fh > target_px)) {
		if (fw >= fh) { fh = (int)((int64_t)sh * target_px / sw); fw = target_px; }
		else { fw = (int)((int64_t)sw * target_px / sh); fh = target_px; }
	}
	if (fw < 1) fw = 1;
	if (fh < 1) fh = 1;
	if (max_frames <= 0 || max_frames > 24) max_frames = 24;

	struct SwsContext *sws = sws_getContext(sw, sh, ctx->pix_fmt, fw, fh, AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL, NULL, NULL);
	if (!sws) {
		avcodec_free_context(&ctx);
		avformat_close_input(&fmt);
		return false;
	}

	uint8_t *frames[24];
	int durs[24];
	int n_cap = 0;
	memset(frames, 0, sizeof(frames));
	memset(durs, 0, sizeof(durs));

	AVPacket *pkt = av_packet_alloc();
	AVFrame *frm = av_frame_alloc();
	int64_t last_ms = -1;
	while (av_read_frame(fmt, pkt) >= 0 && n_cap < max_frames) {
		if (pkt->stream_index == vidx && avcodec_send_packet(ctx, pkt) == 0) {
			while (avcodec_receive_frame(ctx, frm) == 0 && n_cap < max_frames) {
				uint8_t *buf = malloc((size_t)fw * (size_t)fh * 4u);
				if (!buf) break;
				uint8_t *dstp[4] = { buf, NULL, NULL, NULL };
				int dsts[4] = { fw * 4, 0, 0, 0 };
				sws_scale(sws, (const uint8_t *const *)frm->data, frm->linesize, 0, sh, dstp, dsts);
				int dur = 100;
				if (frm->best_effort_timestamp != AV_NOPTS_VALUE && st->time_base.den > 0) {
					int64_t ms = (frm->best_effort_timestamp * st->time_base.num * 1000LL) / st->time_base.den;
					if (last_ms >= 0 && ms > last_ms && ms - last_ms < 2000) dur = (int)(ms - last_ms);
					last_ms = ms;
				}
				if (dur < 20) dur = 80;
				frames[n_cap] = buf;
				durs[n_cap] = dur;
				n_cap++;
			}
		}
		av_packet_unref(pkt);
	}
	av_frame_free(&frm);
	av_packet_free(&pkt);
	sws_freeContext(sws);
	avcodec_free_context(&ctx);
	avformat_close_input(&fmt);

	if (n_cap <= 0) return false;
	memset(out, 0, sizeof(*out));
	if (!anim_atlas_alloc(out, fw, fh, n_cap)) {
		for (int i = 0; i < n_cap; i++) free(frames[i]);
		return false;
	}
	cairo_surface_flush(out->atlas);
	uint32_t *adst = (uint32_t *)cairo_image_surface_get_data(out->atlas);
	int astride = cairo_image_surface_get_stride(out->atlas) / 4;
	for (int i = 0; i < n_cap; i++) {
		int cx = (i % out->cols) * out->frame_w;
		int cy = (i / out->cols) * out->frame_h;
		rgba_to_premul_argb(frames[i], fw, fh, fw * 4, adst + cy * astride + cx, astride, out->frame_w, out->frame_h);
		out->frame_ms[i] = durs[i];
		out->total_ms += durs[i];
		free(frames[i]);
	}
	cairo_surface_mark_dirty(out->atlas);
	return true;
}

#ifdef HAVE_RLOTTIE
static bool decode_anim_lottie(const char *path, int target_px, int max_frames, struct ztd_anim *out) {
	Lottie_Animation *anim = lottie_animation_from_file(path);
	if (!anim) return false;
	size_t total = lottie_animation_get_totalframe(anim);
	double fps = lottie_animation_get_framerate(anim);
	if (total == 0 || fps <= 0) {
		lottie_animation_destroy(anim);
		return false;
	}
	if (target_px <= 0) target_px = ZTD_STICKER_PX;
	if (target_px > 200) target_px = 200;
	if (max_frames <= 0 || max_frames > 24) max_frames = 24;
	int step = ((int)total > max_frames) ? ((int)total + max_frames - 1) / max_frames : 1;
	int take = ((int)total + step - 1) / step;
	if (take > max_frames) take = max_frames;

	memset(out, 0, sizeof(*out));
	if (!anim_atlas_alloc(out, target_px, target_px, take)) {
		lottie_animation_destroy(anim);
		return false;
	}
	int fms = (int)((1000.0 / fps) * step);
	if (fms < 20) fms = 33;
	cairo_surface_flush(out->atlas);
	uint32_t *adst = (uint32_t *)cairo_image_surface_get_data(out->atlas);
	int astride = cairo_image_surface_get_stride(out->atlas) / 4;
	uint32_t *tmp = malloc((size_t)out->frame_w * (size_t)out->frame_h * 4u);
	if (!tmp) {
		cairo_surface_destroy(out->atlas);
		memset(out, 0, sizeof(*out));
		lottie_animation_destroy(anim);
		return false;
	}
	for (int i = 0; i < take; i++) {
		size_t fidx = (size_t)(i * step);
		if (fidx >= total) fidx = total - 1;
		memset(tmp, 0, (size_t)out->frame_w * (size_t)out->frame_h * 4u);
		lottie_animation_render(anim, fidx, tmp, (size_t)out->frame_w, (size_t)out->frame_h, (size_t)out->frame_w * 4u);
		int cx = (i % out->cols) * out->frame_w;
		int cy = (i / out->cols) * out->frame_h;
		for (int y = 0; y < out->frame_h; y++) {
			memcpy(adst + (cy + y) * astride + cx, tmp + y * out->frame_w, (size_t)out->frame_w * 4u);
		}
		out->frame_ms[i] = fms;
		out->total_ms += fms;
	}
	free(tmp);
	cairo_surface_mark_dirty(out->atlas);
	lottie_animation_destroy(anim);
	return true;
}
#endif

static bool decode_anim_file(const char *path, int format_type, int target_px, int max_frames, struct ztd_anim *out) {
#ifdef HAVE_RLOTTIE
	if (format_type == 3) return decode_anim_lottie(path, target_px, max_frames, out);
#endif
	if (format_type == 1) {
		cairo_surface_t *s = decode_pixbuf_to_cairo(path, target_px);
		if (!s) return false;
		memset(out, 0, sizeof(*out));
		out->atlas = s;
		out->frame_w = cairo_image_surface_get_width(s);
		out->frame_h = cairo_image_surface_get_height(s);
		out->cols = out->rows = out->n_frames = 1;
		out->frame_ms[0] = 1000;
		out->total_ms = 1000;
		return true;
	}
	if (strstr(path, ".webp") && decode_anim_webp(path, target_px, max_frames, out)) return true;
	if (decode_anim_ffmpeg(path, target_px, max_frames, out)) return true;
	cairo_surface_t *s = decode_pixbuf_to_cairo(path, target_px);
	if (!s) return false;
	memset(out, 0, sizeof(*out));
	out->atlas = s;
	out->frame_w = cairo_image_surface_get_width(s);
	out->frame_h = cairo_image_surface_get_height(s);
	out->cols = out->rows = out->n_frames = 1;
	out->frame_ms[0] = 1000;
	out->total_ms = 1000;
	return true;
}

static size_t surface_bytes(cairo_surface_t *s) {
	if (!s) return 0;
	return (size_t)cairo_image_surface_get_stride(s) * (size_t)cairo_image_surface_get_height(s);
}

static void enqueue_job_locked(const struct media_job *j) {
	if (g_q_count >= MAX_JOB_QUEUE) return;
	g_queue[g_q_tail] = *j;
	g_q_tail = (g_q_tail + 1) % MAX_JOB_QUEUE;
	g_q_count++;
	pthread_cond_signal(&g_cond);
}

static void *worker_main(void *arg) {
	(void)arg;
	char av_dir[512];
	platform_avatar_dir(av_dir, sizeof(av_dir));
	for (;;) {
		struct media_job job;
		pthread_mutex_lock(&g_lock);
		while (g_q_count == 0 && !g_stop) pthread_cond_wait(&g_cond, &g_lock);
		if (g_stop && g_q_count == 0) {
			pthread_mutex_unlock(&g_lock);
			break;
		}
		job = g_queue[g_q_head];
		g_q_head = (g_q_head + 1) % MAX_JOB_QUEUE;
		g_q_count--;
		pthread_mutex_unlock(&g_lock);

		if (job.kind == JOB_AVATAR) {
			char path[720];
			snprintf(path, sizeof(path), "%s/%s_%s_%s.png", av_dir, job.a, job.b, job.c);
			bool ok = (access(path, R_OK) == 0);
			if (!ok) {
				char url[320];
				snprintf(url, sizeof(url), "https://cdn.discordapp.com/%s/%s/%s.png?size=128", job.a, job.b, job.c);
				ok = download_file(url, path);
			}
			cairo_surface_t *surf = ok ? decode_pixbuf_to_cairo(path, 96) : NULL;
			pthread_mutex_lock(&g_lock);
			for (int i = 0; i < g_n_avatars; i++) {
				if (strcmp(g_avatars[i].key, job.key) == 0) {
					g_avatars[i].pending = false;
					if (surf) { g_avatars[i].surf = surf; g_avatars[i].failed = false; g_rev++; surf = NULL; }
					else g_avatars[i].failed = true;
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			if (surf) cairo_surface_destroy(surf);
		} else if (job.kind == JOB_IMAGE) {
			char path[720];
			bool ok = media_download_to_cache(job.b, path, sizeof(path));
			cairo_surface_t *surf = ok ? decode_pixbuf_to_cairo(path, job.target_px) : NULL;
			size_t b = surface_bytes(surf);
			pthread_mutex_lock(&g_lock);
			if (surf) evict_mem_locked(b);
			for (int i = 0; i < g_n_imgs; i++) {
				if (strcmp(g_imgs[i].key, job.key) == 0) {
					g_imgs[i].pending = false;
					snprintf(g_imgs[i].path, sizeof(g_imgs[i].path), "%s", ok ? path : "");
					if (surf) {
						g_imgs[i].surf = surf;
						g_imgs[i].rev = g_next_surf_rev++;
						g_imgs[i].mem_bytes = b;
						g_imgs[i].last_used = g_tick++;
						g_mem_bytes += b;
						g_rev++;
						surf = NULL;
					} else g_imgs[i].failed = true;
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			if (surf) cairo_surface_destroy(surf);
			prune_disk_cache();
		} else if (job.kind == JOB_ANIM || job.kind == JOB_STICKER_ANIM) {
			char path[720];
			bool ok = media_download_to_cache(job.b, path, sizeof(path));
			struct ztd_anim a;
			memset(&a, 0, sizeof(a));
			if (ok) ok = decode_anim_file(path, job.format_type, job.target_px, job.max_frames, &a);
			size_t b = ok ? surface_bytes(a.atlas) : 0;
			pthread_mutex_lock(&g_lock);
			if (ok) evict_mem_locked(b);
			for (int i = 0; i < g_n_anims; i++) {
				if (strcmp(g_anims[i].key, job.key) == 0) {
					g_anims[i].pending = false;
					if (ok) {
						a.rev = g_next_surf_rev++;
						g_anims[i].anim = a;
						g_anims[i].mem_bytes = b;
						g_anims[i].last_used = g_tick++;
						g_mem_bytes += b;
						g_rev++;
						ok = false;
					} else g_anims[i].failed = true;
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			if (ok && a.atlas) cairo_surface_destroy(a.atlas);
			prune_disk_cache();
		} else if (job.kind == JOB_LOCAL_THUMB) {
			cairo_surface_t *surf = decode_pixbuf_to_cairo(job.b, job.target_px);
			size_t b = surface_bytes(surf);
			pthread_mutex_lock(&g_lock);
			if (surf) evict_mem_locked(b);
			for (int i = 0; i < g_n_thumbs; i++) {
				if (strcmp(g_thumbs[i].key, job.key) == 0) {
					g_thumbs[i].pending = false;
					if (surf) {
						g_thumbs[i].surf = surf;
						g_thumbs[i].rev = g_next_surf_rev++;
						g_thumbs[i].mem_bytes = b;
						g_thumbs[i].last_used = g_tick++;
						g_mem_bytes += b;
						g_rev++;
						surf = NULL;
					} else g_thumbs[i].failed = true;
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			if (surf) cairo_surface_destroy(surf);
		}
		store_wake_ui();
	}
	return NULL;
}

void media_init(void) {
	pthread_mutex_lock(&g_lock);
	if (!g_running) {
		g_stop = false;
		g_running = true;
		for (int i = 0; i < 2; i++) {
			if (pthread_create(&g_workers[i], NULL, worker_main, NULL) != 0) {
				if (i == 0) g_running = false;
			}
		}
	}
	pthread_mutex_unlock(&g_lock);
}

void media_shutdown(void) {
	pthread_mutex_lock(&g_lock);
	g_stop = true;
	pthread_cond_broadcast(&g_cond);
	bool run = g_running;
	g_running = false;
	pthread_mutex_unlock(&g_lock);
	if (run) {
		for (int i = 0; i < 2; i++) pthread_join(g_workers[i], NULL);
	}
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < g_n_avatars; i++) if (g_avatars[i].surf) cairo_surface_destroy(g_avatars[i].surf);
	for (int i = 0; i < g_n_imgs; i++) if (g_imgs[i].surf) cairo_surface_destroy(g_imgs[i].surf);
	for (int i = 0; i < g_n_anims; i++) if (g_anims[i].anim.atlas) cairo_surface_destroy(g_anims[i].anim.atlas);
	for (int i = 0; i < g_n_thumbs; i++) if (g_thumbs[i].surf) cairo_surface_destroy(g_thumbs[i].surf);
	memset(g_avatars, 0, sizeof(g_avatars));
	memset(g_imgs, 0, sizeof(g_imgs));
	memset(g_anims, 0, sizeof(g_anims));
	memset(g_thumbs, 0, sizeof(g_thumbs));
	g_n_avatars = g_n_imgs = g_n_anims = g_n_thumbs = 0;
	g_mem_bytes = 0;
	pthread_mutex_unlock(&g_lock);
}

cairo_surface_t *media_avatar_get(const char *kind, const char *id, const char *hash) {
	if (!kind || !id || !id[0] || !hash || !hash[0]) return NULL;
	char key[160];
	snprintf(key, sizeof(key), "%s:%s:%s", kind, id, hash);
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < g_n_avatars; i++) {
		if (strcmp(g_avatars[i].key, key) == 0) {
			cairo_surface_t *s = g_avatars[i].surf;
			pthread_mutex_unlock(&g_lock);
			return s;
		}
	}
	if (g_n_avatars < MAX_AVATAR_CACHE) {
		struct avatar_entry *e = &g_avatars[g_n_avatars++];
		snprintf(e->key, sizeof(e->key), "%s", key);
		e->surf = NULL; e->pending = true; e->failed = false;
		struct media_job j;
		memset(&j, 0, sizeof(j));
		j.kind = JOB_AVATAR;
		snprintf(j.a, sizeof(j.a), "%s", kind);
		snprintf(j.b, sizeof(j.b), "%s", id);
		snprintf(j.c, sizeof(j.c), "%s", hash);
		snprintf(j.key, sizeof(j.key), "%s", key);
		enqueue_job_locked(&j);
	}
	pthread_mutex_unlock(&g_lock);
	return NULL;
}

bool media_draw_avatar(cairo_t *cr, const char *kind, const char *id, const char *hash, double x, double y, double size) {
	cairo_surface_t *s = media_avatar_get(kind, id, hash);
	if (!s) return false;
	zmc_picture(cr, s, x, y, size);
	return true;
}

cairo_surface_t *media_image_get(const char *url, int max_px, unsigned *rev_out) {
	if (!url || !url[0]) return NULL;
	int cap = media_viewport_max_px();
	if (max_px <= 0 || max_px > cap) max_px = cap;
	char key[544];
	snprintf(key, sizeof(key), "%d:%s", max_px, url);

	pthread_mutex_lock(&g_lock);
	int free_slot = -1;
	for (int i = 0; i < g_n_imgs; i++) {
		if (!g_imgs[i].key[0]) { if (free_slot < 0) free_slot = i; continue; }
		if (strcmp(g_imgs[i].key, key) == 0) {
			g_imgs[i].last_used = g_tick++;
			if (rev_out) *rev_out = g_imgs[i].rev;
			cairo_surface_t *s = g_imgs[i].surf;
			pthread_mutex_unlock(&g_lock);
			return s;
		}
	}
	int slot = free_slot;
	if (slot < 0 && g_n_imgs < MAX_IMG_CACHE) slot = g_n_imgs++;
	if (slot < 0) {
		uint64_t best_t = UINT64_MAX;
		for (int i = 0; i < g_n_imgs; i++) {
			if (!g_imgs[i].pending && g_imgs[i].last_used < best_t) {
				best_t = g_imgs[i].last_used;
				slot = i;
			}
		}
	}
	if (slot >= 0) {
		if (g_imgs[slot].surf) {
			cairo_surface_destroy(g_imgs[slot].surf);
			g_mem_bytes -= g_imgs[slot].mem_bytes;
		}
		memset(&g_imgs[slot], 0, sizeof(g_imgs[slot]));
		snprintf(g_imgs[slot].key, sizeof(g_imgs[slot].key), "%s", key);
		snprintf(g_imgs[slot].url, sizeof(g_imgs[slot].url), "%s", url);
		g_imgs[slot].max_px = max_px;
		g_imgs[slot].pending = true;
		g_imgs[slot].last_used = g_tick++;
		struct media_job j;
		memset(&j, 0, sizeof(j));
		j.kind = JOB_IMAGE;
		snprintf(j.b, sizeof(j.b), "%s", url);
		snprintf(j.key, sizeof(j.key), "%s", key);
		j.target_px = max_px;
		enqueue_job_locked(&j);
	}
	pthread_mutex_unlock(&g_lock);
	return NULL;
}

cairo_surface_t *media_image_get_sync_path(const char *url, char *path_out, size_t path_n) {
	char p[720];
	cache_path_for_url(url, p, sizeof(p));
	if (access(p, R_OK) == 0 && path_out) snprintf(path_out, path_n, "%s", p);
	return media_image_get(url, media_viewport_max_px(), NULL);
}

static bool anim_lookup_or_queue(const char *key, const char *url, int format_type, int target_px, int max_frames, struct ztd_anim *out) {
	pthread_mutex_lock(&g_lock);
	int free_slot = -1;
	for (int i = 0; i < g_n_anims; i++) {
		if (!g_anims[i].key[0]) { if (free_slot < 0) free_slot = i; continue; }
		if (strcmp(g_anims[i].key, key) == 0) {
			g_anims[i].last_used = g_tick++;
			if (g_anims[i].anim.atlas) {
				if (out) *out = g_anims[i].anim;
				pthread_mutex_unlock(&g_lock);
				return true;
			}
			pthread_mutex_unlock(&g_lock);
			return false;
		}
	}
	int slot = free_slot;
	if (slot < 0 && g_n_anims < MAX_ANIM_CACHE) slot = g_n_anims++;
	if (slot < 0) {
		uint64_t best_t = UINT64_MAX;
		for (int i = 0; i < g_n_anims; i++) {
			if (!g_anims[i].pending && g_anims[i].last_used < best_t) {
				best_t = g_anims[i].last_used;
				slot = i;
			}
		}
	}
	if (slot >= 0) {
		if (g_anims[slot].anim.atlas) {
			cairo_surface_destroy(g_anims[slot].anim.atlas);
			g_mem_bytes -= g_anims[slot].mem_bytes;
		}
		memset(&g_anims[slot], 0, sizeof(g_anims[slot]));
		snprintf(g_anims[slot].key, sizeof(g_anims[slot].key), "%s", key);
		g_anims[slot].pending = true;
		g_anims[slot].last_used = g_tick++;
		struct media_job j;
		memset(&j, 0, sizeof(j));
		j.kind = format_type ? JOB_STICKER_ANIM : JOB_ANIM;
		snprintf(j.b, sizeof(j.b), "%s", url);
		snprintf(j.key, sizeof(j.key), "%s", key);
		j.format_type = format_type;
		j.target_px = target_px;
		j.max_frames = max_frames;
		enqueue_job_locked(&j);
	}
	pthread_mutex_unlock(&g_lock);
	return false;
}

bool media_anim_get(const char *url, int target_px, int max_frames, struct ztd_anim *out) {
	if (!url || !url[0]) return false;
	if (target_px <= 0) target_px = 160;
	if (max_frames <= 0) max_frames = 20;
	char key[544];
	snprintf(key, sizeof(key), "a:%d:%s", target_px, url);
	return anim_lookup_or_queue(key, url, 0, target_px, max_frames, out);
}

bool media_anim_sticker_get(const struct ztd_sticker *stk, int target_px, struct ztd_anim *out) {
	if (!stk || !stk->id[0]) return false;
	if (target_px <= 0) target_px = ZTD_STICKER_PX;
	char url[256];
	if (stk->format_type == 3) {
		snprintf(url, sizeof(url), "https://cdn.discordapp.com/stickers/%s.json", stk->id);
	} else if (stk->format_type == 4) {
		snprintf(url, sizeof(url), "https://media.discordapp.net/stickers/%s.gif?size=160", stk->id);
	} else {
		snprintf(url, sizeof(url), "https://media.discordapp.net/stickers/%s.png?size=160", stk->id);
	}
	char key[544];
	snprintf(key, sizeof(key), "s%d:%d:%s", stk->format_type, target_px, stk->id);
	return anim_lookup_or_queue(key, url, stk->format_type, target_px, 24, out);
}

bool media_anim_rect(const struct ztd_anim *a, uint64_t now_ms, double *ox, double *oy, double *ow, double *oh) {
	if (!a || !a->atlas || a->n_frames <= 0 || a->frame_w <= 0 || a->frame_h <= 0) return false;
	int idx = 0;
	if (a->n_frames > 1 && a->total_ms > 0) {
		int t = (int)(now_ms % (uint64_t)a->total_ms);
		int acc = 0;
		for (int i = 0; i < a->n_frames; i++) {
			acc += a->frame_ms[i];
			if (t < acc) { idx = i; break; }
		}
	}
	int col = idx % a->cols;
	int row = idx / a->cols;
	if (ox) *ox = (double)(col * a->frame_w);
	if (oy) *oy = (double)(row * a->frame_h);
	if (ow) *ow = (double)a->frame_w;
	if (oh) *oh = (double)a->frame_h;
	return true;
}

cairo_surface_t *media_local_thumb_get(const char *path, int max_px) {
	if (!path || !path[0]) return NULL;
	if (max_px <= 0) max_px = 96;
	char key[544];
	snprintf(key, sizeof(key), "t:%d:%s", max_px, path);
	pthread_mutex_lock(&g_lock);
	int free_slot = -1;
	for (int i = 0; i < g_n_thumbs; i++) {
		if (!g_thumbs[i].key[0]) { if (free_slot < 0) free_slot = i; continue; }
		if (strcmp(g_thumbs[i].key, key) == 0) {
			g_thumbs[i].last_used = g_tick++;
			cairo_surface_t *s = g_thumbs[i].surf;
			pthread_mutex_unlock(&g_lock);
			return s;
		}
	}
	int slot = free_slot;
	if (slot < 0 && g_n_thumbs < MAX_THUMB_CACHE) slot = g_n_thumbs++;
	if (slot < 0) {
		uint64_t best_t = UINT64_MAX;
		for (int i = 0; i < g_n_thumbs; i++) {
			if (!g_thumbs[i].pending && g_thumbs[i].last_used < best_t) {
				best_t = g_thumbs[i].last_used;
				slot = i;
			}
		}
	}
	if (slot >= 0) {
		if (g_thumbs[slot].surf) {
			cairo_surface_destroy(g_thumbs[slot].surf);
			g_mem_bytes -= g_thumbs[slot].mem_bytes;
		}
		memset(&g_thumbs[slot], 0, sizeof(g_thumbs[slot]));
		snprintf(g_thumbs[slot].key, sizeof(g_thumbs[slot].key), "%s", key);
		g_thumbs[slot].pending = true;
		g_thumbs[slot].last_used = g_tick++;
		struct media_job j;
		memset(&j, 0, sizeof(j));
		j.kind = JOB_LOCAL_THUMB;
		snprintf(j.b, sizeof(j.b), "%s", path);
		snprintf(j.key, sizeof(j.key), "%s", key);
		j.target_px = max_px;
		enqueue_job_locked(&j);
	}
	pthread_mutex_unlock(&g_lock);
	return NULL;
}

bool media_save_to_downloads(const char *url_or_path, const char *filename, char *out_path, size_t out_n) {
	if (!url_or_path || !url_or_path[0]) return false;
	char src_path[720];
	if (strncmp(url_or_path, "http://", 7) == 0 || strncmp(url_or_path, "https://", 8) == 0) {
		if (!media_download_to_cache(url_or_path, src_path, sizeof(src_path))) return false;
	} else {
		snprintf(src_path, sizeof(src_path), "%s", url_or_path);
	}
	char base[160];
	if (filename && filename[0]) {
		const char *sl = strrchr(filename, '/');
		snprintf(base, sizeof(base), "%s", sl ? sl + 1 : filename);
	} else {
		snprintf(base, sizeof(base), "discord_%llu.bin", (unsigned long long)platform_now_ms());
	}
	for (char *p = base; *p; p++) {
		if (*p == '/' || *p == '\\' || (unsigned char)*p < 32) *p = '_';
	}
	char ddir[512];
	platform_downloads_dir(ddir, sizeof(ddir));
	char dst[768];
	snprintf(dst, sizeof(dst), "%s/%s", ddir, base);

	FILE *in = fopen(src_path, "rb");
	if (!in) return false;
	FILE *out = fopen(dst, "wb");
	if (!out) { fclose(in); return false; }
	uint8_t buf[32768];
	size_t n;
	bool ok = true;
	while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
		if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
	}
	fclose(in);
	fclose(out);
	if (!ok) { unlink(dst); return false; }
	if (out_path) snprintf(out_path, out_n, "%s", dst);
	return true;
}

uint64_t media_revision(void) {
	pthread_mutex_lock(&g_lock);
	uint64_t r = g_rev;
	pthread_mutex_unlock(&g_lock);
	return r;
}
