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

#define MAX_CHAT_MSGS 80
#define MAX_CHAT_ANIMS 96
#define MAX_CHAT_ATTS 128
#define MAX_CHAT_REACTS 256
#define MAX_CHAT_VOICES 64

struct anim_slot {
	bool is_sticker;
	struct ztd_sticker stk;
	char url[256];
	int target_px;
	double x, y, w, h;
};

struct att_hit {
	struct ztd_attachment att;
	bool is_video;
	bool is_image;
	bool is_voice;
};

struct react_hit {
	int msg_idx;
	struct ztd_reaction r;
};

struct voice_hit {
	char msg_id[32];
	char url[512];
};

static struct ztd_message g_msgs[MAX_CHAT_MSGS];
static int g_n_msgs = 0;

static struct anim_slot g_anim_slots[MAX_CHAT_ANIMS];
static int g_n_anim_slots = 0;
static struct att_hit g_att_hits[MAX_CHAT_ATTS];
static int g_n_att_hits = 0;
static struct react_hit g_react_hits[MAX_CHAT_REACTS];
static int g_n_react_hits = 0;
static struct voice_hit g_voice_hits[MAX_CHAT_VOICES];
static int g_n_voice_hits = 0;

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

static bool g_menu_open = false;
static int g_menu_idx = -1;
static double g_menu_y = 200;

static bool g_frame_loop = false;
static char g_toast[96];
static uint64_t g_toast_until = 0;

static cairo_surface_t *g_hdr_surf = NULL;
static unsigned g_hdr_rev = 1;
static int g_hdr_w = 0, g_hdr_scale = 0, g_hdr_theme = -1;
static uint32_t g_hdr_accent = 0;
static char g_hdr_title[128];

static cairo_surface_t *g_comp_surf = NULL;
static unsigned g_comp_rev = 1;
static int g_comp_w = 0, g_comp_h = 0, g_comp_scale = 0, g_comp_theme = -1;
static uint32_t g_comp_accent = 0;
static char g_comp_sig[ZTD_MAX_COMPOSER + 256];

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

static void show_toast(const char *msg) {
	snprintf(g_toast, sizeof(g_toast), "%s", msg ? msg : "");
	g_toast_until = platform_now_ms() + 2200;
	zmc_redraw();
}

static double composer_overlay_h(void) {
	double h = ZTD_COMPOSER_H;
	if (g_reply_id[0] || g_edit_id[0]) h += 28;
	pthread_mutex_lock(&g_up_lock);
	int nu = g_n_uploads;
	bool up = g_uploading;
	pthread_mutex_unlock(&g_up_lock);
	if (nu > 0 || up) h += 30;
	char typ[128];
	if (store_get_typing(g_app.active_channel_id, typ, sizeof(typ))) h += 20;
	return h;
}

static void chat_frame_step(void) {
	if (zmc.page != PAGE_CHAT || zmc_board_up()) {
		g_frame_loop = false;
		zmc_on_frame(NULL);
		return;
	}
	zmc_present();
}

static void ensure_frame_loop(bool want) {
	if (want && !g_frame_loop && !zmc_board_up()) {
		g_frame_loop = true;
		zmc_on_frame(chat_frame_step);
	} else if (!want && g_frame_loop) {
		g_frame_loop = false;
		zmc_on_frame(NULL);
	}
}

void ui_chat_open(const char *channel_id, const char *title, bool is_dm) {
	snprintf(g_app.active_channel_id, sizeof(g_app.active_channel_id), "%s", channel_id ? channel_id : "");
	snprintf(g_app.active_channel_title, sizeof(g_app.active_channel_title), "%s", title ? title : "chat");
	g_app.active_channel_is_dm = is_dm;
	g_reply_id[0] = g_reply_author[0] = g_edit_id[0] = '\0';
	g_menu_open = false;
	g_composer_focused = false;
	g_app.force_scroll_end = true;
	store_channel_clear_unread(g_app.active_channel_id);
	rest_fetch_messages_async(g_app.active_channel_id);
	ui_chat_invalidate_overlay();
	zmc_go(PAGE_CHAT, 1);
}

void ui_chat_on_arrived(void) {
	ui_chat_invalidate_overlay();
}

void ui_chat_leave(void) {
	ensure_frame_loop(false);
}

void ui_chat_insert_text(const char *s) {
	if (!s || !s[0]) return;
	size_t len = strlen(g_composer);
	size_t add = strlen(s);
	if (len + add + 1 < sizeof(g_composer)) {
		memcpy(g_composer + len, s, add + 1);
		ui_chat_invalidate_overlay();
		zmc_present();
	}
}

