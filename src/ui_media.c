#include "ztdiscord.h"

#include <dirent.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#define MAX_PICKER_ENTRIES 160
#define VID_AUD_CAP (48000u * 4u)
#define FP_ROW_H 56.0

struct picker_entry {
	char name[160];
	char path[512];
	int64_t size;
	bool is_dir;
	bool is_image;
	bool selected;
};

struct vid_ctx {
	char url[512];
	_Atomic bool stop;
	_Atomic bool paused;
	_Atomic int64_t seek_to_ms;
	_Atomic bool has_new_frame;
	_Atomic int front_idx;
	_Atomic int buf_in_use;
	_Atomic int width;
	_Atomic int height;
	_Atomic int64_t pos_ms;
	_Atomic int64_t dur_ms;
	_Atomic unsigned rev;
	_Atomic int err_flag;
	char err[96];
	uint16_t *buf[2];
	int buf_stride[2];
	_Atomic int refs;

	struct pw_thread_loop *pw_loop;
	struct pw_stream *pw_stream;
	int16_t aud_ring[VID_AUD_CAP];
	_Atomic size_t aud_r;
	_Atomic size_t aud_w;
	_Atomic bool aud_flush;
};

static bool g_media_is_video = false;
static char g_media_url[512];
static char g_media_filename[160];
static pthread_mutex_t g_save_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_save_status[256];
static uint64_t g_save_status_until = 0;

static double g_zoom = 1.0;
static double g_pan_x = 0.0, g_pan_y = 0.0;
static double g_drag_last_x = 0.0, g_drag_last_y = 0.0;
static bool g_dragging = false;
static uint64_t g_last_tap_ms = 0;
static bool g_img_dirty = false;

static struct vid_ctx *g_vid_ctx = NULL;
static gpu_tex_t g_vid_tex = 0;
static unsigned g_vid_tex_rev = 0;
static int g_vid_tex_w = 0, g_vid_tex_h = 0;

static char g_fp_dir[512];
static struct picker_entry g_fp_entries[MAX_PICKER_ENTRIES];
static int g_fp_n = 0;
static int g_fp_selected = 0;
static char g_fp_err[128];

static double g_fp_scroll = 0.0, g_fp_max_scroll = 0.0, g_fp_vel = 0.0;
static bool g_fp_flinging = false;
static uint64_t g_fp_fling_us = 0;
static bool g_fp_dragging = false;
static int g_fp_drag_id = -1;
static double g_fp_down_x = 0.0, g_fp_down_y = 0.0, g_fp_last_y = 0.0, g_fp_down_scroll = 0.0;
static uint64_t g_fp_last_us = 0;
static bool g_fp_moved = false;
static double g_fp_list_top = 180.0;
static int g_fp_press_row = -1;
static double g_fp_press_fx = 0.5, g_fp_press_fy = 0.5;
static double g_fp_press_from = 0.0, g_fp_press_to = 0.0, g_fp_press_val = 0.0;
static uint64_t g_fp_press_us = 0;
static double g_fp_confirm_y = 0.0;
static bool g_fp_has_confirm = false;

static void vid_ctx_unref(struct vid_ctx *ctx) {
	if (!ctx) return;
	if (atomic_fetch_sub_explicit(&ctx->refs, 1, memory_order_acq_rel) == 1) {
		for (int i = 0; i < 2; i++) {
			free(ctx->buf[i]);
			ctx->buf[i] = NULL;
			ctx->buf_stride[i] = 0;
		}
		free(ctx);
	}
}

static bool has_image_ext(const char *name) {
	const char *dot = strrchr(name, '.');
	if (!dot) return false;
	return strcasecmp(dot, ".png") == 0 || strcasecmp(dot, ".jpg") == 0 ||
	       strcasecmp(dot, ".jpeg") == 0 || strcasecmp(dot, ".webp") == 0 ||
	       strcasecmp(dot, ".gif") == 0;
}

static int cmp_picker(const void *a, const void *b) {
	const struct picker_entry *ea = a, *eb = b;
	if (ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1;
	return strcasecmp(ea->name, eb->name);
}

static void fp_load_dir(const char *dir) {
	if (!dir || !dir[0]) return;
	snprintf(g_fp_dir, sizeof(g_fp_dir), "%s", dir);
	g_fp_n = 0;
	g_fp_selected = 0;
	g_fp_err[0] = '\0';
	g_fp_scroll = 0.0;
	g_fp_vel = 0.0;
	g_fp_flinging = false;
	g_fp_press_row = -1;
	g_fp_press_val = 0.0;
	DIR *d = opendir(dir);
	if (!d) {
		snprintf(g_fp_err, sizeof(g_fp_err), "Cannot open directory");
		return;
	}
	struct dirent *de;
	while ((de = readdir(d)) != NULL && g_fp_n < MAX_PICKER_ENTRIES) {
		if (de->d_name[0] == '.') continue;
		char full[512];
		int fn = snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
		if (fn < 0 || (size_t)fn >= sizeof(full)) continue;
		struct stat st;
		if (stat(full, &st) != 0) continue;
		if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)) continue;
		struct picker_entry *e = &g_fp_entries[g_fp_n++];
		memset(e, 0, sizeof(*e));
		snprintf(e->name, sizeof(e->name), "%.159s", de->d_name);
		snprintf(e->path, sizeof(e->path), "%s", full);
		e->size = st.st_size;
		e->is_dir = S_ISDIR(st.st_mode);
		e->is_image = !e->is_dir && has_image_ext(de->d_name);
	}
	closedir(d);
	if (g_fp_n > 1) qsort(g_fp_entries, (size_t)g_fp_n, sizeof(g_fp_entries[0]), cmp_picker);
}

void ui_file_picker_open(void) {
	const char *home = getenv("HOME");
	char pic[512];
	snprintf(pic, sizeof(pic), "%s/Pictures", home && home[0] ? home : "/tmp");
	if (access(pic, R_OK) == 0) fp_load_dir(pic);
	else fp_load_dir(home && home[0] ? home : "/tmp");
	ztd_nav_go(GPU_PAGE_FILE_PICKER, 1);
}

