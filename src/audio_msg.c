#include "ztdiscord.h"

#include <errno.h>
#include <malloc.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>
#include <ogg/ogg.h>
#include <opus/opus.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#define VOICE_RATE 48000
#define VOICE_FRAME 960
#define MAX_REC_SECS 120
#define MAX_REC_SAMPLES ((size_t)VOICE_RATE * MAX_REC_SECS)
#define REC_CHUNK_SAMPLES 32768u
#define REC_MAX_CHUNKS ((MAX_REC_SAMPLES + REC_CHUNK_SAMPLES - 1u) / REC_CHUNK_SAMPLES)
#define MAX_PLAY_BYTES (16u * 1024u * 1024u)
#define MAX_PLAY_SAMPLES (MAX_PLAY_BYTES / sizeof(int16_t))
#define AUDIO_CMD_QUEUE 32

enum audio_cmd_kind {
	ACMD_PLAY = 1,
	ACMD_STOP_PLAY,
	ACMD_REC_START,
	ACMD_REC_STOP_SYNC,
	ACMD_REC_STOP_ASYNC,
	ACMD_REC_CANCEL,
	ACMD_SHUTDOWN,
};

struct audio_cmd {
	enum audio_cmd_kind kind;
	uint64_t gen;
	char url[512];
	char msg_id[32];
	void (*rec_cb)(bool ok, const char *ogg_path, double dur, const char *wf_b64);
	char *out_path;
	size_t out_path_n;
	double *out_dur;
	char *out_wf;
	size_t out_wf_n;
	bool *done;
	bool *ok;
	pthread_mutex_t *sync_lock;
	pthread_cond_t *sync_cond;
};

static pthread_mutex_t g_cmd_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cmd_cond = PTHREAD_COND_INITIALIZER;
static struct audio_cmd g_cmds[AUDIO_CMD_QUEUE];
static int g_cmd_head = 0, g_cmd_tail = 0, g_cmd_count = 0;
static bool g_worker_started = false;
static pthread_t g_worker_thread;

static _Atomic uint64_t g_play_gen = 1;
static _Atomic bool g_play_active = false;
static _Atomic bool g_play_done = false;
static _Atomic size_t g_play_pos = 0;
static size_t g_play_len = 0;
static int16_t *g_play_pcm = NULL;
static pthread_mutex_t g_meta_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_play_msg_id[32];
static struct pw_thread_loop *g_play_loop = NULL;
static struct pw_stream *g_play_stream = NULL;

static _Atomic bool g_rec_active = false;
static _Atomic size_t g_rec_len = 0;
static _Atomic uint64_t g_rec_start_ms = 0;
static _Atomic uint32_t g_rec_fmt_format = SPA_AUDIO_FORMAT_S16;
static _Atomic uint32_t g_rec_fmt_rate = VOICE_RATE;
static _Atomic uint32_t g_rec_fmt_channels = 1;
static _Atomic(int16_t *) g_rec_chunks[REC_MAX_CHUNKS];
static double g_rec_rs_pos = 0.0;
static struct pw_thread_loop *g_rec_loop = NULL;
static struct pw_stream *g_rec_stream = NULL;

static void *audio_worker_main(void *arg);

static void ensure_worker_started(void) {
	pthread_mutex_lock(&g_cmd_lock);
	if (!g_worker_started) {
		if (pthread_create(&g_worker_thread, NULL, audio_worker_main, NULL) == 0) {
			g_worker_started = true;
		}
	}
	pthread_mutex_unlock(&g_cmd_lock);
}

static bool enqueue_cmd(const struct audio_cmd *cmd) {
	ensure_worker_started();
	pthread_mutex_lock(&g_cmd_lock);
	if (g_cmd_count >= AUDIO_CMD_QUEUE) {
		pthread_mutex_unlock(&g_cmd_lock);
		return false;
	}
	g_cmds[g_cmd_tail] = *cmd;
	g_cmd_tail = (g_cmd_tail + 1) % AUDIO_CMD_QUEUE;
	g_cmd_count++;
	pthread_cond_signal(&g_cmd_cond);
	pthread_mutex_unlock(&g_cmd_lock);
	return true;
}

void audio_msg_init(void) {
	pw_init(NULL, NULL);
	ensure_worker_started();
}

int audio_msg_decode_waveform(const char *b64, uint8_t out[256]) {
	memset(out, 16, 256);
	if (!b64 || !b64[0]) return 0;
	uint8_t raw[384];
	int n = platform_b64_decode(b64, raw, sizeof(raw));
	if (n <= 0) return 0;
	for (int i = 0; i < 256; i++) {
		int idx = (i * n) / 256;
		if (idx >= n) idx = n - 1;
		out[i] = raw[idx];
	}
	return n;
}