void ui_chat_add_attachment(const char *local_path) {
	if (!local_path || !local_path[0]) return;
	struct stat st;
	if (stat(local_path, &st) != 0 || !S_ISREG(st.st_mode)) return;
	if (st.st_size > store_upload_limit_bytes()) {
		show_toast("File exceeds upload limit");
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
	ui_chat_invalidate_overlay();
	zmc_redraw();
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
	bool ok = rest_upload_attachments_and_send(j->ch, j->content, j->reply, j->flags, j->atts, j->n_atts, ui_chat_upload_progress);
	pthread_mutex_lock(&g_up_lock);
	g_uploading = false;
	g_upload_status[0] = '\0';
	if (ok) g_n_uploads = 0;
	pthread_mutex_unlock(&g_up_lock);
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
	ui_chat_invalidate_overlay();
	zmc_redraw();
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
	memcpy(name_out, q, nl); name_out[nl] = '\0';
	memcpy(id_out, c2 + 1, il); id_out[il] = '\0';
	*anim_out = anim;
	*consumed = (size_t)(gt - p + 1);
	return true;
}

static double render_rich_text(cairo_t *cr, const char *s, double x0, double y0, double max_w, bool dry_run, bool mine) {
	double x = x0, y = y0, line_h = 21.0, em_sz = 20.0;
	const char *p = s ? s : "";
	while (*p) {
		if (*p == '\n') {
			x = x0; y += line_h; p++;
			continue;
		}
		bool anim = false;
		char ename[64], eid[32];
		size_t used = 0;
		if (parse_custom_emoji(p, &anim, ename, sizeof(ename), eid, sizeof(eid), &used)) {
			if (x > x0 && x + em_sz + 2 > x0 + max_w) { x = x0; y += line_h; }
			if (!dry_run) {
				char url[256];
				snprintf(url, sizeof(url), "https://cdn.discordapp.com/emojis/%s.%s?size=64", eid, anim ? "gif" : "webp");
				if (anim) {
					if (g_n_anim_slots < MAX_CHAT_ANIMS) {
						struct anim_slot *sl = &g_anim_slots[g_n_anim_slots++];
						memset(sl, 0, sizeof(*sl));
						snprintf(sl->url, sizeof(sl->url), "%s", url);
						sl->target_px = 64;
						sl->x = x; sl->y = y; sl->w = em_sz; sl->h = em_sz;
					}
				} else {
					unsigned rev = 0;
					cairo_surface_t *es = media_image_get(url, 64, &rev);
					if (es) zmc_picture(cr, es, x, y, em_sz);
				}
			}
			x += em_sz + 2;
			p += used;
			continue;
		}
		const char *next = p;
		while (*next && *next != '\n' && *next != '<') {
			if (*next == ' ') { next++; break; }
			next++;
		}
		if (next == p && *next == '<') next++;
		size_t tlen = (size_t)(next - p);
		if (tlen >= 256) tlen = 255;
		char tok[256];
		memcpy(tok, p, tlen); tok[tlen] = '\0';
		double tw = zmc_text_width(tok, FONT_REGULAR, 14.5);
		if (x > x0 && x + tw > x0 + max_w) { x = x0; y += line_h; }
		if (!dry_run) {
			if (mine) cairo_set_source_rgb(cr, 1, 1, 1);
			else zmc_fg(cr);
			zmc_text(cr, tok, FONT_REGULAR, 14.5, x, y, 0);
		}
		x += tw;
		p += tlen;
	}
	return (y - y0) + line_h;
}

static void draw_chat_bubble(cairo_t *cr, int idx, double *y_io, const char *my_id) {
	const struct ztd_message *m = &g_msgs[idx];
	bool mine = (my_id[0] && strcmp(my_id, m->author_id) == 0);
	bool is_voice = (m->flags & ZTD_MSG_FLAG_VOICE) != 0;
	double max_w = fmin(zmc.width - 2 * ZMC_MARGIN - 24, zmc.width * 0.80);
	double pad_x = 12, pad_y = 8;

	struct ztd_attachment atts[4];
	int n_atts = msg_parse_attachments(m->attachments_json, atts, 4);
	struct ztd_sticker stks[4];
	int n_stks = msg_parse_stickers(m->stickers_json, stks, 4);
	struct ztd_reaction reacts[12];
	int n_reacts = msg_parse_reactions(m->reactions_json, reacts, 12);

	char hhmm[16];
	format_msg_hhmm(m->timestamp, m->id, hhmm, sizeof(hhmm));
	char meta[140];
	snprintf(meta, sizeof(meta), "%s  %s%s", m->author_name, hhmm, m->edited_at[0] ? " (edited)" : "");

	double text_w = max_w - pad_x * 2;
	double meta_w = zmc_text_width(meta, FONT_SEMIBOLD, 11.5);
	double bubble_w = fmin(max_w, meta_w + pad_x * 2 + 12);
	if (m->content[0]) {
		double cw = zmc_text_width(m->content, FONT_REGULAR, 14.5) + pad_x * 2 + 8;
		if (cw > bubble_w) bubble_w = fmin(max_w, cw);
	}
	if (n_atts > 0 || n_stks > 0) bubble_w = max_w;
	if (bubble_w < 120) bubble_w = 120;

	double content_h = 0;
	if (m->content[0]) content_h = render_rich_text(cr, m->content, 0, 0, text_w, true, mine);
	double reply_h = m->reply_preview[0] ? 20 : 0;

	double att_h = 0;
	for (int i = 0; i < n_atts; i++) {
		if (is_voice) att_h += 54;
		else if (is_image_att(&atts[i]) || is_video_att(&atts[i])) {
			double aw = bubble_w - pad_x * 2;
			double ah = 180;
			if (atts[i].width > 0 && atts[i].height > 0) {
				ah = fmin(280, fmax(90, aw * ((double)atts[i].height / (double)atts[i].width)));
			}
			att_h += ah + 8;
		} else att_h += 50;
	}
	double stk_h = (n_stks > 0) ? (n_stks * (ZTD_STICKER_PX + 8)) : 0;

	double bubble_h = pad_y + 18 + reply_h + content_h + att_h + stk_h + pad_y;
	double bx = mine ? (zmc.width - ZMC_MARGIN - bubble_w) : ZMC_MARGIN;
	double by = *y_io;

	if (mine) zmc_set_rgb(cr, zmc.accent);
	else if (zmc.theme == ZMC_THEME_LIGHT) cairo_set_source_rgb(cr, 0.90, 0.90, 0.90);
	else cairo_set_source_rgb(cr, 0.16, 0.16, 0.16);
	cairo_rectangle(cr, bx, by, bubble_w, bubble_h);
	cairo_fill(cr);

	double ty = by + pad_y;
	if (mine) cairo_set_source_rgba(cr, 1, 1, 1, 0.84);
	else if (zmc.theme == ZMC_THEME_LIGHT) cairo_set_source_rgba(cr, 0, 0, 0, 0.58);
	else cairo_set_source_rgba(cr, 1, 1, 1, 0.62);
	zmc_text_line(cr, meta, FONT_SEMIBOLD, 11.5, bx + pad_x, ty, bubble_w - pad_x * 2);
	ty += 18;

	if (m->reply_preview[0]) {
		char rp[180];
		snprintf(rp, sizeof(rp), "↳ %s: %s", m->reply_author[0] ? m->reply_author : "reply", m->reply_preview);
		if (mine) cairo_set_source_rgba(cr, 1, 1, 1, 0.72);
		else cairo_set_source_rgba(cr, 0.55, 0.55, 0.55, 1.0);
		zmc_text_line(cr, rp, FONT_REGULAR, 11, bx + pad_x, ty, bubble_w - pad_x * 2);
		ty += 20;
	}

	if (m->content[0]) {
		render_rich_text(cr, m->content, bx + pad_x, ty, bubble_w - pad_x * 2, false, mine);
		ty += content_h;
	}

	for (int i = 0; i < n_atts; i++) {
		const struct ztd_attachment *a = &atts[i];
		double ax = bx + pad_x, aw = bubble_w - pad_x * 2;
		if (is_voice) {
			double vh = 46;
			cairo_set_source_rgba(cr, 0, 0, 0, 0.25);
			cairo_rectangle(cr, ax, ty, aw, vh);
			cairo_fill(cr);
			double pos = 0, dur = a->duration_secs;
			bool playing = audio_msg_is_playing(m->id, &pos, &dur);
			cairo_set_source_rgb(cr, 1, 1, 1);
			cairo_arc(cr, ax + 22, ty + vh * 0.5, 15, 0, 2 * M_PI);
			cairo_fill(cr);
			zmc_set_rgb(cr, zmc.accent);
			zmc_text_centred(cr, playing ? "❚❚" : "▶", FONT_SEMIBOLD, 10, ax + 22, ty + vh * 0.5 - 7);

			uint8_t wf[256];
			audio_msg_decode_waveform(a->waveform_b64, wf);
			double wx = ax + 46, ww = aw - 94;
			int bars = 36;
			double bw = ww / bars;
			double prog = (playing && dur > 0.01) ? (pos / dur) : 0.0;
			for (int b = 0; b < bars; b++) {
				int widx = (b * 256) / bars;
				double amp = fmax(0.12, (double)wf[widx] / 255.0);
				double bh = amp * 28.0;
				double bx0 = wx + b * bw;
				if ((double)b / bars < prog) cairo_set_source_rgb(cr, 1, 1, 1);
				else cairo_set_source_rgba(cr, 1, 1, 1, 0.40);
				cairo_rectangle(cr, bx0, ty + vh * 0.5 - bh * 0.5, fmax(1.5, bw - 1.5), bh);
				cairo_fill(cr);
			}
			char dbuf[16];
			int dsec = (int)(playing ? pos : a->duration_secs);
			snprintf(dbuf, sizeof(dbuf), "%d:%02d", dsec / 60, dsec % 60);
			cairo_set_source_rgb(cr, 1, 1, 1);
			zmc_text(cr, dbuf, FONT_SEMIBOLD, 11, ax + aw - 40, ty + vh * 0.5 - 7, 0);

			if (g_n_voice_hits < MAX_CHAT_VOICES) {
				int vi = g_n_voice_hits++;
				snprintf(g_voice_hits[vi].msg_id, sizeof(g_voice_hits[vi].msg_id), "%s", m->id);
				snprintf(g_voice_hits[vi].url, sizeof(g_voice_hits[vi].url), "%s", a->url);
				zmc_add_hit(ax, ty, aw, vh, ACT_VOICE_TOGGLE, vi);
			}
			ty += 54;
		} else if (is_image_att(a) || is_video_att(a)) {
			double ah = 180;
			if (a->width > 0 && a->height > 0) {
				ah = fmin(280, fmax(90, aw * ((double)a->height / (double)a->width)));
			}
			bool vid = is_video_att(a);
			if (!vid && is_gif_url(a->url) && g_n_anim_slots < MAX_CHAT_ANIMS) {
				struct anim_slot *sl = &g_anim_slots[g_n_anim_slots++];
				memset(sl, 0, sizeof(*sl));
				snprintf(sl->url, sizeof(sl->url), "%s", a->proxy_url[0] ? a->proxy_url : a->url);
				sl->target_px = (int)fmin(media_viewport_max_px(), 320);
				sl->x = ax; sl->y = ty; sl->w = aw; sl->h = ah;
			} else {
				const char *img_url = vid ? (a->proxy_url[0] ? a->proxy_url : a->url) : a->url;
				unsigned rev = 0;
				cairo_surface_t *s = (!vid) ? media_image_get(img_url, media_viewport_max_px(), &rev) : NULL;
				if (s) {
					double sw = cairo_image_surface_get_width(s), sh = cairo_image_surface_get_height(s);
					double fit = fmin(aw / sw, ah / sh);
					double dw = sw * fit, dh = sh * fit;
					double dx = ax + (aw - dw) * 0.5, dy = ty + (ah - dh) * 0.5;
					cairo_save(cr);
					cairo_translate(cr, dx, dy);
					cairo_scale(cr, dw / sw, dh / sh);
					cairo_set_source_surface(cr, s, 0, 0);
					cairo_paint(cr);
					cairo_restore(cr);
				} else {
					cairo_set_source_rgba(cr, 0, 0, 0, 0.30);
					cairo_rectangle(cr, ax, ty, aw, ah);
					cairo_fill(cr);
					cairo_set_source_rgb(cr, 1, 1, 1);
					zmc_text_centred(cr, vid ? "▶ VIDEO" : "loading...", FONT_SEMIBOLD, 13, ax + aw * 0.5, ty + ah * 0.5 - 8);
				}
			}
			if (vid) {
				cairo_set_source_rgba(cr, 0, 0, 0, 0.55);
				cairo_arc(cr, ax + aw * 0.5, ty + ah * 0.5, 22, 0, 2 * M_PI);
				cairo_fill(cr);
				cairo_set_source_rgb(cr, 1, 1, 1);
				zmc_text_centred(cr, "▶", FONT_SEMIBOLD, 16, ax + aw * 0.5 + 2, ty + ah * 0.5 - 10);
			}
			if (g_n_att_hits < MAX_CHAT_ATTS) {
				int ai = g_n_att_hits++;
				g_att_hits[ai].att = *a;
				g_att_hits[ai].is_video = vid;
				g_att_hits[ai].is_image = !vid;
				g_att_hits[ai].is_voice = false;
				zmc_add_hit(ax, ty, aw, ah, ACT_ATT_OPEN, ai);
			}
			ty += ah + 8;
		} else {
			cairo_set_source_rgba(cr, 0, 0, 0, 0.25);
			cairo_rectangle(cr, ax, ty, aw, 42);
			cairo_fill(cr);
			cairo_set_source_rgb(cr, 1, 1, 1);
			zmc_text_line(cr, a->filename, FONT_SEMIBOLD, 12.5, ax + 10, ty + 6, aw - 20);
			char sz[32];
			format_bytes(a->size, sz, sizeof(sz));
			cairo_set_source_rgba(cr, 1, 1, 1, 0.7);
			zmc_text(cr, sz, FONT_REGULAR, 10.5, ax + 10, ty + 23, 0);
			if (g_n_att_hits < MAX_CHAT_ATTS) {
				int ai = g_n_att_hits++;
				g_att_hits[ai].att = *a;
				g_att_hits[ai].is_video = g_att_hits[ai].is_image = g_att_hits[ai].is_voice = false;
				zmc_add_hit(ax, ty, aw, 42, ACT_ATT_OPEN, ai);
			}
			ty += 50;
		}
	}

	for (int i = 0; i < n_stks; i++) {
		double sx = bx + pad_x;
		if (stks[i].format_type == 1) {
			char surl[256];
			snprintf(surl, sizeof(surl), "https://media.discordapp.net/stickers/%.31s.png?size=160", stks[i].id);
			unsigned rev = 0;
			cairo_surface_t *ss = media_image_get(surl, ZTD_STICKER_PX, &rev);
			if (ss) zmc_picture(cr, ss, sx, ty, ZTD_STICKER_PX);
		} else if (g_n_anim_slots < MAX_CHAT_ANIMS) {
			struct anim_slot *sl = &g_anim_slots[g_n_anim_slots++];
			memset(sl, 0, sizeof(*sl));
			sl->is_sticker = true;
			sl->stk = stks[i];
			sl->target_px = ZTD_STICKER_PX;
			sl->x = sx; sl->y = ty; sl->w = ZTD_STICKER_PX; sl->h = ZTD_STICKER_PX;
		}
		ty += ZTD_STICKER_PX + 8;
	}

	zmc_add_hit(bx, by, bubble_w, bubble_h, ACT_MSG_ROW, idx);
	double next_y = by + bubble_h + 4;

	if (n_reacts > 0) {
		double rx = bx, ry = next_y;
		for (int i = 0; i < n_reacts; i++) {
			const struct ztd_reaction *r = &reacts[i];
			char plbl[80];
			if (r->id[0]) snprintf(plbl, sizeof(plbl), "   %d", r->count);
			else snprintf(plbl, sizeof(plbl), "%s %d", r->name, r->count);
			if (r->count_burst > 0) {
				char btmp[24];
				snprintf(btmp, sizeof(btmp), " ★%d", r->count_burst);
				strncat(plbl, btmp, sizeof(plbl) - strlen(plbl) - 1);
			}
			double pw = fmax(42, zmc_text_width(plbl, FONT_SEMIBOLD, 11.5) + 16);
			if (rx > bx && rx + pw > bx + bubble_w) { rx = bx; ry += 28; }
			bool mine_r = (r->me || r->me_burst);
			if (mine_r) zmc_set_rgb(cr, zmc.accent);
			else if (zmc.theme == ZMC_THEME_LIGHT) cairo_set_source_rgb(cr, 0.88, 0.88, 0.88);
			else cairo_set_source_rgb(cr, 0.14, 0.14, 0.14);
			cairo_rectangle(cr, rx, ry, pw, 24);
			cairo_fill(cr);
			cairo_set_line_width(cr, mine_r || r->count_burst > 0 ? 1.5 : 1.0);
			if (r->count_burst > 0) cairo_set_source_rgb(cr, 1.0, 0.72, 0.18);
			else if (mine_r) cairo_set_source_rgb(cr, 1, 1, 1);
			else cairo_set_source_rgb(cr, 0.35, 0.35, 0.35);
			cairo_rectangle(cr, rx + 0.5, ry + 0.5, pw - 1, 23);
			cairo_stroke(cr);
			if (r->id[0]) {
				char eurl[256];
				snprintf(eurl, sizeof(eurl), "https://cdn.discordapp.com/emojis/%s.%s?size=64", r->id, r->animated ? "gif" : "webp");
				if (r->animated && g_n_anim_slots < MAX_CHAT_ANIMS) {
					struct anim_slot *sl = &g_anim_slots[g_n_anim_slots++];
					memset(sl, 0, sizeof(*sl));
					snprintf(sl->url, sizeof(sl->url), "%s", eurl);
					sl->target_px = 48;
					sl->x = rx + 5; sl->y = ry + 4; sl->w = 16; sl->h = 16;
				} else {
					unsigned rev = 0;
					cairo_surface_t *es = media_image_get(eurl, 48, &rev);
					if (es) zmc_picture(cr, es, rx + 5, ry + 4, 16);
				}
			}
			if (mine_r) cairo_set_source_rgb(cr, 1, 1, 1);
			else zmc_fg(cr);
			zmc_text(cr, plbl, FONT_SEMIBOLD, 11.5, rx + 7, ry + 4, 0);
			if (g_n_react_hits < MAX_CHAT_REACTS) {
				int ri = g_n_react_hits++;
				g_react_hits[ri].msg_idx = idx;
				g_react_hits[ri].r = *r;
				zmc_add_hit(rx, ry, pw, 24, ACT_REACT_PILL, ri);
			}
			rx += pw + 6;
		}
		next_y = ry + 32;
	} else {
		next_y += 6;
	}
	*y_io = next_y;
}

static double render_members_page(cairo_t *cr) {
	double y = zmc_header(cr, "members");
	y = zmc_field(cr, y, "CHANNEL", g_app.active_channel_title);
	y = zmc_field(cr, y, "TYPE", g_app.active_channel_is_dm ? "Direct Message" : "Server Channel");
	char seen[16][96];
	int nseen = 0;
	for (int i = g_n_msgs - 1; i >= 0 && nseen < 16; i--) {
		bool dup = false;
		for (int j = 0; j < nseen; j++) {
			if (strcmp(seen[j], g_msgs[i].author_name) == 0) { dup = true; break; }
		}
		if (!dup && g_msgs[i].author_name[0]) snprintf(seen[nseen++], sizeof(seen[0]), "%s", g_msgs[i].author_name);
	}
	if (nseen > 0) {
		cairo_set_source_rgb(cr, 0.56, 0.56, 0.56);
		zmc_text(cr, "RECENT PARTICIPANTS", FONT_SEMIBOLD, 11.5, ZMC_MARGIN, y + 6, 0);
		y += 28;
		for (int i = 0; i < nseen; i++) y = zmc_entry(cr, y, seen[i], "", ACT_NONE, 0);
	}
	return y + 24;
}

double ui_chat_render(cairo_t *cr, int page) {
	if (page == PAGE_MEMBERS) return render_members_page(cr);

	g_n_anim_slots = 0;
	g_n_att_hits = 0;
	g_n_react_hits = 0;
	g_n_voice_hits = 0;

	g_n_msgs = store_get_messages(g_app.active_channel_id, g_msgs, MAX_CHAT_MSGS);
	struct ztd_config cfg = config_snapshot();
	double y = ZTD_CHAT_HDR_H + 10;

	if (g_n_msgs == 0) {
		cairo_set_source_rgb(cr, 0.58, 0.58, 0.58);
		zmc_text(cr, "No messages cached yet.", FONT_SEMILIGHT, 18, ZMC_MARGIN, y + 20, zmc.width - 2 * ZMC_MARGIN);
		y += 120;
	} else {
		for (int i = 0; i < g_n_msgs; i++) draw_chat_bubble(cr, i, &y, cfg.user_id);
	}

	if (g_toast[0] && platform_now_ms() < g_toast_until) {
		zmc_set_rgb(cr, zmc.accent);
		cairo_rectangle(cr, ZMC_MARGIN, y, zmc.width - 2 * ZMC_MARGIN, 30);
		cairo_fill(cr);
		cairo_set_source_rgb(cr, 1, 1, 1);
		zmc_text_centred(cr, g_toast, FONT_SEMIBOLD, 12, zmc.width * 0.5, y + 7);
		y += 38;
	}

	if (g_app.force_scroll_end) {
		g_app.force_scroll_end = false;
		zmc_scroll_end();
	}

	if (g_menu_open && g_menu_idx >= 0 && g_menu_idx < g_n_msgs) {
		static const char *const items_own[5] = { "reply", "react", "edit", "delete", "copy" };
		static const char *const items_other[3] = { "reply", "react", "copy" };
		bool mine = (cfg.user_id[0] && strcmp(cfg.user_id, g_msgs[g_menu_idx].author_id) == 0);
		if (mine) zmc_menu(cr, g_menu_y, items_own, 5, ACT_MENU_PICK, ACT_MENU_CANCEL);
		else zmc_menu(cr, g_menu_y, items_other, 3, ACT_MENU_PICK, ACT_MENU_CANCEL);
	}

	return y + composer_overlay_h() + 14;
}

static void redraw_hdr_surface(void) {
	int scale = zmc.scale > 0 ? zmc.scale : 1;
	int pw = zmc.width * scale;
	int ph = (int)(ZTD_CHAT_HDR_H * scale);
	if (pw <= 0 || ph <= 0) return;
	if (!g_hdr_surf || g_hdr_w != pw || g_hdr_scale != scale) {
		if (g_hdr_surf) cairo_surface_destroy(g_hdr_surf);
		g_hdr_surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
		g_hdr_w = pw; g_hdr_scale = scale;
	}
	cairo_t *cr = cairo_create(g_hdr_surf);
	cairo_scale(cr, scale, scale);
	zmc_bg(cr);
	cairo_paint(cr);
	if (zmc.theme == ZMC_THEME_LIGHT) cairo_set_source_rgb(cr, 0.80, 0.80, 0.80);
	else cairo_set_source_rgb(cr, 0.22, 0.22, 0.22);
	cairo_set_line_width(cr, 1.0);
	cairo_move_to(cr, 0, ZTD_CHAT_HDR_H - 0.5);
	cairo_line_to(cr, zmc.width, ZTD_CHAT_HDR_H - 0.5);
	cairo_stroke(cr);
	zmc_fg(cr);
	zmc_text(cr, "<-", FONT_SEMILIGHT, 22, ZMC_MARGIN, 16, 0);
	zmc_text_line(cr, g_app.active_channel_title[0] ? g_app.active_channel_title : "chat",
		FONT_SEMILIGHT, 24, ZMC_MARGIN + 34, 14, zmc.width - ZMC_MARGIN * 2 - 86);
	double mx = zmc.width - ZMC_MARGIN - 20, my = ZTD_CHAT_HDR_H * 0.5;
	cairo_set_line_width(cr, 1.6);
	cairo_arc(cr, mx, my, 17, 0, 2 * M_PI); cairo_stroke(cr);
	cairo_arc(cr, mx, my - 4, 4, 0, 2 * M_PI); cairo_stroke(cr);
	cairo_arc(cr, mx, my + 8, 7, M_PI, 2 * M_PI); cairo_stroke(cr);
	cairo_destroy(cr);
	g_hdr_rev++;
	g_hdr_theme = zmc.theme;
	g_hdr_accent = zmc.accent;
	snprintf(g_hdr_title, sizeof(g_hdr_title), "%s", g_app.active_channel_title);
}

static void redraw_composer_surface(const char *typing, const char *mode, const char *up_str, int n_up, bool rec_on, double rec_sec) {
	int scale = zmc.scale > 0 ? zmc.scale : 1;
	double ch = composer_overlay_h();
	int pw = zmc.width * scale;
	int ph = (int)(ch * scale);
	if (pw <= 0 || ph <= 0) return;
	if (!g_comp_surf || g_comp_w != pw || g_comp_h != ph || g_comp_scale != scale) {
		if (g_comp_surf) cairo_surface_destroy(g_comp_surf);
		g_comp_surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
		g_comp_w = pw; g_comp_h = ph; g_comp_scale = scale;
	}
	cairo_t *cr = cairo_create(g_comp_surf);
	cairo_scale(cr, scale, scale);
	if (zmc.theme == ZMC_THEME_LIGHT) cairo_set_source_rgb(cr, 0.94, 0.94, 0.94);
	else cairo_set_source_rgb(cr, 0.08, 0.08, 0.08);
	cairo_paint(cr);

	double y = 0;
	if (typing && typing[0]) {
		zmc_set_rgb(cr, zmc.accent);
		zmc_text_line(cr, typing, FONT_REGULAR, 11.5, ZMC_MARGIN, y + 3, zmc.width - 2 * ZMC_MARGIN);
		y += 20;
	}
	if (n_up > 0 || (up_str && up_str[0])) {
		cairo_set_source_rgb(cr, 0.14, 0.14, 0.14);
		cairo_rectangle(cr, 0, y, zmc.width, 30);
		cairo_fill(cr);
		char ubuf[128];
		if (up_str && up_str[0]) snprintf(ubuf, sizeof(ubuf), "%s", up_str);
		else snprintf(ubuf, sizeof(ubuf), "%d attachment(s) ready", n_up);
		zmc_set_rgb(cr, zmc.accent);
		zmc_text_line(cr, ubuf, FONT_SEMIBOLD, 11.5, ZMC_MARGIN, y + 7, zmc.width - 64);
		cairo_set_source_rgb(cr, 1, 1, 1);
		zmc_text(cr, "x", FONT_SEMIBOLD, 13, zmc.width - ZMC_MARGIN - 16, y + 6, 0);
		y += 30;
	}
	if (mode && mode[0]) {
		if (zmc.theme == ZMC_THEME_LIGHT) cairo_set_source_rgb(cr, 0.85, 0.85, 0.85);
		else cairo_set_source_rgb(cr, 0.16, 0.16, 0.16);
		cairo_rectangle(cr, 0, y, zmc.width, 28);
		cairo_fill(cr);
		zmc_fg(cr);
		zmc_text_line(cr, mode, FONT_SEMIBOLD, 12, ZMC_MARGIN, y + 6, zmc.width - 64);
		zmc_text(cr, "x", FONT_SEMIBOLD, 14, zmc.width - ZMC_MARGIN - 16, y + 4, 0);
		y += 28;
	}

	double btn_w = 34;
	double box_x = ZMC_MARGIN + btn_w * 2 + 4;
	double box_y = y + 9;
	double box_w = zmc.width - ZMC_MARGIN * 2 - btn_w * 2 - 50;
	double box_h = 40;

	cairo_set_source_rgb(cr, 0.22, 0.22, 0.22);
	cairo_rectangle(cr, ZMC_MARGIN, box_y, btn_w - 2, box_h);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 1, 1, 1);
	zmc_text_centred(cr, "+", FONT_SEMILIGHT, 22, ZMC_MARGIN + (btn_w - 2) * 0.5, box_y + 4);

	cairo_set_source_rgb(cr, 0.22, 0.22, 0.22);
	cairo_rectangle(cr, ZMC_MARGIN + btn_w, box_y, btn_w - 2, box_h);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 1, 1, 1);
	zmc_text_centred(cr, "☺", FONT_REGULAR, 17, ZMC_MARGIN + btn_w + (btn_w - 2) * 0.5, box_y + 8);

	if (rec_on) {
		cairo_set_source_rgb(cr, 0.72, 0.14, 0.14);
		cairo_rectangle(cr, box_x, box_y, box_w, box_h);
		cairo_fill(cr);
		char rbuf[64];
		snprintf(rbuf, sizeof(rbuf), "● Recording %d:%02d  (tap to cancel)", (int)rec_sec / 60, (int)rec_sec % 60);
		cairo_set_source_rgb(cr, 1, 1, 1);
		zmc_text_line(cr, rbuf, FONT_SEMIBOLD, 12.5, box_x + 10, box_y + 11, box_w - 16);
	} else {
		if (g_composer_focused || zmc.theme == ZMC_THEME_LIGHT) cairo_set_source_rgb(cr, 1, 1, 1);
		else cairo_set_source_rgb(cr, 0.18, 0.18, 0.18);
		cairo_rectangle(cr, box_x, box_y, box_w, box_h);
		cairo_fill(cr);
		cairo_set_line_width(cr, g_composer_focused ? 2.0 : 1.0);
		if (g_composer_focused) zmc_set_rgb(cr, zmc.accent);
		else cairo_set_source_rgb(cr, 0.40, 0.40, 0.40);
		cairo_rectangle(cr, box_x + 0.5, box_y + 0.5, box_w - 1, box_h - 1);
		cairo_stroke(cr);
		if (g_composer[0]) {
			if (g_composer_focused || zmc.theme == ZMC_THEME_LIGHT) cairo_set_source_rgb(cr, 0, 0, 0);
			else cairo_set_source_rgb(cr, 1, 1, 1);
			zmc_text_line(cr, g_composer, FONT_REGULAR, 14.5, box_x + 10, box_y + 10, box_w - 20);
		} else {
			cairo_set_source_rgb(cr, 0.50, 0.50, 0.50);
			zmc_text(cr, "message...", FONT_REGULAR, 14.5, box_x + 10, box_y + 10, 0);
		}
	}

	double sx = zmc.width - ZMC_MARGIN - 20, sy = box_y + box_h * 0.5;
	if (rec_on) cairo_set_source_rgb(cr, 0.85, 0.2, 0.2);
	else zmc_set_rgb(cr, zmc.accent);
	cairo_arc(cr, sx, sy, 18, 0, 2 * M_PI);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 1, 1, 1);
	if (g_composer[0] || n_up > 0 || rec_on) {
		cairo_move_to(cr, sx - 6, sy - 7);
		cairo_line_to(cr, sx + 8, sy);
		cairo_line_to(cr, sx - 6, sy + 7);
		cairo_close_path(cr);
		cairo_fill(cr);
	} else {
		zmc_text_centred(cr, "mic", FONT_SEMIBOLD, 10, sx, sy - 7);
	}

	cairo_destroy(cr);
	g_comp_rev++;
	g_comp_theme = zmc.theme;
	g_comp_accent = zmc.accent;
}