static void on_vid_audio_process(void *ud) {
	struct vid_ctx *ctx = ud;
	if (!ctx || !ctx->pw_stream) return;
	struct pw_buffer *b = pw_stream_dequeue_buffer(ctx->pw_stream);
	if (!b) return;
	struct spa_buffer *buf = b->buffer;
	int16_t *dst = buf->datas[0].data;
	if (!dst) { pw_stream_queue_buffer(ctx->pw_stream, b); return; }
	uint32_t max_frames = buf->datas[0].maxsize / (sizeof(int16_t) * 2);
	uint32_t frames = max_frames > 1024 ? 1024 : max_frames;

	if (atomic_exchange_explicit(&ctx->aud_flush, false, memory_order_acq_rel)) {
		size_t w = atomic_load_explicit(&ctx->aud_w, memory_order_acquire);
		atomic_store_explicit(&ctx->aud_r, w, memory_order_release);
	}
	bool paused = atomic_load_explicit(&ctx->paused, memory_order_relaxed);
	size_t r = atomic_load_explicit(&ctx->aud_r, memory_order_relaxed);
	size_t w = atomic_load_explicit(&ctx->aud_w, memory_order_acquire);
	size_t avail = (w >= r) ? (w - r) : (VID_AUD_CAP - r + w);
	uint32_t n = frames * 2;
	if (paused || avail == 0) {
		memset(dst, 0, n * sizeof(int16_t));
	} else {
		for (uint32_t i = 0; i < n; i++) {
			if (avail > 0) {
				dst[i] = ctx->aud_ring[r];
				r = (r + 1) % VID_AUD_CAP;
				avail--;
			} else {
				dst[i] = 0;
			}
		}
		atomic_store_explicit(&ctx->aud_r, r, memory_order_release);
	}
	buf->datas[0].chunk->offset = 0;
	buf->datas[0].chunk->stride = sizeof(int16_t) * 2;
	buf->datas[0].chunk->size = frames * sizeof(int16_t) * 2;
	pw_stream_queue_buffer(ctx->pw_stream, b);
}

static const struct pw_stream_events g_vid_pw_events = {
	PW_VERSION_STREAM_EVENTS,
	.process = on_vid_audio_process,
};

static bool vid_audio_start(struct vid_ctx *ctx) {
	pw_init(NULL, NULL);
	ctx->pw_loop = pw_thread_loop_new("ztd-vid-aud", NULL);
	if (!ctx->pw_loop) return false;
	pw_thread_loop_lock(ctx->pw_loop);
	ctx->pw_stream = pw_stream_new_simple(
		pw_thread_loop_get_loop(ctx->pw_loop),
		"ztDiscord Video",
		pw_properties_new(
			PW_KEY_MEDIA_TYPE, "Audio",
			PW_KEY_MEDIA_CATEGORY, "Playback",
			PW_KEY_MEDIA_ROLE, "Movie",
			NULL),
		&g_vid_pw_events,
		ctx);
	if (!ctx->pw_stream) {
		pw_thread_loop_unlock(ctx->pw_loop);
		pw_thread_loop_destroy(ctx->pw_loop);
		ctx->pw_loop = NULL;
		return false;
	}
	uint8_t pod_buf[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
	const struct spa_pod *params[1];
	params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat,
		&SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_S16, .rate = 48000, .channels = 2));
	pw_stream_connect(ctx->pw_stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
		PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
		params, 1);
	pw_thread_loop_start(ctx->pw_loop);
	pw_thread_loop_unlock(ctx->pw_loop);
	return true;
}

static void vid_audio_stop(struct vid_ctx *ctx) {
	if (!ctx->pw_loop) return;
	pw_thread_loop_stop(ctx->pw_loop);
	if (ctx->pw_stream) { pw_stream_destroy(ctx->pw_stream); ctx->pw_stream = NULL; }
	pw_thread_loop_destroy(ctx->pw_loop);
	ctx->pw_loop = NULL;
	atomic_store_explicit(&ctx->aud_r, 0, memory_order_release);
	atomic_store_explicit(&ctx->aud_w, 0, memory_order_release);
	atomic_store_explicit(&ctx->aud_flush, false, memory_order_release);
}