static void on_play_process(void *ud) {
	(void)ud;
	struct pw_stream *stream = g_play_stream;
	if (!stream) return;
	struct pw_buffer *b = pw_stream_dequeue_buffer(stream);
	if (!b) return;
	struct spa_buffer *buf = b->buffer;
	int16_t *dst = buf->datas[0].data;
	if (!dst) { pw_stream_queue_buffer(stream, b); return; }
	uint32_t max_frames = buf->datas[0].maxsize / sizeof(int16_t);
	uint32_t frames = max_frames > 1024 ? 1024 : max_frames;

	bool active = atomic_load_explicit(&g_play_active, memory_order_acquire);
	bool finished = false;
	if (active && g_play_pcm) {
		size_t pos = atomic_load_explicit(&g_play_pos, memory_order_relaxed);
		if (pos < g_play_len) {
			size_t avail = g_play_len - pos;
			size_t copy = avail < frames ? avail : frames;
			memcpy(dst, g_play_pcm + pos, copy * sizeof(int16_t));
			if (copy < frames) memset(dst + copy, 0, (frames - copy) * sizeof(int16_t));
			pos += copy;
			atomic_store_explicit(&g_play_pos, pos, memory_order_release);
			if (pos >= g_play_len) finished = true;
		} else {
			memset(dst, 0, frames * sizeof(int16_t));
			finished = true;
		}
	} else {
		memset(dst, 0, frames * sizeof(int16_t));
	}

	buf->datas[0].chunk->offset = 0;
	buf->datas[0].chunk->stride = sizeof(int16_t);
	buf->datas[0].chunk->size = frames * sizeof(int16_t);
	pw_stream_queue_buffer(stream, b);

	if (finished) {
		bool was_done = atomic_exchange_explicit(&g_play_done, true, memory_order_acq_rel);
		atomic_store_explicit(&g_play_active, false, memory_order_release);
		if (!was_done) store_wake_ui();
	}
}

static const struct pw_stream_events g_play_events = {
	PW_VERSION_STREAM_EVENTS,
	.process = on_play_process,
};

static void play_teardown_worker(void) {
	atomic_store_explicit(&g_play_active, false, memory_order_release);
	atomic_store_explicit(&g_play_done, false, memory_order_release);
	pthread_mutex_lock(&g_meta_lock);
	g_play_msg_id[0] = '\0';
	pthread_mutex_unlock(&g_meta_lock);

	if (g_play_loop) {
		pw_thread_loop_stop(g_play_loop);
		if (g_play_stream) {
			pw_stream_destroy(g_play_stream);
			g_play_stream = NULL;
		}
		pw_thread_loop_destroy(g_play_loop);
		g_play_loop = NULL;
	}
	bool had_pcm = (g_play_pcm != NULL);
	free(g_play_pcm);
	g_play_pcm = NULL;
	g_play_len = 0;
	atomic_store_explicit(&g_play_pos, 0, memory_order_release);
	if (had_pcm) malloc_trim(0);
}

static bool decode_audio_to_pcm48k(const char *path, uint64_t gen, int16_t **pcm_out, size_t *len_out) {
	AVFormatContext *fmt = NULL;
	if (avformat_open_input(&fmt, path, NULL, NULL) < 0) return false;
	if (avformat_find_stream_info(fmt, NULL) < 0) { avformat_close_input(&fmt); return false; }
	int aidx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
	if (aidx < 0) { avformat_close_input(&fmt); return false; }
	AVStream *st = fmt->streams[aidx];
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
	AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_MONO;
	SwrContext *swr = NULL;
	swr_alloc_set_opts2(&swr, &out_ch, AV_SAMPLE_FMT_S16, VOICE_RATE,
		&ctx->ch_layout, ctx->sample_fmt, ctx->sample_rate, 0, NULL);
	if (!swr || swr_init(swr) < 0) {
		if (swr) swr_free(&swr);
		avcodec_free_context(&ctx);
		avformat_close_input(&fmt);
		return false;
	}

	size_t cap = VOICE_RATE * 5, len = 0;
	if (cap > MAX_PLAY_SAMPLES) cap = MAX_PLAY_SAMPLES;
	int16_t *pcm = malloc(cap * sizeof(int16_t));
	AVPacket *pkt = av_packet_alloc();
	AVFrame *frm = av_frame_alloc();
	bool full = false;
	while (pcm && !full && av_read_frame(fmt, pkt) >= 0) {
		if (atomic_load_explicit(&g_play_gen, memory_order_acquire) != gen) {
			av_packet_unref(pkt);
			break;
		}
		if (pkt->stream_index == aidx && avcodec_send_packet(ctx, pkt) == 0) {
			while (!full && avcodec_receive_frame(ctx, frm) == 0) {
				int out_s = swr_get_out_samples(swr, frm->nb_samples);
				if (out_s <= 0) continue;
				if (len >= MAX_PLAY_SAMPLES) { full = true; break; }
				if ((size_t)out_s > MAX_PLAY_SAMPLES - len) out_s = (int)(MAX_PLAY_SAMPLES - len);
				if (len + (size_t)out_s > cap) {
					size_t ncap = cap * 2;
					if (ncap < len + (size_t)out_s) ncap = len + (size_t)out_s;
					if (ncap > MAX_PLAY_SAMPLES) ncap = MAX_PLAY_SAMPLES;
					int16_t *np = realloc(pcm, ncap * sizeof(int16_t));
					if (!np) { full = true; break; }
					pcm = np;
					cap = ncap;
				}
				uint8_t *outp[1] = { (uint8_t *)(pcm + len) };
				int conv = swr_convert(swr, outp, out_s, (const uint8_t **)frm->data, frm->nb_samples);
				if (conv > 0) len += (size_t)conv;
			}
		}
		av_packet_unref(pkt);
	}
	av_frame_free(&frm);
	av_packet_free(&pkt);
	swr_free(&swr);
	avcodec_free_context(&ctx);
	avformat_close_input(&fmt);

	if (atomic_load_explicit(&g_play_gen, memory_order_acquire) != gen || !pcm || len == 0) {
		free(pcm);
		return false;
	}
	*pcm_out = pcm;
	*len_out = len;
	return true;
}