void ui_chat_overlay(int page) {
	if (page != PAGE_CHAT) return;
	int scale = zmc.scale > 0 ? zmc.scale : 1;
	double ch = composer_overlay_h();
	double clip_top = ZTD_CHAT_HDR_H;
	double clip_bot = zmc.height - ch;

	uint64_t now = platform_now_ms();
	bool want_frame = false;
	for (int i = 0; i < g_n_anim_slots; i++) {
		const struct anim_slot *sl = &g_anim_slots[i];
		double sy = sl->y - zmc.scroll;
		if (sy + sl->h <= clip_top || sy >= clip_bot) continue;
		struct ztd_anim a;
		bool ok = sl->is_sticker
			? media_anim_sticker_get(&sl->stk, sl->target_px, &a)
			: media_anim_get(sl->url, sl->target_px, 20, &a);
		if (!ok || !a.atlas) continue;
		double ox = 0, oy = 0, ow = 0, oh = 0;
		if (!media_anim_rect(&a, now, &ox, &oy, &ow, &oh)) continue;

		double dy0 = sy, dy1 = sy + sl->h;
		double src_y0 = oy, src_h0 = oh;
		if (dy0 < clip_top) {
			double frac = (clip_top - dy0) / sl->h;
			src_y0 += frac * oh;
			src_h0 -= frac * oh;
			dy0 = clip_top;
		}
		if (dy1 > clip_bot) {
			double frac = (dy1 - clip_bot) / sl->h;
			src_h0 -= frac * oh;
			dy1 = clip_bot;
		}
		if (dy1 <= dy0 || src_h0 <= 0.5) continue;
		double q[4][3] = {
			{ sl->x, dy0, 0 },
			{ sl->x + sl->w, dy0, 0 },
			{ sl->x, dy1, 0 },
			{ sl->x + sl->w, dy1, 0 },
		};
		zmc_gpu_quad_region(a.atlas, a.rev, ox, src_y0, ow, src_h0, q, 1.0);
		if (a.n_frames > 1) want_frame = true;
	}

	if (!g_hdr_surf || g_hdr_w != zmc.width * scale || g_hdr_scale != scale ||
	    g_hdr_theme != zmc.theme || g_hdr_accent != zmc.accent ||
	    strcmp(g_hdr_title, g_app.active_channel_title) != 0) {
		zmc_list_lock(true);
		redraw_hdr_surface();
		zmc_list_lock(false);
	}
	if (g_hdr_surf) {
		double hc[4][3] = { { 0, 0, 0 }, { zmc.width, 0, 0 }, { 0, ZTD_CHAT_HDR_H, 0 }, { zmc.width, ZTD_CHAT_HDR_H, 0 } };
		zmc_gpu_quad(g_hdr_surf, g_hdr_rev, hc, 1.0);
	}

	char typing[128] = "";
	store_get_typing(g_app.active_channel_id, typing, sizeof(typing));
	char mode[128] = "";
	if (g_edit_id[0]) snprintf(mode, sizeof(mode), "Editing message");
	else if (g_reply_id[0]) snprintf(mode, sizeof(mode), "Replying to %s", g_reply_author);

	pthread_mutex_lock(&g_up_lock);
	int n_up = g_n_uploads;
	char up_str[96];
	snprintf(up_str, sizeof(up_str), "%s", g_upload_status);
	pthread_mutex_unlock(&g_up_lock);

	double rec_sec = 0;
	bool rec_on = audio_msg_rec_is_active(&rec_sec);
	if (rec_on) want_frame = true;

	char sig[ZTD_MAX_COMPOSER + 256];
	snprintf(sig, sizeof(sig), "%d:%d:%d:%d:%d:%s|%s|%s|%s",
		g_composer_focused ? 1 : 0, n_up, rec_on ? 1 : 0, (int)rec_sec, (int)ch,
		g_composer, mode, typing, up_str);
	if (!g_comp_surf || g_comp_w != zmc.width * scale || g_comp_h != (int)(ch * scale) ||
	    g_comp_scale != scale || g_comp_theme != zmc.theme || g_comp_accent != zmc.accent ||
	    strcmp(g_comp_sig, sig) != 0) {
		zmc_list_lock(true);
		redraw_composer_surface(typing, mode, up_str, n_up, rec_on, rec_sec);
		snprintf(g_comp_sig, sizeof(g_comp_sig), "%s", sig);
		zmc_list_lock(false);
	}
	if (g_comp_surf) {
		double y0 = zmc.height - ch;
		double cc[4][3] = { { 0, y0, 0 }, { zmc.width, y0, 0 }, { 0, zmc.height, 0 }, { zmc.width, zmc.height, 0 } };
		zmc_gpu_quad(g_comp_surf, g_comp_rev, cc, 1.0);
	}
	ensure_frame_loop(want_frame);
}