static void *video_decode_thread(void *arg) {
	struct vid_ctx *ctx = arg;
	char local_path[720];
	if (!media_download_to_cache(ctx->url, local_path, sizeof(local_path))) {
		snprintf(local_path, sizeof(local_path), "%s", ctx->url);
	}
	if (atomic_load_explicit(&ctx->stop, memory_order_acquire)) {
		vid_ctx_unref(ctx);
		return NULL;
	}
	AVFormatContext *fmt = NULL;
	if (avformat_open_input(&fmt, local_path, NULL, NULL) < 0) {
		snprintf(ctx->err, sizeof(ctx->err), "Cannot open video");
		atomic_store_explicit(&ctx->err_flag, 1, memory_order_release);
		store_wake_ui();
		vid_ctx_unref(ctx);
		return NULL;
	}
	if (avformat_find_stream_info(fmt, NULL) < 0) {
		avformat_close_input(&fmt);
		vid_ctx_unref(ctx);
		return NULL;
	}
	int vidx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	int aidx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
	if (vidx < 0) {
		avformat_close_input(&fmt);
		vid_ctx_unref(ctx);
		return NULL;
	}
	AVStream *vst = fmt->streams[vidx];
	const AVCodec *vc = avcodec_find_decoder(vst->codecpar->codec_id);
	AVCodecContext *vctx = vc ? avcodec_alloc_context3(vc) : NULL;
	if (!vctx) {
		avformat_close_input(&fmt);
		vid_ctx_unref(ctx);
		return NULL;
	}
	avcodec_parameters_to_context(vctx, vst->codecpar);
	vctx->thread_count = 1;
	if (avcodec_open2(vctx, vc, NULL) < 0) {
		avcodec_free_context(&vctx);
		avformat_close_input(&fmt);
		vid_ctx_unref(ctx);
		return NULL;
	}

	AVCodecContext *actx = NULL;
	SwrContext *swr = NULL;
	if (aidx >= 0) {
		AVStream *ast = fmt->streams[aidx];
		const AVCodec *ac = avcodec_find_decoder(ast->codecpar->codec_id);
		if (ac) {
			actx = avcodec_alloc_context3(ac);
			avcodec_parameters_to_context(actx, ast->codecpar);
			actx->thread_count = 1;
			if (avcodec_open2(actx, ac, NULL) == 0) {
				AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
				swr_alloc_set_opts2(&swr, &out_ch, AV_SAMPLE_FMT_S16, 48000,
					&actx->ch_layout, actx->sample_fmt, actx->sample_rate, 0, NULL);
				if (swr) swr_init(swr);
				vid_audio_start(ctx);
			} else {
				avcodec_free_context(&actx);
			}
		}
	}

	int max_px = media_viewport_max_px();
	int sw = vctx->width, sh = vctx->height;
	int dw = sw, dh = sh;
	if (dw > max_px || dh > max_px) {
		if (dw >= dh) { dh = (int)((int64_t)sh * max_px / sw); dw = max_px; }
		else { dw = (int)((int64_t)sw * max_px / sh); dh = max_px; }
	}
	if (dw < 16) dw = 16;
	if (dh < 16) dh = 16;
	if (dw & 1) dw &= ~1;

	struct SwsContext *sws = sws_getContext(sw, sh, vctx->pix_fmt, dw, dh, AV_PIX_FMT_RGB565LE, SWS_BILINEAR, NULL, NULL, NULL);
	if (!sws) {
		vid_audio_stop(ctx);
		if (swr) swr_free(&swr);
		if (actx) avcodec_free_context(&actx);
		avcodec_free_context(&vctx);
		avformat_close_input(&fmt);
		vid_ctx_unref(ctx);
		return NULL;
	}
	int stride = dw * (int)sizeof(uint16_t);
	ctx->buf_stride[0] = stride;
	ctx->buf_stride[1] = stride;
	ctx->buf[0] = malloc((size_t)stride * (size_t)dh);
	ctx->buf[1] = malloc((size_t)stride * (size_t)dh);
	if (!ctx->buf[0] || !ctx->buf[1]) {
		sws_freeContext(sws);
		vid_audio_stop(ctx);
		if (swr) swr_free(&swr);
		if (actx) avcodec_free_context(&actx);
		avcodec_free_context(&vctx);
		avformat_close_input(&fmt);
		vid_ctx_unref(ctx);
		return NULL;
	}
	atomic_store_explicit(&ctx->width, dw, memory_order_release);
	atomic_store_explicit(&ctx->height, dh, memory_order_release);
	if (fmt->duration > 0) {
		atomic_store_explicit(&ctx->dur_ms, (fmt->duration * 1000LL) / AV_TIME_BASE, memory_order_release);
	}

	AVPacket *pkt = av_packet_alloc();
	AVFrame *frm = av_frame_alloc();
	AVFrame *afrm = av_frame_alloc();
	uint64_t clock_base_ms = platform_now_ms();
	double pts_base = 0.0;
	bool have_base = false;

	while (!atomic_load_explicit(&ctx->stop, memory_order_acquire)) {
		int64_t seek_ms = atomic_exchange_explicit(&ctx->seek_to_ms, -1, memory_order_acq_rel);
		if (seek_ms >= 0) {
			av_seek_frame(fmt, -1, (seek_ms * AV_TIME_BASE) / 1000LL, AVSEEK_FLAG_BACKWARD);
			avcodec_flush_buffers(vctx);
			if (actx) avcodec_flush_buffers(actx);
			atomic_store_explicit(&ctx->aud_flush, true, memory_order_release);
			have_base = false;
		}
		if (atomic_load_explicit(&ctx->paused, memory_order_acquire)) {
			usleep(20000);
			have_base = false;
			continue;
		}
		if (av_read_frame(fmt, pkt) < 0) {
			av_seek_frame(fmt, -1, 0, AVSEEK_FLAG_BACKWARD);
			avcodec_flush_buffers(vctx);
			if (actx) avcodec_flush_buffers(actx);
			have_base = false;
			continue;
		}
		if (pkt->stream_index == vidx && avcodec_send_packet(vctx, pkt) == 0) {
			while (avcodec_receive_frame(vctx, frm) == 0 &&
			       !atomic_load_explicit(&ctx->stop, memory_order_acquire)) {
				double cur_pos = (double)atomic_load_explicit(&ctx->pos_ms, memory_order_relaxed) / 1000.0;
				double pts = (frm->best_effort_timestamp != AV_NOPTS_VALUE)
					? (double)frm->best_effort_timestamp * av_q2d(vst->time_base) : cur_pos + 0.033;
				if (!have_base) { clock_base_ms = platform_now_ms(); pts_base = pts; have_base = true; }
				double target_ms = (pts - pts_base) * 1000.0;
				double elapsed_ms = (double)(platform_now_ms() - clock_base_ms);
				if (target_ms > elapsed_ms + 2.0) {
					double wait_ms = fmin(100.0, target_ms - elapsed_ms);
					while (wait_ms > 0.0 && !atomic_load_explicit(&ctx->stop, memory_order_acquire)) {
						double step = wait_ms > 10.0 ? 10.0 : wait_ms;
						usleep((useconds_t)(step * 1000.0));
						wait_ms -= step;
					}
				}
				if (atomic_load_explicit(&ctx->stop, memory_order_acquire)) break;
				int back = 1 - atomic_load_explicit(&ctx->front_idx, memory_order_relaxed);
				for (int tries = 0; tries < 20 && atomic_load_explicit(&ctx->buf_in_use, memory_order_acquire) == back; tries++) {
					usleep(1000);
				}
				if (atomic_load_explicit(&ctx->buf_in_use, memory_order_acquire) == back) continue;

				uint8_t *dstp[4] = { (uint8_t *)ctx->buf[back], NULL, NULL, NULL };
				int dsts[4] = { ctx->buf_stride[back], 0, 0, 0 };
				sws_scale(sws, (const uint8_t *const *)frm->data, frm->linesize, 0, sh, dstp, dsts);

				atomic_store_explicit(&ctx->front_idx, back, memory_order_release);
				atomic_store_explicit(&ctx->pos_ms, (int64_t)(pts * 1000.0), memory_order_relaxed);
				atomic_fetch_add_explicit(&ctx->rev, 1, memory_order_release);
				atomic_store_explicit(&ctx->has_new_frame, true, memory_order_release);
				store_wake_ui();
			}
		} else if (actx && swr && pkt->stream_index == aidx && avcodec_send_packet(actx, pkt) == 0) {
			while (avcodec_receive_frame(actx, afrm) == 0 &&
			       !atomic_load_explicit(&ctx->stop, memory_order_acquire)) {
				int out_samples = swr_get_out_samples(swr, afrm->nb_samples);
				if (out_samples <= 0) continue;
				int16_t *abuf = malloc((size_t)out_samples * 2 * sizeof(int16_t));
				if (!abuf) continue;
				uint8_t *outp[1] = { (uint8_t *)abuf };
				int conv = swr_convert(swr, outp, out_samples, (const uint8_t **)afrm->data, afrm->nb_samples);
				if (conv > 0) {
					size_t w = atomic_load_explicit(&ctx->aud_w, memory_order_relaxed);
					size_t r = atomic_load_explicit(&ctx->aud_r, memory_order_acquire);
					for (int i = 0; i < conv * 2; i++) {
						size_t nw = (w + 1) % VID_AUD_CAP;
						if (nw == r) break;
						ctx->aud_ring[w] = abuf[i];
						w = nw;
					}
					atomic_store_explicit(&ctx->aud_w, w, memory_order_release);
				}
				free(abuf);
			}
		}
		av_packet_unref(pkt);
	}

	vid_audio_stop(ctx);
	av_frame_free(&afrm);
	av_frame_free(&frm);
	av_packet_free(&pkt);
	sws_freeContext(sws);
	if (swr) swr_free(&swr);
	if (actx) avcodec_free_context(&actx);
	avcodec_free_context(&vctx);
	avformat_close_input(&fmt);
	vid_ctx_unref(ctx);
	return NULL;
}

