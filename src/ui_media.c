#include "ztdiscord.h"

#include <dirent.h>
#include <math.h>
#include <pthread.h>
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

struct picker_entry {
	char name[160];
	char path[512];
	int64_t size;
	bool is_dir;
	bool is_image;
	bool selected;
};

static bool g_media_is_video = false;
static char g_media_url[512];
static char g_media_filename[160];
static char g_save_status[256];
static uint64_t g_save_status_until = 0;

static double g_zoom = 1.0;
static double g_pan_x = 0.0, g_pan_y = 0.0;
static double g_drag_last_x = 0.0, g_drag_last_y = 0.0;
static bool g_dragging = false;
static uint64_t g_last_tap_ms = 0;

static pthread_t g_vid_thread;
static bool g_vid_running = false;
static volatile bool g_vid_stop = false;
static volatile bool g_vid_paused = false;
static volatile double g_vid_seek_to = -1.0;
static pthread_mutex_t g_vid_lock = PTHREAD_MUTEX_INITIALIZER;
static cairo_surface_t *g_vid_surf = NULL;
static unsigned g_vid_rev = 1;
static int g_vid_w = 0, g_vid_h = 0;
static double g_vid_pos = 0.0, g_vid_dur = 0.0;
static char g_vid_err[96];

static struct pw_thread_loop *g_vid_pw_loop = NULL;
static struct pw_stream *g_vid_pw_stream = NULL;
static int16_t g_aud_ring[48000 * 4];
static size_t g_aud_r = 0, g_aud_w = 0, g_aud_count = 0;
static pthread_mutex_t g_aud_lock = PTHREAD_MUTEX_INITIALIZER;

static char g_fp_dir[512];
static struct picker_entry g_fp_entries[MAX_PICKER_ENTRIES];
static int g_fp_n = 0;
static int g_fp_selected = 0;
static char g_fp_err[128];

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
	DIR *d = opendir(dir);
	if (!d) {
		snprintf(g_fp_err, sizeof(g_fp_err), "Cannot open directory");
		return;
	}
	struct dirent *de;
	while ((de = readdir(d)) != NULL && g_fp_n < MAX_PICKER_ENTRIES) {
		if (de->d_name[0] == '.') continue;
		char full[512];
		snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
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
	zmc_go(PAGE_FILE_PICKER, 1);
}

static void on_vid_audio_process(void *ud) {
	(void)ud;
	struct pw_buffer *b = pw_stream_dequeue_buffer(g_vid_pw_stream);
	if (!b) return;
	struct spa_buffer *buf = b->buffer;
	int16_t *dst = buf->datas[0].data;
	if (!dst) { pw_stream_queue_buffer(g_vid_pw_stream, b); return; }
	uint32_t max_frames = buf->datas[0].maxsize / (sizeof(int16_t) * 2);
	uint32_t frames = max_frames > 1024 ? 1024 : max_frames;
	size_t cap = sizeof(g_aud_ring) / sizeof(g_aud_ring[0]);
	pthread_mutex_lock(&g_aud_lock);
	for (uint32_t i = 0; i < frames * 2; i++) {
		if (!g_vid_paused && g_aud_count > 0) {
			dst[i] = g_aud_ring[g_aud_r];
			g_aud_r = (g_aud_r + 1) % cap;
			g_aud_count--;
		} else {
			dst[i] = 0;
		}
	}
	pthread_mutex_unlock(&g_aud_lock);
	buf->datas[0].chunk->offset = 0;
	buf->datas[0].chunk->stride = sizeof(int16_t) * 2;
	buf->datas[0].chunk->size = frames * sizeof(int16_t) * 2;
	pw_stream_queue_buffer(g_vid_pw_stream, b);
}

static const struct pw_stream_events g_vid_pw_events = {
	PW_VERSION_STREAM_EVENTS,
	.process = on_vid_audio_process,
};