static void submit_composer(void) {
	if (!g_app.active_channel_id[0]) return;
	double rec_sec = 0;
	if (audio_msg_rec_is_active(&rec_sec)) {
		char ogg[720], wf[512];
		double dur = 0;
		if (audio_msg_rec_stop_and_encode(ogg, sizeof(ogg), &dur, wf, sizeof(wf))) {
			ui_chat_submit_voice(ogg, dur, wf);
		} else {
			show_toast("Voice too short");
		}
		ui_chat_invalidate_overlay();
		zmc_redraw();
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
		ui_chat_invalidate_overlay();
		zmc_redraw();
		return;
	}

	if (!g_composer[0]) {
		if (audio_msg_rec_start()) ensure_frame_loop(true);
		else show_toast("Mic unavailable");
		ui_chat_invalidate_overlay();
		zmc_present();
		return;
	}

	if (g_edit_id[0]) {
		rest_edit_async(g_app.active_channel_id, g_edit_id, g_composer);
		g_edit_id[0] = '\0';
	} else {
		rest_send_async(g_app.active_channel_id, g_composer, g_reply_id);
		g_reply_id[0] = g_reply_author[0] = '\0';
	}
	g_composer[0] = '\0';
	g_app.force_scroll_end = true;
	ui_chat_invalidate_overlay();
	zmc_redraw();
}