static void video_stop(void) {
	if (g_vid_ctx) {
		atomic_store_explicit(&g_vid_ctx->stop, true, memory_order_release);
		vid_ctx_unref(g_vid_ctx);
		g_vid_ctx = NULL;
	}
	if (g_vid_tex) {
		gpu_tex_free(g_vid_tex);
		g_vid_tex = 0;
	}
	g_vid_tex_rev = 0;
	g_vid_tex_w = g_vid_tex_h = 0;
}

bool ui_media_wants_frame(enum ztd_gpu_page page) {
	if (page == GPU_PAGE_FILE_PICKER) {
		return g_fp_flinging || (g_fp_press_row >= 0);
	}
	if (page != GPU_PAGE_MEDIA) return false;
	if (!g_media_is_video) return g_img_dirty;
	if (!g_vid_ctx) return false;
	if (atomic_load_explicit(&g_vid_ctx->paused, memory_order_relaxed)) return false;
	return atomic_load_explicit(&g_vid_ctx->has_new_frame, memory_order_acquire);
}

void ui_media_step_frame(enum ztd_gpu_page page) {
	uint64_t now_us = platform_now_us();
	if (page == GPU_PAGE_FILE_PICKER) {
		if (g_fp_flinging) {
			double dt = (g_fp_fling_us > 0 && now_us > g_fp_fling_us)
				? (double)(now_us - g_fp_fling_us) / 1e6 : 0.016;
			if (dt < 0.001) dt = 0.001;
			if (dt > 0.05) dt = 0.05;
			g_fp_fling_us = now_us;
			g_fp_scroll += g_fp_vel * dt;
			g_fp_vel *= exp(-4.8 * dt);
			if (g_fp_scroll < 0.0) { g_fp_scroll = 0.0; g_fp_vel = 0.0; g_fp_flinging = false; }
			else if (g_fp_scroll > g_fp_max_scroll) { g_fp_scroll = g_fp_max_scroll; g_fp_vel = 0.0; g_fp_flinging = false; }
			else if (fabs(g_fp_vel) < 12.0) { g_fp_vel = 0.0; g_fp_flinging = false; }
		}
		if (g_fp_press_row >= 0) {
			g_fp_press_val = ui_tilt_ease((double)g_fp_press_us / 1000.0,
				(double)now_us / 1000.0, g_fp_press_from, g_fp_press_to);
			if (fabs(g_fp_press_val - g_fp_press_to) <= 0.005 && g_fp_press_to == 0.0) {
				g_fp_press_row = -1;
				g_fp_press_val = 0.0;
			}
		}
		return;
	}
	if (ui_media_wants_frame(page)) zmc_present();
}

void ui_media_open_image(const char *url, const char *filename) {
	video_stop();
	g_media_is_video = false;
	g_zoom = 1.0;
	g_pan_x = g_pan_y = 0.0;
	g_dragging = false;
	g_img_dirty = false;
	pthread_mutex_lock(&g_save_lock);
	g_save_status[0] = '\0';
	pthread_mutex_unlock(&g_save_lock);
	snprintf(g_media_url, sizeof(g_media_url), "%s", url ? url : "");
	snprintf(g_media_filename, sizeof(g_media_filename), "%s", filename && filename[0] ? filename : "image.png");
	ztd_nav_go(GPU_PAGE_MEDIA, 1);
}

void ui_media_open_video(const char *url, const char *filename, double duration_secs) {
	video_stop();
	g_media_is_video = true;
	g_img_dirty = false;
	pthread_mutex_lock(&g_save_lock);
	g_save_status[0] = '\0';
	pthread_mutex_unlock(&g_save_lock);
	snprintf(g_media_url, sizeof(g_media_url), "%s", url ? url : "");
	snprintf(g_media_filename, sizeof(g_media_filename), "%s", filename && filename[0] ? filename : "video.mp4");

	struct vid_ctx *ctx = calloc(1, sizeof(*ctx));
	if (ctx) {
		snprintf(ctx->url, sizeof(ctx->url), "%s", g_media_url);
		atomic_init(&ctx->stop, false);
		atomic_init(&ctx->paused, false);
		atomic_init(&ctx->seek_to_ms, -1);
		atomic_init(&ctx->has_new_frame, false);
		atomic_init(&ctx->front_idx, 0);
		atomic_init(&ctx->buf_in_use, -1);
		atomic_init(&ctx->width, 0);
		atomic_init(&ctx->height, 0);
		atomic_init(&ctx->pos_ms, 0);
		atomic_init(&ctx->dur_ms, duration_secs > 0 ? (int64_t)(duration_secs * 1000.0) : 0);
		atomic_init(&ctx->rev, 0);
		atomic_init(&ctx->err_flag, 0);
		atomic_init(&ctx->refs, 2);
		atomic_init(&ctx->aud_r, 0);
		atomic_init(&ctx->aud_w, 0);
		atomic_init(&ctx->aud_flush, false);
		pthread_t th;
		if (pthread_create(&th, NULL, video_decode_thread, ctx) == 0) {
			pthread_detach(th);
			g_vid_ctx = ctx;
		} else {
			free(ctx);
		}
	}
	ztd_nav_go(GPU_PAGE_MEDIA, 1);
}

static void on_save_done(bool ok, const char *out_path) {
	(void)out_path;
	pthread_mutex_lock(&g_save_lock);
	if (ok) snprintf(g_save_status, sizeof(g_save_status), "Saved to Downloads/%.159s", g_media_filename);
	else snprintf(g_save_status, sizeof(g_save_status), "Save failed");
	g_save_status_until = platform_now_ms() + 2600;
	pthread_mutex_unlock(&g_save_lock);
	store_wake_ui();
}

