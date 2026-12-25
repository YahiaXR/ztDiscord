#include "ztdiscord.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <malloc.h>
#include <math.h>
#include <png.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <jpeglib.h>

#include <curl/curl.h>
#include <webp/decode.h>
#include <webp/demux.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
#ifdef HAVE_RLOTTIE
#include <rlottie_capi.h>
#endif

#define MAX_AVATAR_CACHE 256
#define MAX_IMG_CACHE 48
#define MAX_ANIM_CACHE 24
#define MAX_THUMB_CACHE 48
#define MAX_JOB_QUEUE 192
#define MAX_CPU_MEDIA_BYTES (4u * 1024u * 1024u)
#define MAX_ANIM_ATLAS_BYTES (2u * 1024u * 1024u)
#define MAX_MEDIA_DISK_BYTES (60ULL * 1024ULL * 1024ULL)
#define MAX_AVATAR_DISK_BYTES (30ULL * 1024ULL * 1024ULL)
#define MAX_AVATAR_PX 64
#define MAX_ATLAS_DIM 2048

#define AV_ATLAS_W 1024
#define AV_ATLAS_H 512
#define AV_ATLAS_SLOT_PX 64
#define AV_ATLAS_COLS (AV_ATLAS_W / AV_ATLAS_SLOT_PX)
#define AV_ATLAS_ROWS (AV_ATLAS_H / AV_ATLAS_SLOT_PX)
#define AV_ATLAS_SLOTS (AV_ATLAS_COLS * AV_ATLAS_ROWS)

struct ztd_raw_buf {
	uint8_t *pixels;
	int w, h;
	int stride;
	int fmt; /* GPU_FMT_RGB565 or GPU_FMT_RGBA8 */
	size_t bytes;
};

enum media_job_kind {
	JOB_AVATAR = 1,
	JOB_IMAGE,
	JOB_ANIM,
	JOB_STICKER_ANIM,
	JOB_LOCAL_THUMB,
};

struct avatar_entry {
	char key[160];
	struct ztd_raw_buf raw;
	uint64_t last_used;
	bool pending;
	bool failed;
};

struct av_atlas_slot {
	char key[160];
	uint64_t last_used;
	uint64_t used_frame;
	bool used;
};

struct img_entry {
	char key[544];
	char url[512];
	char path[720];
	int max_px;
	struct ztd_raw_buf raw;
	gpu_tex_t tex;
	int tex_w;
	int tex_h;
	uint64_t last_used;
	uint64_t frame_gen;
	bool pending;
	bool failed;
};