bool ui_chat_touch(int phase, int id, double x, double y, uint32_t time) {
	(void)id; (void)time;
	if (phase != 0 || g_menu_open) return false;

	if (y <= ZTD_CHAT_HDR_H) {
		if (x <= 58) { zmc_haptic("tap"); ui_chat_back(); return true; }
		if (x >= zmc.width - 60) { zmc_haptic("tap"); zmc_go(PAGE_MEMBERS, 1); return true; }
		return true;
	}

	double ch = composer_overlay_h();
	double y0 = zmc.height - ch;
	if (y >= y0) {
		double row_top = zmc.height - ZTD_COMPOSER_H;
		if (y < row_top) {
			if (x >= zmc.width - 52) {
				pthread_mutex_lock(&g_up_lock);
				if (!g_uploading && g_n_uploads > 0) g_n_uploads = 0;
				pthread_mutex_unlock(&g_up_lock);
				g_reply_id[0] = g_reply_author[0] = g_edit_id[0] = '\0';
				ui_chat_invalidate_overlay();
				zmc_redraw();
			}
			return true;
		}
		if (x < ZMC_MARGIN + 34) {
			zmc_haptic("tap");
			ui_file_picker_open();
			return true;
		}
		if (x < ZMC_MARGIN + 68) {
			zmc_haptic("tap");
			ui_boards_open_emoji_composer();
			return true;
		}
		if (x >= zmc.width - ZMC_MARGIN - 44) {
			zmc_haptic("tap");
			submit_composer();
			return true;
		}
		double rec_sec = 0;
		if (audio_msg_rec_is_active(&rec_sec)) {
			audio_msg_rec_cancel();
			ui_chat_invalidate_overlay();
			zmc_present();
			return true;
		}
		zmc_haptic("tap");
		g_composer_focused = true;
		zmc_keyboard(true);
		zmc_osk_box(zmc.height);
		ui_chat_invalidate_overlay();
		zmc_present();
		return true;
	}
	return false;
}