static void play_start_worker(const char *url, const char *msg_id, uint64_t gen) {
	play_teardown_worker();
	if (atomic_load_explicit(&g_play_gen, memory_order_acquire) != gen) return;

	char local_path[720];
	if (!media_download_to_cache(url, local_path, sizeof(local_path))) return;
	if (atomic_load_explicit(&g_play_gen, memory_order_acquire) != gen) return;

	int16_t *pcm = NULL;
	size_t len = 0;
	if (!decode_audio_to_pcm48k(local_path, gen, &pcm, &len)) return;
	if (atomic_load_explicit(&g_play_gen, memory_order_acquire) != gen) {
		free(pcm);
		malloc_trim(0);
		return;
	}

	g_play_loop = pw_thread_loop_new("ztd-voice-play", NULL);
	if (!g_play_loop) {
		free(pcm);
		malloc_trim(0);
		return;
	}
	g_play_pcm = pcm;
	g_play_len = len;
	atomic_store_explicit(&g_play_pos, 0, memory_order_release);
	atomic_store_explicit(&g_play_done, false, memory_order_release);
	pthread_mutex_lock(&g_meta_lock);
	snprintf(g_play_msg_id, sizeof(g_play_msg_id), "%s", msg_id);
	pthread_mutex_unlock(&g_meta_lock);

	pw_thread_loop_lock(g_play_loop);
	g_play_stream = pw_stream_new_simple(
		pw_thread_loop_get_loop(g_play_loop),
		"ztDiscord Voice",
		pw_properties_new(
			PW_KEY_MEDIA_TYPE, "Audio",
			PW_KEY_MEDIA_CATEGORY, "Playback",
			PW_KEY_MEDIA_ROLE, "Communication",
			NULL),
		&g_play_events,
		NULL);
	if (!g_play_stream) {
		pw_thread_loop_unlock(g_play_loop);
		pw_thread_loop_destroy(g_play_loop);
		g_play_loop = NULL;
		free(g_play_pcm);
		g_play_pcm = NULL;
		g_play_len = 0;
		pthread_mutex_lock(&g_meta_lock);
		g_play_msg_id[0] = '\0';
		pthread_mutex_unlock(&g_meta_lock);
		malloc_trim(0);
		return;
	}
	uint8_t pod[512];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod, sizeof(pod));
	const struct spa_pod *params[1];
	params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat,
		&SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_S16, .rate = VOICE_RATE, .channels = 1));
	int crc = pw_stream_connect(g_play_stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
		PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
		params, 1);
	if (crc < 0) {
		pw_stream_destroy(g_play_stream);
		g_play_stream = NULL;
		pw_thread_loop_unlock(g_play_loop);
		pw_thread_loop_destroy(g_play_loop);
		g_play_loop = NULL;
		free(g_play_pcm);
		g_play_pcm = NULL;
		g_play_len = 0;
		pthread_mutex_lock(&g_meta_lock);
		g_play_msg_id[0] = '\0';
		pthread_mutex_unlock(&g_meta_lock);
		malloc_trim(0);
		return;
	}
	atomic_store_explicit(&g_play_active, true, memory_order_release);
	pw_thread_loop_start(g_play_loop);
	pw_thread_loop_unlock(g_play_loop);
	store_wake_ui();
}

static void on_rec_state_changed(void *ud, enum pw_stream_state old, enum pw_stream_state state, const char *err) {
	(void)ud;
	fprintf(stderr, "[ztdiscord:audio] rec state %s -> %s%s%s\n",
		pw_stream_state_as_string(old), pw_stream_state_as_string(state),
		err ? " err=" : "", err ? err : "");
}

static void on_rec_param_changed(void *ud, uint32_t id, const struct spa_pod *param) {
	(void)ud;
	if (!param || id != SPA_PARAM_Format) return;
	struct spa_audio_info_raw info;
	memset(&info, 0, sizeof(info));
	if (spa_format_audio_raw_parse(param, &info) >= 0) {
		atomic_store_explicit(&g_rec_fmt_format, info.format ? info.format : SPA_AUDIO_FORMAT_S16, memory_order_release);
		atomic_store_explicit(&g_rec_fmt_rate, info.rate ? info.rate : VOICE_RATE, memory_order_release);
		atomic_store_explicit(&g_rec_fmt_channels, info.channels ? info.channels : 1, memory_order_release);
	}
}