struct anim_entry {
	char key[544];
	struct ztd_raw_buf raw;
	struct ztd_anim anim;
	uint64_t last_used;
	uint64_t frame_gen;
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

static gpu_tex_t g_av_atlas_tex = 0;
static struct av_atlas_slot g_av_slots[AV_ATLAS_SLOTS];
static uint64_t g_av_tick = 1;

static struct media_job g_queue[MAX_JOB_QUEUE];
static int g_q_head = 0, g_q_tail = 0, g_q_count = 0;
static bool g_running = false;
static bool g_stop = false;
static pthread_t g_workers[2];
static uint64_t g_rev = 1;
static uint64_t g_tick = 1;
static uint64_t g_frame_gen = 0;
static size_t g_mem_bytes = 0;
static uint64_t g_last_prune_ms = 0;

static inline uint16_t pack_rgb565(uint32_t r, uint32_t g, uint32_t b) {
	return (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

static inline uint32_t pack_rgba8(uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
	return (a << 24) | (b << 16) | (g << 8) | r;
}

static bool raw_buf_alloc(struct ztd_raw_buf *b, int w, int h, int fmt) {
	memset(b, 0, sizeof(*b));
	if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return false;
	int bpp = (fmt == GPU_FMT_RGB565) ? 2 : 4;
	size_t stride = ((size_t)w * (size_t)bpp + 3u) & ~3u;
	size_t bytes = stride * (size_t)h;
	if (bytes == 0 || bytes > 16u * 1024u * 1024u) return false;
	uint8_t *px = calloc(1, bytes);
	if (!px) return false;
	b->pixels = px;
	b->w = w;
	b->h = h;
	b->stride = (int)stride;
	b->fmt = fmt;
	b->bytes = bytes;
	return true;
}

static void raw_buf_free(struct ztd_raw_buf *b) {
	if (!b) return;
	free(b->pixels);
	memset(b, 0, sizeof(*b));
}

static void sub_mem_locked(size_t b) {
	if (b >= g_mem_bytes) g_mem_bytes = 0;
	else g_mem_bytes -= b;
}

static bool evict_cpu_one_locked(bool include_avatars) {
	int best_kind = 0, best_idx = -1;
	uint64_t best_t = UINT64_MAX;
	for (int i = 0; i < g_n_imgs; i++) {
		if (g_imgs[i].raw.pixels && g_imgs[i].last_used < best_t) {
			best_t = g_imgs[i].last_used; best_kind = 1; best_idx = i;
		}
	}
	for (int i = 0; i < g_n_anims; i++) {
		if (g_anims[i].raw.pixels && g_anims[i].last_used < best_t) {
			best_t = g_anims[i].last_used; best_kind = 2; best_idx = i;
		}
	}
	for (int i = 0; i < g_n_thumbs; i++) {
		if (g_thumbs[i].raw.pixels && g_thumbs[i].last_used < best_t) {
			best_t = g_thumbs[i].last_used; best_kind = 3; best_idx = i;
		}
	}
	if (include_avatars) {
		for (int i = 0; i < g_n_avatars; i++) {
			if (g_avatars[i].raw.pixels && g_avatars[i].last_used < best_t) {
				best_t = g_avatars[i].last_used; best_kind = 4; best_idx = i;
			}
		}
	}
	if (best_idx < 0) return false;
	if (best_kind == 1) {
		sub_mem_locked(g_imgs[best_idx].raw.bytes);
		raw_buf_free(&g_imgs[best_idx].raw);
		if (!g_imgs[best_idx].tex) g_imgs[best_idx].key[0] = '\0';
	} else if (best_kind == 2) {
		sub_mem_locked(g_anims[best_idx].raw.bytes);
		raw_buf_free(&g_anims[best_idx].raw);
		if (!g_anims[best_idx].anim.tex) {
			memset(&g_anims[best_idx].anim, 0, sizeof(g_anims[best_idx].anim));
			g_anims[best_idx].key[0] = '\0';
		}
	} else if (best_kind == 3) {
		sub_mem_locked(g_thumbs[best_idx].raw.bytes);
		raw_buf_free(&g_thumbs[best_idx].raw);
		if (!g_thumbs[best_idx].tex) g_thumbs[best_idx].key[0] = '\0';
	} else if (best_kind == 4) {
		sub_mem_locked(g_avatars[best_idx].raw.bytes);
		raw_buf_free(&g_avatars[best_idx].raw);
		g_avatars[best_idx].key[0] = '\0';
	}
	return true;
}

static void evict_mem_locked(size_t need) {
	while (g_mem_bytes + need > MAX_CPU_MEDIA_BYTES) {
		if (!evict_cpu_one_locked(false)) break;
	}
	while (g_mem_bytes + need > MAX_CPU_MEDIA_BYTES) {
		if (!evict_cpu_one_locked(true)) break;
	}
}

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

static bool download_file_curl(CURL *shared, const char *url, const char *dst) {
	if (!url || !url[0] || !dst || !dst[0]) return false;
	char tmp[800];
	int tn = snprintf(tmp, sizeof(tmp), "%s.%lu.part", dst, (unsigned long)pthread_self());
	if (tn < 0 || (size_t)tn >= sizeof(tmp)) return false;
	FILE *f = fopen(tmp, "wb");
	if (!f) return false;
	CURL *c = shared ? shared : curl_easy_init();
	if (!c) { fclose(f); unlink(tmp); return false; }
	if (shared) curl_easy_reset(c);
	curl_easy_setopt(c, CURLOPT_URL, url);
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, file_write_cb);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
	curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(c, CURLOPT_TIMEOUT, 25L);
	curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
	curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(c, CURLOPT_USERAGENT, ZTD_WEB_UA);
	CURLcode rc = curl_easy_perform(c);
	long code = 0;
	curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
	if (!shared) curl_easy_cleanup(c);
	fclose(f);
	if (rc != CURLE_OK || code < 200 || code >= 300) { unlink(tmp); return false; }
	if (rename(tmp, dst) != 0) { unlink(tmp); return false; }
	return true;
}

static bool download_to_cache_curl(CURL *shared, const char *url, char *path_out, size_t path_n) {
	if (!url || !url[0]) return false;
	char dst[720];
	cache_path_for_url(url, dst, sizeof(dst));
	struct stat st;
	if (stat(dst, &st) == 0 && st.st_size > 0) {
		if (path_out) snprintf(path_out, path_n, "%s", dst);
		return true;
	}
	if (!download_file_curl(shared, url, dst)) return false;
	if (path_out) snprintf(path_out, path_n, "%s", dst);
	return true;
}

bool media_download_to_cache(const char *url, char *path_out, size_t path_n) {
	return download_to_cache_curl(NULL, url, path_out, path_n);
}

struct disk_file {
	char path[1024];
	time_t mtime;
	off_t size;
};

static int cmp_disk_file(const void *a, const void *b) {
	const struct disk_file *fa = a, *fb = b;
	if (fa->mtime < fb->mtime) return -1;
	if (fa->mtime > fb->mtime) return 1;
	return 0;
}

static void prune_dir_limit(const char *dir, unsigned long long max_bytes) {
	DIR *d = opendir(dir);
	if (!d) return;
	int cap = 128, n = 0;
	struct disk_file *files = malloc((size_t)cap * sizeof(*files));
	if (!files) { closedir(d); return; }
	unsigned long long total = 0;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.' || strstr(de->d_name, ".part")) continue;
		char p[1024];
		int pn = snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
		if (pn < 0 || (size_t)pn >= sizeof(p)) continue;
		struct stat st;
		if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
		if (n >= cap) {
			cap *= 2;
			struct disk_file *nf = realloc(files, (size_t)cap * sizeof(*files));
			if (!nf) break;
			files = nf;
		}
		memcpy(files[n].path, p, (size_t)pn + 1);
		files[n].mtime = st.st_mtime;
		files[n].size = st.st_size;
		total += (unsigned long long)st.st_size;
		n++;
	}
	closedir(d);
	if (total > max_bytes && n > 0) {
		qsort(files, (size_t)n, sizeof(*files), cmp_disk_file);
		unsigned long long target = (max_bytes * 3ULL) / 4ULL;
		for (int i = 0; i < n && total > target; i++) {
			unlink(files[i].path);
			total -= (unsigned long long)files[i].size;
		}
	}
	free(files);
}

static void prune_disk_cache(void) {
	uint64_t now = platform_now_ms();
	pthread_mutex_lock(&g_lock);
	if (now - g_last_prune_ms < 60000) {
		pthread_mutex_unlock(&g_lock);
		return;
	}
	g_last_prune_ms = now;
	pthread_mutex_unlock(&g_lock);

	char mdir[512], adir[512];
	platform_media_dir(mdir, sizeof(mdir));
	platform_avatar_dir(adir, sizeof(adir));
	prune_dir_limit(mdir, MAX_MEDIA_DISK_BYTES);
	prune_dir_limit(adir, MAX_AVATAR_DISK_BYTES);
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

static void calc_fit_dims(int sw, int sh, int max_px, bool even_w, int *dw_out, int *dh_out) {
	int dw = sw, dh = sh;
	if (max_px > 0 && (dw > max_px || dh > max_px)) {
		if (dw >= dh) { dh = (int)((int64_t)sh * max_px / sw); dw = max_px; }
		else { dw = (int)((int64_t)sw * max_px / sh); dh = max_px; }
	}
	if (dw < 1) dw = 1;
	if (dh < 1) dh = 1;
	if (even_w && dw > 1 && (dw & 1)) dw &= ~1;
	*dw_out = dw;
	*dh_out = dh;
}

struct ztd_jpeg_err {
	struct jpeg_error_mgr pub;
	jmp_buf jmp;
};

static void ztd_jpeg_error_exit(j_common_ptr cinfo) {
	struct ztd_jpeg_err *err = (struct ztd_jpeg_err *)cinfo->err;
	longjmp(err->jmp, 1);
}

static void scale_rgb_row_to_565(const uint8_t *srow, int sw, int ch, uint16_t *drow, int dw) {
	for (int x = 0; x < dw; x++) {
		int sx = (int)((int64_t)x * sw / dw);
		const uint8_t *p = srow + sx * ch;
		uint32_t r = p[0], g = ch >= 3 ? p[1] : p[0], b = ch >= 3 ? p[2] : p[0];
		drow[x] = pack_rgb565(r, g, b);
	}
}

static void scale_rgb_row_to_rgba8(const uint8_t *srow, int sw, int ch, uint32_t *drow, int dw) {
	for (int x = 0; x < dw; x++) {
		int sx = (int)((int64_t)x * sw / dw);
		const uint8_t *p = srow + sx * ch;
		uint32_t r = p[0], g = ch >= 3 ? p[1] : p[0], b = ch >= 3 ? p[2] : p[0];
		uint32_t a = ch >= 4 ? p[3] : 255u;
		drow[x] = pack_rgba8(r, g, b, a);
	}
}

static bool decode_jpeg_raw(const char *path, int max_px, struct ztd_raw_buf *out) {
	memset(out, 0, sizeof(*out));
	FILE *volatile f = fopen(path, "rb");
	if (!f) return false;
	struct jpeg_decompress_struct cinfo;
	struct ztd_jpeg_err jerr;
	uint8_t *volatile rowbuf = NULL;
	volatile bool started = false;
	struct ztd_raw_buf rb_out;
	memset(&rb_out, 0, sizeof(rb_out));

	cinfo.err = jpeg_std_error(&jerr.pub);
	jerr.pub.error_exit = ztd_jpeg_error_exit;
	if (setjmp(jerr.jmp)) {
		if (started) jpeg_abort_decompress(&cinfo);
		jpeg_destroy_decompress(&cinfo);
		free(rowbuf);
		raw_buf_free(&rb_out);
		fclose(f);
		return false;
	}
	jpeg_create_decompress(&cinfo);
	jpeg_stdio_src(&cinfo, f);
	if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
		jpeg_destroy_decompress(&cinfo);
		fclose(f);
		return false;
	}
	int max_src = cinfo.image_width > cinfo.image_height ? (int)cinfo.image_width : (int)cinfo.image_height;
	int denom = 1;
	if (max_px > 0) {
		if (max_src >= max_px * 8) denom = 8;
		else if (max_src >= max_px * 4) denom = 4;
		else if (max_src >= max_px * 2) denom = 2;
	}
	cinfo.scale_num = 1;
	cinfo.scale_denom = (unsigned int)denom;
	cinfo.out_color_space = JCS_RGB;
	jpeg_start_decompress(&cinfo);
	started = true;

	int sw = (int)cinfo.output_width;
	int sh = (int)cinfo.output_height;
	int ch = cinfo.output_components;
	int dw = 0, dh = 0;
	calc_fit_dims(sw, sh, max_px, true, &dw, &dh);
	if (sw <= 0 || sh <= 0 || ch <= 0 || sw > 16384 || sh > 16384 ||
	    !raw_buf_alloc(&rb_out, dw, dh, GPU_FMT_RGB565)) {
		jpeg_abort_decompress(&cinfo);
		jpeg_destroy_decompress(&cinfo);
		fclose(f);
		return false;
	}
	rowbuf = malloc((size_t)sw * (size_t)ch);
	if (!rowbuf) {
		jpeg_abort_decompress(&cinfo);
		jpeg_destroy_decompress(&cinfo);
		raw_buf_free(&rb_out);
		fclose(f);
		return false;
	}
	int next_dy = 0;
	while ((int)cinfo.output_scanline < sh && next_dy < dh) {
		int cur_y = (int)cinfo.output_scanline;
		JSAMPROW rp = rowbuf;
		jpeg_read_scanlines(&cinfo, &rp, 1);
		while (next_dy < dh && (int)((int64_t)next_dy * sh / dh) == cur_y) {
			scale_rgb_row_to_565(rowbuf, sw, ch, (uint16_t *)(rb_out.pixels + next_dy * rb_out.stride), dw);
			next_dy++;
		}
	}
	if ((int)cinfo.output_scanline >= sh) jpeg_finish_decompress(&cinfo);
	else jpeg_abort_decompress(&cinfo);
	jpeg_destroy_decompress(&cinfo);
	free(rowbuf);
	fclose(f);
	*out = rb_out;
	return true;
}

static bool decode_png_raw(const char *path, int max_px, bool force_rgba, struct ztd_raw_buf *out) {
	memset(out, 0, sizeof(*out));
	FILE *volatile f = fopen(path, "rb");
	if (!f) return false;
	uint8_t sig[8];
	if (fread(sig, 1, 8, f) != 8 || png_sig_cmp(sig, 0, 8) != 0) { fclose(f); return false; }
	png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
	if (!png) { fclose(f); return false; }
	png_infop info = png_create_info_struct(png);
	if (!info) { png_destroy_read_struct(&png, NULL, NULL); fclose(f); return false; }

	uint8_t *volatile rowbuf = NULL;
	uint8_t *volatile fullbuf = NULL;
	png_bytep *volatile rows = NULL;
	struct ztd_raw_buf rb_out;
	memset(&rb_out, 0, sizeof(rb_out));

	if (setjmp(png_jmpbuf(png))) {
		png_destroy_read_struct(&png, &info, NULL);
		free(rows);
		free(fullbuf);
		free(rowbuf);
		raw_buf_free(&rb_out);
		fclose(f);
		return false;
	}

	png_init_io(png, f);
	png_set_sig_bytes(png, 8);
	png_read_info(png, info);

	png_uint_32 pw = 0, ph = 0;
	int bit_depth = 0, color_type = 0, interlace = 0;
	png_get_IHDR(png, info, &pw, &ph, &bit_depth, &color_type, &interlace, NULL, NULL);
	if (pw == 0 || ph == 0 || pw > 16384 || ph > 16384) {
		png_destroy_read_struct(&png, &info, NULL);
		fclose(f);
		return false;
	}
	bool has_alpha = ((color_type & PNG_COLOR_MASK_ALPHA) != 0) || (png_get_valid(png, info, PNG_INFO_tRNS) != 0);
	bool use_rgba = force_rgba || has_alpha;

	if (bit_depth == 16) png_set_strip_16(png);
	if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
	if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png);
	if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
	if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);
	if (use_rgba && !(color_type & PNG_COLOR_MASK_ALPHA) && !png_get_valid(png, info, PNG_INFO_tRNS)) {
		png_set_filler(png, 0xFF, PNG_FILLER_AFTER);
	}
	int passes = (interlace != PNG_INTERLACE_NONE) ? png_set_interlace_handling(png) : 1;
	png_read_update_info(png, info);

	size_t rb = png_get_rowbytes(png, info);
	int ch = (int)png_get_channels(png, info);
	int sw = (int)pw, sh = (int)ph;
	int dw = 0, dh = 0;
	calc_fit_dims(sw, sh, max_px, !use_rgba, &dw, &dh);

	if (!raw_buf_alloc(&rb_out, dw, dh, use_rgba ? GPU_FMT_RGBA8 : GPU_FMT_RGB565)) {
		png_destroy_read_struct(&png, &info, NULL);
		fclose(f);
		return false;
	}

	if (passes == 1) {
		rowbuf = malloc(rb);
		if (!rowbuf) longjmp(png_jmpbuf(png), 1);
		int next_dy = 0;
		for (int y = 0; y < sh; y++) {
			png_read_row(png, rowbuf, NULL);
			while (next_dy < dh && (int)((int64_t)next_dy * sh / dh) == y) {
				if (use_rgba) scale_rgb_row_to_rgba8(rowbuf, sw, ch, (uint32_t *)(rb_out.pixels + next_dy * rb_out.stride), dw);
				else scale_rgb_row_to_565(rowbuf, sw, ch, (uint16_t *)(rb_out.pixels + next_dy * rb_out.stride), dw);
				next_dy++;
			}
		}
		free(rowbuf);
		rowbuf = NULL;
	} else {
		if ((size_t)sw * (size_t)sh > 4096u * 4096u || rb > 65536u) longjmp(png_jmpbuf(png), 1);
		fullbuf = malloc(rb * (size_t)sh);
		rows = malloc(sizeof(png_bytep) * (size_t)sh);
		if (!fullbuf || !rows) longjmp(png_jmpbuf(png), 1);
		for (int y = 0; y < sh; y++) rows[y] = fullbuf + (size_t)y * rb;
		png_read_image(png, rows);
		for (int dy = 0; dy < dh; dy++) {
			int sy = (int)((int64_t)dy * sh / dh);
			if (use_rgba) scale_rgb_row_to_rgba8(rows[sy], sw, ch, (uint32_t *)(rb_out.pixels + dy * rb_out.stride), dw);
			else scale_rgb_row_to_565(rows[sy], sw, ch, (uint16_t *)(rb_out.pixels + dy * rb_out.stride), dw);
		}
		free(rows); rows = NULL;
		free(fullbuf); fullbuf = NULL;
	}
	png_destroy_read_struct(&png, &info, NULL);
	fclose(f);
	*out = rb_out;
	return true;
}

