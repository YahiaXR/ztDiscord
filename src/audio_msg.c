#include "ztdiscord.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
#define MAX_REC_SAMPLES (VOICE_RATE * MAX_REC_SECS)

static pthread_mutex_t g_play_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_playing = false;
static char g_play_msg_id[32];
static int16_t *g_play_pcm = NULL;
static size_t g_play_len = 0;
static size_t g_play_pos = 0;
static struct pw_thread_loop *g_play_loop = NULL;
static struct pw_stream *g_play_stream = NULL;

static pthread_mutex_t g_rec_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_recording = false;
static int16_t *g_rec_pcm = NULL;
static size_t g_rec_len = 0;
static uint64_t g_rec_start_ms = 0;
static struct pw_thread_loop *g_rec_loop = NULL;
static struct pw_stream *g_rec_stream = NULL;

void audio_msg_init(void) {
	pw_init(NULL, NULL);
}

void audio_msg_shutdown(void) {
	audio_msg_stop_play();
	audio_msg_rec_cancel();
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
	struct pw_buffer *b = pw_stream_dequeue_buffer(g_play_stream);
	if (!b) return;
	struct spa_buffer *buf = b->buffer;
	int16_t *dst = buf->datas[0].data;
	if (!dst) { pw_stream_queue_buffer(g_play_stream, b); return; }
	uint32_t max_frames = buf->datas[0].maxsize / sizeof(int16_t);
	uint32_t frames = max_frames > 1024 ? 1024 : max_frames;

	bool done = false;
	pthread_mutex_lock(&g_play_lock);
	if (g_playing && g_play_pcm && g_play_pos < g_play_len) {
		size_t avail = g_play_len - g_play_pos;
		size_t copy = avail < frames ? avail : frames;
		memcpy(dst, g_play_pcm + g_play_pos, copy * sizeof(int16_t));
		if (copy < frames) memset(dst + copy, 0, (frames - copy) * sizeof(int16_t));
		g_play_pos += copy;
		if (g_play_pos >= g_play_len) done = true;
	} else {
		memset(dst, 0, frames * sizeof(int16_t));
		if (g_playing) done = true;
	}
	pthread_mutex_unlock(&g_play_lock);

	buf->datas[0].chunk->offset = 0;
	buf->datas[0].chunk->stride = sizeof(int16_t);
	buf->datas[0].chunk->size = frames * sizeof(int16_t);
	pw_stream_queue_buffer(g_play_stream, b);
	if (done) {
		pthread_mutex_lock(&g_play_lock);
		g_playing = false;
		g_play_msg_id[0] = '\0';
		pthread_mutex_unlock(&g_play_lock);
		store_wake_ui();
	}
}

static const struct pw_stream_events g_play_events = {
	PW_VERSION_STREAM_EVENTS,
	.process = on_play_process,
};

void audio_msg_stop_play(void) {
	struct pw_thread_loop *loop = NULL;
	struct pw_stream *stream = NULL;
	pthread_mutex_lock(&g_play_lock);
	g_playing = false;
	g_play_msg_id[0] = '\0';
	loop = g_play_loop; g_play_loop = NULL;
	stream = g_play_stream; g_play_stream = NULL;
	pthread_mutex_unlock(&g_play_lock);
	if (loop) {
		pw_thread_loop_stop(loop);
		if (stream) pw_stream_destroy(stream);
		pw_thread_loop_destroy(loop);
	}
	pthread_mutex_lock(&g_play_lock);
	free(g_play_pcm);
	g_play_pcm = NULL;
	g_play_len = g_play_pos = 0;
	pthread_mutex_unlock(&g_play_lock);
}