static int16_t read_sample_s16(const uint8_t *base, uint32_t fmt, uint32_t idx) {
	if (fmt == SPA_AUDIO_FORMAT_S16 || fmt == SPA_AUDIO_FORMAT_S16_LE) {
		int16_t v = 0;
		memcpy(&v, base + (size_t)idx * 2, 2);
		return v;
	}
	if (fmt == SPA_AUDIO_FORMAT_F32 || fmt == SPA_AUDIO_FORMAT_F32_LE) {
		float f = 0.0f;
		memcpy(&f, base + (size_t)idx * 4, 4);
		if (f > 1.0f) f = 1.0f;
		if (f < -1.0f) f = -1.0f;
		return (int16_t)(f * 32767.0f);
	}
	if (fmt == SPA_AUDIO_FORMAT_S32 || fmt == SPA_AUDIO_FORMAT_S32_LE) {
		int32_t v = 0;
		memcpy(&v, base + (size_t)idx * 4, 4);
		return (int16_t)(v >> 16);
	}
	if (fmt == SPA_AUDIO_FORMAT_S24 || fmt == SPA_AUDIO_FORMAT_S24_LE) {
		const uint8_t *p = base + (size_t)idx * 3;
		int32_t v = (int32_t)(p[0] | (p[1] << 8) | (p[2] << 16));
		if (v & 0x800000) v |= ~0xFFFFFF;
		return (int16_t)(v >> 8);
	}
	return 0;
}

static uint32_t fmt_bps(uint32_t fmt) {
	if (fmt == SPA_AUDIO_FORMAT_S16 || fmt == SPA_AUDIO_FORMAT_S16_LE) return 2;
	if (fmt == SPA_AUDIO_FORMAT_S24 || fmt == SPA_AUDIO_FORMAT_S24_LE) return 3;
	if (fmt == SPA_AUDIO_FORMAT_F32 || fmt == SPA_AUDIO_FORMAT_F32_LE ||
	    fmt == SPA_AUDIO_FORMAT_S32 || fmt == SPA_AUDIO_FORMAT_S32_LE) return 4;
	return 2;
}

static inline bool rec_write_sample(size_t idx, int16_t s) {
	if (idx >= MAX_REC_SAMPLES) return false;
	size_t ci = idx / REC_CHUNK_SAMPLES;
	size_t off = idx % REC_CHUNK_SAMPLES;
	int16_t *chunk = atomic_load_explicit(&g_rec_chunks[ci], memory_order_acquire);
	if (!chunk) return false;
	chunk[off] = s;
	return true;
}

static inline int16_t rec_read_sample(size_t idx) {
	size_t ci = idx / REC_CHUNK_SAMPLES;
	size_t off = idx % REC_CHUNK_SAMPLES;
	int16_t *chunk = atomic_load_explicit(&g_rec_chunks[ci], memory_order_relaxed);
	return chunk ? chunk[off] : 0;
}

static void on_rec_process(void *ud) {
	(void)ud;
	struct pw_stream *stream = g_rec_stream;
	if (!stream) return;
	struct pw_buffer *b = pw_stream_dequeue_buffer(stream);
	if (!b) return;
	struct spa_buffer *buf = b->buffer;
	if (atomic_load_explicit(&g_rec_active, memory_order_acquire) &&
	    buf && buf->n_datas > 0 && buf->datas[0].data && buf->datas[0].chunk) {
		uint32_t off = buf->datas[0].chunk->offset;
		uint32_t sz = buf->datas[0].chunk->size;
		uint32_t maxsz = buf->datas[0].maxsize;
		if (sz > 0 && off < maxsz) {
			if (off + sz > maxsz) sz = maxsz - off;
			const uint8_t *raw = (const uint8_t *)buf->datas[0].data + off;
			uint32_t fmt = atomic_load_explicit(&g_rec_fmt_format, memory_order_relaxed);
			uint32_t ch = atomic_load_explicit(&g_rec_fmt_channels, memory_order_relaxed);
			uint32_t rate = atomic_load_explicit(&g_rec_fmt_rate, memory_order_relaxed);
			if (ch == 0) ch = 1;
			if (rate == 0) rate = VOICE_RATE;
			uint32_t bps = fmt_bps(fmt);
			uint32_t stride = bps * ch;
			uint32_t n_frames = stride > 0 ? sz / stride : 0;
			size_t cur = atomic_load_explicit(&g_rec_len, memory_order_relaxed);

			if (n_frames > 0 && cur < MAX_REC_SAMPLES) {
				if (rate == VOICE_RATE && ch == 1 &&
				    (fmt == SPA_AUDIO_FORMAT_S16 || fmt == SPA_AUDIO_FORMAT_S16_LE)) {
					size_t remain = n_frames;
					size_t src_off = 0;
					while (remain > 0 && cur < MAX_REC_SAMPLES) {
						size_t ci = cur / REC_CHUNK_SAMPLES;
						size_t coff = cur % REC_CHUNK_SAMPLES;
						int16_t *chunk = atomic_load_explicit(&g_rec_chunks[ci], memory_order_acquire);
						if (!chunk) break;
						size_t space = REC_CHUNK_SAMPLES - coff;
						size_t copy = remain < space ? remain : space;
						if (cur + copy > MAX_REC_SAMPLES) copy = MAX_REC_SAMPLES - cur;
						memcpy(chunk + coff, raw + src_off * sizeof(int16_t), copy * sizeof(int16_t));
						cur += copy;
						src_off += copy;
						remain -= copy;
					}
				} else {
					double step = (double)rate / (double)VOICE_RATE;
					double pos = g_rec_rs_pos;
					while (pos < (double)n_frames && cur < MAX_REC_SAMPLES) {
						uint32_t fi = (uint32_t)pos;
						int32_t sum = 0;
						for (uint32_t c = 0; c < ch; c++) {
							sum += read_sample_s16(raw, fmt, fi * ch + c);
						}
						if (!rec_write_sample(cur, (int16_t)(sum / (int32_t)ch))) break;
						cur++;
						pos += step;
					}
					g_rec_rs_pos = pos - (double)n_frames;
					if (g_rec_rs_pos < 0.0) g_rec_rs_pos = 0.0;
				}
				atomic_store_explicit(&g_rec_len, cur, memory_order_release);
			}
		}
	}
	pw_stream_queue_buffer(stream, b);
}