static bool vid_audio_start(void) {
	pw_init(NULL, NULL);
	g_vid_pw_loop = pw_thread_loop_new("ztd-vid-aud", NULL);
	if (!g_vid_pw_loop) return false;
	pw_thread_loop_lock(g_vid_pw_loop);
	g_vid_pw_stream = pw_stream_new_simple(
		pw_thread_loop_get_loop(g_vid_pw_loop),
		"ztDiscord Video",
		pw_properties_new(
			PW_KEY_MEDIA_TYPE, "Audio",
			PW_KEY_MEDIA_CATEGORY, "Playback",
			PW_KEY_MEDIA_ROLE, "Movie",
			NULL),
		&g_vid_pw_events,
		NULL);
	if (!g_vid_pw_stream) {
		pw_thread_loop_unlock(g_vid_pw_loop);
		pw_thread_loop_destroy(g_vid_pw_loop);
		g_vid_pw_loop = NULL;
		return false;
	}
	uint8_t pod_buf[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
	const struct spa_pod *params[1];
	params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat,
		&SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_S16, .rate = 48000, .channels = 2));
	pw_stream_connect(g_vid_pw_stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
		PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
		params, 1);
	pw_thread_loop_start(g_vid_pw_loop);
	pw_thread_loop_unlock(g_vid_pw_loop);
	return true;
}

static void vid_audio_stop(void) {
	if (!g_vid_pw_loop) return;
	pw_thread_loop_stop(g_vid_pw_loop);
	if (g_vid_pw_stream) { pw_stream_destroy(g_vid_pw_stream); g_vid_pw_stream = NULL; }
	pw_thread_loop_destroy(g_vid_pw_loop);
	g_vid_pw_loop = NULL;
	pthread_mutex_lock(&g_aud_lock);
	g_aud_r = g_aud_w = g_aud_count = 0;
	pthread_mutex_unlock(&g_aud_lock);
}