static bool decode_static_webp_raw(const char *path, int max_px, bool force_rgba, struct ztd_raw_buf *out) {
	memset(out, 0, sizeof(*out));
	size_t len = 0;
	uint8_t *buf = read_all_file(path, &len);
	if (!buf) return false;
	WebPDecoderConfig cfg;
	if (!WebPInitDecoderConfig(&cfg) ||
	    WebPGetFeatures(buf, len, &cfg.input) != VP8_STATUS_OK ||
	    cfg.input.width <= 0 || cfg.input.height <= 0) {
		free(buf);
		return false;
	}
	bool use_rgba = force_rgba || (cfg.input.has_alpha != 0);
	int dw = 0, dh = 0;
	calc_fit_dims(cfg.input.width, cfg.input.height, max_px, !use_rgba, &dw, &dh);
	cfg.options.use_scaling = 1;
	cfg.options.scaled_width = dw;
	cfg.options.scaled_height = dh;

	if (!raw_buf_alloc(out, dw, dh, use_rgba ? GPU_FMT_RGBA8 : GPU_FMT_RGB565)) {
		free(buf);
		return false;
	}
	if (use_rgba) {
		cfg.output.colorspace = MODE_RGBA;
		cfg.output.u.RGBA.rgba = out->pixels;
		cfg.output.u.RGBA.stride = out->stride;
		cfg.output.u.RGBA.size = out->bytes;
		cfg.output.is_external_memory = 1;
		VP8StatusCode st = WebPDecode(buf, len, &cfg);
		WebPFreeDecBuffer(&cfg.output);
		free(buf);
		if (st != VP8_STATUS_OK) { raw_buf_free(out); return false; }
	} else {
		size_t rstride = (size_t)dw * 3u;
		uint8_t *rgb = malloc(rstride * (size_t)dh);
		if (!rgb) { raw_buf_free(out); free(buf); return false; }
		cfg.output.colorspace = MODE_RGB;
		cfg.output.u.RGBA.rgba = rgb;
		cfg.output.u.RGBA.stride = (int)rstride;
		cfg.output.u.RGBA.size = rstride * (size_t)dh;
		cfg.output.is_external_memory = 1;
		VP8StatusCode st = WebPDecode(buf, len, &cfg);
		WebPFreeDecBuffer(&cfg.output);
		free(buf);
		if (st != VP8_STATUS_OK) { free(rgb); raw_buf_free(out); return false; }
		for (int y = 0; y < dh; y++) {
			scale_rgb_row_to_565(rgb + (size_t)y * rstride, dw, 3, (uint16_t *)(out->pixels + y * out->stride), dw);
		}
		free(rgb);
	}
	return true;
}

static bool decode_single_ffmpeg_raw(const char *path, int max_px, bool force_rgba, struct ztd_raw_buf *out) {
	memset(out, 0, sizeof(*out));
	AVFormatContext *fmt = NULL;
	if (avformat_open_input(&fmt, path, NULL, NULL) < 0) return false;
	if (avformat_find_stream_info(fmt, NULL) < 0) { avformat_close_input(&fmt); return false; }
	int vidx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	if (vidx < 0) { avformat_close_input(&fmt); return false; }
	AVStream *st = fmt->streams[vidx];
	const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
	AVCodecContext *ctx = codec ? avcodec_alloc_context3(codec) : NULL;
	if (!ctx) { avformat_close_input(&fmt); return false; }
	avcodec_parameters_to_context(ctx, st->codecpar);
	ctx->thread_count = 1;
	if (avcodec_open2(ctx, codec, NULL) < 0) {
		avcodec_free_context(&ctx);
		avformat_close_input(&fmt);
		return false;
	}
	AVPacket *pkt = av_packet_alloc();
	AVFrame *frm = av_frame_alloc();
	bool ok = false;
	bool got = false;
	while (av_read_frame(fmt, pkt) >= 0 && !got) {
		if (pkt->stream_index == vidx && avcodec_send_packet(ctx, pkt) == 0) {
			if (avcodec_receive_frame(ctx, frm) == 0) got = true;
		}
		av_packet_unref(pkt);
	}
	if (got && ctx->width > 0 && ctx->height > 0) {
		const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(ctx->pix_fmt);
		bool has_alpha = desc && ((desc->flags & AV_PIX_FMT_FLAG_ALPHA) || (desc->flags & AV_PIX_FMT_FLAG_PAL));
		bool use_rgba = force_rgba || has_alpha;
		int dw = 0, dh = 0;
		calc_fit_dims(ctx->width, ctx->height, max_px, !use_rgba, &dw, &dh);
		enum AVPixelFormat dst_pf = use_rgba ? AV_PIX_FMT_RGBA : AV_PIX_FMT_RGB565LE;
		struct SwsContext *sws = sws_getContext(ctx->width, ctx->height, ctx->pix_fmt,
			dw, dh, dst_pf, SWS_BILINEAR, NULL, NULL, NULL);
		if (sws && raw_buf_alloc(out, dw, dh, use_rgba ? GPU_FMT_RGBA8 : GPU_FMT_RGB565)) {
			uint8_t *dstp[4] = { out->pixels, NULL, NULL, NULL };
			int dsts[4] = { out->stride, 0, 0, 0 };
			sws_scale(sws, (const uint8_t *const *)frm->data, frm->linesize, 0, ctx->height, dstp, dsts);
			ok = true;
		}
		if (sws) sws_freeContext(sws);
	}
	av_frame_free(&frm);
	av_packet_free(&pkt);
	avcodec_free_context(&ctx);
	avformat_close_input(&fmt);
	return ok;
}

static bool decode_image_raw(const char *path, int max_px, bool force_rgba, struct ztd_raw_buf *out) {
	FILE *f = fopen(path, "rb");
	if (!f) return false;
	uint8_t hdr[12];
	size_t n = fread(hdr, 1, sizeof(hdr), f);
	fclose(f);
	if (n >= 3 && hdr[0] == 0xFF && hdr[1] == 0xD8 && hdr[2] == 0xFF) {
		if (!force_rgba) return decode_jpeg_raw(path, max_px, out);
		struct ztd_raw_buf tmp;
		if (!decode_jpeg_raw(path, max_px, &tmp)) return false;
		if (!raw_buf_alloc(out, tmp.w, tmp.h, GPU_FMT_RGBA8)) { raw_buf_free(&tmp); return false; }
		for (int y = 0; y < tmp.h; y++) {
			const uint16_t *sr = (const uint16_t *)(tmp.pixels + y * tmp.stride);
			uint32_t *dr = (uint32_t *)(out->pixels + y * out->stride);
			for (int x = 0; x < tmp.w; x++) {
				uint16_t p = sr[x];
				uint32_t r = ((p >> 11) & 0x1Fu) * 255u / 31u;
				uint32_t g = ((p >> 5) & 0x3Fu) * 255u / 63u;
				uint32_t b = (p & 0x1Fu) * 255u / 31u;
				dr[x] = pack_rgba8(r, g, b, 255u);
			}
		}
		raw_buf_free(&tmp);
		return true;
	}
	if (n >= 8 && hdr[0] == 0x89 && hdr[1] == 0x50 && hdr[2] == 0x4E && hdr[3] == 0x47 &&
	    hdr[4] == 0x0D && hdr[5] == 0x0A && hdr[6] == 0x1A && hdr[7] == 0x0A) {
		return decode_png_raw(path, max_px, force_rgba, out);
	}
	if (n >= 12 && memcmp(hdr, "RIFF", 4) == 0 && memcmp(hdr + 8, "WEBP", 4) == 0) {
		return decode_static_webp_raw(path, max_px, force_rgba, out);
	}
	if (decode_single_ffmpeg_raw(path, max_px, force_rgba, out)) return true;
	return decode_static_webp_raw(path, max_px, force_rgba, out);
}