static bool decode_audio_to_pcm48k(const char *path, int16_t **pcm_out, size_t *len_out) {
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

	size_t cap = VOICE_RATE * 10, len = 0;
	int16_t *pcm = malloc(cap * sizeof(int16_t));
	AVPacket *pkt = av_packet_alloc();
	AVFrame *frm = av_frame_alloc();
	while (pcm && av_read_frame(fmt, pkt) >= 0) {
		if (pkt->stream_index == aidx && avcodec_send_packet(ctx, pkt) == 0) {
			while (avcodec_receive_frame(ctx, frm) == 0) {
				int out_s = swr_get_out_samples(swr, frm->nb_samples);
				if (out_s <= 0) continue;
				if (len + (size_t)out_s > cap) {
					size_t ncap = cap * 2 + (size_t)out_s;
					if (ncap > MAX_REC_SAMPLES * 4) break;
					int16_t *np = realloc(pcm, ncap * sizeof(int16_t));
					if (!np) break;
					pcm = np; cap = ncap;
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
	if (!pcm || len == 0) { free(pcm); return false; }
	*pcm_out = pcm;
	*len_out = len;
	return true;
}

struct play_req {
	char url[512];
	char msg_id[32];
};

static void *play_start_thread(void *arg) {
	struct play_req *req = arg;
	char local_path[720];
	if (!media_download_to_cache(req->url, local_path, sizeof(local_path))) {
		free(req);
		return NULL;
	}
	int16_t *pcm = NULL;
	size_t len = 0;
	if (!decode_audio_to_pcm48k(local_path, &pcm, &len)) {
		free(req);
		return NULL;
	}
	pthread_mutex_lock(&g_play_lock);
	g_play_pcm = pcm;
	g_play_len = len;
	g_play_pos = 0;
	snprintf(g_play_msg_id, sizeof(g_play_msg_id), "%s", req->msg_id);
	g_playing = true;
	g_play_loop = pw_thread_loop_new("ztd-voice-play", NULL);
	if (g_play_loop) {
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
		if (g_play_stream) {
			uint8_t pod[512];
			struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod, sizeof(pod));
			const struct spa_pod *params[1];
			params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat,
				&SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_S16, .rate = VOICE_RATE, .channels = 1));
			pw_stream_connect(g_play_stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
				PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
				params, 1);
			pw_thread_loop_start(g_play_loop);
		}
		pw_thread_loop_unlock(g_play_loop);
	}
	pthread_mutex_unlock(&g_play_lock);
	free(req);
	store_wake_ui();
	return NULL;
}

bool audio_msg_toggle_play(const char *url, const char *msg_id) {
	if (!url || !url[0] || !msg_id || !msg_id[0]) return false;
	pthread_mutex_lock(&g_play_lock);
	bool same = g_playing && strcmp(g_play_msg_id, msg_id) == 0;
	pthread_mutex_unlock(&g_play_lock);
	audio_msg_stop_play();
	if (same) return false;
	struct play_req *req = calloc(1, sizeof(*req));
	if (!req) return false;
	snprintf(req->url, sizeof(req->url), "%s", url);
	snprintf(req->msg_id, sizeof(req->msg_id), "%s", msg_id);
	pthread_t th;
	if (pthread_create(&th, NULL, play_start_thread, req) == 0) pthread_detach(th);
	else { free(req); return false; }
	return true;
}

bool audio_msg_is_playing(const char *msg_id, double *pos_out, double *dur_out) {
	pthread_mutex_lock(&g_play_lock);
	bool on = g_playing && msg_id && strcmp(g_play_msg_id, msg_id) == 0;
	if (on) {
		if (pos_out) *pos_out = (double)g_play_pos / VOICE_RATE;
		if (dur_out) *dur_out = (double)g_play_len / VOICE_RATE;
	}
	pthread_mutex_unlock(&g_play_lock);
	return on;
}

static void on_rec_process(void *ud) {
	(void)ud;
	struct pw_buffer *b = pw_stream_dequeue_buffer(g_rec_stream);
	if (!b) return;
	struct spa_buffer *buf = b->buffer;
	int16_t *src = buf->datas[0].data;
	uint32_t bytes = buf->datas[0].chunk->size;
	uint32_t samples = bytes / sizeof(int16_t);
	if (src && samples > 0) {
		pthread_mutex_lock(&g_rec_lock);
		if (g_recording && g_rec_pcm && g_rec_len < MAX_REC_SAMPLES) {
			size_t copy = samples;
			if (g_rec_len + copy > MAX_REC_SAMPLES) copy = MAX_REC_SAMPLES - g_rec_len;
			memcpy(g_rec_pcm + g_rec_len, src + buf->datas[0].chunk->offset / sizeof(int16_t), copy * sizeof(int16_t));
			g_rec_len += copy;
		}
		pthread_mutex_unlock(&g_rec_lock);
	}
	pw_stream_queue_buffer(g_rec_stream, b);
}

static const struct pw_stream_events g_rec_events = {
	PW_VERSION_STREAM_EVENTS,
	.process = on_rec_process,
};

bool audio_msg_rec_start(void) {
	audio_msg_rec_cancel();
	audio_msg_stop_play();
	int16_t *buf = calloc(MAX_REC_SAMPLES, sizeof(int16_t));
	if (!buf) return false;

	pthread_mutex_lock(&g_rec_lock);
	g_rec_pcm = buf;
	g_rec_len = 0;
	g_rec_start_ms = platform_now_ms();
	g_recording = true;
	g_rec_loop = pw_thread_loop_new("ztd-voice-rec", NULL);
	if (!g_rec_loop) {
		free(g_rec_pcm); g_rec_pcm = NULL; g_recording = false;
		pthread_mutex_unlock(&g_rec_lock);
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
			NULL),
		&g_rec_events,
		NULL);
	if (!g_rec_stream) {
		pw_thread_loop_unlock(g_rec_loop);
		pw_thread_loop_destroy(g_rec_loop);
		g_rec_loop = NULL;
		free(g_rec_pcm); g_rec_pcm = NULL; g_recording = false;
		pthread_mutex_unlock(&g_rec_lock);
		return false;
	}
	uint8_t pod[512];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod, sizeof(pod));
	const struct spa_pod *params[1];
	params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat,
		&SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_S16, .rate = VOICE_RATE, .channels = 1));
	pw_stream_connect(g_rec_stream, PW_DIRECTION_INPUT, PW_ID_ANY,
		PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
		params, 1);
	pw_thread_loop_start(g_rec_loop);
	pw_thread_loop_unlock(g_rec_loop);
	pthread_mutex_unlock(&g_rec_lock);
	return true;
}