static const struct pw_stream_events g_rec_events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = on_rec_state_changed,
	.param_changed = on_rec_param_changed,
	.process = on_rec_process,
};

static void rec_free_chunks_worker(void) {
	bool any = false;
	for (size_t i = 0; i < REC_MAX_CHUNKS; i++) {
		int16_t *p = atomic_exchange_explicit(&g_rec_chunks[i], NULL, memory_order_acq_rel);
		if (p) {
			free(p);
			any = true;
		}
	}
	atomic_store_explicit(&g_rec_len, 0, memory_order_release);
	if (any) malloc_trim(0);
}

static void rec_prefetch_chunks_worker(void) {
	size_t cur = atomic_load_explicit(&g_rec_len, memory_order_acquire);
	size_t need = (cur / REC_CHUNK_SAMPLES) + 2u;
	if (need > REC_MAX_CHUNKS) need = REC_MAX_CHUNKS;
	for (size_t i = 0; i < need; i++) {
		if (!atomic_load_explicit(&g_rec_chunks[i], memory_order_relaxed)) {
			int16_t *p = malloc(REC_CHUNK_SAMPLES * sizeof(int16_t));
			if (!p) break;
			atomic_store_explicit(&g_rec_chunks[i], p, memory_order_release);
		}
	}
}

static void rec_stop_loop_worker(void) {
	atomic_store_explicit(&g_rec_active, false, memory_order_release);
	if (g_rec_loop) {
		pw_thread_loop_stop(g_rec_loop);
		if (g_rec_stream) {
			pw_stream_destroy(g_rec_stream);
			g_rec_stream = NULL;
		}
		pw_thread_loop_destroy(g_rec_loop);
		g_rec_loop = NULL;
	}
}

static bool rec_start_worker(void) {
	rec_stop_loop_worker();
	rec_free_chunks_worker();
	play_teardown_worker();

	for (size_t i = 0; i < 2; i++) {
		int16_t *p = calloc(REC_CHUNK_SAMPLES, sizeof(int16_t));
		if (!p) {
			rec_free_chunks_worker();
			return false;
		}
		atomic_store_explicit(&g_rec_chunks[i], p, memory_order_release);
	}
	atomic_store_explicit(&g_rec_len, 0, memory_order_release);
	atomic_store_explicit(&g_rec_fmt_format, SPA_AUDIO_FORMAT_S16, memory_order_release);
	atomic_store_explicit(&g_rec_fmt_rate, VOICE_RATE, memory_order_release);
	atomic_store_explicit(&g_rec_fmt_channels, 1, memory_order_release);
	atomic_store_explicit(&g_rec_start_ms, platform_now_ms(), memory_order_release);
	g_rec_rs_pos = 0.0;

	g_rec_loop = pw_thread_loop_new("ztd-voice-rec", NULL);
	if (!g_rec_loop) {
		rec_free_chunks_worker();
		return false;
	}
	pw_thread_loop_lock(g_rec_loop);
	g_rec_stream = pw_stream_new_simple(
		pw_thread_loop_get_loop(g_rec_loop),
		"ztDiscord Capture",
		pw_properties_new(
			PW_KEY_MEDIA_TYPE, "Audio",
			PW_KEY_MEDIA_CATEGORY, "Capture",
			PW_KEY_MEDIA_ROLE, "Communication",
			PW_KEY_NODE_LATENCY, "1024/48000",
			NULL),
		&g_rec_events,
		NULL);
	if (!g_rec_stream) {
		pw_thread_loop_unlock(g_rec_loop);
		pw_thread_loop_destroy(g_rec_loop);
		g_rec_loop = NULL;
		rec_free_chunks_worker();
		return false;
	}
	uint8_t pod[512];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod, sizeof(pod));
	const struct spa_pod *params[1];
	params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat,
		&SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_S16, .rate = VOICE_RATE, .channels = 1));
	int crc = pw_stream_connect(g_rec_stream, PW_DIRECTION_INPUT, PW_ID_ANY,
		PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
		params, 1);
	if (crc < 0) {
		pw_stream_destroy(g_rec_stream);
		g_rec_stream = NULL;
		pw_thread_loop_unlock(g_rec_loop);
		pw_thread_loop_destroy(g_rec_loop);
		g_rec_loop = NULL;
		rec_free_chunks_worker();
		return false;
	}
	atomic_store_explicit(&g_rec_active, true, memory_order_release);
	pw_thread_loop_start(g_rec_loop);
	pw_thread_loop_unlock(g_rec_loop);
	return true;
}