void ui_chat_activate(int action, int arg) {
	if (action == ACT_MENU_CANCEL) { g_menu_open = false; zmc_redraw(); return; }
	if (action == ACT_REACT_PILL && arg >= 0 && arg < g_n_react_hits) {
		const struct react_hit *rh = &g_react_hits[arg];
		if (rh->msg_idx >= 0 && rh->msg_idx < g_n_msgs) {
			bool add = !rh->r.me;
			rest_reaction_async(g_app.active_channel_id, g_msgs[rh->msg_idx].id,
				rh->r.name, rh->r.id, rh->r.animated, false, add);
			zmc_haptic("tap");
		}
		return;
	}
	if (action == ACT_ATT_OPEN && arg >= 0 && arg < g_n_att_hits) {
		const struct att_hit *ah = &g_att_hits[arg];
		if (ah->is_video) ui_media_open_video(ah->att.url, ah->att.filename, ah->att.duration_secs);
		else if (ah->is_image) ui_media_open_image(ah->att.url, ah->att.filename);
		else {
			char saved[768];
			if (media_save_to_downloads(ah->att.url, ah->att.filename, saved, sizeof(saved))) show_toast("Saved to Downloads");
			else show_toast("Download failed");
		}
		return;
	}
	if (action == ACT_VOICE_TOGGLE && arg >= 0 && arg < g_n_voice_hits) {
		const struct voice_hit *vh = &g_voice_hits[arg];
		audio_msg_toggle_play(vh->url, vh->msg_id);
		ensure_frame_loop(true);
		zmc_redraw();
		return;
	}
	if (action == ACT_MENU_PICK && g_menu_open && g_menu_idx >= 0 && g_menu_idx < g_n_msgs) {
		struct ztd_config cfg = config_snapshot();
		struct ztd_message *m = &g_msgs[g_menu_idx];
		bool mine = (cfg.user_id[0] && strcmp(cfg.user_id, m->author_id) == 0);
		g_menu_open = false;
		if (arg == 0) {
			snprintf(g_reply_id, sizeof(g_reply_id), "%s", m->id);
			snprintf(g_reply_author, sizeof(g_reply_author), "%s", m->author_name);
			g_edit_id[0] = '\0';
			g_composer_focused = true;
			zmc_keyboard(true);
			zmc_osk_box(zmc.height);
		} else if (arg == 1) {
			ui_boards_open_emoji_react(g_app.active_channel_id, m->id);
		} else if (mine && arg == 2) {
			snprintf(g_edit_id, sizeof(g_edit_id), "%s", m->id);
			snprintf(g_composer, sizeof(g_composer), "%s", m->content);
			g_reply_id[0] = g_reply_author[0] = '\0';
			g_composer_focused = true;
			zmc_keyboard(true);
			zmc_osk_box(zmc.height);
		} else if (mine && arg == 3) {
			rest_delete_async(g_app.active_channel_id, m->id);
		} else if ((mine && arg == 4) || (!mine && arg == 2)) {
			platform_copy_text(m->content);
		}
		ui_chat_invalidate_overlay();
		zmc_redraw();
		return;
	}
	if (action == ACT_MSG_ROW && g_composer_focused) {
		g_composer_focused = false;
		zmc_keyboard(false);
		ui_chat_invalidate_overlay();
		zmc_present();
	}
}