static void render_file_picker_gpu(void) {
	uint32_t bg = zmc_bg_color();
	uint32_t fg = zmc_fg_color();
	uint32_t acc = zmc.accent & 0xFFFFFFu;
	uint32_t pill = (zmc.theme == ZMC_THEME_LIGHT) ? 0xE2E2E2u : 0x2E2E2Eu;
	uint32_t muted = (zmc.theme == ZMC_THEME_LIGHT) ? 0x666666u : 0x8F8F8Fu;
	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double h = zmc.height > 0 ? (double)zmc.height : 800.0;

	gpu_batch_rect(0.0, 0.0, w, h, bg, 1.0f);
	gpu_text_draw_str("<-", ZTD_FONT_SEMILIGHT, 22.0, ZMC_MARGIN, 18.0, 36.0, false, fg, 1.0f);
	gpu_text_draw_str("attach", ZTD_FONT_LIGHT, 34.0, ZMC_MARGIN + 34.0, 10.0, w - 80.0, true, fg, 1.0f);

	double y = 66.0;
	double qx = ZMC_MARGIN;
	bool has_sd = (access("/mnt/sdcard", R_OK) == 0);
	static const char *const labels[4] = { "Pictures", "Downloads", "SDCard", ".." };
	static const double widths[4] = { 82.0, 92.0, 74.0, 44.0 };
	for (int i = 0; i < 4; i++) {
		if (i == 2 && !has_sd) continue;
		gpu_batch_rect(qx, y, widths[i], 32.0, pill, 1.0f);
		gpu_text_draw_str_centred(labels[i], ZTD_FONT_SEMIBOLD, 12.0, qx + widths[i] * 0.5, y + 8.0, fg, 1.0f);
		qx += widths[i] + 8.0;
	}
	y += 42.0;

	gpu_text_draw_str(g_fp_dir, ZTD_FONT_REGULAR, 11.5, ZMC_MARGIN, y, w - 2.0 * ZMC_MARGIN, true, muted, 1.0f);
	y += 20.0;

	if (g_fp_err[0]) {
		gpu_text_draw_str(g_fp_err, ZTD_FONT_REGULAR, 12.5, ZMC_MARGIN, y, w - 2.0 * ZMC_MARGIN, true, acc, 1.0f);
		y += 22.0;
	}

	g_fp_has_confirm = (g_fp_selected > 0);
	if (g_fp_has_confirm) {
		g_fp_confirm_y = y;
		char lbl[64];
		snprintf(lbl, sizeof(lbl), "attach (%d)", g_fp_selected);
		gpu_batch_rect(ZMC_MARGIN, y, w - 2.0 * ZMC_MARGIN, 38.0, acc, 1.0f);
		gpu_text_draw_str_centred(lbl, ZTD_FONT_SEMIBOLD, 14.0, w * 0.5, y + 10.0, 0xFFFFFFu, 1.0f);
		y += 46.0;
	}

	g_fp_list_top = y;
	double vh = fmax(0.0, h - g_fp_list_top);
	double total_h = (double)g_fp_n * FP_ROW_H + 24.0;
	g_fp_max_scroll = fmax(0.0, total_h - vh);
	if (g_fp_scroll > g_fp_max_scroll) g_fp_scroll = g_fp_max_scroll;
	if (g_fp_scroll < 0.0) g_fp_scroll = 0.0;

	if (vh > 0.0 && g_fp_n > 0) {
		gpu_batch_scissor_push(0.0, g_fp_list_top, w, vh);
		int r0 = (int)floor(g_fp_scroll / FP_ROW_H);
		int r1 = (int)ceil((g_fp_scroll + vh) / FP_ROW_H);
		if (r0 < 0) r0 = 0;
		if (r1 >= g_fp_n) r1 = g_fp_n - 1;

		for (int i = r0; i <= r1; i++) {
			const struct picker_entry *e = &g_fp_entries[i];
			double ry = g_fp_list_top + i * FP_ROW_H - g_fp_scroll;
			bool tilt = (g_fp_press_row == i && g_fp_press_val > 0.005);
			if (tilt) {
				gpu_batch_push_tilt(ZMC_MARGIN, ry, w - 2.0 * ZMC_MARGIN, FP_ROW_H,
					g_fp_press_val, g_fp_press_fx, g_fp_press_fy);
			}
			if (e->selected) {
				gpu_batch_sdf_rect(ZMC_MARGIN, ry + 2.0, w - 2.0 * ZMC_MARGIN, FP_ROW_H - 4.0, 0.0, 2.0, acc, 1.0f);
				gpu_batch_rect(ZMC_MARGIN, ry + 2.0, 5.0, FP_ROW_H - 4.0, acc, 1.0f);
			}
			double tx = ZMC_MARGIN + 10.0;
			if (e->is_image) {
				int tw = 0, th = 0;
				gpu_tex_t tex = media_local_thumb_tex(e->path, 96, &tw, &th);
				if (tex && tw > 0 && th > 0) {
					double scale_fit = fmin(44.0 / tw, 44.0 / th);
					double dw = tw * scale_fit, dh = th * scale_fit;
					gpu_batch_quad(tex, 0.0, 0.0, 1.0, 1.0, tx + (44.0 - dw) * 0.5, ry + 6.0 + (44.0 - dh) * 0.5, dw, dh, 1.0f);
				} else {
					gpu_batch_rect(tx, ry + 6.0, 44.0, 44.0, pill, 1.0f);
				}
			} else {
				uint32_t box_rgb = e->is_dir ? (zmc.theme == ZMC_THEME_LIGHT ? 0xCCCCCCu : 0x454545u) : pill;
				gpu_batch_rect(tx, ry + 6.0, 44.0, 44.0, box_rgb, 1.0f);
				gpu_text_draw_str_centred(e->is_dir ? "DIR" : "FILE", ZTD_FONT_SEMIBOLD, 10.0, tx + 22.0, ry + 21.0, fg, 1.0f);
			}
			tx += 56.0;
			gpu_text_draw_str(e->name, ZTD_FONT_SEMILIGHT, 16.5, tx, ry + 8.0, w - tx - ZMC_MARGIN, true, fg, 1.0f);
			char sub[64];
			if (e->is_dir) snprintf(sub, sizeof(sub), "folder");
			else format_bytes(e->size, sub, sizeof(sub));
			gpu_text_draw_str(sub, ZTD_FONT_REGULAR, 11.5, tx, ry + 32.0, w - tx - ZMC_MARGIN, true, muted, 1.0f);
			if (tilt) gpu_batch_pop_transform();
		}
		gpu_batch_scissor_pop();
	}
}