static void write_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void write_le32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static bool encode_ogg_opus_chunks(size_t n_samples, const char *dst_path) {
	int err = 0;
	OpusEncoder *enc = opus_encoder_create(VOICE_RATE, 1, OPUS_APPLICATION_VOIP, &err);
	if (!enc || err != OPUS_OK) return false;
	opus_encoder_ctl(enc, OPUS_SET_BITRATE(32000));
	int32_t preskip = 0;
	opus_encoder_ctl(enc, OPUS_GET_LOOKAHEAD(&preskip));

	FILE *f = fopen(dst_path, "wb");
	if (!f) { opus_encoder_destroy(enc); return false; }

	ogg_stream_state os;
	ogg_stream_init(&os, (int)(platform_now_ms() & 0x7FFFFFFF));
	ogg_page og;
	ogg_packet op;

	uint8_t head[19];
	memcpy(head, "OpusHead", 8);
	head[8] = 1;
	head[9] = 1;
	write_le16(head + 10, (uint16_t)(preskip > 0 ? preskip : 312));
	write_le32(head + 12, VOICE_RATE);
	write_le16(head + 16, 0);
	head[18] = 0;
	memset(&op, 0, sizeof(op));
	op.packet = head; op.bytes = sizeof(head); op.b_o_s = 1; op.packetno = 0;
	ogg_stream_packetin(&os, &op);
	while (ogg_stream_flush(&os, &og)) {
		fwrite(og.header, 1, (size_t)og.header_len, f);
		fwrite(og.body, 1, (size_t)og.body_len, f);
	}

	const char *vendor = "ztDiscord";
	uint8_t tags[64];
	size_t vlen = strlen(vendor);
	memcpy(tags, "OpusTags", 8);
	write_le32(tags + 8, (uint32_t)vlen);
	memcpy(tags + 12, vendor, vlen);
	write_le32(tags + 12 + vlen, 0);
	memset(&op, 0, sizeof(op));
	op.packet = tags; op.bytes = (long)(16 + vlen); op.packetno = 1;
	ogg_stream_packetin(&os, &op);
	while (ogg_stream_flush(&os, &og)) {
		fwrite(og.header, 1, (size_t)og.header_len, f);
		fwrite(og.body, 1, (size_t)og.body_len, f);
	}

	uint8_t pkt_buf[4000];
	int16_t frame_buf[VOICE_FRAME];
	int64_t packetno = 2, granule = 0;
	for (size_t pos = 0; pos < n_samples; pos += VOICE_FRAME) {
		size_t remain = n_samples - pos;
		bool eos = (remain <= VOICE_FRAME);
		size_t copy = remain < VOICE_FRAME ? remain : VOICE_FRAME;
		for (size_t j = 0; j < copy; j++) frame_buf[j] = rec_read_sample(pos + j);
		if (copy < VOICE_FRAME) memset(frame_buf + copy, 0, (VOICE_FRAME - copy) * sizeof(int16_t));
		int nb = opus_encode(enc, frame_buf, VOICE_FRAME, pkt_buf, sizeof(pkt_buf));
		if (nb <= 0) continue;
		granule += VOICE_FRAME;
		memset(&op, 0, sizeof(op));
		op.packet = pkt_buf; op.bytes = nb;
		op.e_o_s = eos ? 1 : 0;
		op.granulepos = granule;
		op.packetno = packetno++;
		ogg_stream_packetin(&os, &op);
		while ((eos ? ogg_stream_flush(&os, &og) : ogg_stream_pageout(&os, &og))) {
			fwrite(og.header, 1, (size_t)og.header_len, f);
			fwrite(og.body, 1, (size_t)og.body_len, f);
		}
	}

	ogg_stream_clear(&os);
	fclose(f);
	opus_encoder_destroy(enc);
	return true;
}

static bool rec_finish_encode_worker(char *ogg_path_out, size_t path_n, double *dur_out, char *wf_out, size_t wf_n) {
	bool was_rec = (g_rec_loop != NULL);
	rec_stop_loop_worker();
	size_t n_samples = atomic_load_explicit(&g_rec_len, memory_order_acquire);
	if (!was_rec || n_samples < VOICE_RATE / 5) {
		rec_free_chunks_worker();
		return false;
	}

	uint8_t wf[256];
	double peak_max = 1.0;
	double buckets[256];
	for (int i = 0; i < 256; i++) {
		size_t s0 = (size_t)(((uint64_t)i * n_samples) / 256u);
		size_t s1 = (size_t)(((uint64_t)(i + 1) * n_samples) / 256u);
		if (s1 <= s0) s1 = s0 + 1;
		if (s1 > n_samples) s1 = n_samples;
		double sum_sq = 0.0;
		for (size_t j = s0; j < s1; j++) {
			double v = (double)rec_read_sample(j);
			sum_sq += v * v;
		}
		double rms = sqrt(sum_sq / (double)(s1 - s0));
		buckets[i] = rms;
		if (rms > peak_max) peak_max = rms;
	}
	for (int i = 0; i < 256; i++) {
		double norm = (buckets[i] / peak_max) * 255.0;
		if (norm < 0) norm = 0;
		if (norm > 255) norm = 255;
		wf[i] = (uint8_t)norm;
	}
	if (wf_out && wf_n > 0) platform_b64_encode(wf, sizeof(wf), wf_out, wf_n);

	char mdir[480];
	platform_media_dir(mdir, sizeof(mdir));
	if (ogg_path_out && path_n > 0) {
		snprintf(ogg_path_out, path_n, "%s/voice_%llu.ogg", mdir, (unsigned long long)platform_now_ms());
	}
	bool ok = (ogg_path_out && path_n > 0) ? encode_ogg_opus_chunks(n_samples, ogg_path_out) : false;
	rec_free_chunks_worker();
	if (dur_out) *dur_out = (double)n_samples / VOICE_RATE;
	return ok;
}