bool ui_chat_hold(int action, int arg) {
	if (action == ACT_REACT_PILL && arg >= 0 && arg < g_n_react_hits) {
		const struct react_hit *rh = &g_react_hits[arg];
		if (rh->msg_idx >= 0 && rh->msg_idx < g_n_msgs) {
			zmc_haptic("heavy");
			ui_boards_open_reaction_users(g_app.active_channel_id, g_msgs[rh->msg_idx].id, &rh->r, rh->r.count_burst > 0 && rh->r.count_normal == 0);
			return true;
		}
	}
	if (action != ACT_MSG_ROW || arg < 0 || arg >= g_n_msgs) return false;
	zmc_haptic("heavy");
	g_menu_open = true;
	g_menu_idx = arg;
	g_menu_y = fmax(ZTD_CHAT_HDR_H + 16, fmin(zmc.height - 280.0, zmc.down_y - 30.0));
	zmc_redraw();
	return true;
}

void ui_chat_text(const char *typed) {
	if (!g_composer_focused || !typed) return;
	size_t len = strlen(g_composer);
	if (strcmp(typed, "\b") == 0) {
		while (len > 0 && (g_composer[len - 1] & 0xC0) == 0x80) len--;
		if (len > 0) g_composer[len - 1] = '\0';
		ui_chat_invalidate_overlay();
		zmc_present();
	} else if (strcmp(typed, "\n") == 0 || strcmp(typed, "\r") == 0) {
		submit_composer();
	} else if ((unsigned char)typed[0] >= 32 && len + strlen(typed) + 1 < sizeof(g_composer)) {
		strcat(g_composer, typed);
		ui_chat_invalidate_overlay();
		zmc_present();
	}
}

bool ui_chat_back(void) {
	if (g_menu_open) { g_menu_open = false; zmc_redraw(); return true; }
	if (g_composer_focused) {
		g_composer_focused = false;
		zmc_keyboard(false);
		ui_chat_invalidate_overlay();
		zmc_present();
		return true;
	}
	ensure_frame_loop(false);
	audio_msg_stop_play();
	audio_msg_rec_cancel();
	g_app.active_channel_id[0] = '\0';
	zmc_go(PAGE_MESSAGES, -1);
	return true;
}

void ui_chat_resized(void) {
	g_hdr_w = 0;
	g_comp_w = 0;
}

void ui_chat_invalidate_overlay(void) {
	g_hdr_title[0] = '\0';
	g_comp_sig[0] = '\0';
}