static void *video_decode_thread(void *arg) {
	char *url = arg;
	char local_path[720];
	if (!media_download_to_cache(url, local_path, sizeof(local_path))) {
		snprintf(local_path, sizeof(local_path), "%s", url);
	}
	AVFormatContext *fmt = NULL;
	if (avformat_open_input(&fmt, local_path, NULL, NULL) < 0) {
		pthread_mutex_lock(&g_vid_lock);
		snprintf(g_vid_err, sizeof(g_vid_err), "Cannot open video");
		pthread_mutex_unlock(&g_vid_lock);
		free(url);
		store_wake_ui();
		return NULL;
	}
	if (avformat_find_stream_info(fmt, NULL) < 0) {
		avformat_close_input(&fmt);
		free(url);
		return NULL;
	}
	int vidx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	int aidx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
	if (vidx < 0) {
		avformat_close_input(&fmt);
		free(url);
		return NULL;
	}
	AVStream *vst = fmt->streams[vidx];
	const AVCodec *vc = avcodec_find_decoder(vst->codecpar->codec_id);
	AVCodecContext *vctx = vc ? avcodec_alloc_context3(vc) : NULL;
	if (!vctx) { avformat_close_input(&fmt); free(url); return NULL; }
	avcodec_parameters_to_context(vctx, vst->codecpar);
	if (avcodec_open2(vctx, vc, NULL) < 0) {
		avcodec_free_context(&vctx);
		avformat_close_input(&fmt);
		free(url);
		return NULL;
	}

	AVCodecContext *actx = NULL;
	SwrContext *swr = NULL;
	AVStream *ast = NULL;
	if (aidx >= 0) {
		ast = fmt->streams[aidx];
		const AVCodec *ac = avcodec_find_decoder(ast->codecpar->codec_id);
		if (ac) {
			actx = avcodec_alloc_context3(ac);
			avcodec_parameters_to_context(actx, ast->codecpar);
			if (avcodec_open2(actx, ac, NULL) == 0) {
				AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
				swr_alloc_set_opts2(&swr, &out_ch, AV_SAMPLE_FMT_S16, 48000,
					&actx->ch_layout, actx->sample_fmt, actx->sample_rate, 0, NULL);
				if (swr) swr_init(swr);
				vid_audio_start();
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
	struct SwsContext *sws = sws_getContext(sw, sh, vctx->pix_fmt, dw, dh, AV_PIX_FMT_BGRA, SWS_BILINEAR, NULL, NULL, NULL);
	pthread_mutex_lock(&g_vid_lock);
	g_vid_w = dw;
	g_vid_h = dh;
	if (fmt->duration > 0) g_vid_dur = (double)fmt->duration / AV_TIME_BASE;
	pthread_mutex_unlock(&g_vid_lock);

	AVPacket *pkt = av_packet_alloc();
	AVFrame *frm = av_frame_alloc();
	AVFrame *afrm = av_frame_alloc();
	uint64_t clock_base_ms = platform_now_ms();
	double pts_base = 0.0;
	bool have_base = false;

	while (!g_vid_stop) {
		if (g_vid_seek_to >= 0.0) {
			double st_sec = g_vid_seek_to;
			g_vid_seek_to = -1.0;
			av_seek_frame(fmt, -1, (int64_t)(st_sec * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD);
			avcodec_flush_buffers(vctx);
			if (actx) avcodec_flush_buffers(actx);
			pthread_mutex_lock(&g_aud_lock);
			g_aud_r = g_aud_w = g_aud_count = 0;
			pthread_mutex_unlock(&g_aud_lock);
			have_base = false;
		}
		if (g_vid_paused) {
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
			while (avcodec_receive_frame(vctx, frm) == 0 && !g_vid_stop) {
				double pts = (frm->best_effort_timestamp != AV_NOPTS_VALUE)
					? (double)frm->best_effort_timestamp * av_q2d(vst->time_base) : g_vid_pos + 0.033;
				if (!have_base) { clock_base_ms = platform_now_ms(); pts_base = pts; have_base = true; }
				double target_ms = (pts - pts_base) * 1000.0;
				double elapsed_ms = (double)(platform_now_ms() - clock_base_ms);
				if (target_ms > elapsed_ms + 2.0) {
					double wait_ms = fmin(100.0, target_ms - elapsed_ms);
					usleep((useconds_t)(wait_ms * 1000.0));
				}
				pthread_mutex_lock(&g_vid_lock);
				if (!g_vid_surf || cairo_image_surface_get_width(g_vid_surf) != dw || cairo_image_surface_get_height(g_vid_surf) != dh) {
					if (g_vid_surf) cairo_surface_destroy(g_vid_surf);
					g_vid_surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, dw, dh);
				}
				cairo_surface_flush(g_vid_surf);
				uint8_t *dstp[4] = { cairo_image_surface_get_data(g_vid_surf), NULL, NULL, NULL };
				int dsts[4] = { cairo_image_surface_get_stride(g_vid_surf), 0, 0, 0 };
				sws_scale(sws, (const uint8_t *const *)frm->data, frm->linesize, 0, sh, dstp, dsts);
				cairo_surface_mark_dirty(g_vid_surf);
				g_vid_rev++;
				g_vid_pos = pts;
				pthread_mutex_unlock(&g_vid_lock);
			}
		} else if (actx && swr && pkt->stream_index == aidx && avcodec_send_packet(actx, pkt) == 0) {
			while (avcodec_receive_frame(actx, afrm) == 0 && !g_vid_stop) {
				int out_samples = swr_get_out_samples(swr, afrm->nb_samples);
				if (out_samples <= 0) continue;
				int16_t *abuf = malloc((size_t)out_samples * 2 * sizeof(int16_t));
				if (!abuf) continue;
				uint8_t *outp[1] = { (uint8_t *)abuf };
				int conv = swr_convert(swr, outp, out_samples, (const uint8_t **)afrm->data, afrm->nb_samples);
				if (conv > 0) {
					size_t cap = sizeof(g_aud_ring) / sizeof(g_aud_ring[0]);
					pthread_mutex_lock(&g_aud_lock);
					for (int i = 0; i < conv * 2; i++) {
						if (g_aud_count < cap) {
							g_aud_ring[g_aud_w] = abuf[i];
							g_aud_w = (g_aud_w + 1) % cap;
							g_aud_count++;
						}
					}
					pthread_mutex_unlock(&g_aud_lock);
				}
				free(abuf);
			}
		}
		av_packet_unref(pkt);
	}

	vid_audio_stop();
	av_frame_free(&afrm);
	av_frame_free(&frm);
	av_packet_free(&pkt);
	sws_freeContext(sws);
	if (swr) swr_free(&swr);
	if (actx) avcodec_free_context(&actx);
	avcodec_free_context(&vctx);
	avformat_close_input(&fmt);
	free(url);
	return NULL;
}

static void video_stop(void) {
	if (g_vid_running) {
		g_vid_stop = true;
		pthread_join(g_vid_thread, NULL);
		g_vid_running = false;
	}
	pthread_mutex_lock(&g_vid_lock);
	if (g_vid_surf) { cairo_surface_destroy(g_vid_surf); g_vid_surf = NULL; }
	pthread_mutex_unlock(&g_vid_lock);
	zmc_on_frame(NULL);
}

static void vid_frame_step(void) {
	if (zmc.page == PAGE_MEDIA && g_media_is_video) zmc_present();
	else zmc_on_frame(NULL);
}

void ui_media_open_image(const char *url, const char *filename) {
	video_stop();
	g_media_is_video = false;
	g_zoom = 1.0; g_pan_x = g_pan_y = 0.0; g_dragging = false;
	g_save_status[0] = '\0';
	snprintf(g_media_url, sizeof(g_media_url), "%s", url ? url : "");
	snprintf(g_media_filename, sizeof(g_media_filename), "%s", filename && filename[0] ? filename : "image.png");
	zmc_go(PAGE_MEDIA, 1);
}

void ui_media_open_video(const char *url, const char *filename, double duration_secs) {
	video_stop();
	g_media_is_video = true;
	g_vid_stop = false;
	g_vid_paused = false;
	g_vid_seek_to = -1.0;
	g_vid_pos = 0.0;
	g_vid_dur = duration_secs > 0 ? duration_secs : 0.0;
	g_vid_err[0] = '\0';
	g_save_status[0] = '\0';
	snprintf(g_media_url, sizeof(g_media_url), "%s", url ? url : "");
	snprintf(g_media_filename, sizeof(g_media_filename), "%s", filename && filename[0] ? filename : "video.mp4");
	char *u = strdup(g_media_url);
	if (pthread_create(&g_vid_thread, NULL, video_decode_thread, u) == 0) {
		g_vid_running = true;
		zmc_on_frame(vid_frame_step);
	} else {
		free(u);
	}
	zmc_go(PAGE_MEDIA, 1);
}

static double render_file_picker(cairo_t *cr) {
	double y = zmc_header(cr, "attach");
	const char *home = getenv("HOME");
	char pic[512], dl[512];
	snprintf(pic, sizeof(pic), "%s/Pictures", home && home[0] ? home : "/tmp");
	snprintf(dl, sizeof(dl), "%s/Downloads", home && home[0] ? home : "/tmp");

	double qx = ZMC_MARGIN;
	cairo_set_source_rgb(cr, 0.22, 0.22, 0.22);
	cairo_rectangle(cr, qx, y, 86, 34); cairo_fill(cr);
	zmc_add_hit(qx, y, 86, 34, ACT_FILE_DIR_JUMP, 0);
	zmc_fg(cr); zmc_text_centred(cr, "Pictures", FONT_SEMIBOLD, 12, qx + 43, y + 9);
	qx += 94;

	cairo_set_source_rgb(cr, 0.22, 0.22, 0.22);
	cairo_rectangle(cr, qx, y, 96, 34); cairo_fill(cr);
	zmc_add_hit(qx, y, 96, 34, ACT_FILE_DIR_JUMP, 1);
	zmc_fg(cr); zmc_text_centred(cr, "Downloads", FONT_SEMIBOLD, 12, qx + 48, y + 9);
	qx += 104;

	if (access("/mnt/sdcard", R_OK) == 0) {
		cairo_set_source_rgb(cr, 0.22, 0.22, 0.22);
		cairo_rectangle(cr, qx, y, 78, 34); cairo_fill(cr);
		zmc_add_hit(qx, y, 78, 34, ACT_FILE_DIR_JUMP, 2);
		zmc_fg(cr); zmc_text_centred(cr, "SDCard", FONT_SEMIBOLD, 12, qx + 39, y + 9);
		qx += 86;
	}
	cairo_set_source_rgb(cr, 0.22, 0.22, 0.22);
	cairo_rectangle(cr, qx, y, 48, 34); cairo_fill(cr);
	zmc_add_hit(qx, y, 48, 34, ACT_FILE_DIR_JUMP, 3);
	zmc_fg(cr); zmc_text_centred(cr, "..", FONT_SEMIBOLD, 14, qx + 24, y + 8);
	y += 46;

	cairo_set_source_rgb(cr, 0.56, 0.56, 0.56);
	zmc_text_line(cr, g_fp_dir, FONT_REGULAR, 11.5, ZMC_MARGIN, y, zmc.width - 2 * ZMC_MARGIN);
	y += 22;

	if (g_fp_err[0]) {
		zmc_set_rgb(cr, zmc.accent);
		zmc_text(cr, g_fp_err, FONT_REGULAR, 13, ZMC_MARGIN, y, zmc.width - 2 * ZMC_MARGIN);
		y += 24;
	}

	if (g_fp_selected > 0) {
		char lbl[64];
		snprintf(lbl, sizeof(lbl), "attach %d selected", g_fp_selected);
		y = zmc_button(cr, ZMC_MARGIN, y, zmc.width - 2 * ZMC_MARGIN, lbl, ACT_FILE_CONFIRM, 0) + 8;
	}

	for (int i = 0; i < g_fp_n; i++) {
		const struct picker_entry *e = &g_fp_entries[i];
		double rh = 56;
		if (e->selected) {
			zmc_set_rgb(cr, zmc.accent);
			cairo_rectangle(cr, ZMC_MARGIN, y, 5, rh - 4);
			cairo_fill(cr);
		}
		double tx = ZMC_MARGIN + 10;
		if (e->is_image) {
			cairo_surface_t *th = media_local_thumb_get(e->path, 96);
			if (th) zmc_picture(cr, th, tx, y + 4, 44);
			else {
				cairo_set_source_rgb(cr, 0.22, 0.22, 0.22);
				cairo_rectangle(cr, tx, y + 4, 44, 44);
				cairo_fill(cr);
			}
			tx += 56;
		} else {
			cairo_set_source_rgb(cr, e->is_dir ? 0.30 : 0.20, e->is_dir ? 0.30 : 0.20, e->is_dir ? 0.30 : 0.20);
			cairo_rectangle(cr, tx, y + 4, 44, 44);
			cairo_fill(cr);
			zmc_fg(cr);
			zmc_text_centred(cr, e->is_dir ? "DIR" : "FILE", FONT_SEMIBOLD, 10, tx + 22, y + 18);
			tx += 56;
		}
		zmc_fg(cr);
		zmc_text_line(cr, e->name, FONT_SEMILIGHT, 17, tx, y + 6, zmc.width - tx - ZMC_MARGIN);
		char sub[64];
		if (e->is_dir) snprintf(sub, sizeof(sub), "folder");
		else format_bytes(e->size, sub, sizeof(sub));
		cairo_set_source_rgb(cr, 0.56, 0.56, 0.56);
		zmc_text_line(cr, sub, FONT_REGULAR, 11.5, tx, y + 30, zmc.width - tx - ZMC_MARGIN);
		zmc_add_hit(ZMC_MARGIN, y, zmc.width - 2 * ZMC_MARGIN, rh, ACT_FILE_ENTRY, i);
		y += rh;
	}
	(void)pic; (void)dl;
	return y + 40;
}

double ui_media_render(cairo_t *cr, int page) {
	if (page == PAGE_FILE_PICKER) return render_file_picker(cr);

	cairo_set_source_rgb(cr, 0, 0, 0);
	cairo_paint(cr);
	if (!g_media_is_video) {
		unsigned rev = 0;
		cairo_surface_t *s = media_image_get(g_media_url, media_viewport_max_px(), &rev);
		if (s) {
			double sw = cairo_image_surface_get_width(s);
			double sh = cairo_image_surface_get_height(s);
			double fit = fmin((double)zmc.width / sw, (double)(zmc.height - 120) / sh);
			double dw = sw * fit * g_zoom;
			double dh = sh * fit * g_zoom;
			double dx = (zmc.width - dw) * 0.5 + g_pan_x;
			double dy = (zmc.height - dh) * 0.5 + g_pan_y;
			cairo_save(cr);
			cairo_translate(cr, dx, dy);
			cairo_scale(cr, dw / sw, dh / sh);
			cairo_set_source_surface(cr, s, 0, 0);
			cairo_paint(cr);
			cairo_restore(cr);
		} else {
			cairo_set_source_rgb(cr, 0.7, 0.7, 0.7);
			zmc_text_centred(cr, "loading image...", FONT_SEMILIGHT, 18, zmc.width * 0.5, zmc.height * 0.5 - 12);
		}
	} else {
		pthread_mutex_lock(&g_vid_lock);
		if (g_vid_err[0]) {
			cairo_set_source_rgb(cr, 1, 0.4, 0.4);
			zmc_text_centred(cr, g_vid_err, FONT_SEMILIGHT, 18, zmc.width * 0.5, zmc.height * 0.5);
		} else if (!g_vid_surf) {
			cairo_set_source_rgb(cr, 0.7, 0.7, 0.7);
			zmc_text_centred(cr, "loading video...", FONT_SEMILIGHT, 18, zmc.width * 0.5, zmc.height * 0.5);
		}
		pthread_mutex_unlock(&g_vid_lock);
	}

	cairo_set_source_rgba(cr, 0, 0, 0, 0.65);
	cairo_rectangle(cr, 0, 0, zmc.width, 56);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 1, 1, 1);
	zmc_text(cr, "<-", FONT_SEMILIGHT, 22, ZMC_MARGIN, 14, 0);
	zmc_text_line(cr, g_media_filename, FONT_SEMILIGHT, 18, ZMC_MARGIN + 34, 16, zmc.width - 2 * ZMC_MARGIN - 40);
	zmc_add_hit(0, 0, 64, 56, ACT_MEDIA_BACK, 0);

	if (g_save_status[0] && platform_now_ms() < g_save_status_until) {
		zmc_set_rgb(cr, zmc.accent);
		cairo_rectangle(cr, ZMC_MARGIN, zmc.height - 130, zmc.width - 2 * ZMC_MARGIN, 34);
		cairo_fill(cr);
		cairo_set_source_rgb(cr, 1, 1, 1);
		zmc_text_centred(cr, g_save_status, FONT_SEMIBOLD, 12.5, zmc.width * 0.5, zmc.height - 120);
	}

	double sx = zmc.width - ZMC_MARGIN - 26;
	double sy = zmc.height - 46;
	cairo_set_source_rgba(cr, 0, 0, 0, 0.75);
	cairo_arc(cr, sx, sy, 22, 0, 2 * M_PI);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_set_line_width(cr, 1.8);
	cairo_arc(cr, sx, sy, 22, 0, 2 * M_PI);
	cairo_stroke(cr);
	zmc_text_centred(cr, "↓", FONT_SEMIBOLD, 18, sx, sy - 11);
	zmc_add_hit(sx - 26, sy - 26, 52, 52, ACT_MEDIA_SAVE, 0);

	if (g_media_is_video) {
		double px = ZMC_MARGIN + 22, py = sy;
		cairo_set_source_rgba(cr, 0, 0, 0, 0.75);
		cairo_arc(cr, px, py, 22, 0, 2 * M_PI);
		cairo_fill(cr);
		cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_set_line_width(cr, 1.8);
		cairo_arc(cr, px, py, 22, 0, 2 * M_PI);
		cairo_stroke(cr);
		zmc_text_centred(cr, g_vid_paused ? "▶" : "❚❚", FONT_SEMIBOLD, 13, px, py - 9);
		zmc_add_hit(px - 26, py - 26, 52, 52, ACT_MEDIA_PLAYPAUSE, 0);
	}
	return zmc.height;
}

void ui_media_overlay(int page) {
	if (page != PAGE_MEDIA || !g_media_is_video) return;
	pthread_mutex_lock(&g_vid_lock);
	if (g_vid_surf && g_vid_w > 0 && g_vid_h > 0) {
		double fit = fmin((double)zmc.width / g_vid_w, (double)(zmc.height - 140) / g_vid_h);
		double dw = g_vid_w * fit, dh = g_vid_h * fit;
		double dx = (zmc.width - dw) * 0.5, dy = (zmc.height - dh) * 0.5;
		double q[4][3] = { { dx, dy, 0 }, { dx + dw, dy, 0 }, { dx, dy + dh, 0 }, { dx + dw, dy + dh, 0 } };
		zmc_gpu_quad(g_vid_surf, g_vid_rev, q, 1.0);

		double bx = ZMC_MARGIN + 56, bw = zmc.width - 2 * ZMC_MARGIN - 112, by = zmc.height - 48;
		zmc_gpu_rect(bx, by, bw, 4, 0.35, 0.35, 0.35);
		double pct = g_vid_dur > 0.01 ? fmin(1.0, g_vid_pos / g_vid_dur) : 0.0;
		double r = ((zmc.accent >> 16) & 0xFF) / 255.0;
		double g = ((zmc.accent >> 8) & 0xFF) / 255.0;
		double b = (zmc.accent & 0xFF) / 255.0;
		zmc_gpu_rect(bx, by, bw * pct, 4, r, g, b);
	}
	pthread_mutex_unlock(&g_vid_lock);
}

bool ui_media_touch(int phase, int id, double x, double y, uint32_t time) {
	(void)id; (void)time;
	if (zmc.page != PAGE_MEDIA) return false;
	if (y < 60) return false;
	if (y > zmc.height - 80) {
		if (g_media_is_video && phase == 0) {
			double bx = ZMC_MARGIN + 56, bw = zmc.width - 2 * ZMC_MARGIN - 112;
			if (x >= bx && x <= bx + bw && g_vid_dur > 0.01) {
				g_vid_seek_to = ((x - bx) / bw) * g_vid_dur;
				return true;
			}
		}
		return false;
	}
	if (g_media_is_video) {
		if (phase == 0) { g_vid_paused = !g_vid_paused; zmc_redraw(); }
		return true;
	}
	if (phase == 0) {
		uint64_t now = platform_now_ms();
		if (now - g_last_tap_ms < 280) {
			g_zoom = (g_zoom < 1.5) ? 2.5 : 1.0;
			g_pan_x = g_pan_y = 0.0;
			zmc_redraw();
			g_last_tap_ms = 0;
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
		double lim_x = zmc.width * 0.75, lim_y = zmc.height * 0.75;
		if (g_pan_x > lim_x) g_pan_x = lim_x;
		if (g_pan_x < -lim_x) g_pan_x = -lim_x;
		if (g_pan_y > lim_y) g_pan_y = lim_y;
		if (g_pan_y < -lim_y) g_pan_y = -lim_y;
		zmc_redraw();
		return true;
	} else if (phase == 2) {
		g_dragging = false;
	}
	return false;
}

void ui_media_activate(int action, int arg) {
	if (action == ACT_MEDIA_BACK) {
		video_stop();
		zmc_go(PAGE_CHAT, -1);
		return;
	}
	if (action == ACT_MEDIA_PLAYPAUSE) {
		g_vid_paused = !g_vid_paused;
		zmc_redraw();
		return;
	}
	if (action == ACT_MEDIA_SAVE) {
		char saved[768];
		if (media_save_to_downloads(g_media_url, g_media_filename, saved, sizeof(saved))) {
			snprintf(g_save_status, sizeof(g_save_status), "Saved to Downloads/%.159s", g_media_filename);
		} else {
			snprintf(g_save_status, sizeof(g_save_status), "Save failed");
		}
		g_save_status_until = platform_now_ms() + 2600;
		zmc_haptic("tap");
		zmc_redraw();
		return;
	}
	if (action == ACT_FILE_DIR_JUMP) {
		const char *home = getenv("HOME");
		char buf[512];
		if (arg == 0) snprintf(buf, sizeof(buf), "%s/Pictures", home && home[0] ? home : "/tmp");
		else if (arg == 1) snprintf(buf, sizeof(buf), "%s/Downloads", home && home[0] ? home : "/tmp");
		else if (arg == 2) snprintf(buf, sizeof(buf), "/mnt/sdcard");
		else {
			snprintf(buf, sizeof(buf), "%s", g_fp_dir);
			char *sl = strrchr(buf, '/');
			if (sl && sl != buf) *sl = '\0';
			else snprintf(buf, sizeof(buf), "/");
		}
		fp_load_dir(buf);
		zmc_redraw();
		return;
	}
	if (action == ACT_FILE_ENTRY && arg >= 0 && arg < g_fp_n) {
		struct picker_entry *e = &g_fp_entries[arg];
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
		zmc_redraw();
		return;
	}
	if (action == ACT_FILE_CONFIRM) {
		for (int i = 0; i < g_fp_n; i++) {
			if (g_fp_entries[i].selected) ui_chat_add_attachment(g_fp_entries[i].path);
		}
		zmc_go(PAGE_CHAT, -1);
		return;
	}
}

void ui_media_resized(void) {}

bool ui_media_back(int page) {
	if (page == PAGE_MEDIA) {
		video_stop();
		zmc_go(PAGE_CHAT, -1);
		return true;
	}
	if (page == PAGE_FILE_PICKER) {
		zmc_go(PAGE_CHAT, -1);
		return true;
	}
	return false;
}

void ui_media_leave(int page) {
	if (page == PAGE_MEDIA) video_stop();
}