static void *audio_worker_main(void *arg) {
	(void)arg;
	for (;;) {
		struct audio_cmd cmd;
		bool have_cmd = false;
		pthread_mutex_lock(&g_cmd_lock);
		if (g_cmd_count == 0) {
			if (g_play_loop != NULL || g_rec_loop != NULL) {
				struct timespec ts;
				clock_gettime(CLOCK_REALTIME, &ts);
				ts.tv_nsec += 150000000L;
				if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
				pthread_cond_timedwait(&g_cmd_cond, &g_cmd_lock, &ts);
			} else {
				pthread_cond_wait(&g_cmd_cond, &g_cmd_lock);
			}
		}
		if (g_cmd_count > 0) {
			cmd = g_cmds[g_cmd_head];
			g_cmd_head = (g_cmd_head + 1) % AUDIO_CMD_QUEUE;
			g_cmd_count--;
			have_cmd = true;
		}
		pthread_mutex_unlock(&g_cmd_lock);

		if (atomic_load_explicit(&g_play_done, memory_order_acquire)) {
			play_teardown_worker();
		}
		if (g_rec_loop != NULL && atomic_load_explicit(&g_rec_active, memory_order_acquire)) {
			rec_prefetch_chunks_worker();
		}
		if (!have_cmd) continue;

		if (cmd.kind == ACMD_SHUTDOWN) {
			play_teardown_worker();
			rec_stop_loop_worker();
			rec_free_chunks_worker();
			break;
		} else if (cmd.kind == ACMD_PLAY) {
			play_start_worker(cmd.url, cmd.msg_id, cmd.gen);
		} else if (cmd.kind == ACMD_STOP_PLAY) {
			if (atomic_load_explicit(&g_play_gen, memory_order_acquire) == cmd.gen || !g_play_active) {
				play_teardown_worker();
			}
		} else if (cmd.kind == ACMD_REC_START) {
			bool ok = rec_start_worker();
			pthread_mutex_lock(cmd.sync_lock);
			*cmd.ok = ok;
			*cmd.done = true;
			pthread_cond_signal(cmd.sync_cond);
			pthread_mutex_unlock(cmd.sync_lock);
		} else if (cmd.kind == ACMD_REC_STOP_SYNC) {
			bool ok = rec_finish_encode_worker(cmd.out_path, cmd.out_path_n, cmd.out_dur, cmd.out_wf, cmd.out_wf_n);
			pthread_mutex_lock(cmd.sync_lock);
			*cmd.ok = ok;
			*cmd.done = true;
			pthread_cond_signal(cmd.sync_cond);
			pthread_mutex_unlock(cmd.sync_lock);
		} else if (cmd.kind == ACMD_REC_STOP_ASYNC) {
			char ogg_path[720];
			char wf_b64[512];
			ogg_path[0] = '\0';
			wf_b64[0] = '\0';
			double dur = 0.0;
			bool ok = rec_finish_encode_worker(ogg_path, sizeof(ogg_path), &dur, wf_b64, sizeof(wf_b64));
			if (cmd.rec_cb) cmd.rec_cb(ok, ok ? ogg_path : "", dur, ok ? wf_b64 : "");
			store_wake_ui();
		} else if (cmd.kind == ACMD_REC_CANCEL) {
			rec_stop_loop_worker();
			rec_free_chunks_worker();
		}
	}
	return NULL;
}

void audio_msg_shutdown(void) {
	pthread_mutex_lock(&g_cmd_lock);
	bool started = g_worker_started;
	pthread_mutex_unlock(&g_cmd_lock);
	if (!started) return;
	atomic_fetch_add_explicit(&g_play_gen, 1, memory_order_acq_rel);
	atomic_store_explicit(&g_play_active, false, memory_order_release);
	atomic_store_explicit(&g_rec_active, false, memory_order_release);
	struct audio_cmd cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.kind = ACMD_SHUTDOWN;
	enqueue_cmd(&cmd);
	pthread_join(g_worker_thread, NULL);
	pthread_mutex_lock(&g_cmd_lock);
	g_worker_started = false;
	g_cmd_head = g_cmd_tail = g_cmd_count = 0;
	pthread_mutex_unlock(&g_cmd_lock);
}

void audio_msg_stop_play(void) {
	uint64_t gen = atomic_fetch_add_explicit(&g_play_gen, 1, memory_order_acq_rel) + 1;
	atomic_store_explicit(&g_play_active, false, memory_order_release);
	pthread_mutex_lock(&g_meta_lock);
	g_play_msg_id[0] = '\0';
	pthread_mutex_unlock(&g_meta_lock);
	struct audio_cmd cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.kind = ACMD_STOP_PLAY;
	cmd.gen = gen;
	enqueue_cmd(&cmd);
}