static bool decode_avatar_raw(const char *path, struct ztd_raw_buf *out) {
	struct ztd_raw_buf src;
	if (!decode_image_raw(path, 128, true, &src)) return false;
	if (src.w == AV_ATLAS_SLOT_PX && src.h == AV_ATLAS_SLOT_PX && src.fmt == GPU_FMT_RGBA8) {
		*out = src;
		return true;
	}
	if (!raw_buf_alloc(out, AV_ATLAS_SLOT_PX, AV_ATLAS_SLOT_PX, GPU_FMT_RGBA8)) {
		raw_buf_free(&src);
		return false;
	}
	int side = src.w < src.h ? src.w : src.h;
	int ox = (src.w - side) / 2;
	int oy = (src.h - side) / 2;
	for (int dy = 0; dy < AV_ATLAS_SLOT_PX; dy++) {
		int sy = oy + (int)((int64_t)dy * side / AV_ATLAS_SLOT_PX);
		const uint32_t *srow = (const uint32_t *)(src.pixels + sy * src.stride);
		uint32_t *drow = (uint32_t *)(out->pixels + dy * out->stride);
		for (int dx = 0; dx < AV_ATLAS_SLOT_PX; dx++) {
			int sx = ox + (int)((int64_t)dx * side / AV_ATLAS_SLOT_PX);
			drow[dx] = srow[sx];
		}
	}
	raw_buf_free(&src);
	return true;
}

static size_t estimate_atlas_bytes(int fw, int fh, int n_frames, int bpp, int *cols_out, int *rows_out) {
	int cols = (int)ceil(sqrt((double)n_frames));
	if (cols < 1) cols = 1;
	while (cols * fw > MAX_ATLAS_DIM && cols > 1) cols--;
	int rows = (n_frames + cols - 1) / cols;
	size_t stride = ((size_t)cols * (size_t)fw * (size_t)bpp + 3u) & ~3u;
	if (cols_out) *cols_out = cols;
	if (rows_out) *rows_out = rows;
	return stride * (size_t)(rows * fh);
}

static bool anim_atlas_alloc_fmt(struct ztd_raw_buf *raw, struct ztd_anim *a, int fw, int fh, int n_frames, int fmt) {
	if (fw <= 0 || fh <= 0 || n_frames <= 0) return false;
	if (n_frames > 64) n_frames = 64;
	int bpp = (fmt == GPU_FMT_RGB565) ? 2 : 4;
	if (fmt == GPU_FMT_RGB565 && fw > 1 && (fw & 1)) fw &= ~1;
	int cols = 1, rows = 1;
	for (;;) {
		size_t bytes = estimate_atlas_bytes(fw, fh, n_frames, bpp, &cols, &rows);
		if (cols * fw <= MAX_ATLAS_DIM && rows * fh <= MAX_ATLAS_DIM && bytes <= MAX_ANIM_ATLAS_BYTES) break;
		if (fw > 64 || fh > 64) {
			double scale = sqrt((double)MAX_ANIM_ATLAS_BYTES / (double)(bytes > 0 ? bytes : 1));
			if (scale > 0.9) scale = 0.85;
			int nfw = (int)fmax(16, floor(fw * scale));
			int nfh = (int)fmax(16, floor(fh * scale));
			if (fmt == GPU_FMT_RGB565 && nfw > 1 && (nfw & 1)) nfw &= ~1;
			if (nfw < fw || nfh < fh) { fw = nfw; fh = nfh; continue; }
		}
		if (n_frames > 4) {
			n_frames = (n_frames * 3) / 4;
			if (n_frames < 1) n_frames = 1;
			continue;
		}
		if (fw <= 16 || fh <= 16) return false;
		fw = (fw > 32) ? (fw * 3) / 4 : 16;
		fh = (fh > 32) ? (fh * 3) / 4 : 16;
		if (fmt == GPU_FMT_RGB565 && fw > 1 && (fw & 1)) fw &= ~1;
	}
	if (!raw_buf_alloc(raw, cols * fw, rows * fh, fmt)) return false;
	a->tex = 0;
	a->w = raw->w;
	a->h = raw->h;
	a->frame_w = fw;
	a->frame_h = fh;
	a->cols = cols;
	a->rows = rows;
	a->n_frames = n_frames;
	a->total_ms = 0;
	return true;
}

static bool decode_anim_webp_raw(const char *path, int target_px, int max_frames, struct ztd_raw_buf *raw_out, struct ztd_anim *out) {
	size_t len = 0;
	uint8_t *buf = read_all_file(path, &len);
	if (!buf) return false;
	WebPData data = { buf, len };
	WebPAnimDecoderOptions opt;
	WebPAnimDecoderOptionsInit(&opt);
	opt.color_mode = MODE_RGBA;
	WebPAnimDecoder *dec = WebPAnimDecoderNew(&data, &opt);
	if (!dec) { free(buf); return false; }
	WebPAnimInfo info;
	if (!WebPAnimDecoderGetInfo(dec, &info) || info.canvas_width == 0 || info.canvas_height == 0 || info.frame_count == 0) {
		WebPAnimDecoderDelete(dec);
		free(buf);
		return false;
	}
	int sw = (int)info.canvas_width, sh = (int)info.canvas_height;
	int fw = 0, fh = 0;
	calc_fit_dims(sw, sh, target_px, false, &fw, &fh);
	if (max_frames <= 0 || max_frames > 24) max_frames = 24;
	int total = (int)info.frame_count;
	int step = (total > max_frames) ? (total + max_frames - 1) / max_frames : 1;
	int take = (total + step - 1) / step;
	if (take > max_frames) take = max_frames;

	memset(raw_out, 0, sizeof(*raw_out));
	memset(out, 0, sizeof(*out));
	if (!anim_atlas_alloc_fmt(raw_out, out, fw, fh, take, GPU_FMT_RGBA8)) {
		WebPAnimDecoderDelete(dec);
		free(buf);
		return false;
	}
	if (out->n_frames < take) {
		take = out->n_frames;
		step = (total > take) ? (total + take - 1) / take : 1;
	}
	uint32_t *adst = (uint32_t *)raw_out->pixels;
	int astride = raw_out->stride / 4;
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
			const uint32_t *src32 = (const uint32_t *)rgba;
			for (int y = 0; y < out->frame_h; y++) {
				int sy = (int)((int64_t)y * sh / out->frame_h);
				const uint32_t *srow = src32 + sy * sw;
				uint32_t *drow = fdst + y * astride;
				for (int x = 0; x < out->frame_w; x++) {
					int sx = (int)((int64_t)x * sw / out->frame_w);
					drow[x] = srow[sx];
				}
			}
			out->frame_ms[out_idx] = dur * step;
			out->total_ms += out->frame_ms[out_idx];
			out_idx++;
		}
		idx++;
	}
	out->n_frames = out_idx;
	WebPAnimDecoderDelete(dec);
	free(buf);
	if (out_idx <= 0) {
		raw_buf_free(raw_out);
		memset(out, 0, sizeof(*out));
		return false;
	}
	return true;
}

static bool decode_anim_ffmpeg_raw(const char *path, int target_px, int max_frames, struct ztd_raw_buf *raw_out, struct ztd_anim *out) {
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
	ctx->thread_count = 1;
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
	const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(ctx->pix_fmt);
	bool has_alpha = desc && ((desc->flags & AV_PIX_FMT_FLAG_ALPHA) || (desc->flags & AV_PIX_FMT_FLAG_PAL));
	int rfmt = has_alpha ? GPU_FMT_RGBA8 : GPU_FMT_RGB565;
	enum AVPixelFormat dst_pf = has_alpha ? AV_PIX_FMT_RGBA : AV_PIX_FMT_RGB565LE;
	int bpp = has_alpha ? 4 : 2;

	int fw = 0, fh = 0;
	calc_fit_dims(sw, sh, target_px, !has_alpha, &fw, &fh);
	if (max_frames <= 0 || max_frames > 24) max_frames = 24;

	int64_t est_total = st->nb_frames;
	if (est_total <= 0 && fmt->duration > 0 && st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0) {
		double secs = (double)fmt->duration / AV_TIME_BASE;
		double fps = av_q2d(st->avg_frame_rate);
		if (fps > 0.1 && fps < 120.0) est_total = (int64_t)(secs * fps);
	}
	int take = max_frames;
	if (est_total > 0 && est_total < take) take = (int)est_total;
	if (take < 1) take = 1;

	memset(raw_out, 0, sizeof(*raw_out));
	memset(out, 0, sizeof(*out));
	if (!anim_atlas_alloc_fmt(raw_out, out, fw, fh, take, rfmt)) {
		avcodec_free_context(&ctx);
		avformat_close_input(&fmt);
		return false;
	}
	take = out->n_frames;
	int step = (est_total > take) ? (int)((est_total + take - 1) / take) : 1;

	struct SwsContext *sws = sws_getContext(sw, sh, ctx->pix_fmt,
		out->frame_w, out->frame_h, dst_pf, SWS_BILINEAR, NULL, NULL, NULL);
	if (!sws) {
		raw_buf_free(raw_out);
		memset(out, 0, sizeof(*out));
		avcodec_free_context(&ctx);
		avformat_close_input(&fmt);
		return false;
	}

	AVPacket *pkt = av_packet_alloc();
	AVFrame *frm = av_frame_alloc();
	int64_t last_ms = -1, last_taken_ms = -1;
	int idx = 0, out_idx = 0;

	while (av_read_frame(fmt, pkt) >= 0 && out_idx < take) {
		if (pkt->stream_index == vidx && avcodec_send_packet(ctx, pkt) == 0) {
			while (avcodec_receive_frame(ctx, frm) == 0 && out_idx < take) {
				int64_t cur_ms = -1;
				int dur = 100;
				if (frm->best_effort_timestamp != AV_NOPTS_VALUE && st->time_base.den > 0) {
					cur_ms = (frm->best_effort_timestamp * st->time_base.num * 1000LL) / st->time_base.den;
					if (last_ms >= 0 && cur_ms > last_ms && cur_ms - last_ms < 2000) dur = (int)(cur_ms - last_ms);
					last_ms = cur_ms;
				}
				if (idx % step == 0) {
					int cx = (out_idx % out->cols) * out->frame_w;
					int cy = (out_idx / out->cols) * out->frame_h;
					uint8_t *cell = raw_out->pixels + cy * raw_out->stride + cx * bpp;
					uint8_t *dstp[4] = { cell, NULL, NULL, NULL };
					int dsts[4] = { raw_out->stride, 0, 0, 0 };
					sws_scale(sws, (const uint8_t *const *)frm->data, frm->linesize, 0, sh, dstp, dsts);
					int fd = dur * step;
					if (cur_ms >= 0 && last_taken_ms >= 0 && cur_ms > last_taken_ms && cur_ms - last_taken_ms < 4000) {
						fd = (int)(cur_ms - last_taken_ms);
					}
					if (cur_ms >= 0) last_taken_ms = cur_ms;
					if (fd < 20) fd = 80;
					out->frame_ms[out_idx] = fd;
					out->total_ms += fd;
					out_idx++;
				}
				idx++;
			}
		}
		av_packet_unref(pkt);
	}
	av_frame_free(&frm);
	av_packet_free(&pkt);
	sws_freeContext(sws);
	avcodec_free_context(&ctx);
	avformat_close_input(&fmt);

	if (out_idx <= 0) {
		raw_buf_free(raw_out);
		memset(out, 0, sizeof(*out));
		return false;
	}
	out->n_frames = out_idx;
	return true;
}