void ui_media_render(enum ztd_gpu_page page) {
	if (page == GPU_PAGE_FILE_PICKER) {
		render_file_picker_gpu();
		return;
	}

	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double h = zmc.height > 0 ? (double)zmc.height : 800.0;
	uint32_t acc = zmc.accent & 0xFFFFFFu;

	gpu_batch_rect(0.0, 0.0, w, h, 0x000000u, 1.0f);

	double clip_y = 56.0;
	double clip_h = fmax(0.0, h - 130.0);

	if (!g_media_is_video) {
		int sw = 0, sh = 0;
		gpu_tex_t tex = media_image_tex(g_media_url, media_viewport_max_px(), &sw, &sh);
		if (tex && sw > 0 && sh > 0) {
			double fit = fmin(w / (double)sw, fmax(1.0, h - 120.0) / (double)sh);
			double dw = sw * fit * g_zoom;
			double dh = sh * fit * g_zoom;
			double dx = (w - dw) * 0.5 + g_pan_x;
			double dy = (h - dh) * 0.5 + g_pan_y;
			gpu_batch_scissor_push(0.0, clip_y, w, clip_h);
			gpu_batch_quad(tex, 0.0, 0.0, 1.0, 1.0, dx, dy, dw, dh, 1.0f);
			gpu_batch_scissor_pop();
		} else {
			gpu_text_draw_str_centred("loading image...", ZTD_FONT_SEMILIGHT, 18.0, w * 0.5, h * 0.5 - 12.0, 0xB3B3B3u, 1.0f);
		}
		g_img_dirty = false;
	} else {
		struct vid_ctx *ctx = g_vid_ctx;
		if (ctx && atomic_load_explicit(&ctx->err_flag, memory_order_acquire)) {
			gpu_text_draw_str_centred(ctx->err, ZTD_FONT_SEMILIGHT, 18.0, w * 0.5, h * 0.5 - 12.0, 0xFF6666u, 1.0f);
		} else if (!ctx || atomic_load_explicit(&ctx->rev, memory_order_acquire) == 0) {
			gpu_text_draw_str_centred("loading video...", ZTD_FONT_SEMILIGHT, 18.0, w * 0.5, h * 0.5 - 12.0, 0xB3B3B3u, 1.0f);
		} else {
			int vw = atomic_load_explicit(&ctx->width, memory_order_acquire);
			int vh = atomic_load_explicit(&ctx->height, memory_order_acquire);
			unsigned rev = atomic_load_explicit(&ctx->rev, memory_order_acquire);
			if (vw > 0 && vh > 0) {
				if (g_vid_tex && !gpu_tex_valid(g_vid_tex)) {
					g_vid_tex = 0;
					g_vid_tex_rev = 0;
				}
				if (!g_vid_tex || g_vid_tex_w != vw || g_vid_tex_h != vh) {
					if (g_vid_tex) gpu_tex_free(g_vid_tex);
					g_vid_tex = gpu_tex_create(vw, vh, GPU_FMT_RGB565);
					if (g_vid_tex) gpu_tex_pin(g_vid_tex, true);
					g_vid_tex_w = vw;
					g_vid_tex_h = vh;
					g_vid_tex_rev = 0;
				}
				if (g_vid_tex && rev != g_vid_tex_rev) {
					int front = atomic_load_explicit(&ctx->front_idx, memory_order_acquire);
					atomic_store_explicit(&ctx->buf_in_use, front, memory_order_release);
					int verify = atomic_load_explicit(&ctx->front_idx, memory_order_acquire);
					if (verify != front) {
						front = verify;
						atomic_store_explicit(&ctx->buf_in_use, front, memory_order_release);
					}
					uint16_t *px = ctx->buf[front];
					if (px && gpu_tex_upload_rgb565(g_vid_tex, vw, vh, px, ctx->buf_stride[front], true)) {
						g_vid_tex_rev = rev;
						atomic_store_explicit(&ctx->has_new_frame, false, memory_order_release);
					}
					atomic_store_explicit(&ctx->buf_in_use, -1, memory_order_release);
				}
				if (g_vid_tex) {
					double fit = fmin(w / (double)vw, fmax(1.0, h - 140.0) / (double)vh);
					double dw = vw * fit, dh = vh * fit;
					double dx = (w - dw) * 0.5, dy = (h - dh) * 0.5;
					gpu_batch_scissor_push(0.0, clip_y, w, clip_h);
					gpu_batch_quad(g_vid_tex, 0.0, 0.0, 1.0, 1.0, dx, dy, dw, dh, 1.0f);
					gpu_batch_scissor_pop();
				}
				double pos_s = (double)atomic_load_explicit(&ctx->pos_ms, memory_order_relaxed) / 1000.0;
				double dur_s = (double)atomic_load_explicit(&ctx->dur_ms, memory_order_relaxed) / 1000.0;
				double bx = ZMC_MARGIN + 56.0;
				double bw = fmax(20.0, w - 2.0 * ZMC_MARGIN - 112.0);
				double by = h - 48.0;
				double pct = dur_s > 0.01 ? fmin(1.0, fmax(0.0, pos_s / dur_s)) : 0.0;
				gpu_batch_rect(bx, by, bw, 4.0, 0x595959u, 1.0f);
				gpu_batch_rect(bx, by, bw * pct, 4.0, acc, 1.0f);
				gpu_batch_sdf_circle(bx + bw * pct, by + 2.0, 6.0, 0.0, acc, 1.0f);
			}
		}
	}

	gpu_batch_rect(0.0, 0.0, w, 56.0, 0x000000u, 0.68f);
	gpu_text_draw_str("<-", ZTD_FONT_SEMILIGHT, 22.0, ZMC_MARGIN, 14.0, 36.0, false, 0xFFFFFFu, 1.0f);
	gpu_text_draw_str(g_media_filename, ZTD_FONT_SEMILIGHT, 18.0, ZMC_MARGIN + 34.0, 16.0,
		fmax(20.0, w - 2.0 * ZMC_MARGIN - 40.0), true, 0xFFFFFFu, 1.0f);

	char status[256];
	uint64_t until = 0;
	pthread_mutex_lock(&g_save_lock);
	snprintf(status, sizeof(status), "%s", g_save_status);
	until = g_save_status_until;
	pthread_mutex_unlock(&g_save_lock);
	if (status[0] && platform_now_ms() < until) {
		gpu_batch_rect(ZMC_MARGIN, h - 130.0, w - 2.0 * ZMC_MARGIN, 34.0, acc, 0.95f);
		gpu_text_draw_str_centred(status, ZTD_FONT_SEMIBOLD, 12.5, w * 0.5, h - 121.0, 0xFFFFFFu, 1.0f);
	}

	double sx = w - ZMC_MARGIN - 26.0;
	double sy = h - 46.0;
	gpu_batch_sdf_circle(sx, sy, 22.0, 0.0, 0x000000u, 0.78f);
	gpu_batch_sdf_circle(sx, sy, 22.0, 1.8, 0xFFFFFFu, 1.0f);
	gpu_batch_sdf_line(sx, sy - 8.0, sx, sy + 4.0, 2.0, 0xFFFFFFu, 1.0f);
	gpu_batch_sdf_tri(sx - 6.0, sy + 1.0, sx + 6.0, sy + 1.0, sx, sy + 9.0, 0xFFFFFFu, 1.0f);

	if (g_media_is_video) {
		bool paused = g_vid_ctx ? atomic_load_explicit(&g_vid_ctx->paused, memory_order_relaxed) : false;
		double px = ZMC_MARGIN + 22.0;
		double py = sy;
		gpu_batch_sdf_circle(px, py, 22.0, 0.0, 0x000000u, 0.78f);
		gpu_batch_sdf_circle(px, py, 22.0, 1.8, 0xFFFFFFu, 1.0f);
		if (paused) {
			gpu_batch_sdf_tri(px - 5.0, py - 8.0, px - 5.0, py + 8.0, px + 8.0, py, 0xFFFFFFu, 1.0f);
		} else {
			gpu_batch_rect(px - 6.0, py - 7.5, 4.0, 15.0, 0xFFFFFFu, 1.0f);
			gpu_batch_rect(px + 2.0, py - 7.5, 4.0, 15.0, 0xFFFFFFu, 1.0f);
		}
	}
}

