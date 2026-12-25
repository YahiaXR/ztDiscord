#include "ztdiscord.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define BUBBLE_PAD_X 12.0
#define BUBBLE_PAD_Y 8.0
#define AV_CHAT_SZ 32.0
#define MAX_VIS_MSGS 96
#define MAX_MEDIA_QUADS 128
#define MAX_INLINE_TOKENS 128
#define MAX_FB_AVATARS 64
#define MAX_VOICE_BARS 2048
#define MAX_TEXT_OVERLAYS 512
#define MENU_ITEM_H 48.0

struct att_hit {
	double x, y, w, h;
	struct ztd_attachment att;
	bool is_video;
	bool is_image;
};

struct react_hit {
	double x, y, w, h;
	struct ztd_reaction r;
};

struct voice_hit {
	double x, y, w, h;
	char msg_id[32];
	char url[512];
};

struct msg_geom {
	bool mine;
	bool is_voice;
	double bx, bw, bh, row_h;
	double meta_y, reply_y, content_y, content_h;
	struct att_hit atts[ZTD_MSG_MAX_ATTS];
	double att_y[ZTD_MSG_MAX_ATTS];
	double att_w[ZTD_MSG_MAX_ATTS];
	double att_h[ZTD_MSG_MAX_ATTS];
	bool att_is_voice[ZTD_MSG_MAX_ATTS];
	bool att_is_media[ZTD_MSG_MAX_ATTS];
	bool att_is_vid[ZTD_MSG_MAX_ATTS];
	int n_atts;
	double stk_y[ZTD_MSG_MAX_STKS];
	int n_stks;
	struct react_hit reacts[ZTD_MSG_MAX_REACTS];
	int n_reacts;
	struct voice_hit voices[2];
	int n_voices;
};

struct vis_entry {
	int idx;
	double raw_y0;
	double raw_h;
	bool pressed;
	struct msg_geom g;
};

struct media_quad_item {
	gpu_tex_t tex;
	float u0, v0, u1, v1;
	double x, y, w, h;
	double radius;
	bool pressed;
	double p_bx, p_y, p_bw, p_bh;
	bool is_vid_overlay;
};

struct fb_avatar_item {
	double cx, cy, r;
	uint32_t bg_rgb;
	char initial[8];
	bool pressed;
	double p_bx, p_y, p_bw, p_bh;
};

struct inline_text_item {
	char text[256];
	double x, y;
	uint32_t rgb;
	bool pressed;
	double p_bx, p_y, p_bw, p_bh;
};

struct voice_bar_item {
	double x, y, w, h;
	uint32_t rgb;
	float alpha;
	bool pressed;
	double p_bx, p_y, p_bw, p_bh;
};

struct text_overlay_item {
	char text[168];
	int font_id;
	double size_pt;
	double x, y, max_w;
	bool centred;
	uint32_t rgb;
	float alpha;
	bool pressed;
	double p_bx, p_y, p_bw, p_bh;
};

struct comp_layout {
	double row_y;
	double plus_x, plus_w;
	double box_x, box_w;
	double emo_x, emo_w;
	double send_x, send_w;
	double btn_y, btn_h;
};

static char g_loaded_ch[32];
static uint64_t g_last_snap_seq = 0;
static uint64_t g_last_older_req = 0;
static int g_layout_w = 0, g_layout_scale = 0, g_layout_theme = -1;
static uint32_t g_layout_accent = 0;
static uint64_t g_frame_gen = 1;

static int g_n_rows = 0;
static double g_row_y[ZTD_CHAT_WIN_MAX];
static double g_row_h[ZTD_CHAT_WIN_MAX];
static char g_row_id[ZTD_CHAT_WIN_MAX][32];
static double g_total_h = 0;

static double g_scroll = 0;
static double g_vel_y = 0;
static bool g_flinging = false;
static uint64_t g_fling_us = 0;
static bool g_dragging = false;
static int g_drag_id = -1;
static double g_down_x = 0, g_down_y = 0, g_last_y = 0, g_down_scroll = 0;
static uint32_t g_last_t = 0;
static uint64_t g_last_move_us = 0;
static uint64_t g_down_us = 0;
static bool g_moved = false;
static bool g_hold_fired = false;

static int g_press_msg = -1;
static double g_press_fx = 0.5, g_press_fy = 0.5;
static double g_press_from = 0.0, g_press_to = 0.0, g_press_val = 0.0;
static uint64_t g_press_start_us = 0;

static double g_chat_squish = 0.0;
static double g_chat_squish_vel = 0.0;
static uint64_t g_chat_squish_us = 0;

static bool g_voice_touch_active = false;
static int g_voice_touch_id = -1;
static double g_voice_down_x = 0;
static uint64_t g_voice_down_us = 0;
static bool g_voice_cancel_zone = false;
static char g_playing_voice_id[32];

static char g_composer[ZTD_MAX_COMPOSER];
static bool g_composer_focused = false;
static char g_reply_id[32];
static char g_reply_author[96];
static char g_edit_id[32];

static pthread_mutex_t g_up_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ztd_pending_upload g_uploads[ZTD_MAX_PENDING_UPLOADS];
static int g_n_uploads = 0;
static bool g_uploading = false;
static char g_upload_status[96];

static pthread_mutex_t g_toast_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_toast[160];
static uint64_t g_toast_until_ms = 0;

static bool g_menu_open = false;
static double g_menu_y = 200;
static bool g_menu_mine = false;
static char g_menu_msg_id[32];
static char g_menu_author[96];
static char g_menu_content[ZTD_MAX_MSG_TEXT];

static bool g_has_visible_anim = false;
static uint64_t g_perf_start_ms = 0;
static uint64_t g_perf_frames = 0;

static struct vis_entry g_vis[MAX_VIS_MSGS];
static struct media_quad_item g_mquads[MAX_MEDIA_QUADS];
static struct inline_text_item g_itexts[MAX_INLINE_TOKENS];
static struct fb_avatar_item g_fb_avs[MAX_FB_AVATARS];
static struct voice_bar_item g_vbars[MAX_VOICE_BARS];
static struct text_overlay_item g_tovs[MAX_TEXT_OVERLAYS];

static const uint32_t k_av_palette[8] = {
	0x5865F2u, 0x3BA55Du, 0xFAA61Au, 0xED4245u,
	0xEB459Eu, 0x1ABC9Cu, 0x9B59B6u, 0x3498DBu
};

static uint32_t hash_av_color(const char *name) {
	uint32_t h = 2166136261u;
	if (name) {
		for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
			h ^= *p;
			h *= 16777619u;
		}
	}
	return k_av_palette[h & 7u];
}

static void pick_initial(const char *name, char out[8]) {
	out[0] = '?';
	out[1] = '\0';
	if (!name) return;
	while (*name == ' ' || *name == '\t') name++;
	if (!*name) return;
	unsigned char c = (unsigned char)name[0];
	if (c < 0x80) {
		out[0] = (char)toupper(c);
		out[1] = '\0';
	} else {
		size_t n = 1;
		while (n < 4 && (name[n] & 0xC0) == 0x80) n++;
		memcpy(out, name, n);
		out[n] = '\0';
	}
}

static bool is_image_att(const struct ztd_attachment *a) {
	if (strncmp(a->content_type, "image/", 6) == 0) return true;
	const char *dot = strrchr(a->filename, '.');
	if (!dot) return false;
	return strcasecmp(dot, ".png") == 0 || strcasecmp(dot, ".jpg") == 0 ||
	       strcasecmp(dot, ".jpeg") == 0 || strcasecmp(dot, ".webp") == 0 ||
	       strcasecmp(dot, ".gif") == 0;
}

static bool is_video_att(const struct ztd_attachment *a) {
	if (strncmp(a->content_type, "video/", 6) == 0) return true;
	const char *dot = strrchr(a->filename, '.');
	if (!dot) return false;
	return strcasecmp(dot, ".mp4") == 0 || strcasecmp(dot, ".webm") == 0 ||
	       strcasecmp(dot, ".mov") == 0 || strcasecmp(dot, ".mkv") == 0;
}

static bool is_gif_url(const char *s) {
	if (!s || !s[0]) return false;
	const char *q = strchr(s, '?');
	size_t len = q ? (size_t)(q - s) : strlen(s);
	return len >= 4 && strncasecmp(s + len - 4, ".gif", 4) == 0;
}

static const char *guess_mime(const char *path) {
	const char *dot = strrchr(path, '.');
	if (!dot) return "application/octet-stream";
	if (strcasecmp(dot, ".png") == 0) return "image/png";
	if (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0) return "image/jpeg";
	if (strcasecmp(dot, ".webp") == 0) return "image/webp";
	if (strcasecmp(dot, ".gif") == 0) return "image/gif";
	if (strcasecmp(dot, ".mp4") == 0) return "video/mp4";
	if (strcasecmp(dot, ".webm") == 0) return "video/webm";
	if (strcasecmp(dot, ".ogg") == 0 || strcasecmp(dot, ".opus") == 0) return "audio/ogg";
	if (strcasecmp(dot, ".mp3") == 0) return "audio/mpeg";
	if (strcasecmp(dot, ".pdf") == 0) return "application/pdf";
	if (strcasecmp(dot, ".txt") == 0) return "text/plain";
	return "application/octet-stream";
}

void ui_chat_set_toast(const char *msg) {
	pthread_mutex_lock(&g_toast_lock);
	snprintf(g_toast, sizeof(g_toast), "%s", msg ? msg : "");
	g_toast_until_ms = platform_now_ms() + 3000;
	pthread_mutex_unlock(&g_toast_lock);
	store_wake_ui();
}

static void on_download_done(bool ok, const char *out_path) {
	(void)out_path;
	ui_chat_set_toast(ok ? "Saved to Downloads" : "Download failed");
}

static void on_voice_encoded(bool ok, const char *ogg_path, double dur, const char *wf_b64) {
	if (ok && ogg_path && ogg_path[0]) {
		ui_chat_submit_voice(ogg_path, dur, wf_b64);
	} else {
		ui_chat_set_toast("Voice too short");
	}
	g_voice_cancel_zone = false;
	ztd_frame_sync();
}

static bool parse_custom_emoji(const char *p, bool *anim_out, char *name_out, size_t name_n, char *id_out, size_t id_n, size_t *consumed) {
	if (p[0] != '<') return false;
	const char *q = p + 1;
	bool anim = false;
	if (*q == 'a' && q[1] == ':') { anim = true; q += 2; }
	else if (*q == ':') { q++; }
	else return false;
	const char *c2 = strchr(q, ':');
	if (!c2 || c2 == q || (size_t)(c2 - q) >= name_n) return false;
	const char *gt = strchr(c2 + 1, '>');
	if (!gt || gt <= c2 + 1 || (size_t)(gt - (c2 + 1)) >= id_n) return false;
	for (const char *d = c2 + 1; d < gt; d++) {
		if (!isdigit((unsigned char)*d)) return false;
	}
	size_t nl = (size_t)(c2 - q);
	size_t il = (size_t)(gt - (c2 + 1));
	memcpy(name_out, q, nl);
	name_out[nl] = '\0';
	memcpy(id_out, c2 + 1, il);
	id_out[il] = '\0';
	*anim_out = anim;
	*consumed = (size_t)(gt - p + 1);
	return true;
}

static double composer_overlay_h(void) {
	double h = ZTD_COMPOSER_H;
	if (g_reply_id[0] || g_edit_id[0]) h += 28.0;
	pthread_mutex_lock(&g_up_lock);
	int nu = g_n_uploads;
	bool up = g_uploading;
	pthread_mutex_unlock(&g_up_lock);
	if (nu > 0 || up) h += 30.0;
	char typ[128];
	if (async_snap_get_typing(g_app.active_channel_id, typ, sizeof(typ))) h += 20.0;
	return h;
}

static struct comp_layout comp_rects(double row_y) {
	struct comp_layout l;
	double gap = 5.0;
	double btn_w = 40.0;
	l.row_y = row_y;
	l.btn_h = 43.0;
	l.btn_y = row_y + (ZTD_COMPOSER_H - l.btn_h) * 0.5;
	l.plus_x = ZMC_MARGIN;
	l.plus_w = btn_w;
	l.send_w = btn_w;
	l.send_x = zmc.width - ZMC_MARGIN - btn_w;
	l.emo_w = btn_w;
	l.emo_x = l.send_x - gap - btn_w;
	l.box_x = l.plus_x + l.plus_w + gap;
	l.box_w = l.emo_x - gap - l.box_x;
	if (l.box_w < 60.0) l.box_w = 60.0;
	return l;
}