bool audio_msg_toggle_play(const char *url, const char *msg_id) {
	if (!url || !url[0] || !msg_id || !msg_id[0]) return false;
	bool same = false;
	if (atomic_load_explicit(&g_play_active, memory_order_acquire) &&
	    !atomic_load_explicit(&g_play_done, memory_order_acquire)) {
		pthread_mutex_lock(&g_meta_lock);
		same = (strcmp(g_play_msg_id, msg_id) == 0);
		pthread_mutex_unlock(&g_meta_lock);
	}
	uint64_t gen = atomic_fetch_add_explicit(&g_play_gen, 1, memory_order_acq_rel) + 1;
	atomic_store_explicit(&g_play_active, false, memory_order_release);
	pthread_mutex_lock(&g_meta_lock);
	g_play_msg_id[0] = '\0';
	pthread_mutex_unlock(&g_meta_lock);

	struct audio_cmd cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.gen = gen;
	if (same) {
		cmd.kind = ACMD_STOP_PLAY;
		enqueue_cmd(&cmd);
		return false;
	}
	cmd.kind = ACMD_PLAY;
	snprintf(cmd.url, sizeof(cmd.url), "%s", url);
	snprintf(cmd.msg_id, sizeof(cmd.msg_id), "%s", msg_id);
	return enqueue_cmd(&cmd);
}

bool audio_msg_is_playing(const char *msg_id, double *pos_out, double *dur_out) {
	if (!msg_id || !atomic_load_explicit(&g_play_active, memory_order_acquire) ||
	    atomic_load_explicit(&g_play_done, memory_order_acquire)) {
		return false;
	}
	pthread_mutex_lock(&g_meta_lock);
	bool on = (strcmp(g_play_msg_id, msg_id) == 0);
	pthread_mutex_unlock(&g_meta_lock);
	if (on) {
		if (pos_out) *pos_out = (double)atomic_load_explicit(&g_play_pos, memory_order_relaxed) / VOICE_RATE;
		if (dur_out) *dur_out = (double)g_play_len / VOICE_RATE;
	}
	return on;
}

bool audio_msg_rec_start(void) {
	pthread_mutex_t sl = PTHREAD_MUTEX_INITIALIZER;
	pthread_cond_t sc = PTHREAD_COND_INITIALIZER;
	bool done = false, ok = false;
	struct audio_cmd cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.kind = ACMD_REC_START;
	cmd.done = &done;
	cmd.ok = &ok;
	cmd.sync_lock = &sl;
	cmd.sync_cond = &sc;
	if (!enqueue_cmd(&cmd)) return false;
	pthread_mutex_lock(&sl);
	while (!done) pthread_cond_wait(&sc, &sl);
	pthread_mutex_unlock(&sl);
	pthread_cond_destroy(&sc);
	pthread_mutex_destroy(&sl);
	return ok;
}

bool audio_msg_rec_is_active(double *elapsed_out) {
	bool act = atomic_load_explicit(&g_rec_active, memory_order_acquire);
	if (act && elapsed_out) {
		uint64_t start = atomic_load_explicit(&g_rec_start_ms, memory_order_relaxed);
		uint64_t now = platform_now_ms();
		*elapsed_out = (now >= start) ? (double)(now - start) / 1000.0 : 0.0;
	}
	return act;
}

void audio_msg_rec_cancel(void) {
	atomic_store_explicit(&g_rec_active, false, memory_order_release);
	struct audio_cmd cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.kind = ACMD_REC_CANCEL;
	enqueue_cmd(&cmd);
}

bool audio_msg_rec_stop_and_encode(char *ogg_path_out, size_t path_n, double *dur_out, char *waveform_b64_out, size_t wf_n) {
	pthread_mutex_t sl = PTHREAD_MUTEX_INITIALIZER;
	pthread_cond_t sc = PTHREAD_COND_INITIALIZER;
	bool done = false, ok = false;
	struct audio_cmd cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.kind = ACMD_REC_STOP_SYNC;
	cmd.out_path = ogg_path_out;
	cmd.out_path_n = path_n;
	cmd.out_dur = dur_out;
	cmd.out_wf = waveform_b64_out;
	cmd.out_wf_n = wf_n;
	cmd.done = &done;
	cmd.ok = &ok;
	cmd.sync_lock = &sl;
	cmd.sync_cond = &sc;
	if (!enqueue_cmd(&cmd)) return false;
	pthread_mutex_lock(&sl);
	while (!done) pthread_cond_wait(&sc, &sl);
	pthread_mutex_unlock(&sl);
	pthread_cond_destroy(&sc);
	pthread_mutex_destroy(&sl);
	return ok;
}

void audio_msg_rec_stop_async(void (*cb)(bool ok, const char *ogg_path, double dur, const char *wf_b64)) {
	atomic_store_explicit(&g_rec_active, false, memory_order_release);
	struct audio_cmd cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.kind = ACMD_REC_STOP_ASYNC;
	cmd.rec_cb = cb;
	if (!enqueue_cmd(&cmd) && cb) {
		cb(false, "", 0.0, "");
	}
}