static bool touch_file_picker(int phase, int id, double x, double y) {
	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	uint64_t now_us = platform_now_us();

	if (phase == 0) {
		g_fp_flinging = false;
		g_fp_dragging = true;
		g_fp_drag_id = id;
		g_fp_down_x = x;
		g_fp_down_y = y;
		g_fp_last_y = y;
		g_fp_down_scroll = g_fp_scroll;
		g_fp_last_us = now_us;
		g_fp_vel = 0.0;
		g_fp_moved = false;
		if (y >= g_fp_list_top) {
			int row = (int)((y - g_fp_list_top + g_fp_scroll) / FP_ROW_H);
			if (row >= 0 && row < g_fp_n) {
				g_fp_press_row = row;
				g_fp_press_fx = fmax(0.0, fmin(1.0, x / fmax(1.0, w)));
				g_fp_press_fy = fmax(0.0, fmin(1.0, fmod(y - g_fp_list_top + g_fp_scroll, FP_ROW_H) / FP_ROW_H));
				g_fp_press_from = g_fp_press_val;
				g_fp_press_to = 1.0;
				g_fp_press_us = now_us;
				ztd_frame_sync();
			}
		}
		return true;
	}
	if (!g_fp_dragging || id != g_fp_drag_id) return true;
	if (phase == 1) {
		double dy = y - g_fp_last_y;
		double dt_ms = (g_fp_last_us > 0 && now_us > g_fp_last_us) ? (double)(now_us - g_fp_last_us) / 1000.0 : 16.0;
		if (dt_ms < 4.0) dt_ms = 4.0;
		if (dt_ms > 80.0) dt_ms = 80.0;
		if (fabs(y - g_fp_down_y) > 8.0 || fabs(x - g_fp_down_x) > 8.0) {
			g_fp_moved = true;
			if (g_fp_press_row >= 0) {
				g_fp_press_from = g_fp_press_val;
				g_fp_press_to = 0.0;
				g_fp_press_us = now_us;
			}
		}
		if (g_fp_moved && g_fp_down_y >= g_fp_list_top) {
			g_fp_scroll = g_fp_down_scroll - (y - g_fp_down_y);
			if (g_fp_scroll < 0.0) g_fp_scroll = 0.0;
			if (g_fp_scroll > g_fp_max_scroll) g_fp_scroll = g_fp_max_scroll;
			double iv = -(dy / dt_ms) * 1000.0;
			g_fp_vel = g_fp_vel * 0.4 + iv * 0.6;
			zmc_present();
		}
		g_fp_last_y = y;
		g_fp_last_us = now_us;
		return true;
	}
	g_fp_dragging = false;
	if (g_fp_press_row >= 0) {
		g_fp_press_from = g_fp_press_val;
		g_fp_press_to = 0.0;
		g_fp_press_us = now_us;
	}
	if (phase == 2 && !g_fp_moved) {
		double tx = g_fp_down_x, ty = g_fp_down_y;
		if (ty < 60.0 && tx < 90.0) {
			zmc_haptic("tap");
			ztd_nav_go(GPU_PAGE_CHAT, -1);
			return true;
		}
		if (ty >= 64.0 && ty <= 104.0) {
			bool has_sd = (access("/mnt/sdcard", R_OK) == 0);
			static const double widths[4] = { 82.0, 92.0, 74.0, 44.0 };
			double qx = ZMC_MARGIN;
			for (int i = 0; i < 4; i++) {
				if (i == 2 && !has_sd) continue;
				if (tx >= qx && tx <= qx + widths[i]) {
					const char *home = getenv("HOME");
					char buf[512];
					if (i == 0) snprintf(buf, sizeof(buf), "%s/Pictures", home && home[0] ? home : "/tmp");
					else if (i == 1) snprintf(buf, sizeof(buf), "%s/Downloads", home && home[0] ? home : "/tmp");
					else if (i == 2) snprintf(buf, sizeof(buf), "/mnt/sdcard");
					else {
						snprintf(buf, sizeof(buf), "%s", g_fp_dir);
						char *sl = strrchr(buf, '/');
						if (sl && sl != buf) *sl = '\0';
						else snprintf(buf, sizeof(buf), "/");
					}
					fp_load_dir(buf);
					zmc_present();
					return true;
				}
				qx += widths[i] + 8.0;
			}
			return true;
		}
		if (g_fp_has_confirm && ty >= g_fp_confirm_y && ty <= g_fp_confirm_y + 42.0) {
			for (int i = 0; i < g_fp_n; i++) {
				if (g_fp_entries[i].selected) ui_chat_add_attachment(g_fp_entries[i].path);
			}
			ztd_nav_go(GPU_PAGE_CHAT, -1);
			return true;
		}
		if (ty >= g_fp_list_top) {
			int idx = (int)((ty - g_fp_list_top + g_fp_scroll) / FP_ROW_H);
			if (idx >= 0 && idx < g_fp_n) {
				struct picker_entry *e = &g_fp_entries[idx];
				if (e->is_dir) {
					fp_load_dir(e->path);
				} else if (e->selected) {
					e->selected = false;
					g_fp_selected--;
				} else {
					int64_t lim = store_upload_limit_bytes();
					if (e->size > lim) {
						char sz[32];
						format_bytes(lim, sz, sizeof(sz));
						snprintf(g_fp_err, sizeof(g_fp_err), "Exceeds %s limit", sz);
					} else if (g_fp_selected >= ZTD_MAX_PENDING_UPLOADS) {
						snprintf(g_fp_err, sizeof(g_fp_err), "Max %d files", ZTD_MAX_PENDING_UPLOADS);
					} else {
						e->selected = true;
						g_fp_selected++;
						g_fp_err[0] = '\0';
					}
				}
				zmc_haptic("tap");
				zmc_present();
			}
			return true;
		}
	} else if (phase == 2 && g_fp_moved && fabs(g_fp_vel) > 40.0) {
		g_fp_flinging = true;
		g_fp_fling_us = now_us;
	}
	ztd_frame_sync();
	return true;
}