bool audio_msg_rec_is_active(double *elapsed_out) {
	pthread_mutex_lock(&g_rec_lock);
	bool act = g_recording;
	if (act && elapsed_out) *elapsed_out = (double)(platform_now_ms() - g_rec_start_ms) / 1000.0;
	pthread_mutex_unlock(&g_rec_lock);
	return act;
}

void audio_msg_rec_cancel(void) {
	struct pw_thread_loop *loop = NULL;
	struct pw_stream *stream = NULL;
	pthread_mutex_lock(&g_rec_lock);
	g_recording = false;
	loop = g_rec_loop; g_rec_loop = NULL;
	stream = g_rec_stream; g_rec_stream = NULL;
	pthread_mutex_unlock(&g_rec_lock);
	if (loop) {
		pw_thread_loop_stop(loop);
		if (stream) pw_stream_destroy(stream);
		pw_thread_loop_destroy(loop);
	}
	pthread_mutex_lock(&g_rec_lock);
	free(g_rec_pcm);
	g_rec_pcm = NULL;
	g_rec_len = 0;
	pthread_mutex_unlock(&g_rec_lock);
}

static void write_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void write_le32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static bool encode_ogg_opus(const int16_t *pcm, size_t n_samples, const char *dst_path) {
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
		if (remain >= VOICE_FRAME) memcpy(frame_buf, pcm + pos, sizeof(frame_buf));
		else {
			memcpy(frame_buf, pcm + pos, remain * sizeof(int16_t));
			memset(frame_buf + remain, 0, (VOICE_FRAME - remain) * sizeof(int16_t));
		}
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

bool audio_msg_rec_stop_and_encode(char *ogg_path_out, size_t path_n, double *dur_out, char *waveform_b64_out, size_t wf_n) {
	struct pw_thread_loop *loop = NULL;
	struct pw_stream *stream = NULL;
	pthread_mutex_lock(&g_rec_lock);
	bool was_rec = g_recording;
	g_recording = false;
	loop = g_rec_loop; g_rec_loop = NULL;
	stream = g_rec_stream; g_rec_stream = NULL;
	pthread_mutex_unlock(&g_rec_lock);
	if (loop) {
		pw_thread_loop_stop(loop);
		if (stream) pw_stream_destroy(stream);
		pw_thread_loop_destroy(loop);
	}
	pthread_mutex_lock(&g_rec_lock);
	int16_t *pcm = g_rec_pcm; g_rec_pcm = NULL;
	size_t n_samples = g_rec_len; g_rec_len = 0;
	pthread_mutex_unlock(&g_rec_lock);

	if (!was_rec || !pcm || n_samples < VOICE_RATE / 4) {
		free(pcm);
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
			double v = (double)pcm[j];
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
	platform_b64_encode(wf, sizeof(wf), waveform_b64_out, wf_n);

	char mdir[480];
	platform_media_dir(mdir, sizeof(mdir));
	snprintf(ogg_path_out, path_n, "%s/voice_%llu.ogg", mdir, (unsigned long long)platform_now_ms());
	bool ok = encode_ogg_opus(pcm, n_samples, ogg_path_out);
	free(pcm);
	if (dur_out) *dur_out = (double)n_samples / VOICE_RATE;
	return ok;
}