static double max_chat_scroll(void) {
	double vh = zmc.height - ZTD_CHAT_HDR_H - composer_overlay_h();
	if (vh < 1.0) vh = 1.0;
	double ms = g_total_h - vh;
	return ms > 0.0 ? ms : 0.0;
}

static void format_react_label(const struct ztd_reaction *r, char *out, size_t n) {
	if (r->id[0]) snprintf(out, n, "   %d", r->count);
	else snprintf(out, n, "%s %d", r->name, r->count);
	if (r->count_burst > 0) {
		char btmp[24];
		snprintf(btmp, sizeof(btmp), " ★%d", r->count_burst);
		size_t cur = strlen(out);
		if (cur + 1 < n) strncat(out, btmp, n - cur - 1);
	}
}

static double measure_custom_emoji_height(const char *s, double max_w) {
	if (!s || !s[0]) return 0.0;
	double line_h = 20.0;
	double x = 0.0, y = 0.0;
	const char *p = s;
	char tok[256];
	while (*p) {
		if (*p == '\n') {
			x = 0.0;
			y += line_h;
			p++;
			continue;
		}
		bool anim = false;
		char ename[64], eid[32];
		size_t cons = 0;
		if (parse_custom_emoji(p, &anim, ename, sizeof(ename), eid, sizeof(eid), &cons)) {
			if (x > 0.0 && x + 20.0 > max_w) {
				x = 0.0;
				y += line_h;
			}
			x += 20.0;
			p += cons;
			continue;
		}
		size_t tl = 0;
		while (p[tl] && p[tl] != '\n' && p[tl] != '<' && p[tl] != ' ' && tl < sizeof(tok) - 1) tl++;
		if (tl == 0) {
			if (*p == ' ') {
				while (p[tl] == ' ' && tl < sizeof(tok) - 1) tl++;
			} else {
				tok[0] = *p++;
				tok[1] = '\0';
				double tw = gpu_text_measure_width(tok, ZTD_FONT_REGULAR, 14.5);
				if (x > 0.0 && x + tw > max_w) { x = 0.0; y += line_h; }
				x += tw;
				continue;
			}
		}
		memcpy(tok, p, tl);
		tok[tl] = '\0';
		double tw = gpu_text_measure_width(tok, ZTD_FONT_REGULAR, 14.5);
		if (x > 0.0 && x + tw > max_w && tok[0] != ' ') {
			x = 0.0;
			y += line_h;
		}
		x += tw;
		p += tl;
	}
	return fmax(20.0, y + line_h);
}

static void compute_msg_geom(const struct ztd_msg_view *m, const char *my_id, struct msg_geom *g) {
	memset(g, 0, sizeof(*g));
	g->mine = (my_id[0] && strcmp(my_id, m->author_id) == 0);
	g->is_voice = (m->flags & ZTD_MSG_FLAG_VOICE) != 0;

	double av_gutter = g->mine ? 0.0 : (AV_CHAT_SZ + 8.0);
	double max_w = fmin(zmc.width - 2.0 * ZMC_MARGIN - av_gutter - 12.0, zmc.width * 0.76);
	if (max_w < 120.0) max_w = 120.0;

	double bw = m->bubble_w;
	double bh = m->bubble_h;
	double content_h = m->content_h;

	if (m->layout_w_key != zmc.width || bw <= 0.0 || bh <= 0.0) {
		char meta[140];
		snprintf(meta, sizeof(meta), "%s  %s%s", m->author_name, m->hhmm, m->edited_at[0] ? " (edited)" : "");
		double meta_w = gpu_text_measure_width(meta, ZTD_FONT_SEMIBOLD, 11.5);
		bw = fmin(max_w, meta_w + BUBBLE_PAD_X * 2.0 + 12.0);
		if (m->body_run && m->body_run->width_pt > 0.0f) {
			double cw = m->body_run->width_pt + BUBBLE_PAD_X * 2.0 + 10.0;
			if (cw > bw) bw = fmin(max_w, cw);
		} else if (m->content[0]) {
			double cw = gpu_text_measure_width(m->content, ZTD_FONT_REGULAR, 14.5) + BUBBLE_PAD_X * 2.0 + 10.0;
			if (cw > bw) bw = fmin(max_w, cw);
		}
		if (m->n_atts > 0 || m->n_stks > 0) bw = max_w;
		if (bw < 120.0) bw = 120.0;

		if (m->content[0]) {
			if (!m->has_custom_emoji && m->body_run && m->body_run->height_pt > 0.0f) {
				content_h = fmax(20.0, m->body_run->height_pt);
			} else if (m->has_custom_emoji) {
				content_h = measure_custom_emoji_height(m->content, bw - BUBBLE_PAD_X * 2.0);
			} else {
				double est = ceil(gpu_text_measure_width(m->content, ZTD_FONT_REGULAR, 14.5) / fmax(40.0, bw - BUBBLE_PAD_X * 2.0));
				content_h = fmax(20.0, est * 20.0);
			}
		} else {
			content_h = 0.0;
		}
	}

	double bx = g->mine ? (zmc.width - ZMC_MARGIN - bw) : (ZMC_MARGIN + av_gutter);
	double ty = BUBBLE_PAD_Y;
	g->meta_y = ty;
	ty += 18.0;
	if (m->reply_preview[0]) {
		g->reply_y = ty;
		ty += 20.0;
	}
	g->content_y = ty;
	g->content_h = content_h;
	ty += content_h;

	double aw = bw - BUBBLE_PAD_X * 2.0;
	double ax = bx + BUBBLE_PAD_X;
	for (int i = 0; i < m->n_atts && i < ZTD_MSG_MAX_ATTS; i++) {
		const struct ztd_attachment *a = &m->atts[i];
		g->att_y[i] = ty;
		g->att_w[i] = aw;
		if (g->is_voice) {
			double vh = 46.0;
			g->att_is_voice[i] = true;
			g->att_h[i] = vh;
			if (g->n_voices < 2) {
				struct voice_hit *vhit = &g->voices[g->n_voices++];
				vhit->x = ax;
				vhit->y = ty;
				vhit->w = aw;
				vhit->h = vh;
				snprintf(vhit->msg_id, sizeof(vhit->msg_id), "%s", m->id);
				snprintf(vhit->url, sizeof(vhit->url), "%s", a->url);
			}
			ty += 54.0;
		} else if (is_image_att(a) || is_video_att(a)) {
			double ah = 180.0;
			if (a->width > 0 && a->height > 0) {
				ah = fmin(260.0, fmax(90.0, aw * ((double)a->height / (double)a->width)));
			}
			bool vid = is_video_att(a);
			g->att_is_media[i] = true;
			g->att_is_vid[i] = vid;
			g->att_h[i] = ah;
			struct att_hit *ahp = &g->atts[g->n_atts++];
			ahp->x = ax;
			ahp->y = ty;
			ahp->w = aw;
			ahp->h = ah;
			ahp->att = *a;
			ahp->is_video = vid;
			ahp->is_image = !vid;
			ty += ah + 8.0;
		} else {
			g->att_h[i] = 42.0;
			struct att_hit *ahp = &g->atts[g->n_atts++];
			ahp->x = ax;
			ahp->y = ty;
			ahp->w = aw;
			ahp->h = 42.0;
			ahp->att = *a;
			ahp->is_video = false;
			ahp->is_image = false;
			ty += 50.0;
		}
	}

	for (int i = 0; i < m->n_stks && i < ZTD_MSG_MAX_STKS; i++) {
		g->stk_y[i] = ty;
		g->n_stks++;
		ty += ZTD_STICKER_PX + 8.0;
	}

	ty += BUBBLE_PAD_Y;
	if (bh <= 0.0 || m->layout_w_key != zmc.width) bh = ty;

	double react_h = 0.0;
	if (m->n_reacts > 0) {
		double rx = bx, ry = bh + 4.0;
		for (int i = 0; i < m->n_reacts && i < ZTD_MSG_MAX_REACTS; i++) {
			const struct ztd_reaction *r = &m->reacts[i];
			double pw = m->react_w[i];
			if (pw <= 1.0) {
				char plbl[80];
				format_react_label(r, plbl, sizeof(plbl));
				pw = fmax(42.0, gpu_text_measure_width(plbl, ZTD_FONT_SEMIBOLD, 11.5) + 16.0);
			}
			if (rx > bx && rx + pw > bx + bw) {
				rx = bx;
				ry += 28.0;
			}
			struct react_hit *rh = &g->reacts[g->n_reacts++];
			rh->x = rx;
			rh->y = ry;
			rh->w = pw;
			rh->h = 24.0;
			rh->r = *r;
			rx += pw + 6.0;
		}
		react_h = (ry + 28.0) - bh;
	}

	g->bx = bx;
	g->bw = bw;
	g->bh = bh;
	g->row_h = (m->layout_w_key == zmc.width && m->layout_h > 10.0)
		? m->layout_h
		: ceil(fmax(g->mine ? 0.0 : AV_CHAT_SZ + 4.0, bh + react_h) + 8.0);
}

static void sync_layout_from_snap(const struct ztd_chat_snap *snap, const char *my_id) {
	if (!snap) {
		g_n_rows = 0;
		g_total_h = 0.0;
		return;
	}
	bool ch_changed = (strcmp(g_loaded_ch, snap->channel_id) != 0);
	bool geom_changed = (g_layout_w != zmc.width || g_layout_scale != zmc.scale ||
	                     g_layout_theme != zmc.theme || g_layout_accent != zmc.accent);
	if (!ch_changed && !geom_changed && snap->snap_seq == g_last_snap_seq && g_n_rows == snap->count) {
		return;
	}

	double prev_max = max_chat_scroll();
	bool was_bottom = (g_scroll >= prev_max - 48.0);
	char anchor_id[32] = "";
	double anchor_delta = 0.0;
	if (!ch_changed && !g_app.force_scroll_end && !was_bottom && g_n_rows > 0) {
		for (int i = 0; i < g_n_rows; i++) {
			if (g_row_y[i] + g_row_h[i] > g_scroll) {
				snprintf(anchor_id, sizeof(anchor_id), "%s", g_row_id[i]);
				anchor_delta = g_scroll - g_row_y[i];
				break;
			}
		}
	}

	snprintf(g_loaded_ch, sizeof(g_loaded_ch), "%s", snap->channel_id);
	g_last_snap_seq = snap->snap_seq;
	g_layout_w = zmc.width;
	g_layout_scale = zmc.scale;
	g_layout_theme = zmc.theme;
	g_layout_accent = zmc.accent;

	int n = snap->count;
	if (n > ZTD_CHAT_WIN_MAX) n = ZTD_CHAT_WIN_MAX;
	double y = 10.0;
	for (int i = 0; i < n; i++) {
		const struct ztd_msg_view *m = &snap->msgs[i];
		double h = m->layout_h;
		if (m->layout_w_key != zmc.width || h <= 10.0) {
			struct msg_geom g;
			compute_msg_geom(m, my_id, &g);
			h = g.row_h;
		}
		g_row_y[i] = y;
		g_row_h[i] = h;
		snprintf(g_row_id[i], sizeof(g_row_id[i]), "%s", m->id);
		y += h;
	}
	g_n_rows = n;
	g_total_h = y + 10.0;

	double ms = max_chat_scroll();
	if (g_app.force_scroll_end || ch_changed || was_bottom) {
		g_app.force_scroll_end = false;
		g_scroll = ms;
	} else if (anchor_id[0]) {
		bool found = false;
		for (int i = 0; i < g_n_rows; i++) {
			if (strcmp(g_row_id[i], anchor_id) == 0) {
				double new_scroll = g_row_y[i] + anchor_delta;
				if (new_scroll < 0.0) new_scroll = 0.0;
				if (new_scroll > ms) new_scroll = ms;
				if (g_dragging) g_down_scroll += (new_scroll - g_scroll);
				g_scroll = new_scroll;
				found = true;
				break;
			}
		}
		if (!found && g_scroll > ms) g_scroll = ms;
	} else if (g_scroll > ms) {
		g_scroll = ms;
	}
}