bool ui_media_touch(enum ztd_gpu_page page, int phase, int id, double x, double y, uint32_t time) {
	(void)id;
	(void)time;
	if (page == GPU_PAGE_FILE_PICKER) return touch_file_picker(phase, id, x, y);
	if (page != GPU_PAGE_MEDIA) return false;

	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double h = zmc.height > 0 ? (double)zmc.height : 800.0;

	if (phase == 0 && y < 60.0 && x < 80.0) {
		zmc_haptic("tap");
		video_stop();
		ztd_nav_go(GPU_PAGE_CHAT, -1);
		return true;
	}
	if (phase == 0 && y > h - 86.0) {
		double sx = w - ZMC_MARGIN - 26.0;
		double sy = h - 46.0;
		if (fabs(x - sx) <= 30.0 && fabs(y - sy) <= 30.0) {
			pthread_mutex_lock(&g_save_lock);
			snprintf(g_save_status, sizeof(g_save_status), "Saving...");
			g_save_status_until = platform_now_ms() + 10000;
			pthread_mutex_unlock(&g_save_lock);
			media_save_to_downloads_async(g_media_url, g_media_filename, on_save_done);
			zmc_haptic("tap");
			zmc_present();
			return true;
		}
		if (g_media_is_video) {
			double px = ZMC_MARGIN + 22.0;
			if (fabs(x - px) <= 30.0 && fabs(y - sy) <= 30.0) {
				if (g_vid_ctx) {
					bool paused = atomic_load_explicit(&g_vid_ctx->paused, memory_order_relaxed);
					atomic_store_explicit(&g_vid_ctx->paused, !paused, memory_order_release);
				}
				zmc_haptic("tap");
				ztd_frame_sync();
				zmc_present();
				return true;
			}
			double bx = ZMC_MARGIN + 56.0;
			double bw = fmax(20.0, w - 2.0 * ZMC_MARGIN - 112.0);
			if (g_vid_ctx && x >= bx && x <= bx + bw) {
				double dur_s = (double)atomic_load_explicit(&g_vid_ctx->dur_ms, memory_order_relaxed) / 1000.0;
				if (dur_s > 0.01) {
					int64_t ms = (int64_t)(((x - bx) / bw) * dur_s * 1000.0);
					atomic_store_explicit(&g_vid_ctx->seek_to_ms, ms, memory_order_release);
					zmc_present();
					return true;
				}
			}
		}
		return true;
	}
	if (g_media_is_video) {
		if (phase == 0 && g_vid_ctx) {
			bool paused = atomic_load_explicit(&g_vid_ctx->paused, memory_order_relaxed);
			atomic_store_explicit(&g_vid_ctx->paused, !paused, memory_order_release);
			ztd_frame_sync();
			zmc_present();
		}
		return true;
	}
	if (phase == 0) {
		uint64_t now = platform_now_ms();
		if (now - g_last_tap_ms < 280) {
			g_zoom = (g_zoom < 1.5) ? 2.5 : 1.0;
			g_pan_x = g_pan_y = 0.0;
			g_last_tap_ms = 0;
			g_img_dirty = true;
			ztd_frame_sync();
			zmc_present();
			return true;
		}
		g_last_tap_ms = now;
		g_dragging = (g_zoom > 1.05);
		g_drag_last_x = x;
		g_drag_last_y = y;
		return g_dragging;
	} else if (phase == 1 && g_dragging) {
		g_pan_x += x - g_drag_last_x;
		g_pan_y += y - g_drag_last_y;
		g_drag_last_x = x;
		g_drag_last_y = y;
		double lim_x = w * 0.75, lim_y = h * 0.75;
		if (g_pan_x > lim_x) g_pan_x = lim_x;
		if (g_pan_x < -lim_x) g_pan_x = -lim_x;
		if (g_pan_y > lim_y) g_pan_y = lim_y;
		if (g_pan_y < -lim_y) g_pan_y = -lim_y;
		g_img_dirty = true;
		ztd_frame_sync();
		zmc_present();
		return true;
	} else if (phase == 2) {
		g_dragging = false;
	}
	return false;
}

void ui_media_resized(void) {}

bool ui_media_back(enum ztd_gpu_page page) {
	if (page == GPU_PAGE_MEDIA) {
		video_stop();
		ztd_nav_go(GPU_PAGE_CHAT, -1);
		return true;
	}
	if (page == GPU_PAGE_FILE_PICKER) {
		ztd_nav_go(GPU_PAGE_CHAT, -1);
		return true;
	}
	return false;
}

void ui_media_on_leave(enum ztd_gpu_page page) {
	if (page == GPU_PAGE_MEDIA) {
		video_stop();
		g_img_dirty = false;
	}
	if (page == GPU_PAGE_FILE_PICKER) {
		g_fp_flinging = false;
		g_fp_dragging = false;
		g_fp_press_row = -1;
	}
}