#ifdef HAVE_RLOTTIE
static bool decode_anim_lottie_raw(const char *path, int target_px, int max_frames, struct ztd_raw_buf *raw_out, struct ztd_anim *out) {
	Lottie_Animation *anim = lottie_animation_from_file(path);
	if (!anim) return false;
	size_t total = lottie_animation_get_totalframe(anim);
	double fps = lottie_animation_get_framerate(anim);
	if (total == 0 || fps <= 0) { lottie_animation_destroy(anim); return false; }
	if (target_px <= 0) target_px = ZTD_STICKER_PX;
	if (target_px > 200) target_px = 200;
	if (max_frames <= 0 || max_frames > 24) max_frames = 24;
	int step = ((int)total > max_frames) ? ((int)total + max_frames - 1) / max_frames : 1;
	int take = ((int)total + step - 1) / step;
	if (take > max_frames) take = max_frames;

	memset(raw_out, 0, sizeof(*raw_out));
	memset(out, 0, sizeof(*out));
	if (!anim_atlas_alloc_fmt(raw_out, out, target_px, target_px, take, GPU_FMT_RGBA8)) {
		lottie_animation_destroy(anim);
		return false;
	}
	if (out->n_frames < take) {
		take = out->n_frames;
		step = ((int)total > take) ? ((int)total + take - 1) / take : 1;
	}
	int fms = (int)((1000.0 / fps) * step);
	if (fms < 20) fms = 33;
	uint32_t *adst = (uint32_t *)raw_out->pixels;
	int astride = raw_out->stride / 4;
	uint32_t *tmp = malloc((size_t)out->frame_w * (size_t)out->frame_h * 4u);
	if (!tmp) {
		raw_buf_free(raw_out);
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
			const uint32_t *sr = tmp + y * out->frame_w;
			uint32_t *dr = adst + (cy + y) * astride + cx;
			for (int x = 0; x < out->frame_w; x++) {
				uint32_t p = sr[x];
				uint32_t a = (p >> 24) & 0xFFu;
				uint32_t r = (p >> 16) & 0xFFu;
				uint32_t g = (p >> 8) & 0xFFu;
				uint32_t b = p & 0xFFu;
				if (a > 0u && a < 255u) {
					r = (r * 255u + (a >> 1)) / a; if (r > 255u) r = 255u;
					g = (g * 255u + (a >> 1)) / a; if (g > 255u) g = 255u;
					b = (b * 255u + (a >> 1)) / a; if (b > 255u) b = 255u;
				}
				dr[x] = pack_rgba8(r, g, b, a);
			}
		}
		out->frame_ms[i] = fms;
		out->total_ms += fms;
	}
	free(tmp);
	lottie_animation_destroy(anim);
	return true;
}
#endif

static bool decode_anim_file_raw(const char *path, int format_type, int target_px, int max_frames,
	struct ztd_raw_buf *raw_out, struct ztd_anim *out) {
#ifdef HAVE_RLOTTIE
	if (format_type == 3) return decode_anim_lottie_raw(path, target_px, max_frames, raw_out, out);
#endif
	if (format_type == 1) {
		if (!decode_image_raw(path, target_px, false, raw_out)) return false;
		memset(out, 0, sizeof(*out));
		out->w = out->frame_w = raw_out->w;
		out->h = out->frame_h = raw_out->h;
		out->cols = out->rows = out->n_frames = 1;
		out->frame_ms[0] = 1000;
		out->total_ms = 1000;
		return true;
	}
	if (strstr(path, ".webp") && decode_anim_webp_raw(path, target_px, max_frames, raw_out, out)) return true;
	if (decode_anim_ffmpeg_raw(path, target_px, max_frames, raw_out, out)) return true;
	if (!decode_image_raw(path, target_px, false, raw_out)) return false;
	memset(out, 0, sizeof(*out));
	out->w = out->frame_w = raw_out->w;
	out->h = out->frame_h = raw_out->h;
	out->cols = out->rows = out->n_frames = 1;
	out->frame_ms[0] = 1000;
	out->total_ms = 1000;
	return true;
}

static bool enqueue_job_locked(const struct media_job *j) {
	if (g_q_count >= MAX_JOB_QUEUE) return false;
	g_queue[g_q_tail] = *j;
	g_q_tail = (g_q_tail + 1) % MAX_JOB_QUEUE;
	g_q_count++;
	pthread_cond_signal(&g_cond);
	return true;
}

static void utf8_first_initial(const char *s, char out[8]) {
	if (!s || !s[0]) { out[0] = '#'; out[1] = '\0'; return; }
	unsigned char c = (unsigned char)s[0];
	size_t n = 1;
	if ((c & 0xE0) == 0xC0) n = 2;
	else if ((c & 0xF0) == 0xE0) n = 3;
	else if ((c & 0xF8) == 0xF0) n = 4;
	size_t i = 0;
	for (; i < n && s[i]; i++) out[i] = s[i];
	out[i] = '\0';
	if (i == 1 && out[0] >= 'a' && out[0] <= 'z') out[0] -= 32;
}