bool ui_chat_wants_frame(void) {
	if (ztd_nav_page() != GPU_PAGE_CHAT || ui_boards_covers_screen() || g_menu_open) return false;
	if (g_flinging || (g_dragging && !g_moved && !g_hold_fired) ||
	    fabs(g_chat_squish) > 0.002 || g_press_msg >= 0 || g_has_visible_anim) {
		return true;
	}
	double rec_sec = 0.0;
	if (audio_msg_rec_is_active(&rec_sec)) return true;
	if (g_playing_voice_id[0]) {
		double pos = 0.0, dur = 0.0;
		if (audio_msg_is_playing(g_playing_voice_id, &pos, &dur)) return true;
		g_playing_voice_id[0] = '\0';
	}
	pthread_mutex_lock(&g_toast_lock);
	bool toast_on = (g_toast[0] && platform_now_ms() < g_toast_until_ms);
	pthread_mutex_unlock(&g_toast_lock);
	return toast_on;
}

static void open_context_menu(int msg_idx, double touch_y) {
	struct ztd_config cfg = config_snapshot();
	struct ztd_chat_snap *snap = async_snap_acquire_chat();
	if (!snap || msg_idx < 0 || msg_idx >= snap->count) {
		if (snap) async_snap_release_chat(snap);
		return;
	}
	const struct ztd_msg_view *m = &snap->msgs[msg_idx];
	g_menu_open = true;
	g_menu_mine = (cfg.user_id[0] && strcmp(cfg.user_id, m->author_id) == 0);
	snprintf(g_menu_msg_id, sizeof(g_menu_msg_id), "%s", m->id);
	snprintf(g_menu_author, sizeof(g_menu_author), "%s", m->author_name);
	snprintf(g_menu_content, sizeof(g_menu_content), "%s", m->content);
	async_snap_release_chat(snap);
	int count = g_menu_mine ? 5 : 3;
	double ph = count * MENU_ITEM_H;
	g_menu_y = fmax(ZTD_CHAT_HDR_H + 16.0, fmin(zmc.height - ph - 24.0, touch_y - 30.0));
	ztd_frame_sync();
}

void ui_chat_step_frame(void) {
	if (ztd_nav_page() != GPU_PAGE_CHAT || ui_boards_covers_screen() || g_menu_open) {
		g_flinging = false;
		return;
	}
	uint64_t now_us = platform_now_us();
	uint64_t now_ms = now_us / 1000ULL;
	if (g_perf_start_ms == 0) g_perf_start_ms = now_ms;
	g_perf_frames++;
	if (g_app.log_perf && now_ms - g_perf_start_ms >= 2000) {
		double fps = (double)g_perf_frames * 1000.0 / (double)(now_ms - g_perf_start_ms);
		fprintf(stderr, "[ztdiscord:perf] chat fps=%.1f\n", fps);
		g_perf_start_ms = now_ms;
		g_perf_frames = 0;
	}
	if (g_dragging && !g_moved && !g_hold_fired && (now_us - g_down_us) >= 500000ULL) {
		double chat_y = g_down_y - ZTD_CHAT_HDR_H + g_scroll;
		struct ztd_config cfg = config_snapshot();
		struct ztd_chat_snap *snap = async_snap_acquire_chat();
		if (snap && strcmp(snap->channel_id, g_app.active_channel_id) == 0) {
			for (int i = 0; i < g_n_rows && i < snap->count; i++) {
				double ry0 = g_row_y[i];
				if (chat_y < ry0 || chat_y > ry0 + g_row_h[i]) continue;
				struct msg_geom g;
				compute_msg_geom(&snap->msgs[i], cfg.user_id, &g);
				for (int r = 0; r < g.n_reacts; r++) {
					double ry = ry0 + g.reacts[r].y;
					if (g_down_x >= g.reacts[r].x && g_down_x <= g.reacts[r].x + g.reacts[r].w &&
					    chat_y >= ry && chat_y <= ry + g.reacts[r].h) {
						char mid[32];
						struct ztd_reaction rr = g.reacts[r].r;
						snprintf(mid, sizeof(mid), "%s", snap->msgs[i].id);
						async_snap_release_chat(snap);
						g_hold_fired = true;
						zmc_haptic("heavy");
						ui_boards_open_reaction_users(g_app.active_channel_id, mid, &rr,
							rr.count_burst > 0 && rr.count_normal == 0);
						return;
					}
				}
				if (g_down_x >= g.bx && g_down_x <= g.bx + g.bw &&
				    chat_y >= ry0 && chat_y <= ry0 + g.bh) {
					async_snap_release_chat(snap);
					g_hold_fired = true;
					zmc_haptic("heavy");
					open_context_menu(i, g_down_y);
					return;
				}
				break;
			}
		}
		if (snap) async_snap_release_chat(snap);
	}
	if (g_flinging) {
		double dt = (g_fling_us > 0 && now_us > g_fling_us) ? (double)(now_us - g_fling_us) / 1e6 : 0.016;
		if (dt < 0.001) dt = 0.001;
		if (dt > 0.05) dt = 0.05;
		g_fling_us = now_us;
		g_scroll += g_vel_y * dt;
		double ms = max_chat_scroll();
		if (g_scroll < 0.0) {
			g_chat_squish = fmin(0.85, g_chat_squish + fabs(g_vel_y) / 2600.0);
			g_scroll = 0.0;
			g_vel_y = 0.0;
			g_flinging = false;
			g_chat_squish_us = now_us;
		} else if (g_scroll > ms) {
			g_chat_squish = fmax(-0.85, g_chat_squish - fabs(g_vel_y) / 2600.0);
			g_scroll = ms;
			g_vel_y = 0.0;
			g_flinging = false;
			g_chat_squish_us = now_us;
		} else {
			g_vel_y *= exp(-4.8 * dt);
			if (fabs(g_vel_y) < 12.0) {
				g_vel_y = 0.0;
				g_flinging = false;
			}
		}
	}
	if (!g_dragging && fabs(g_chat_squish) > 0.002) {
		double dt = (g_chat_squish_us > 0 && now_us > g_chat_squish_us) ? (double)(now_us - g_chat_squish_us) / 1e6 : 0.016;
		if (dt < 0.001) dt = 0.001;
		if (dt > 0.05) dt = 0.05;
		g_chat_squish_us = now_us;
		double acc = -120.0 * g_chat_squish - 14.0 * g_chat_squish_vel;
		g_chat_squish_vel += acc * dt;
		g_chat_squish += g_chat_squish_vel * dt;
		if (fabs(g_chat_squish) < 0.003 && fabs(g_chat_squish_vel) < 0.02) {
			g_chat_squish = 0.0;
			g_chat_squish_vel = 0.0;
		}
	}
	if (g_press_msg >= 0) {
		g_press_val = ui_tilt_ease((double)g_press_start_us / 1000.0, (double)now_us / 1000.0, g_press_from, g_press_to);
		if (fabs(g_press_val - g_press_to) <= 0.005 && g_press_to == 0.0) {
			g_press_msg = -1;
			g_press_val = 0.0;
		}
	}
}

void ui_chat_open(const char *channel_id, const char *title, bool is_dm) {
	snprintf(g_app.active_channel_id, sizeof(g_app.active_channel_id), "%s", channel_id ? channel_id : "");
	snprintf(g_app.active_channel_title, sizeof(g_app.active_channel_title), "%s", title ? title : "chat");
	g_app.active_channel_is_dm = is_dm;
	g_reply_id[0] = g_reply_author[0] = g_edit_id[0] = '\0';
	g_menu_open = false;
	g_composer_focused = false;
	g_voice_touch_active = false;
	g_flinging = false;
	g_vel_y = 0.0;
	g_loaded_ch[0] = '\0';
	g_last_snap_seq = 0;
	g_last_older_req = 0;
	g_n_rows = 0;
	g_total_h = 0.0;
	g_app.force_scroll_end = true;
	async_snap_set_active_channel(g_app.active_channel_id, zmc.width, zmc.scale > 0 ? zmc.scale : 1);
	async_db_channel_clear_unread(g_app.active_channel_id);
	rest_fetch_messages_async(g_app.active_channel_id);
	ztd_nav_go(GPU_PAGE_CHAT, 1);
}

void ui_chat_on_enter(void) {
	ztd_frame_sync();
}

void ui_chat_on_leave(void) {
	g_flinging = false;
	g_dragging = false;
	g_voice_touch_active = false;
	g_has_visible_anim = false;
	g_menu_open = false;
	if (g_composer_focused) {
		g_composer_focused = false;
		ztd_set_keyboard(false, 0);
	}
	async_snap_set_active_channel("", zmc.width, zmc.scale > 0 ? zmc.scale : 1);
	ztd_frame_sync();
}

void ui_chat_insert_text(const char *s) {
	if (!s || !s[0]) return;
	size_t len = strlen(g_composer);
	size_t add = strlen(s);
	if (len + add + 1 < sizeof(g_composer)) {
		memcpy(g_composer + len, s, add + 1);
		ztd_frame_sync();
	}
}

void ui_chat_add_attachment(const char *local_path) {
	if (!local_path || !local_path[0]) return;
	struct stat st;
	if (stat(local_path, &st) != 0 || !S_ISREG(st.st_mode)) return;
	if (st.st_size > store_upload_limit_bytes()) {
		ui_chat_set_toast("File exceeds upload limit");
		return;
	}
	pthread_mutex_lock(&g_up_lock);
	if (g_n_uploads < ZTD_MAX_PENDING_UPLOADS) {
		struct ztd_pending_upload *u = &g_uploads[g_n_uploads++];
		memset(u, 0, sizeof(*u));
		snprintf(u->local_path, sizeof(u->local_path), "%s", local_path);
		const char *sl = strrchr(local_path, '/');
		snprintf(u->filename, sizeof(u->filename), "%s", sl ? sl + 1 : local_path);
		snprintf(u->content_type, sizeof(u->content_type), "%s", guess_mime(local_path));
		u->size = st.st_size;
	}
	pthread_mutex_unlock(&g_up_lock);
	ztd_frame_sync();
}

void ui_chat_upload_progress(int idx, double pct) {
	pthread_mutex_lock(&g_up_lock);
	if (idx >= 0 && idx < g_n_uploads) g_uploads[idx].progress = pct;
	snprintf(g_upload_status, sizeof(g_upload_status), "Uploading %d%%", (int)(pct * 100.0));
	pthread_mutex_unlock(&g_up_lock);
	store_wake_ui();
}

struct upload_job {
	char ch[32];
	char reply[32];
	char content[ZTD_MAX_COMPOSER];
	int flags;
	struct ztd_pending_upload atts[ZTD_MAX_PENDING_UPLOADS];
	int n_atts;
};

static void *upload_thread(void *arg) {
	struct upload_job *j = arg;
	char err[160] = "";
	bool ok = rest_upload_attachments_and_send(j->ch, j->content, j->reply, j->flags, j->atts, j->n_atts, ui_chat_upload_progress, err, sizeof(err));
	pthread_mutex_lock(&g_up_lock);
	g_uploading = false;
	g_upload_status[0] = '\0';
	if (ok) g_n_uploads = 0;
	pthread_mutex_unlock(&g_up_lock);
	if (!ok) {
		char tbuf[160];
		snprintf(tbuf, sizeof(tbuf), "Upload failed: %.140s", err[0] ? err : "network error");
		ui_chat_set_toast(tbuf);
	}
	for (int i = 0; i < j->n_atts; i++) {
		if (j->atts[i].is_voice) unlink(j->atts[i].local_path);
	}
	free(j);
	store_wake_ui();
	return NULL;
}

void ui_chat_submit_voice(const char *ogg_path, double duration_secs, const char *waveform_b64) {
	if (!ogg_path || !ogg_path[0] || !g_app.active_channel_id[0]) return;
	struct stat st;
	if (stat(ogg_path, &st) != 0) return;
	struct upload_job *j = calloc(1, sizeof(*j));
	if (!j) return;
	snprintf(j->ch, sizeof(j->ch), "%s", g_app.active_channel_id);
	snprintf(j->reply, sizeof(j->reply), "%s", g_reply_id);
	j->flags = ZTD_MSG_FLAG_VOICE;
	j->n_atts = 1;
	snprintf(j->atts[0].local_path, sizeof(j->atts[0].local_path), "%s", ogg_path);
	snprintf(j->atts[0].filename, sizeof(j->atts[0].filename), "voice-message.ogg");
	snprintf(j->atts[0].content_type, sizeof(j->atts[0].content_type), "audio/ogg");
	j->atts[0].size = st.st_size;
	j->atts[0].is_voice = true;
	j->atts[0].duration_secs = duration_secs;
	snprintf(j->atts[0].waveform_b64, sizeof(j->atts[0].waveform_b64), "%s", waveform_b64 ? waveform_b64 : "");
	pthread_mutex_lock(&g_up_lock);
	g_uploading = true;
	snprintf(g_upload_status, sizeof(g_upload_status), "Sending voice...");
	pthread_mutex_unlock(&g_up_lock);
	g_reply_id[0] = g_reply_author[0] = '\0';
	pthread_t th;
	if (pthread_create(&th, NULL, upload_thread, j) == 0) pthread_detach(th);
	else {
		free(j);
		pthread_mutex_lock(&g_up_lock);
		g_uploading = false;
		pthread_mutex_unlock(&g_up_lock);
	}
	ztd_frame_sync();
}