static void *worker_main(void *arg) {
	(void)arg;
	CURL *curl = curl_easy_init();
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
			char path[1024];
			int pn = snprintf(path, sizeof(path), "%s/%s_%s_%s.png", av_dir, job.a, job.b, job.c);
			bool ok = (pn > 0 && (size_t)pn < sizeof(path) && access(path, R_OK) == 0);
			if (!ok && pn > 0 && (size_t)pn < sizeof(path)) {
				char url[800];
				int un = snprintf(url, sizeof(url), "https://cdn.discordapp.com/%s/%s/%s.png?size=64", job.a, job.b, job.c);
				if (un > 0 && (size_t)un < sizeof(url)) ok = download_file_curl(curl, url, path);
			}
			struct ztd_raw_buf raw;
			memset(&raw, 0, sizeof(raw));
			bool dec = ok && decode_avatar_raw(path, &raw);
			pthread_mutex_lock(&g_lock);
			if (dec) evict_mem_locked(raw.bytes);
			for (int i = 0; i < g_n_avatars; i++) {
				if (strcmp(g_avatars[i].key, job.key) == 0) {
					g_avatars[i].pending = false;
					if (dec) {
						sub_mem_locked(g_avatars[i].raw.bytes);
						raw_buf_free(&g_avatars[i].raw);
						g_avatars[i].raw = raw;
						g_avatars[i].last_used = g_tick++;
						g_avatars[i].failed = false;
						g_mem_bytes += raw.bytes;
						g_rev++;
						memset(&raw, 0, sizeof(raw));
					} else g_avatars[i].failed = true;
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			raw_buf_free(&raw);
			prune_disk_cache();
		} else if (job.kind == JOB_IMAGE) {
			char path[720];
			bool ok = download_to_cache_curl(curl, job.b, path, sizeof(path));
			struct ztd_raw_buf raw;
			memset(&raw, 0, sizeof(raw));
			bool dec = ok && decode_image_raw(path, job.target_px, false, &raw);
			pthread_mutex_lock(&g_lock);
			if (dec) evict_mem_locked(raw.bytes);
			for (int i = 0; i < g_n_imgs; i++) {
				if (strcmp(g_imgs[i].key, job.key) == 0) {
					g_imgs[i].pending = false;
					snprintf(g_imgs[i].path, sizeof(g_imgs[i].path), "%s", ok ? path : "");
					if (dec) {
						sub_mem_locked(g_imgs[i].raw.bytes);
						raw_buf_free(&g_imgs[i].raw);
						g_imgs[i].raw = raw;
						g_imgs[i].last_used = g_tick++;
						g_imgs[i].failed = false;
						g_mem_bytes += raw.bytes;
						g_rev++;
						memset(&raw, 0, sizeof(raw));
					} else g_imgs[i].failed = true;
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			raw_buf_free(&raw);
			prune_disk_cache();
		} else if (job.kind == JOB_ANIM || job.kind == JOB_STICKER_ANIM) {
			char path[720];
			bool ok = download_to_cache_curl(curl, job.b, path, sizeof(path));
			struct ztd_raw_buf raw;
			struct ztd_anim a;
			memset(&raw, 0, sizeof(raw));
			memset(&a, 0, sizeof(a));
			bool dec = ok && decode_anim_file_raw(path, job.format_type, job.target_px, job.max_frames, &raw, &a);
			pthread_mutex_lock(&g_lock);
			if (dec) evict_mem_locked(raw.bytes);
			for (int i = 0; i < g_n_anims; i++) {
				if (strcmp(g_anims[i].key, job.key) == 0) {
					g_anims[i].pending = false;
					if (dec) {
						sub_mem_locked(g_anims[i].raw.bytes);
						raw_buf_free(&g_anims[i].raw);
						g_anims[i].raw = raw;
						g_anims[i].anim = a;
						g_anims[i].last_used = g_tick++;
						g_anims[i].frame_gen = g_frame_gen;
						g_anims[i].failed = false;
						g_mem_bytes += raw.bytes;
						g_rev++;
						memset(&raw, 0, sizeof(raw));
					} else g_anims[i].failed = true;
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			raw_buf_free(&raw);
			prune_disk_cache();
		} else if (job.kind == JOB_LOCAL_THUMB) {
			struct ztd_raw_buf raw;
			memset(&raw, 0, sizeof(raw));
			bool dec = decode_image_raw(job.b, job.target_px, false, &raw);
			pthread_mutex_lock(&g_lock);
			if (dec) evict_mem_locked(raw.bytes);
			for (int i = 0; i < g_n_thumbs; i++) {
				if (strcmp(g_thumbs[i].key, job.key) == 0) {
					g_thumbs[i].pending = false;
					if (dec) {
						sub_mem_locked(g_thumbs[i].raw.bytes);
						raw_buf_free(&g_thumbs[i].raw);
						g_thumbs[i].raw = raw;
						g_thumbs[i].last_used = g_tick++;
						g_thumbs[i].failed = false;
						g_mem_bytes += raw.bytes;
						g_rev++;
						memset(&raw, 0, sizeof(raw));
					} else g_thumbs[i].failed = true;
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			raw_buf_free(&raw);
		}
		store_wake_ui();
	}
	if (curl) curl_easy_cleanup(curl);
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

void media_shutdown_gpu(void) {
	gpu_tex_t to_free[MAX_IMG_CACHE + MAX_THUMB_CACHE + MAX_ANIM_CACHE + 1];
	int nf = 0;

	pthread_mutex_lock(&g_lock);
	if (g_av_atlas_tex) {
		to_free[nf++] = g_av_atlas_tex;
		g_av_atlas_tex = 0;
	}
	memset(g_av_slots, 0, sizeof(g_av_slots));
	for (int i = 0; i < g_n_imgs; i++) {
		if (g_imgs[i].tex) { to_free[nf++] = g_imgs[i].tex; g_imgs[i].tex = 0; g_imgs[i].tex_w = g_imgs[i].tex_h = 0; }
	}
	for (int i = 0; i < g_n_thumbs; i++) {
		if (g_thumbs[i].tex) { to_free[nf++] = g_thumbs[i].tex; g_thumbs[i].tex = 0; g_thumbs[i].tex_w = g_thumbs[i].tex_h = 0; }
	}
	for (int i = 0; i < g_n_anims; i++) {
		if (g_anims[i].anim.tex) { to_free[nf++] = g_anims[i].anim.tex; g_anims[i].anim.tex = 0; }
	}
	pthread_mutex_unlock(&g_lock);

	for (int i = 0; i < nf; i++) gpu_tex_free(to_free[i]);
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
	media_shutdown_gpu();
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < g_n_avatars; i++) raw_buf_free(&g_avatars[i].raw);
	for (int i = 0; i < g_n_imgs; i++) raw_buf_free(&g_imgs[i].raw);
	for (int i = 0; i < g_n_anims; i++) raw_buf_free(&g_anims[i].raw);
	for (int i = 0; i < g_n_thumbs; i++) raw_buf_free(&g_thumbs[i].raw);
	memset(g_avatars, 0, sizeof(g_avatars));
	memset(g_imgs, 0, sizeof(g_imgs));
	memset(g_anims, 0, sizeof(g_anims));
	memset(g_thumbs, 0, sizeof(g_thumbs));
	g_n_avatars = g_n_imgs = g_n_anims = g_n_thumbs = 0;
	g_mem_bytes = 0;
	pthread_mutex_unlock(&g_lock);
	malloc_trim(0);
}

void media_evict_offscreen_anims(uint64_t active_frame_gen) {
	gpu_tex_t to_free[MAX_ANIM_CACHE];
	int nf = 0;
	bool freed_cpu = false;
	pthread_mutex_lock(&g_lock);
	uint64_t prev = g_frame_gen;
	for (int i = 0; i < g_n_anims; i++) {
		if (!g_anims[i].pending && g_anims[i].frame_gen < prev &&
		    (g_anims[i].raw.pixels || g_anims[i].anim.tex)) {
			if (g_anims[i].raw.pixels) {
				sub_mem_locked(g_anims[i].raw.bytes);
				raw_buf_free(&g_anims[i].raw);
				freed_cpu = true;
			}
			if (g_anims[i].anim.tex) {
				to_free[nf++] = g_anims[i].anim.tex;
				g_anims[i].anim.tex = 0;
			}
			memset(&g_anims[i].anim, 0, sizeof(g_anims[i].anim));
			g_anims[i].failed = false;
			g_anims[i].key[0] = '\0';
		}
	}
	g_frame_gen = active_frame_gen;
	pthread_mutex_unlock(&g_lock);
	for (int i = 0; i < nf; i++) gpu_tex_free(to_free[i]);
	if (freed_cpu) malloc_trim(0);
}

void media_trim_idle(void) {
	gpu_tex_t to_free[MAX_IMG_CACHE + MAX_THUMB_CACHE + MAX_ANIM_CACHE];
	int nf = 0;
	bool freed_cpu = false;
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < g_n_avatars; i++) {
		if (g_avatars[i].raw.pixels) {
			sub_mem_locked(g_avatars[i].raw.bytes);
			raw_buf_free(&g_avatars[i].raw);
			if (!g_avatars[i].pending) g_avatars[i].key[0] = '\0';
			freed_cpu = true;
		}
	}
	for (int i = 0; i < g_n_imgs; i++) {
		if (g_imgs[i].raw.pixels) {
			sub_mem_locked(g_imgs[i].raw.bytes);
			raw_buf_free(&g_imgs[i].raw);
			freed_cpu = true;
		}
		if (g_imgs[i].tex && g_imgs[i].frame_gen < g_frame_gen) {
			to_free[nf++] = g_imgs[i].tex;
			g_imgs[i].tex = 0;
			g_imgs[i].tex_w = g_imgs[i].tex_h = 0;
		}
		if (!g_imgs[i].tex && !g_imgs[i].pending && !g_imgs[i].failed) g_imgs[i].key[0] = '\0';
	}
	for (int i = 0; i < g_n_thumbs; i++) {
		if (g_thumbs[i].raw.pixels) {
			sub_mem_locked(g_thumbs[i].raw.bytes);
			raw_buf_free(&g_thumbs[i].raw);
			freed_cpu = true;
		}
		if (g_thumbs[i].tex && g_thumbs[i].frame_gen < g_frame_gen) {
			to_free[nf++] = g_thumbs[i].tex;
			g_thumbs[i].tex = 0;
			g_thumbs[i].tex_w = g_thumbs[i].tex_h = 0;
		}
		if (!g_thumbs[i].tex && !g_thumbs[i].pending && !g_thumbs[i].failed) g_thumbs[i].key[0] = '\0';
	}
	for (int i = 0; i < g_n_anims; i++) {
		if (g_anims[i].raw.pixels) {
			sub_mem_locked(g_anims[i].raw.bytes);
			raw_buf_free(&g_anims[i].raw);
			freed_cpu = true;
		}
		if (g_anims[i].anim.tex && g_anims[i].frame_gen < g_frame_gen) {
			to_free[nf++] = g_anims[i].anim.tex;
			g_anims[i].anim.tex = 0;
			memset(&g_anims[i].anim, 0, sizeof(g_anims[i].anim));
		}
		if (!g_anims[i].anim.tex && !g_anims[i].pending && !g_anims[i].failed) g_anims[i].key[0] = '\0';
	}
	pthread_mutex_unlock(&g_lock);
	for (int i = 0; i < nf; i++) gpu_tex_free(to_free[i]);
	if (freed_cpu) malloc_trim(0);
}

static void fill_avatar_uv(int slot, float uv_out[4]) {
	int sx = (slot % AV_ATLAS_COLS) * AV_ATLAS_SLOT_PX;
	int sy = (slot / AV_ATLAS_COLS) * AV_ATLAS_SLOT_PX;
	uv_out[0] = ((float)sx + 0.5f) / (float)AV_ATLAS_W;
	uv_out[1] = ((float)sy + 0.5f) / (float)AV_ATLAS_H;
	uv_out[2] = ((float)(sx + AV_ATLAS_SLOT_PX) - 0.5f) / (float)AV_ATLAS_W;
	uv_out[3] = ((float)(sy + AV_ATLAS_SLOT_PX) - 0.5f) / (float)AV_ATLAS_H;
}

gpu_tex_t media_avatar_tex(const char *kind, const char *id, const char *hash, float uv_out[4]) {
	if (!kind || !id || !id[0] || !hash || !hash[0]) return 0;
	char key[160];
	snprintf(key, sizeof(key), "%s:%s:%s", kind, id, hash);

	if (g_av_atlas_tex && gpu_tex_valid(g_av_atlas_tex)) {
		for (int i = 0; i < AV_ATLAS_SLOTS; i++) {
			if (g_av_slots[i].used && strcmp(g_av_slots[i].key, key) == 0) {
				g_av_slots[i].last_used = ++g_av_tick;
				g_av_slots[i].used_frame = g_frame_gen;
				if (uv_out) fill_avatar_uv(i, uv_out);
				return g_av_atlas_tex;
			}
		}
	} else if (g_av_atlas_tex) {
		g_av_atlas_tex = 0;
		memset(g_av_slots, 0, sizeof(g_av_slots));
	}

	struct ztd_raw_buf upload_raw;
	memset(&upload_raw, 0, sizeof(upload_raw));
	bool do_upload = false;

	pthread_mutex_lock(&g_lock);
	int free_slot = -1;
	int found = -1;
	for (int i = 0; i < g_n_avatars; i++) {
		if (!g_avatars[i].key[0]) { if (free_slot < 0) free_slot = i; continue; }
		if (strcmp(g_avatars[i].key, key) == 0) { found = i; break; }
	}
	if (found >= 0) {
		g_avatars[found].last_used = g_tick++;
		if (g_avatars[found].raw.pixels && gpu_batch_can_upload()) {
			upload_raw = g_avatars[found].raw;
			sub_mem_locked(upload_raw.bytes);
			memset(&g_avatars[found], 0, sizeof(g_avatars[found]));
			do_upload = true;
		}
		pthread_mutex_unlock(&g_lock);
	} else {
		int slot = free_slot;
		if (slot < 0 && g_n_avatars < MAX_AVATAR_CACHE) slot = g_n_avatars++;
		if (slot < 0) {
			uint64_t best_t = UINT64_MAX;
			for (int i = 0; i < g_n_avatars; i++) {
				if (!g_avatars[i].pending && g_avatars[i].last_used < best_t) {
					best_t = g_avatars[i].last_used;
					slot = i;
				}
			}
		}
		if (slot >= 0) {
			struct media_job j;
			memset(&j, 0, sizeof(j));
			j.kind = JOB_AVATAR;
			snprintf(j.a, sizeof(j.a), "%s", kind);
			snprintf(j.b, sizeof(j.b), "%s", id);
			snprintf(j.c, sizeof(j.c), "%s", hash);
			snprintf(j.key, sizeof(j.key), "%s", key);
			if (enqueue_job_locked(&j)) {
				if (g_avatars[slot].raw.pixels) {
					sub_mem_locked(g_avatars[slot].raw.bytes);
					raw_buf_free(&g_avatars[slot].raw);
				}
				memset(&g_avatars[slot], 0, sizeof(g_avatars[slot]));
				snprintf(g_avatars[slot].key, sizeof(g_avatars[slot].key), "%s", key);
				g_avatars[slot].pending = true;
				g_avatars[slot].last_used = g_tick++;
			}
		}
		pthread_mutex_unlock(&g_lock);
		return 0;
	}

	if (!do_upload) return 0;

	if (!g_av_atlas_tex) {
		g_av_atlas_tex = gpu_tex_create(AV_ATLAS_W, AV_ATLAS_H, GPU_FMT_RGBA8);
		if (g_av_atlas_tex) gpu_tex_pin(g_av_atlas_tex, true);
	}
	if (!g_av_atlas_tex) {
		raw_buf_free(&upload_raw);
		return 0;
	}

	int slot = -1;
	uint64_t oldest = UINT64_MAX;
	int oldest_slot = -1;
	for (int i = 0; i < AV_ATLAS_SLOTS; i++) {
		if (!g_av_slots[i].used) { slot = i; break; }
		if (g_av_slots[i].used_frame != g_frame_gen && g_av_slots[i].last_used < oldest) {
			oldest = g_av_slots[i].last_used;
			oldest_slot = i;
		}
	}
	if (slot < 0) slot = oldest_slot;
	if (slot < 0) {
		raw_buf_free(&upload_raw);
		return 0;
	}

	int sx = (slot % AV_ATLAS_COLS) * AV_ATLAS_SLOT_PX;
	int sy = (slot / AV_ATLAS_COLS) * AV_ATLAS_SLOT_PX;
	bool ok = gpu_tex_upload_subrect_noflush(g_av_atlas_tex, sx, sy,
		AV_ATLAS_SLOT_PX, AV_ATLAS_SLOT_PX, GPU_FMT_RGBA8, upload_raw.pixels, upload_raw.stride, false);
	raw_buf_free(&upload_raw);
	if (!ok) return 0;

	snprintf(g_av_slots[slot].key, sizeof(g_av_slots[slot].key), "%s", key);
	g_av_slots[slot].last_used = ++g_av_tick;
	g_av_slots[slot].used_frame = g_frame_gen;
	g_av_slots[slot].used = true;
	if (uv_out) fill_avatar_uv(slot, uv_out);
	return g_av_atlas_tex;
}

void ui_gpu_avatar(const char *kind, const char *id, const char *hash, const char *name,
	double x, double y, double sz, const char *status_or_null, uint32_t bg_rgb) {
	float uv[4];
	gpu_tex_t tex = media_avatar_tex(kind, id, hash, uv);
	if (tex) {
		gpu_batch_avatar_quad(tex, uv[0], uv[1], uv[2], uv[3], x, y, sz, status_or_null != NULL, 1.0f);
	} else {
		gpu_batch_sdf_circle(x + sz * 0.5, y + sz * 0.5, sz * 0.5, 0.0, zmc.accent, 1.0f);
		char init[8];
		utf8_first_initial(name, init);
		gpu_text_draw_str_centred(init, ZTD_FONT_SEMILIGHT, sz * 0.44, x + sz * 0.5, y + sz * 0.23, 0xFFFFFFu, 1.0f);
	}
	if (status_or_null && status_or_null[0]) {
		gpu_batch_status_badge(status_or_null, x, y, sz, bg_rgb);
	}
}

static gpu_tex_t img_cache_tex(struct img_entry *arr, int *count, int cap, enum media_job_kind kind,
	const char *key, const char *path_or_url, int max_px, int *w_out, int *h_out) {
	struct ztd_raw_buf upload_raw;
	memset(&upload_raw, 0, sizeof(upload_raw));
	bool do_upload = false;
	gpu_tex_t ret = 0;
	int rw = 0, rh = 0;

	pthread_mutex_lock(&g_lock);
	int free_slot = -1;
	int found = -1;
	for (int i = 0; i < *count; i++) {
		if (!arr[i].key[0]) { if (free_slot < 0) free_slot = i; continue; }
		if (strcmp(arr[i].key, key) == 0) { found = i; break; }
	}
	if (found >= 0) {
		arr[found].last_used = g_tick++;
		arr[found].frame_gen = g_frame_gen;
		if (arr[found].tex) {
			if (gpu_tex_valid(arr[found].tex)) {
				ret = arr[found].tex;
				rw = arr[found].tex_w;
				rh = arr[found].tex_h;
				pthread_mutex_unlock(&g_lock);
				gpu_tex_touch(ret);
				if (w_out) *w_out = rw;
				if (h_out) *h_out = rh;
				return ret;
			}
			arr[found].tex = 0;
			arr[found].tex_w = arr[found].tex_h = 0;
			if (!arr[found].pending && !arr[found].raw.pixels && !arr[found].failed) {
				struct media_job j;
				memset(&j, 0, sizeof(j));
				j.kind = kind;
				snprintf(j.b, sizeof(j.b), "%s", path_or_url);
				snprintf(j.key, sizeof(j.key), "%s", key);
				j.target_px = max_px;
				if (enqueue_job_locked(&j)) arr[found].pending = true;
			}
		} else if (!ztd_nav_in_transition() && arr[found].raw.pixels && gpu_batch_can_upload()) {
			upload_raw = arr[found].raw;
			sub_mem_locked(upload_raw.bytes);
			memset(&arr[found].raw, 0, sizeof(arr[found].raw));
			do_upload = true;
		}
		pthread_mutex_unlock(&g_lock);
	} else {
		int slot = free_slot;
		if (slot < 0 && *count < cap) slot = (*count)++;
		if (slot < 0) {
			uint64_t best_t = UINT64_MAX;
			for (int i = 0; i < *count; i++) {
				if (!arr[i].pending && arr[i].last_used < best_t) {
					best_t = arr[i].last_used;
					slot = i;
				}
			}
		}
		gpu_tex_t evict_tex = 0;
		if (slot >= 0) {
			struct media_job j;
			memset(&j, 0, sizeof(j));
			j.kind = kind;
			snprintf(j.b, sizeof(j.b), "%s", path_or_url);
			snprintf(j.key, sizeof(j.key), "%s", key);
			j.target_px = max_px;
			if (enqueue_job_locked(&j)) {
				if (arr[slot].raw.pixels) {
					sub_mem_locked(arr[slot].raw.bytes);
					raw_buf_free(&arr[slot].raw);
				}
				evict_tex = arr[slot].tex;
				memset(&arr[slot], 0, sizeof(arr[slot]));
				snprintf(arr[slot].key, sizeof(arr[slot].key), "%s", key);
				snprintf(arr[slot].url, sizeof(arr[slot].url), "%s", path_or_url);
				arr[slot].max_px = max_px;
				arr[slot].pending = true;
				arr[slot].last_used = g_tick++;
				arr[slot].frame_gen = g_frame_gen;
			}
		}
		pthread_mutex_unlock(&g_lock);
		if (evict_tex) gpu_tex_free(evict_tex);
		return 0;
	}

	if (!do_upload) return 0;

	gpu_tex_t t = gpu_tex_create(upload_raw.w, upload_raw.h, upload_raw.fmt);
	bool ok = t && gpu_tex_upload_pixels(t, upload_raw.w, upload_raw.h, upload_raw.fmt,
		upload_raw.pixels, upload_raw.stride, false);
	rw = upload_raw.w;
	rh = upload_raw.h;
	raw_buf_free(&upload_raw);
	if (!ok) {
		if (t) gpu_tex_free(t);
		return 0;
	}

	bool stored = false;
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < *count; i++) {
		if (strcmp(arr[i].key, key) == 0) {
			arr[i].tex = t;
			arr[i].tex_w = rw;
			arr[i].tex_h = rh;
			arr[i].last_used = g_tick++;
			arr[i].frame_gen = g_frame_gen;
			stored = true;
			break;
		}
	}
	pthread_mutex_unlock(&g_lock);
	if (!stored) {
		gpu_tex_free(t);
		return 0;
	}
	if (w_out) *w_out = rw;
	if (h_out) *h_out = rh;
	return t;
}

gpu_tex_t media_image_tex(const char *url, int max_px, int *w_out, int *h_out) {
	if (!url || !url[0]) return 0;
	int cap = media_viewport_max_px();
	if (max_px <= 0 || max_px > cap) max_px = cap;
	char key[544];
	snprintf(key, sizeof(key), "%d:%s", max_px, url);
	return img_cache_tex(g_imgs, &g_n_imgs, MAX_IMG_CACHE, JOB_IMAGE, key, url, max_px, w_out, h_out);
}

gpu_tex_t media_local_thumb_tex(const char *path, int max_px, int *w_out, int *h_out) {
	if (!path || !path[0]) return 0;
	if (max_px <= 0) max_px = 96;
	char key[544];
	snprintf(key, sizeof(key), "t:%d:%s", max_px, path);
	return img_cache_tex(g_thumbs, &g_n_thumbs, MAX_THUMB_CACHE, JOB_LOCAL_THUMB, key, path, max_px, w_out, h_out);
}

static bool anim_lookup_tex(const char *key, const char *url, int format_type, int target_px, int max_frames, struct ztd_anim *out) {
	struct ztd_raw_buf upload_raw;
	memset(&upload_raw, 0, sizeof(upload_raw));
	struct ztd_anim meta;
	memset(&meta, 0, sizeof(meta));
	bool do_upload = false;

	pthread_mutex_lock(&g_lock);
	int free_slot = -1;
	int found = -1;
	for (int i = 0; i < g_n_anims; i++) {
		if (!g_anims[i].key[0]) { if (free_slot < 0) free_slot = i; continue; }
		if (strcmp(g_anims[i].key, key) == 0) { found = i; break; }
	}
	if (found >= 0) {
		g_anims[found].last_used = g_tick++;
		g_anims[found].frame_gen = g_frame_gen;
		if (g_anims[found].anim.tex) {
			if (gpu_tex_valid(g_anims[found].anim.tex)) {
				meta = g_anims[found].anim;
				pthread_mutex_unlock(&g_lock);
				gpu_tex_touch(meta.tex);
				if (out) *out = meta;
				return true;
			}
			g_anims[found].anim.tex = 0;
			if (!g_anims[found].pending && !g_anims[found].raw.pixels && !g_anims[found].failed) {
				struct media_job j;
				memset(&j, 0, sizeof(j));
				j.kind = format_type ? JOB_STICKER_ANIM : JOB_ANIM;
				snprintf(j.b, sizeof(j.b), "%s", url);
				snprintf(j.key, sizeof(j.key), "%s", key);
				j.format_type = format_type;
				j.target_px = target_px;
				j.max_frames = max_frames;
				if (enqueue_job_locked(&j)) g_anims[found].pending = true;
			}
		} else if (!ztd_nav_in_transition() && g_anims[found].raw.pixels && gpu_batch_can_upload()) {
			upload_raw = g_anims[found].raw;
			meta = g_anims[found].anim;
			sub_mem_locked(upload_raw.bytes);
			memset(&g_anims[found].raw, 0, sizeof(g_anims[found].raw));
			do_upload = true;
		}
		pthread_mutex_unlock(&g_lock);
	} else {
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
		gpu_tex_t evict_tex = 0;
		if (slot >= 0) {
			struct media_job j;
			memset(&j, 0, sizeof(j));
			j.kind = format_type ? JOB_STICKER_ANIM : JOB_ANIM;
			snprintf(j.b, sizeof(j.b), "%s", url);
			snprintf(j.key, sizeof(j.key), "%s", key);
			j.format_type = format_type;
			j.target_px = target_px;
			j.max_frames = max_frames;
			if (enqueue_job_locked(&j)) {
				if (g_anims[slot].raw.pixels) {
					sub_mem_locked(g_anims[slot].raw.bytes);
					raw_buf_free(&g_anims[slot].raw);
				}
				evict_tex = g_anims[slot].anim.tex;
				memset(&g_anims[slot], 0, sizeof(g_anims[slot]));
				snprintf(g_anims[slot].key, sizeof(g_anims[slot].key), "%s", key);
				g_anims[slot].pending = true;
				g_anims[slot].last_used = g_tick++;
				g_anims[slot].frame_gen = g_frame_gen;
			}
		}
		pthread_mutex_unlock(&g_lock);
		if (evict_tex) gpu_tex_free(evict_tex);
		return false;
	}

	if (!do_upload) return false;

	gpu_tex_t t = gpu_tex_create(upload_raw.w, upload_raw.h, upload_raw.fmt);
	bool ok = t && gpu_tex_upload_pixels(t, upload_raw.w, upload_raw.h, upload_raw.fmt,
		upload_raw.pixels, upload_raw.stride, false);
	raw_buf_free(&upload_raw);
	if (!ok) {
		if (t) gpu_tex_free(t);
		return false;
	}
	meta.tex = t;

	bool stored = false;
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < g_n_anims; i++) {
		if (strcmp(g_anims[i].key, key) == 0) {
			g_anims[i].anim = meta;
			g_anims[i].last_used = g_tick++;
			g_anims[i].frame_gen = g_frame_gen;
			stored = true;
			break;
		}
	}
	pthread_mutex_unlock(&g_lock);
	if (!stored) {
		gpu_tex_free(t);
		return false;
	}
	if (out) *out = meta;
	return true;
}

bool media_anim_tex(const char *url, int target_px, int max_frames, struct ztd_anim *out) {
	if (!url || !url[0]) return false;
	if (target_px <= 0) target_px = 160;
	if (max_frames <= 0) max_frames = 20;
	char key[544];
	snprintf(key, sizeof(key), "a:%d:%s", target_px, url);
	return anim_lookup_tex(key, url, 0, target_px, max_frames, out);
}

static void sticker_url_and_key(const struct ztd_sticker *stk, int target_px, char url[256], char key[544]) {
	if (stk->format_type == 3) {
		snprintf(url, 256, "https://cdn.discordapp.com/stickers/%s.json", stk->id);
	} else if (stk->format_type == 4) {
		snprintf(url, 256, "https://media.discordapp.net/stickers/%s.gif?size=160", stk->id);
	} else {
		snprintf(url, 256, "https://media.discordapp.net/stickers/%s.png?size=160", stk->id);
	}
	snprintf(key, 544, "s%d:%d:%s", stk->format_type, target_px, stk->id);
}

bool media_anim_sticker_tex(const struct ztd_sticker *stk, int target_px, struct ztd_anim *out) {
	if (!stk || !stk->id[0]) return false;
	if (target_px <= 0) target_px = ZTD_STICKER_PX;
	char url[256], key[544];
	sticker_url_and_key(stk, target_px, url, key);
	return anim_lookup_tex(key, url, stk->format_type, target_px, 24, out);
}

bool media_anim_uv(const struct ztd_anim *a, uint64_t now_ms, float uv_out[4]) {
	if (!a || !a->tex || !uv_out || a->w <= 0 || a->h <= 0 ||
	    a->n_frames <= 0 || a->frame_w <= 0 || a->frame_h <= 0 || a->cols <= 0) return false;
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
	float x0 = (float)(col * a->frame_w);
	float y0 = (float)(row * a->frame_h);
	float x1 = x0 + (float)a->frame_w;
	float y1 = y0 + (float)a->frame_h;
	if (a->cols > 1 || a->rows > 1) {
		x0 += 0.5f; y0 += 0.5f;
		x1 -= 0.5f; y1 -= 0.5f;
	}
	uv_out[0] = x0 / (float)a->w;
	uv_out[1] = y0 / (float)a->h;
	uv_out[2] = x1 / (float)a->w;
	uv_out[3] = y1 / (float)a->h;
	return true;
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

struct save_async_req {
	char url_or_path[720];
	char filename[160];
	void (*cb)(bool ok, const char *out_path);
};

static void *save_async_thread(void *arg) {
	struct save_async_req *req = arg;
	char out_path[768];
	out_path[0] = '\0';
	bool ok = media_save_to_downloads(req->url_or_path, req->filename, out_path, sizeof(out_path));
	if (req->cb) req->cb(ok, ok ? out_path : "");
	free(req);
	return NULL;
}

void media_save_to_downloads_async(const char *url_or_path, const char *filename, void (*cb)(bool ok, const char *out_path)) {
	if (!url_or_path || !url_or_path[0]) {
		if (cb) cb(false, "");
		return;
	}
	struct save_async_req *req = calloc(1, sizeof(*req));
	if (!req) {
		if (cb) cb(false, "");
		return;
	}
	snprintf(req->url_or_path, sizeof(req->url_or_path), "%s", url_or_path);
	snprintf(req->filename, sizeof(req->filename), "%s", filename ? filename : "");
	req->cb = cb;
	pthread_t th;
	if (pthread_create(&th, NULL, save_async_thread, req) == 0) {
		pthread_detach(th);
	} else {
		free(req);
		if (cb) cb(false, "");
	}
}

uint64_t media_revision(void) {
	pthread_mutex_lock(&g_lock);
	uint64_t r = g_rev;
	pthread_mutex_unlock(&g_lock);
	return r;
}