static void push_tilt_if(bool on, double bx, double y, double bw, double bh) {
	if (on) gpu_batch_push_tilt(bx, y, bw, bh, g_press_val, g_press_fx, g_press_fy);
}

static void pop_tilt_if(bool on) {
	if (on) gpu_batch_pop_transform();
}

static void collect_custom_emoji_content(const struct ztd_msg_view *m, double x0, double y0, double max_w,
	uint32_t text_rgb, bool pressed, double p_bx, double p_y, double p_bw, double p_bh,
	uint64_t now_ms, int *n_itexts, int *n_mquads) {
	double line_h = 20.0;
	double x = 0.0, y = 0.0;
	const char *p = m->content;
	char tok[256];
	while (*p) {
		if (*p == '\n') {
			x = 0.0;
			y += line_h;
			p++;
			continue;
		}
		bool anim = false;
		char ename[64], eid[32];
		size_t cons = 0;
		if (parse_custom_emoji(p, &anim, ename, sizeof(ename), eid, sizeof(eid), &cons)) {
			if (x > 0.0 && x + 20.0 > max_w) {
				x = 0.0;
				y += line_h;
			}
			char eurl[256];
			snprintf(eurl, sizeof(eurl), "https://cdn.discordapp.com/emojis/%s.%s?size=64", eid, anim ? "gif" : "webp");
			if (*n_mquads < MAX_MEDIA_QUADS) {
				gpu_tex_t tex = 0;
				float uv[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
				if (anim) {
					struct ztd_anim a;
					if (media_anim_tex(eurl, 48, 20, &a)) {
						if (a.tex && media_anim_uv(&a, now_ms, uv)) tex = a.tex;
						if (a.n_frames > 1) g_has_visible_anim = true;
					}
				} else {
					tex = media_image_tex(eurl, 48, NULL, NULL);
				}
				if (tex) {
					struct media_quad_item *mq = &g_mquads[(*n_mquads)++];
					mq->tex = tex;
					mq->u0 = uv[0]; mq->v0 = uv[1]; mq->u1 = uv[2]; mq->v1 = uv[3];
					mq->x = x0 + x; mq->y = y0 + y + 1.0; mq->w = 18.0; mq->h = 18.0;
					mq->radius = 0.0;
					mq->pressed = pressed;
					mq->p_bx = p_bx; mq->p_y = p_y; mq->p_bw = p_bw; mq->p_bh = p_bh;
					mq->is_vid_overlay = false;
				}
			}
			x += 20.0;
			p += cons;
			continue;
		}
		size_t tl = 0;
		while (p[tl] && p[tl] != '\n' && p[tl] != '<' && p[tl] != ' ' && tl < sizeof(tok) - 1) tl++;
		if (tl == 0) {
			if (*p == ' ') {
				while (p[tl] == ' ' && tl < sizeof(tok) - 1) tl++;
			} else {
				tok[0] = *p++;
				tok[1] = '\0';
				double tw = gpu_text_measure_width(tok, ZTD_FONT_REGULAR, 14.5);
				if (x > 0.0 && x + tw > max_w) { x = 0.0; y += line_h; }
				if (*n_itexts < MAX_INLINE_TOKENS) {
					struct inline_text_item *it = &g_itexts[(*n_itexts)++];
					snprintf(it->text, sizeof(it->text), "%s", tok);
					it->x = x0 + x; it->y = y0 + y; it->rgb = text_rgb;
					it->pressed = pressed;
					it->p_bx = p_bx; it->p_y = p_y; it->p_bw = p_bw; it->p_bh = p_bh;
				}
				x += tw;
				continue;
			}
		}
		memcpy(tok, p, tl);
		tok[tl] = '\0';
		double tw = gpu_text_measure_width(tok, ZTD_FONT_REGULAR, 14.5);
		if (x > 0.0 && x + tw > max_w && tok[0] != ' ') {
			x = 0.0;
			y += line_h;
		}
		if (*n_itexts < MAX_INLINE_TOKENS && (tok[0] != ' ' || x > 0.0)) {
			struct inline_text_item *it = &g_itexts[(*n_itexts)++];
			snprintf(it->text, sizeof(it->text), "%s", tok);
			it->x = x0 + x; it->y = y0 + y; it->rgb = text_rgb;
			it->pressed = pressed;
			it->p_bx = p_bx; it->p_y = p_y; it->p_bw = p_bw; it->p_bh = p_bh;
		}
		x += tw;
		p += tl;
	}
}

static void push_tov(int *n, const char *text, int font_id, double size_pt,
	double x, double y, double max_w, bool centred, uint32_t rgb, float alpha,
	bool pressed, double p_bx, double p_y, double p_bw, double p_bh) {
	if (*n >= MAX_TEXT_OVERLAYS || !text || !text[0]) return;
	struct text_overlay_item *t = &g_tovs[(*n)++];
	snprintf(t->text, sizeof(t->text), "%s", text);
	t->font_id = font_id;
	t->size_pt = size_pt;
	t->x = x;
	t->y = y;
	t->max_w = max_w;
	t->centred = centred;
	t->rgb = rgb;
	t->alpha = alpha;
	t->pressed = pressed;
	t->p_bx = p_bx; t->p_y = p_y; t->p_bw = p_bw; t->p_bh = p_bh;
}

static void render_context_menu(uint32_t bg_rgb, uint32_t fg_rgb) {
	if (!g_menu_open) return;
	static const char *const k_items_mine[5] = { "Reply", "React", "Edit", "Delete", "Copy" };
	static const char *const k_items_other[3] = { "Reply", "React", "Copy" };
	const char *const *items = g_menu_mine ? k_items_mine : k_items_other;
	int count = g_menu_mine ? 5 : 3;

	double px = 0.0;
	double pw = zmc.width;
	double ph = count * MENU_ITEM_H;
	double py = g_menu_y;
	uint32_t panel_bg = (zmc.theme == ZMC_THEME_LIGHT) ? 0xF5F5F5u : 0x1F1F1Fu;
	uint32_t border_rgb = (zmc.theme == ZMC_THEME_LIGHT) ? 0xCCCCCCu : 0x3A3A3Au;

	gpu_batch_rect(0.0, 0.0, zmc.width, zmc.height, 0x000000u, 0.62f);
	gpu_batch_sdf_rect(px, py, pw, ph, 0.0, 0.0, panel_bg, 1.0f);
	gpu_batch_sdf_rect(px, py, pw, ph, 0.0, 1.0, border_rgb, 1.0f);
	for (int i = 1; i < count; i++) {
		gpu_batch_rect(ZMC_MARGIN, py + i * MENU_ITEM_H, pw - 2.0 * ZMC_MARGIN, 1.0, border_rgb, 0.6f);
	}
	for (int i = 0; i < count; i++) {
		uint32_t rgb = (g_menu_mine && i == 3) ? 0xED4245u : fg_rgb;
		gpu_text_draw_str(items[i], ZTD_FONT_SEMILIGHT, 20.0, ZMC_MARGIN + 8.0, py + i * MENU_ITEM_H + 11.0,
			pw - 2.0 * ZMC_MARGIN - 16.0, true, rgb, 1.0f);
	}
	(void)bg_rgb;
}

static void render_header_and_composer(uint32_t bg_rgb, uint32_t fg_rgb, double ch,
	const char *typing, const char *mode, const char *up_str, int n_up,
	bool rec_on, double rec_sec, bool cancel_zone, const char *toast_txt) {
	bool light = (zmc.theme == ZMC_THEME_LIGHT);
	uint32_t div_rgb = light ? 0xCCCCCCu : 0x383838u;
	uint32_t bar_bg = light ? 0xF0F0F0u : 0x141414u;
	uint32_t btn_bg = 0x383838u;
	uint32_t strip_up_bg = light ? 0xE2E2E2u : 0x242424u;
	uint32_t strip_mode_bg = light ? 0xD9D9D9u : 0x292929u;
	double clip_bot = zmc.height - ch;
	double comp_y0 = clip_bot;
	double y = comp_y0;

	if (typing[0]) y += 20.0;
	double up_y = y;
	if (n_up > 0 || up_str[0]) y += 30.0;
	double mode_y = y;
	if (mode[0]) y += 28.0;
	struct comp_layout cl = comp_rects(y);

	gpu_batch_rect(0.0, 0.0, zmc.width, ZTD_CHAT_HDR_H, bg_rgb, 1.0f);
	gpu_batch_rect(0.0, ZTD_CHAT_HDR_H - 1.0, zmc.width, 1.0, div_rgb, 1.0f);

	double ax = ZMC_MARGIN + 4.0, ay = ZTD_CHAT_HDR_H * 0.5;
	gpu_batch_sdf_line(ax, ay, ax + 16.0, ay, 2.0, fg_rgb, 1.0f);
	gpu_batch_sdf_line(ax, ay, ax + 7.5, ay - 7.5, 2.0, fg_rgb, 1.0f);
	gpu_batch_sdf_line(ax, ay, ax + 7.5, ay + 7.5, 2.0, fg_rgb, 1.0f);

	double mx = zmc.width - ZMC_MARGIN - 20.0, my = ZTD_CHAT_HDR_H * 0.5;
	gpu_batch_sdf_circle(mx, my, 17.0, 1.6, fg_rgb, 1.0f);
	gpu_batch_sdf_circle(mx, my - 4.5, 4.0, 1.6, fg_rgb, 1.0f);
	gpu_batch_sdf_circle(mx, my + 6.5, 6.0, 1.6, fg_rgb, 1.0f);

	gpu_batch_rect(0.0, comp_y0, zmc.width, ch, bar_bg, 1.0f);
	gpu_batch_rect(0.0, comp_y0, zmc.width, 1.0, div_rgb, 1.0f);

	if (n_up > 0 || up_str[0]) gpu_batch_rect(0.0, up_y, zmc.width, 30.0, strip_up_bg, 1.0f);
	if (mode[0]) gpu_batch_rect(0.0, mode_y, zmc.width, 28.0, strip_mode_bg, 1.0f);

	gpu_batch_sdf_rect(cl.plus_x, cl.btn_y, cl.plus_w, cl.btn_h, 0.0, 0.0, btn_bg, 1.0f);

	if (rec_on) {
		uint32_t rec_rgb = cancel_zone ? 0x851A1Au : 0xB82424u;
		gpu_batch_sdf_rect(cl.box_x, cl.btn_y, cl.box_w + cl.emo_w + 5.0, cl.btn_h, 0.0, 0.0, rec_rgb, 1.0f);
		gpu_batch_sdf_circle(cl.box_x + 15.0, cl.btn_y + cl.btn_h * 0.5, 4.5, 0.0, 0xFFFFFFu, 1.0f);
	} else {
		uint32_t box_bg = (g_composer_focused || light) ? 0xFFFFFFu : 0x2E2E2Eu;
		uint32_t box_bdr = g_composer_focused ? zmc.accent : 0x666666u;
		double bdr_w = g_composer_focused ? 2.0 : 1.0;
		gpu_batch_sdf_rect(cl.box_x, cl.btn_y, cl.box_w, cl.btn_h, 0.0, 0.0, box_bg, 1.0f);
		gpu_batch_sdf_rect(cl.box_x, cl.btn_y, cl.box_w, cl.btn_h, 0.0, bdr_w, box_bdr, 1.0f);
		gpu_batch_sdf_rect(cl.emo_x, cl.btn_y, cl.emo_w, cl.btn_h, 0.0, 0.0, btn_bg, 1.0f);
		double ex = cl.emo_x + cl.emo_w * 0.5;
		double ey = cl.btn_y + cl.btn_h * 0.5;
		gpu_batch_sdf_circle(ex, ey, 9.5, 1.6, 0xFFFFFFu, 1.0f);
		gpu_batch_sdf_circle(ex - 3.3, ey - 2.3, 1.3, 0.0, 0xFFFFFFu, 1.0f);
		gpu_batch_sdf_circle(ex + 3.3, ey - 2.3, 1.3, 0.0, 0xFFFFFFu, 1.0f);
		gpu_batch_sdf_line(ex - 4.2, ey + 2.3, ex - 1.5, ey + 4.4, 1.4, 0xFFFFFFu, 1.0f);
		gpu_batch_sdf_line(ex - 1.5, ey + 4.4, ex + 1.5, ey + 4.4, 1.4, 0xFFFFFFu, 1.0f);
		gpu_batch_sdf_line(ex + 1.5, ey + 4.4, ex + 4.2, ey + 2.3, 1.4, 0xFFFFFFu, 1.0f);
	}

	uint32_t send_bg = rec_on ? 0xD93333u : zmc.accent;
	gpu_batch_sdf_rect(cl.send_x, cl.btn_y, cl.send_w, cl.btn_h, 0.0, 0.0, send_bg, 1.0f);

	double sx = cl.send_x + cl.send_w * 0.5;
	double sy = cl.btn_y + cl.btn_h * 0.5;
	if (g_composer[0] || n_up > 0 || rec_on) {
		gpu_batch_sdf_tri(sx - 6.0, sy - 7.5, sx + 8.5, sy, sx - 6.0, sy + 7.5, 0xFFFFFFu, 1.0f);
	} else {
		gpu_batch_sdf_rect(sx - 3.5, sy - 8.5, 7.0, 11.0, 3.5, 0.0, 0xFFFFFFu, 1.0f);
		gpu_batch_sdf_line(sx - 6.5, sy - 1.5, sx - 6.5, sy + 2.5, 1.8, 0xFFFFFFu, 1.0f);
		gpu_batch_sdf_line(sx + 6.5, sy - 1.5, sx + 6.5, sy + 2.5, 1.8, 0xFFFFFFu, 1.0f);
		gpu_batch_sdf_line(sx - 6.5, sy + 2.5, sx - 3.0, sy + 6.0, 1.8, 0xFFFFFFu, 1.0f);
		gpu_batch_sdf_line(sx + 6.5, sy + 2.5, sx + 3.0, sy + 6.0, 1.8, 0xFFFFFFu, 1.0f);
		gpu_batch_sdf_line(sx - 3.0, sy + 6.0, sx + 3.0, sy + 6.0, 1.8, 0xFFFFFFu, 1.0f);
		gpu_batch_sdf_line(sx, sy + 6.0, sx, sy + 10.0, 1.8, 0xFFFFFFu, 1.0f);
		gpu_batch_sdf_line(sx - 4.0, sy + 10.0, sx + 4.0, sy + 10.0, 1.8, 0xFFFFFFu, 1.0f);
	}

	if (toast_txt[0]) {
		gpu_batch_sdf_rect(ZMC_MARGIN, clip_bot - 42.0, zmc.width - 2.0 * ZMC_MARGIN, 34.0, 0.0, 0.0, zmc.accent, 1.0f);
	}

	gpu_text_draw_str(g_app.active_channel_title[0] ? g_app.active_channel_title : "chat",
		ZTD_FONT_SEMILIGHT, 24.0, ZMC_MARGIN + 34.0, 14.0, zmc.width - ZMC_MARGIN * 2.0 - 86.0, true, fg_rgb, 1.0f);

	if (typing[0]) {
		gpu_text_draw_str(typing, ZTD_FONT_REGULAR, 11.5, ZMC_MARGIN, comp_y0 + 3.0, zmc.width - 2.0 * ZMC_MARGIN, true, zmc.accent, 1.0f);
	}
	if (n_up > 0 || up_str[0]) {
		char ubuf[128];
		if (up_str[0]) snprintf(ubuf, sizeof(ubuf), "%s", up_str);
		else snprintf(ubuf, sizeof(ubuf), "%d attachment(s) ready", n_up);
		gpu_text_draw_str(ubuf, ZTD_FONT_SEMIBOLD, 11.5, ZMC_MARGIN, up_y + 7.0, zmc.width - 64.0, true, zmc.accent, 1.0f);
		gpu_text_draw_str("x", ZTD_FONT_SEMIBOLD, 13.0, zmc.width - ZMC_MARGIN - 16.0, up_y + 6.0, 0.0, false, fg_rgb, 1.0f);
	}
	if (mode[0]) {
		gpu_text_draw_str(mode, ZTD_FONT_SEMIBOLD, 12.0, ZMC_MARGIN, mode_y + 6.0, zmc.width - 64.0, true, fg_rgb, 1.0f);
		gpu_text_draw_str("x", ZTD_FONT_SEMIBOLD, 14.0, zmc.width - ZMC_MARGIN - 16.0, mode_y + 4.0, 0.0, false, fg_rgb, 1.0f);
	}

	gpu_text_draw_str_centred("+", ZTD_FONT_SEMILIGHT, 24.0, cl.plus_x + cl.plus_w * 0.5, cl.btn_y + 4.0, 0xFFFFFFu, 1.0f);
	if (rec_on) {
		char rbuf[80];
		if (cancel_zone) snprintf(rbuf, sizeof(rbuf), "Release to cancel");
		else snprintf(rbuf, sizeof(rbuf), "%d:%02d  < slide to cancel", (int)rec_sec / 60, (int)rec_sec % 60);
		gpu_text_draw_str(rbuf, ZTD_FONT_SEMIBOLD, 12.5, cl.box_x + 26.0, cl.btn_y + 12.0,
			cl.box_w + cl.emo_w - 28.0, true, 0xFFFFFFu, 1.0f);
	} else {
		if (g_composer[0]) {
			uint32_t c_rgb = (g_composer_focused || light) ? 0x000000u : 0xFFFFFFu;
			gpu_text_draw_str(g_composer, ZTD_FONT_REGULAR, 14.5, cl.box_x + 10.0, cl.btn_y + 11.0,
				cl.box_w - 20.0, true, c_rgb, 1.0f);
		} else {
			gpu_text_draw_str("message...", ZTD_FONT_REGULAR, 14.5, cl.box_x + 10.0, cl.btn_y + 11.0,
				cl.box_w - 20.0, false, 0x858585u, 1.0f);
		}
	}

	if (toast_txt[0]) {
		gpu_text_draw_str(toast_txt, ZTD_FONT_SEMIBOLD, 12.0, ZMC_MARGIN + 10.0, clip_bot - 33.0,
			zmc.width - 2.0 * ZMC_MARGIN - 20.0, true, 0xFFFFFFu, 1.0f);
	}
}

void ui_chat_render(void) {
	double ch = composer_overlay_h();
	double clip_top = ZTD_CHAT_HDR_H;
	double clip_bot = zmc.height - ch;
	bool light = (zmc.theme == ZMC_THEME_LIGHT);
	uint32_t bg_rgb = zmc_bg_color();
	uint32_t fg_rgb = zmc_fg_color();
	uint32_t other_bubble = light ? 0xE6E6E6u : 0x292929u;
	uint32_t other_meta = light ? 0x555555u : 0xA8A8A8u;
	uint32_t other_reply = 0x8F8F8Fu;
	uint32_t other_pill = light ? 0xE0E0E0u : 0x242424u;
	uint32_t card_bg = light ? 0xD0D0D0u : 0x1E1E1Eu;

	struct ztd_config cfg = config_snapshot();
	struct ztd_chat_snap *snap = async_snap_acquire_chat();
	if (snap && strcmp(snap->channel_id, g_app.active_channel_id) != 0) {
		async_snap_release_chat(snap);
		snap = NULL;
	}
	sync_layout_from_snap(snap, cfg.user_id);

	if (snap && snap->has_older && snap->count < ZTD_CHAT_WIN_MAX &&
	    snap->oldest_snowflake > 0 && g_scroll < 180.0 &&
	    g_last_older_req != snap->oldest_snowflake) {
		g_last_older_req = snap->oldest_snowflake;
		async_snap_request_older_messages(snap->channel_id, snap->oldest_snowflake);
	}

	uint64_t now_ms = platform_now_ms();
	g_frame_gen++;
	g_has_visible_anim = false;
	bool moving = (g_flinging || g_dragging);
	perf_mark_steady_scroll(moving);

	if (!snap || g_n_rows == 0) {
		char errmsg[160] = "";
		int cst = rest_get_channel_state(g_app.active_channel_id, errmsg, sizeof(errmsg));
		const char *label = "Loading messages...";
		if (cst == CH_STATE_FORBIDDEN) label = "Missing Access (HTTP 403)";
		else if (cst == CH_STATE_ERROR) label = errmsg[0] ? errmsg : "Failed to load messages";
		else if (cst == CH_STATE_EMPTY) label = "No messages in this channel.";
		double cy = clip_top + (clip_bot - clip_top) * 0.40;
		gpu_text_draw_str_centred(label, ZTD_FONT_SEMILIGHT, 17.0, zmc.width * 0.5, cy, 0xA6A6A6u, 1.0f);
	} else {
		double voice_pos = 0.0, voice_dur = 0.0;
		bool voice_active = g_playing_voice_id[0] && audio_msg_is_playing(g_playing_voice_id, &voice_pos, &voice_dur);
		if (!voice_active) g_playing_voice_id[0] = '\0';

		int n_vis = 0;
		int n_mquads = 0;
		int n_itexts = 0;
		int n_fb_avs = 0;
		int n_vbars = 0;
		int n_tovs = 0;

		for (int i = 0; i < g_n_rows && i < snap->count && n_vis < MAX_VIS_MSGS; i++) {
			double raw_y0 = clip_top + g_row_y[i] - g_scroll;
			double raw_h = g_row_h[i];
			if (raw_y0 + raw_h <= clip_top || raw_y0 >= clip_bot) continue;
			struct vis_entry *ve = &g_vis[n_vis++];
			ve->idx = i;
			ve->raw_y0 = raw_y0;
			ve->raw_h = raw_h;
			ve->pressed = (g_press_msg == i && g_press_val > 0.005);
			compute_msg_geom(&snap->msgs[i], cfg.user_id, &ve->g);
		}

		bool squish_on = (fabs(g_chat_squish) > 0.002);
		gpu_batch_scissor_push(0.0, clip_top, zmc.width, fmax(0.0, clip_bot - clip_top));
		if (squish_on) gpu_batch_push_squish(clip_top, clip_bot, g_chat_squish);

		for (int v = 0; v < n_vis; v++) {
			const struct vis_entry *ve = &g_vis[v];
			const struct ztd_msg_view *m = &snap->msgs[ve->idx];
			const struct msg_geom *g = &ve->g;
			double y0 = ve->raw_y0;
			bool pr = ve->pressed;

			push_tilt_if(pr, g->bx, y0, g->bw, g->bh);

			uint32_t b_rgb = g->mine ? zmc.accent : other_bubble;
			gpu_batch_sdf_rect(g->bx, y0, g->bw, g->bh, 0.0, 0.0, b_rgb, 1.0f);

			if (m->reply_preview[0]) {
				gpu_batch_sdf_rect(g->bx + BUBBLE_PAD_X - 5.0, y0 + g->reply_y + 2.0, 2.5, 13.0, 0.0, 0.0,
					g->mine ? 0xFFFFFFu : zmc.accent, g->mine ? 0.65f : 0.90f);
			}

			double ax = g->bx + BUBBLE_PAD_X;
			for (int a_i = 0; a_i < m->n_atts && a_i < ZTD_MSG_MAX_ATTS; a_i++) {
				const struct ztd_attachment *a = &m->atts[a_i];
				double ay = y0 + g->att_y[a_i];
				double aw = g->att_w[a_i];
				double ah = g->att_h[a_i];
				if (g->att_is_voice[a_i]) {
					gpu_batch_sdf_rect(ax, ay, aw, ah, 0.0, 0.0, 0x000000u, 0.25f);
					gpu_batch_sdf_circle(ax + 22.0, ay + ah * 0.5, 15.0, 0.0, 0xFFFFFFu, 1.0f);
					bool is_cur = voice_active && strcmp(m->id, g_playing_voice_id) == 0 && voice_dur > 0.01;
					double pct = is_cur ? fmax(0.0, fmin(1.0, voice_pos / voice_dur)) : 0.0;
					if (is_cur) {
						gpu_batch_sdf_rect(ax + 17.5, ay + ah * 0.5 - 5.5, 3.0, 11.0, 0.0, 0.0, zmc.accent, 1.0f);
						gpu_batch_sdf_rect(ax + 23.5, ay + ah * 0.5 - 5.5, 3.0, 11.0, 0.0, 0.0, zmc.accent, 1.0f);
					} else {
						gpu_batch_sdf_tri(ax + 18.5, ay + ah * 0.5 - 6.0, ax + 28.0, ay + ah * 0.5,
							ax + 18.5, ay + ah * 0.5 + 6.0, zmc.accent, 1.0f);
					}
					uint8_t wf[256];
					audio_msg_decode_waveform(a->waveform_b64, wf);
					double wx = ax + 46.0, ww = aw - 94.0;
					int bars = 36;
					double bar_step = ww / bars;
					for (int b = 0; b < bars && n_vbars < MAX_VOICE_BARS; b++) {
						int widx = (b * 256) / bars;
						double amp = fmax(0.12, (double)wf[widx] / 255.0);
						double bh = amp * 28.0;
						bool lit = is_cur && ((double)(b + 1) / bars <= pct);
						struct voice_bar_item *vb = &g_vbars[n_vbars++];
						vb->x = wx + b * bar_step;
						vb->y = ay + ah * 0.5 - bh * 0.5;
						vb->w = fmax(1.5, bar_step - 1.5);
						vb->h = bh;
						vb->rgb = lit ? zmc.accent : 0xFFFFFFu;
						vb->alpha = lit ? 1.0f : 0.45f;
						vb->pressed = pr;
						vb->p_bx = g->bx; vb->p_y = y0; vb->p_bw = g->bw; vb->p_bh = g->bh;
					}
					if (is_cur) {
						gpu_batch_rect(ax, ay + ah - 3.0, aw * pct, 3.0, zmc.accent, 1.0f);
					}
					char dbuf[16];
					int dsec = (int)a->duration_secs;
					snprintf(dbuf, sizeof(dbuf), "%d:%02d", dsec / 60, dsec % 60);
					push_tov(&n_tovs, dbuf, ZTD_FONT_SEMIBOLD, 11.0, ax + aw - 40.0, ay + ah * 0.5 - 7.0,
						38.0, false, 0xFFFFFFu, 1.0f, pr, g->bx, y0, g->bw, g->bh);
				} else if (g->att_is_media[a_i]) {
					gpu_tex_t tex = 0;
					float uv[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
					bool vid = g->att_is_vid[a_i];
					if (!vid && is_gif_url(a->url)) {
						struct ztd_anim anim;
						const char *gurl = a->proxy_url[0] ? a->proxy_url : a->url;
						if (media_anim_tex(gurl, (int)fmin(media_viewport_max_px(), 320), 20, &anim)) {
							if (anim.tex && media_anim_uv(&anim, now_ms, uv)) tex = anim.tex;
							if (anim.n_frames > 1) g_has_visible_anim = true;
						}
					} else {
						const char *img_url = vid ? (a->proxy_url[0] ? a->proxy_url : a->url) : a->url;
						int iw = 0, ih = 0;
						tex = media_image_tex(img_url, media_viewport_max_px(), &iw, &ih);
					}
					if (tex && n_mquads < MAX_MEDIA_QUADS) {
						struct media_quad_item *mq = &g_mquads[n_mquads++];
						mq->tex = tex;
						mq->u0 = uv[0]; mq->v0 = uv[1]; mq->u1 = uv[2]; mq->v1 = uv[3];
						mq->x = ax; mq->y = ay; mq->w = aw; mq->h = ah;
						mq->radius = 4.0;
						mq->pressed = pr;
						mq->p_bx = g->bx; mq->p_y = y0; mq->p_bw = g->bw; mq->p_bh = g->bh;
						mq->is_vid_overlay = vid;
					} else {
						gpu_batch_sdf_rect(ax, ay, aw, ah, 0.0, 0.0, 0x000000u, 0.30f);
						push_tov(&n_tovs, vid ? "▶ VIDEO" : "loading...", ZTD_FONT_SEMIBOLD, 13.0,
							ax + aw * 0.5, ay + ah * 0.5 - 8.0, aw, true, 0xFFFFFFu, 1.0f,
							pr, g->bx, y0, g->bw, g->bh);
					}
				} else {
					gpu_batch_sdf_rect(ax, ay, aw, ah, 0.0, 0.0, card_bg, 0.85f);
					char sz[32];
					format_bytes(a->size, sz, sizeof(sz));
					push_tov(&n_tovs, a->filename, ZTD_FONT_SEMIBOLD, 12.5, ax + 10.0, ay + 6.0,
						aw - 20.0, false, g->mine ? 0xFFFFFFu : fg_rgb, 1.0f, pr, g->bx, y0, g->bw, g->bh);
					push_tov(&n_tovs, sz, ZTD_FONT_REGULAR, 10.5, ax + 10.0, ay + 23.0,
						aw - 20.0, false, g->mine ? 0xEAEAEAu : other_meta, 0.85f, pr, g->bx, y0, g->bw, g->bh);
				}
			}

			for (int s_i = 0; s_i < g->n_stks && s_i < ZTD_MSG_MAX_STKS; s_i++) {
				const struct ztd_sticker *stk = &m->stks[s_i];
				double sx = g->bx + BUBBLE_PAD_X;
				double sy = y0 + g->stk_y[s_i];
				gpu_tex_t tex = 0;
				float uv[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
				if (stk->format_type == 1) {
					char surl[256];
					snprintf(surl, sizeof(surl), "https://media.discordapp.net/stickers/%.31s.png?size=160", stk->id);
					tex = media_image_tex(surl, ZTD_STICKER_PX, NULL, NULL);
				} else {
					struct ztd_anim anim;
					if (media_anim_sticker_tex(stk, ZTD_STICKER_PX, &anim)) {
						if (anim.tex && media_anim_uv(&anim, now_ms, uv)) tex = anim.tex;
						if (anim.n_frames > 1) g_has_visible_anim = true;
					}
				}
				if (tex && n_mquads < MAX_MEDIA_QUADS) {
					struct media_quad_item *mq = &g_mquads[n_mquads++];
					mq->tex = tex;
					mq->u0 = uv[0]; mq->v0 = uv[1]; mq->u1 = uv[2]; mq->v1 = uv[3];
					mq->x = sx; mq->y = sy; mq->w = ZTD_STICKER_PX; mq->h = ZTD_STICKER_PX;
					mq->radius = 0.0;
					mq->pressed = pr;
					mq->p_bx = g->bx; mq->p_y = y0; mq->p_bw = g->bw; mq->p_bh = g->bh;
					mq->is_vid_overlay = false;
				}
			}

			for (int r_i = 0; r_i < g->n_reacts; r_i++) {
				const struct react_hit *rh = &g->reacts[r_i];
				const struct ztd_reaction *r = &rh->r;
				double ry = y0 + rh->y;
				bool mine_r = (r->me || r->me_burst);
				uint32_t pill_bg = mine_r ? zmc.accent : other_pill;
				uint32_t pill_bdr = (r->count_burst > 0) ? 0xFFB82Eu : (mine_r ? 0xFFFFFFu : 0x595959u);
				double pill_bw = (mine_r || r->count_burst > 0) ? 1.5 : 1.0;
				gpu_batch_sdf_rect(rh->x, ry, rh->w, rh->h, 0.0, 0.0, pill_bg, 1.0f);
				gpu_batch_sdf_rect(rh->x, ry, rh->w, rh->h, 0.0, pill_bw, pill_bdr, 1.0f);
				if (r->id[0] && n_mquads < MAX_MEDIA_QUADS) {
					char eurl[256];
					snprintf(eurl, sizeof(eurl), "https://cdn.discordapp.com/emojis/%s.%s?size=64",
						r->id, r->animated ? "gif" : "webp");
					gpu_tex_t tex = 0;
					float uv[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
					if (r->animated) {
						struct ztd_anim anim;
						if (media_anim_tex(eurl, 48, 20, &anim)) {
							if (anim.tex && media_anim_uv(&anim, now_ms, uv)) tex = anim.tex;
							if (anim.n_frames > 1) g_has_visible_anim = true;
						}
					} else {
						tex = media_image_tex(eurl, 48, NULL, NULL);
					}
					if (tex) {
						struct media_quad_item *mq = &g_mquads[n_mquads++];
						mq->tex = tex;
						mq->u0 = uv[0]; mq->v0 = uv[1]; mq->u1 = uv[2]; mq->v1 = uv[3];
						mq->x = rh->x + 5.0; mq->y = ry + 4.0; mq->w = 16.0; mq->h = 16.0;
						mq->radius = 0.0;
						mq->pressed = pr;
						mq->p_bx = g->bx; mq->p_y = y0; mq->p_bw = g->bw; mq->p_bh = g->bh;
						mq->is_vid_overlay = false;
					}
				}
			}

			pop_tilt_if(pr);
		}

		for (int b = 0; b < n_vbars; b++) {
			const struct voice_bar_item *vb = &g_vbars[b];
			push_tilt_if(vb->pressed, vb->p_bx, vb->p_y, vb->p_bw, vb->p_bh);
			gpu_batch_rect(vb->x, vb->y, vb->w, vb->h, vb->rgb, vb->alpha);
			pop_tilt_if(vb->pressed);
		}

		gpu_tex_t av_tex[MAX_VIS_MSGS];
		float av_uv[MAX_VIS_MSGS][4];
		memset(av_tex, 0, sizeof(av_tex));
		for (int v = 0; v < n_vis; v++) {
			const struct vis_entry *ve = &g_vis[v];
			const struct ztd_msg_view *m = &snap->msgs[ve->idx];
			const struct msg_geom *g = &ve->g;
			if (g->mine) continue;
			av_tex[v] = media_avatar_tex("avatars", m->author_id, m->author_avatar, av_uv[v]);
			if (!av_tex[v] && n_fb_avs < MAX_FB_AVATARS) {
				struct fb_avatar_item *fb = &g_fb_avs[n_fb_avs++];
				fb->cx = ZMC_MARGIN + AV_CHAT_SZ * 0.5;
				fb->cy = ve->raw_y0 + 2.0 + AV_CHAT_SZ * 0.5;
				fb->r = AV_CHAT_SZ * 0.5;
				fb->bg_rgb = hash_av_color(m->author_name);
				pick_initial(m->author_name, fb->initial);
				fb->pressed = ve->pressed;
				fb->p_bx = g->bx; fb->p_y = ve->raw_y0; fb->p_bw = g->bw; fb->p_bh = g->bh;
				push_tilt_if(fb->pressed, fb->p_bx, fb->p_y, fb->p_bw, fb->p_bh);
				gpu_batch_sdf_circle(fb->cx, fb->cy, fb->r, 0.0, fb->bg_rgb, 1.0f);
				pop_tilt_if(fb->pressed);
			}
		}

		for (int v = 0; v < n_vis; v++) {
			const struct vis_entry *ve = &g_vis[v];
			const struct msg_geom *g = &ve->g;
			if (g->mine || !av_tex[v]) continue;
			push_tilt_if(ve->pressed, g->bx, ve->raw_y0, g->bw, g->bh);
			gpu_batch_avatar_quad(av_tex[v], av_uv[v][0], av_uv[v][1], av_uv[v][2], av_uv[v][3],
				ZMC_MARGIN, ve->raw_y0 + 2.0, AV_CHAT_SZ, false, 1.0f);
			pop_tilt_if(ve->pressed);
		}

		for (int v = 0; v < n_vis; v++) {
			const struct vis_entry *ve = &g_vis[v];
			const struct ztd_msg_view *m = &snap->msgs[ve->idx];
			const struct msg_geom *g = &ve->g;
			double y0 = ve->raw_y0;
			bool pr = ve->pressed;
			uint32_t meta_rgb = g->mine ? 0xFFFFFFu : other_meta;
			float meta_alpha = g->mine ? 0.86f : 1.0f;
			uint32_t reply_rgb = g->mine ? 0xFFFFFFu : other_reply;
			float reply_alpha = g->mine ? 0.74f : 1.0f;
			uint32_t body_rgb = g->mine ? 0xFFFFFFu : fg_rgb;

			push_tilt_if(pr, g->bx, y0, g->bw, g->bh);
			if (m->meta_run) {
				gpu_text_draw_run_pass(m->meta_run, g->bx + BUBBLE_PAD_X, y0 + g->meta_y, meta_rgb, meta_alpha, 0);
			} else {
				char meta[140];
				snprintf(meta, sizeof(meta), "%s  %s%s", m->author_name, m->hhmm, m->edited_at[0] ? " (edited)" : "");
				gpu_text_draw_str(meta, ZTD_FONT_SEMIBOLD, 11.5, g->bx + BUBBLE_PAD_X, y0 + g->meta_y,
					g->bw - BUBBLE_PAD_X * 2.0, true, meta_rgb, meta_alpha);
			}
			if (m->reply_preview[0]) {
				if (m->reply_run) {
					gpu_text_draw_run_pass(m->reply_run, g->bx + BUBBLE_PAD_X, y0 + g->reply_y, reply_rgb, reply_alpha, 0);
				} else {
					char rp[180];
					snprintf(rp, sizeof(rp), "↳ %s: %s", m->reply_author[0] ? m->reply_author : "reply", m->reply_preview);
					gpu_text_draw_str(rp, ZTD_FONT_REGULAR, 11.0, g->bx + BUBBLE_PAD_X, y0 + g->reply_y,
						g->bw - BUBBLE_PAD_X * 2.0, true, reply_rgb, reply_alpha);
				}
			}
			if (m->content[0]) {
				if (!m->has_custom_emoji && m->body_run) {
					gpu_text_draw_run_pass(m->body_run, g->bx + BUBBLE_PAD_X, y0 + g->content_y, body_rgb, 1.0f, 0);
				} else if (m->has_custom_emoji) {
					collect_custom_emoji_content(m, g->bx + BUBBLE_PAD_X, y0 + g->content_y, g->bw - BUBBLE_PAD_X * 2.0,
						body_rgb, pr, g->bx, y0, g->bw, g->bh, now_ms, &n_itexts, &n_mquads);
				} else {
					gpu_text_draw_str_wrapped(m->content, ZTD_FONT_REGULAR, 14.5, g->bx + BUBBLE_PAD_X,
						y0 + g->content_y, g->bw - BUBBLE_PAD_X * 2.0, body_rgb, 1.0f);
				}
			}
			for (int r_i = 0; r_i < g->n_reacts; r_i++) {
				const struct react_hit *rh = &g->reacts[r_i];
				char plbl[80];
				snprintf(plbl, sizeof(plbl), "%d", rh->r.count);
				if (rh->r.count_burst > 0) {
					char btmp[24];
					snprintf(btmp, sizeof(btmp), " ★%d", rh->r.count_burst);
					size_t cur = strlen(plbl);
					if (cur + 1 < sizeof(plbl)) strncat(plbl, btmp, sizeof(plbl) - cur - 1);
				}
				bool mine_r = (rh->r.me || rh->r.me_burst);
				gpu_text_draw_str(plbl, ZTD_FONT_SEMIBOLD, 11.5, rh->x + 24.0, y0 + rh->y + 4.0,
					fmax(10.0, rh->w - 28.0), false, mine_r ? 0xFFFFFFu : fg_rgb, 1.0f);
			}
			pop_tilt_if(pr);
		}

		for (int i = 0; i < n_itexts; i++) {
			const struct inline_text_item *it = &g_itexts[i];
			push_tilt_if(it->pressed, it->p_bx, it->p_y, it->p_bw, it->p_bh);
			gpu_text_draw_str(it->text, ZTD_FONT_REGULAR, 14.5, it->x, it->y, 0.0, false, it->rgb, 1.0f);
			pop_tilt_if(it->pressed);
		}

		for (int i = 0; i < n_tovs; i++) {
			const struct text_overlay_item *t = &g_tovs[i];
			push_tilt_if(t->pressed, t->p_bx, t->p_y, t->p_bw, t->p_bh);
			if (t->centred) {
				gpu_text_draw_str_centred(t->text, t->font_id, t->size_pt, t->x, t->y, t->rgb, t->alpha);
			} else {
				gpu_text_draw_str(t->text, t->font_id, t->size_pt, t->x, t->y, t->max_w, true, t->rgb, t->alpha);
			}
			pop_tilt_if(t->pressed);
		}

		for (int f = 0; f < n_fb_avs; f++) {
			const struct fb_avatar_item *fb = &g_fb_avs[f];
			push_tilt_if(fb->pressed, fb->p_bx, fb->p_y, fb->p_bw, fb->p_bh);
			gpu_text_draw_str_centred(fb->initial, ZTD_FONT_SEMIBOLD, 14.0, fb->cx, fb->cy - 8.5, 0xFFFFFFu, 1.0f);
			pop_tilt_if(fb->pressed);
		}

		for (int v = 0; v < n_vis; v++) {
			const struct vis_entry *ve = &g_vis[v];
			const struct ztd_msg_view *m = &snap->msgs[ve->idx];
			const struct msg_geom *g = &ve->g;
			double y0 = ve->raw_y0;
			bool pr = ve->pressed;

			push_tilt_if(pr, g->bx, y0, g->bw, g->bh);
			if (m->meta_run && m->meta_run->has_color) {
				gpu_text_draw_run_pass(m->meta_run, g->bx + BUBBLE_PAD_X, y0 + g->meta_y, 0xFFFFFFu, 1.0f, 1);
			}
			if (m->reply_preview[0] && m->reply_run && m->reply_run->has_color) {
				gpu_text_draw_run_pass(m->reply_run, g->bx + BUBBLE_PAD_X, y0 + g->reply_y, 0xFFFFFFu, 1.0f, 1);
			}
			if (!m->has_custom_emoji && m->body_run && m->body_run->has_color) {
				gpu_text_draw_run_pass(m->body_run, g->bx + BUBBLE_PAD_X, y0 + g->content_y, 0xFFFFFFu, 1.0f, 1);
			}
			for (int r_i = 0; r_i < g->n_reacts; r_i++) {
				const struct react_hit *rh = &g->reacts[r_i];
				if (!rh->r.id[0] && rh->r.name[0]) {
					gpu_text_draw_emoji(rh->r.name, rh->x + 12.0, y0 + rh->y + 12.0, 15.0, 1.0f);
				}
			}
			pop_tilt_if(pr);
		}

		for (int q = 0; q < n_mquads; q++) {
			const struct media_quad_item *mq = &g_mquads[q];
			push_tilt_if(mq->pressed, mq->p_bx, mq->p_y, mq->p_bw, mq->p_bh);
			if (mq->radius > 0.0) {
				gpu_batch_quad_rounded(mq->tex, mq->u0, mq->v0, mq->u1, mq->v1, mq->x, mq->y, mq->w, mq->h, mq->radius, 1.0f);
			} else {
				gpu_batch_quad(mq->tex, mq->u0, mq->v0, mq->u1, mq->v1, mq->x, mq->y, mq->w, mq->h, 1.0f);
			}
			if (mq->is_vid_overlay) {
				double cx = mq->x + mq->w * 0.5;
				double cy = mq->y + mq->h * 0.5;
				gpu_batch_sdf_circle(cx, cy, 22.0, 0.0, 0x000000u, 0.58f);
				gpu_batch_sdf_tri(cx - 5.5, cy - 8.5, cx + 9.0, cy, cx - 5.5, cy + 8.5, 0xFFFFFFu, 1.0f);
			}
			pop_tilt_if(mq->pressed);
		}

		if (squish_on) gpu_batch_pop_transform();
		gpu_batch_scissor_pop();
	}

	if (snap) async_snap_release_chat(snap);

	char typing[128] = "";
	async_snap_get_typing(g_app.active_channel_id, typing, sizeof(typing));
	char mode[128] = "";
	if (g_edit_id[0]) snprintf(mode, sizeof(mode), "Editing message");
	else if (g_reply_id[0]) snprintf(mode, sizeof(mode), "Replying to %s", g_reply_author);

	pthread_mutex_lock(&g_up_lock);
	int n_up = g_n_uploads;
	char up_str[96];
	snprintf(up_str, sizeof(up_str), "%s", g_upload_status);
	pthread_mutex_unlock(&g_up_lock);

	double rec_sec = 0.0;
	bool rec_on = audio_msg_rec_is_active(&rec_sec);

	pthread_mutex_lock(&g_toast_lock);
	char tcopy[160] = "";
	if (g_toast[0] && now_ms < g_toast_until_ms) snprintf(tcopy, sizeof(tcopy), "%s", g_toast);
	pthread_mutex_unlock(&g_toast_lock);

	render_header_and_composer(bg_rgb, fg_rgb, ch, typing, mode, up_str, n_up, rec_on, rec_sec, g_voice_cancel_zone, tcopy);
	render_context_menu(bg_rgb, fg_rgb);
}

static void finish_voice_and_send(void) {
	audio_msg_rec_stop_async(on_voice_encoded);
	g_voice_cancel_zone = false;
	ztd_frame_sync();
}

static void submit_composer(void) {
	if (!g_app.active_channel_id[0]) return;
	double rec_sec = 0.0;
	if (audio_msg_rec_is_active(&rec_sec)) {
		finish_voice_and_send();
		return;
	}

	pthread_mutex_lock(&g_up_lock);
	int n_up = g_n_uploads;
	bool busy = g_uploading;
	pthread_mutex_unlock(&g_up_lock);
	if (busy) return;

	if (n_up > 0) {
		struct upload_job *j = calloc(1, sizeof(*j));
		if (!j) return;
		snprintf(j->ch, sizeof(j->ch), "%s", g_app.active_channel_id);
		snprintf(j->reply, sizeof(j->reply), "%s", g_reply_id);
		snprintf(j->content, sizeof(j->content), "%s", g_composer);
		pthread_mutex_lock(&g_up_lock);
		j->n_atts = g_n_uploads;
		for (int i = 0; i < g_n_uploads; i++) j->atts[i] = g_uploads[i];
		g_uploading = true;
		snprintf(g_upload_status, sizeof(g_upload_status), "Uploading...");
		pthread_mutex_unlock(&g_up_lock);
		g_composer[0] = g_reply_id[0] = g_reply_author[0] = '\0';
		g_app.force_scroll_end = true;
		pthread_t th;
		if (pthread_create(&th, NULL, upload_thread, j) == 0) pthread_detach(th);
		else free(j);
		ztd_frame_sync();
		return;
	}

	if (!g_composer[0]) return;

	if (g_edit_id[0]) {
		rest_edit_async(g_app.active_channel_id, g_edit_id, g_composer);
		g_edit_id[0] = '\0';
	} else {
		rest_send_async(g_app.active_channel_id, g_composer, g_reply_id);
		g_reply_id[0] = g_reply_author[0] = '\0';
	}
	g_composer[0] = '\0';
	g_app.force_scroll_end = true;
	ztd_frame_sync();
}

static bool handle_chat_tap(double x, double y) {
	double chat_y = y - ZTD_CHAT_HDR_H + g_scroll;
	struct ztd_config cfg = config_snapshot();
	struct ztd_chat_snap *snap = async_snap_acquire_chat();
	if (snap && strcmp(snap->channel_id, g_app.active_channel_id) == 0) {
		for (int i = 0; i < g_n_rows && i < snap->count; i++) {
			double ry0 = g_row_y[i];
			if (chat_y < ry0 || chat_y > ry0 + g_row_h[i]) continue;
			struct msg_geom g;
			compute_msg_geom(&snap->msgs[i], cfg.user_id, &g);
			for (int v = 0; v < g.n_voices; v++) {
				double vy = ry0 + g.voices[v].y;
				if (x >= g.voices[v].x && x <= g.voices[v].x + g.voices[v].w &&
				    chat_y >= vy && chat_y <= vy + g.voices[v].h) {
					bool playing = audio_msg_toggle_play(g.voices[v].url, g.voices[v].msg_id);
					if (playing) snprintf(g_playing_voice_id, sizeof(g_playing_voice_id), "%s", g.voices[v].msg_id);
					else g_playing_voice_id[0] = '\0';
					async_snap_release_chat(snap);
					ztd_frame_sync();
					return true;
				}
			}
			for (int a = 0; a < g.n_atts; a++) {
				double ay = ry0 + g.atts[a].y;
				if (x >= g.atts[a].x && x <= g.atts[a].x + g.atts[a].w &&
				    chat_y >= ay && chat_y <= ay + g.atts[a].h) {
					struct att_hit ah = g.atts[a];
					async_snap_release_chat(snap);
					if (ah.is_video) ui_media_open_video(ah.att.url, ah.att.filename, ah.att.duration_secs);
					else if (ah.is_image) ui_media_open_image(ah.att.url, ah.att.filename);
					else media_save_to_downloads_async(ah.att.url, ah.att.filename, on_download_done);
					return true;
				}
			}
			for (int r = 0; r < g.n_reacts; r++) {
				double ry = ry0 + g.reacts[r].y;
				if (x >= g.reacts[r].x && x <= g.reacts[r].x + g.reacts[r].w &&
				    chat_y >= ry && chat_y <= ry + g.reacts[r].h) {
					struct react_hit rh = g.reacts[r];
					char mid[32];
					snprintf(mid, sizeof(mid), "%s", snap->msgs[i].id);
					async_snap_release_chat(snap);
					rest_reaction_async(g_app.active_channel_id, mid,
						rh.r.name, rh.r.id, rh.r.animated, false, !rh.r.me);
					zmc_haptic("tap");
					return true;
				}
			}
			break;
		}
	}
	if (snap) async_snap_release_chat(snap);
	if (g_composer_focused) {
		g_composer_focused = false;
		ztd_set_keyboard(false, 0);
		ztd_frame_sync();
		return true;
	}
	return false;
}

static void handle_menu_pick(int arg) {
	bool mine = g_menu_mine;
	char mid[32], author[96], content[ZTD_MAX_MSG_TEXT];
	snprintf(mid, sizeof(mid), "%s", g_menu_msg_id);
	snprintf(author, sizeof(author), "%s", g_menu_author);
	snprintf(content, sizeof(content), "%s", g_menu_content);
	g_menu_open = false;

	if (arg == 0) {
		snprintf(g_reply_id, sizeof(g_reply_id), "%s", mid);
		snprintf(g_reply_author, sizeof(g_reply_author), "%s", author);
		g_edit_id[0] = '\0';
		g_composer_focused = true;
		ztd_set_keyboard(true, zmc.height);
	} else if (arg == 1) {
		ui_boards_open_emoji_react(g_app.active_channel_id, mid);
	} else if (mine && arg == 2) {
		snprintf(g_edit_id, sizeof(g_edit_id), "%s", mid);
		snprintf(g_composer, sizeof(g_composer), "%s", content);
		g_reply_id[0] = g_reply_author[0] = '\0';
		g_composer_focused = true;
		ztd_set_keyboard(true, zmc.height);
	} else if (mine && arg == 3) {
		rest_delete_async(g_app.active_channel_id, mid);
	} else if ((mine && arg == 4) || (!mine && arg == 2)) {
		platform_copy_text(content);
		ui_chat_set_toast("Copied");
	}
	ztd_frame_sync();
}

bool ui_chat_touch(int phase, int id, double x, double y, uint32_t time) {
	if (g_menu_open) {
		if (phase == 2) {
			int count = g_menu_mine ? 5 : 3;
			double ph = count * MENU_ITEM_H;
			if (y >= g_menu_y && y < g_menu_y + ph) {
				int idx = (int)((y - g_menu_y) / MENU_ITEM_H);
				if (idx >= 0 && idx < count) {
					zmc_haptic("tap");
					handle_menu_pick(idx);
					return true;
				}
			}
			g_menu_open = false;
			ztd_frame_sync();
		} else if (phase == 3) {
			g_menu_open = false;
			ztd_frame_sync();
		}
		return true;
	}

	if (g_voice_touch_active && id == g_voice_touch_id) {
		if (phase == 1) {
			bool cz = (g_voice_down_x - x) > 64.0;
			if (cz != g_voice_cancel_zone) {
				g_voice_cancel_zone = cz;
				ztd_frame_sync();
			}
			return true;
		}
		g_voice_touch_active = false;
		uint64_t held_ms = (platform_now_us() - g_voice_down_us) / 1000ULL;
		if (phase == 3 || g_voice_cancel_zone) {
			audio_msg_rec_cancel();
			g_voice_cancel_zone = false;
			ui_chat_set_toast("Recording cancelled");
			ztd_frame_sync();
		} else if (held_ms >= 280) {
			finish_voice_and_send();
		}
		return true;
	}

	if (phase == 0) {
		if (y <= ZTD_CHAT_HDR_H) {
			if (x <= 58.0) { zmc_haptic("tap"); ui_chat_back(); return true; }
			if (x >= zmc.width - 60.0) { zmc_haptic("tap"); ztd_nav_go(GPU_PAGE_MEMBERS, 1); return true; }
			return true;
		}

		double ch = composer_overlay_h();
		double y0 = zmc.height - ch;
		if (y >= y0) {
			double row_top = zmc.height - ZTD_COMPOSER_H;
			if (y < row_top) {
				if (x >= zmc.width - 52.0) {
					pthread_mutex_lock(&g_up_lock);
					if (!g_uploading && g_n_uploads > 0) g_n_uploads = 0;
					pthread_mutex_unlock(&g_up_lock);
					g_reply_id[0] = g_reply_author[0] = g_edit_id[0] = '\0';
					ztd_frame_sync();
				}
				return true;
			}
			struct comp_layout cl = comp_rects(row_top);
			if (x >= cl.plus_x - 4.0 && x <= cl.plus_x + cl.plus_w + 3.0) {
				zmc_haptic("tap");
				ui_file_picker_open();
				return true;
			}
			if (x >= cl.send_x - 3.0 && x <= cl.send_x + cl.send_w + 6.0) {
				double rec_sec = 0.0;
				pthread_mutex_lock(&g_up_lock);
				int n_up = g_n_uploads;
				pthread_mutex_unlock(&g_up_lock);
				if (audio_msg_rec_is_active(&rec_sec) || g_composer[0] || n_up > 0) {
					zmc_haptic("tap");
					submit_composer();
					return true;
				}
				zmc_haptic("tap");
				g_voice_cancel_zone = false;
				if (audio_msg_rec_start()) {
					g_voice_touch_active = true;
					g_voice_touch_id = id;
					g_voice_down_x = x;
					g_voice_down_us = platform_now_us();
				} else {
					ui_chat_set_toast("Mic unavailable");
				}
				ztd_frame_sync();
				return true;
			}
			double rec_sec = 0.0;
			if (audio_msg_rec_is_active(&rec_sec)) {
				audio_msg_rec_cancel();
				g_voice_cancel_zone = false;
				ztd_frame_sync();
				return true;
			}
			if (x >= cl.emo_x - 3.0 && x <= cl.emo_x + cl.emo_w + 3.0) {
				zmc_haptic("tap");
				ui_boards_open_emoji_composer();
				return true;
			}
			zmc_haptic("tap");
			g_composer_focused = true;
			ztd_set_keyboard(true, zmc.height);
			ztd_frame_sync();
			return true;
		}

		uint64_t now_us = platform_now_us();
		g_flinging = false;
		g_dragging = true;
		g_drag_id = id;
		g_down_x = x; g_down_y = y; g_last_y = y;
		g_down_scroll = g_scroll;
		g_last_t = time;
		g_last_move_us = now_us;
		g_down_us = now_us;
		g_vel_y = 0.0;
		g_chat_squish = 0.0;
		g_chat_squish_vel = 0.0;
		g_moved = false;
		g_hold_fired = false;

		double chat_y = y - ZTD_CHAT_HDR_H + g_scroll;
		struct ztd_config cfg = config_snapshot();
		struct ztd_chat_snap *snap = async_snap_acquire_chat();
		for (int i = 0; i < g_n_rows; i++) {
			if (chat_y >= g_row_y[i] && chat_y <= g_row_y[i] + g_row_h[i]) {
				double bx = ZMC_MARGIN;
				double bw = zmc.width - 2.0 * ZMC_MARGIN;
				if (snap && strcmp(snap->channel_id, g_app.active_channel_id) == 0 && i < snap->count) {
					struct msg_geom g;
					compute_msg_geom(&snap->msgs[i], cfg.user_id, &g);
					bx = g.bx;
					bw = g.bw;
				}
				g_press_msg = i;
				g_press_fx = fmax(0.0, fmin(1.0, (x - bx) / fmax(1.0, bw)));
				g_press_fy = fmax(0.0, fmin(1.0, (chat_y - g_row_y[i]) / fmax(1.0, g_row_h[i])));
				g_press_from = g_press_val;
				g_press_to = 1.0;
				g_press_start_us = now_us;
				break;
			}
		}
		if (snap) async_snap_release_chat(snap);
		ztd_frame_sync();
		return true;
	}

	if (!g_dragging || id != g_drag_id) return false;
	if (phase == 1) {
		uint64_t now_us = platform_now_us();
		double dy = y - g_last_y;
		double dt_ms = (time > g_last_t) ? (double)(time - g_last_t) : ((double)(now_us - g_last_move_us) / 1000.0);
		if (dt_ms < 4.0) dt_ms = 4.0;
		if (dt_ms > 80.0) dt_ms = 80.0;
		if (fabs(y - g_down_y) > 8.0 || fabs(x - g_down_x) > 8.0) {
			g_moved = true;
			if (g_press_msg >= 0) {
				g_press_from = g_press_val;
				g_press_to = 0.0;
				g_press_start_us = now_us;
			}
		}
		if (g_moved) {
			g_scroll = g_down_scroll - (y - g_down_y);
			double ms = max_chat_scroll();
			if (g_scroll < 0.0) { g_chat_squish = fmin(1.0, -g_scroll / 180.0); g_scroll = 0.0; }
			else if (g_scroll > ms) { g_chat_squish = fmax(-1.0, -(g_scroll - ms) / 180.0); g_scroll = ms; }
			else { g_chat_squish = 0.0; }
			double iv = -(dy / dt_ms) * 1000.0;
			g_vel_y = g_vel_y * 0.4 + iv * 0.6;
			ztd_frame_sync();
		}
		g_last_y = y;
		g_last_t = time;
		g_last_move_us = now_us;
		return true;
	}
	uint64_t now_us = platform_now_us();
	g_dragging = false;
	if (g_press_msg >= 0) {
		g_press_from = g_press_val;
		g_press_to = 0.0;
		g_press_start_us = now_us;
	}
	if (fabs(g_chat_squish) > 0.002) {
		g_chat_squish_us = now_us;
		g_chat_squish_vel = 0.0;
	}
	if (phase == 2 && !g_moved && !g_hold_fired) {
		handle_chat_tap(g_down_x, g_down_y);
	} else if (phase == 2 && g_moved && fabs(g_vel_y) > 40.0) {
		g_flinging = true;
		g_fling_us = now_us;
	}
	ztd_frame_sync();
	return true;
}

bool ui_chat_is_typing(void) {
	return g_composer_focused;
}

void ui_chat_text(const char *typed) {
	if (!g_composer_focused || !typed) return;
	size_t len = strlen(g_composer);
	if (strcmp(typed, "\b") == 0) {
		while (len > 0 && (g_composer[len - 1] & 0xC0) == 0x80) len--;
		if (len > 0) g_composer[len - 1] = '\0';
		ztd_frame_sync();
	} else if (strcmp(typed, "\n") == 0 || strcmp(typed, "\r") == 0) {
		submit_composer();
	} else if ((unsigned char)typed[0] >= 32 && len + strlen(typed) + 1 < sizeof(g_composer)) {
		strcat(g_composer, typed);
		ztd_frame_sync();
	}
}

bool ui_chat_back(void) {
	if (g_menu_open) {
		g_menu_open = false;
		ztd_frame_sync();
		return true;
	}
	if (g_composer_focused) {
		g_composer_focused = false;
		ztd_set_keyboard(false, 0);
		ztd_frame_sync();
		return true;
	}
	g_flinging = false;
	g_dragging = false;
	audio_msg_stop_play();
	audio_msg_rec_cancel();
	g_playing_voice_id[0] = '\0';
	g_app.active_channel_id[0] = '\0';
	ztd_frame_sync();
	ztd_nav_go(GPU_PAGE_PIVOT, -1);
	return true;
}

void ui_chat_resized(void) {
	g_layout_w = 0;
	if (g_app.active_channel_id[0]) {
		async_snap_set_active_channel(g_app.active_channel_id, zmc.width, zmc.scale > 0 ? zmc.scale : 1);
	}
	ztd_frame_sync();
}
