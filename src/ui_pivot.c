#include "ztdiscord.h"
#include "zrnboard.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PIV_TAB_COUNT 3
#define PIV_ROW_H 68.0
#define PIV_HDR_H 92.0
#define PIV_LBL_Y 40.0
#define PIV_LBL_SIZE 34.0
#define PIV_LBL_GAP 26.0
#define PIV_MAX_VIS_ROWS 48

static const char *const k_piv_labels[PIV_TAB_COUNT] = { "messages", "servers", "friends" };

static const uint32_t k_av_palette[8] = {
	0x5865F2u, 0x3BA55Du, 0xFAA61Au, 0xED4245u,
	0xEB459Eu, 0x1ABC9Cu, 0x9B59B6u, 0x3498DBu
};

struct piv_fb_av {
	double cx, cy, r;
	uint32_t bg_rgb;
	char initial[8];
	bool pressed;
	double p_y;
};

struct piv_badge {
	char status[16];
	double x, y, sz;
	bool pressed;
	double p_y;
};

static double g_lbl_w[PIV_TAB_COUNT];
static double g_lbl_x[PIV_TAB_COUNT];
static double g_lbl_cycle_w = 0.0;
static int g_lbl_scale = 0;

static int g_piv_idx = 0;
static double g_piv_offset = 0.0;
static double g_piv_snap_from = 0.0;
static double g_piv_snap_to = 0.0;
static int g_piv_snap_step = 0;
static bool g_piv_snapping = false;
static uint64_t g_piv_snap_start_us = 0;
static const double g_piv_snap_ms = 240.0;

static double g_tab_scroll[PIV_TAB_COUNT];
static double g_tab_vel_y[PIV_TAB_COUNT];
static bool g_tab_flinging = false;
static uint64_t g_fling_us = 0;

static bool g_piv_dragging = false;
static int g_piv_drag_id = -1;
static int g_piv_axis = 0;
static double g_down_x = 0.0, g_down_y = 0.0, g_last_x = 0.0, g_last_y = 0.0;
static double g_down_off = 0.0, g_down_scroll = 0.0;
static double g_vel_x = 0.0;
static uint32_t g_last_t = 0;
static bool g_moved = false;

static int g_press_row = -1;
static int g_press_tab = -1;
static double g_press_fx = 0.5, g_press_fy = 0.5;
static double g_press_from = 0.0, g_press_to = 0.0, g_press_val = 0.0;
static uint64_t g_press_start_us = 0;

static double g_piv_squish = 0.0;
static double g_piv_squish_vel = 0.0;
static uint64_t g_piv_squish_us = 0;

static int mod_pos(int a, int n) {
	return ((a % n) + n) % n;
}

static double piv_header_h(void) {
	return zmc_landscape() ? 64.0 : PIV_HDR_H;
}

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

static int tab_count_from_snap(const struct ztd_lists_snap *s, int tab) {
	if (!s) return 0;
	if (tab == 0) return s->n_dms;
	if (tab == 1) return s->n_guilds;
	return s->n_friends;
}

static double max_scroll_for_count(int n) {
	double vh = zmc.height - piv_header_h() - ZTD_BOTTOM_BAR_H;
	if (vh < 1.0) vh = 1.0;
	double total = n * PIV_ROW_H + 12.0;
	double ms = total - vh;
	return ms > 0.0 ? ms : 0.0;
}

static void ensure_label_metrics(void) {
	int scale = zmc.scale > 0 ? zmc.scale : 1;
	if (g_lbl_scale == scale && g_lbl_cycle_w > 1.0) return;
	double x = 0.0;
	for (int i = 0; i < PIV_TAB_COUNT; i++) {
		g_lbl_x[i] = x;
		g_lbl_w[i] = gpu_text_measure_width(k_piv_labels[i], ZTD_FONT_LIGHT, PIV_LBL_SIZE);
		x += g_lbl_w[i] + PIV_LBL_GAP;
	}
	g_lbl_cycle_w = x;
	g_lbl_scale = scale;
}

static void push_row_tilt(bool on, double x_off, double row_y) {
	if (on) gpu_batch_push_tilt(x_off, row_y, zmc.width, PIV_ROW_H, g_press_val, g_press_fx, g_press_fy);
}

static void pop_row_tilt(bool on) {
	if (on) gpu_batch_pop_transform();
}

void ztd_pivot_set_tab(int tab) {
	g_piv_idx = mod_pos(tab, PIV_TAB_COUNT);
	g_piv_offset = 0.0;
	g_piv_snapping = false;
	g_piv_snap_step = 0;
}

int ztd_pivot_get_tab(void) {
	return g_piv_idx;
}

struct piv_slice {
	int tab;
	double x_off;
	bool is_primary;
	int r0, r1;
	double scr;
	bool squish_on;
	gpu_tex_t av_tex[PIV_MAX_VIS_ROWS];
	float av_uv[PIV_MAX_VIS_ROWS][4];
	bool av_cutout[PIV_MAX_VIS_ROWS];
	double unread_bw[PIV_MAX_VIS_ROWS];
	char unread_txt[PIV_MAX_VIS_ROWS][16];
	struct piv_fb_av fb_avs[PIV_MAX_VIS_ROWS];
	int n_fb;
	struct piv_badge badges[PIV_MAX_VIS_ROWS];
	int n_badges;
};

static double g_hhmm_w = 0.0;

static void draw_tab_slices(const struct ztd_lists_snap *snap, struct piv_slice *slices, int n_slices,
	uint32_t bg_rgb, uint32_t fg_rgb) {
	if (!snap) return;
	double clip_top = piv_header_h();
	double clip_bot = zmc.height - ZTD_BOTTOM_BAR_H;
	double vh = clip_bot - clip_top;
	if (vh <= 0.0 || n_slices <= 0) return;

	if (g_hhmm_w <= 0.0) g_hhmm_w = gpu_text_measure_width("00:00", ZTD_FONT_REGULAR, 11.5);

	for (int s = 0; s < n_slices; s++) {
		struct piv_slice *sl = &slices[s];
		sl->r0 = 0; sl->r1 = -1; sl->n_fb = 0; sl->n_badges = 0; sl->squish_on = false;
		int n = tab_count_from_snap(snap, sl->tab);
		sl->scr = g_tab_scroll[sl->tab];
		int r0 = (int)floor(sl->scr / PIV_ROW_H);
		int r1 = (int)ceil((sl->scr + vh) / PIV_ROW_H);
		if (r0 < 0) r0 = 0;
		if (r1 >= n) r1 = n - 1;
		if (r1 - r0 + 1 > PIV_MAX_VIS_ROWS) r1 = r0 + PIV_MAX_VIS_ROWS - 1;
		sl->r0 = r0; sl->r1 = r1;
		if (r1 < r0) continue;
		memset(sl->av_tex, 0, sizeof(sl->av_tex));
		memset(sl->av_cutout, 0, sizeof(sl->av_cutout));
		memset(sl->unread_bw, 0, sizeof(sl->unread_bw));
		sl->squish_on = (sl->is_primary && fabs(g_piv_offset) < 0.5 && fabs(g_piv_squish) > 0.002);

		if (sl->squish_on) gpu_batch_push_squish(clip_top, clip_bot, g_piv_squish);
		for (int row = r0; row <= r1; row++) {
			int vi = row - r0;
			double row_y = clip_top + row * PIV_ROW_H - sl->scr;
			bool pr = (sl->is_primary && fabs(g_piv_offset) < 0.5 &&
			           g_press_row == row && g_press_tab == sl->tab && g_press_val > 0.005);

			if (sl->tab == 0 && snap->dms && snap->dms[row].unread_count > 0) {
				const struct ztd_channel *c = &snap->dms[row];
				snprintf(sl->unread_txt[vi], sizeof(sl->unread_txt[vi]), "%d", c->unread_count > 99 ? 99 : c->unread_count);
				double bw = (c->unread_count >= 10) ? 26.0 : 22.0;
				sl->unread_bw[vi] = bw;
				double bx = sl->x_off + zmc.width - ZMC_MARGIN - bw;
				push_row_tilt(pr, sl->x_off, row_y);
				gpu_batch_sdf_rect(bx, row_y + 36.0, bw, 18.0, 0.0, 0.0, zmc.accent, 1.0f);
				pop_row_tilt(pr);
			}

			const char *kind = (sl->tab == 1) ? "icons" : "avatars";
			const char *id = "";
			const char *hash = "";
			const char *name = "";
			char fnbuf[96];
			if (sl->tab == 0 && snap->dms) {
				const struct ztd_channel *c = &snap->dms[row];
				id = c->recipient_id;
				hash = c->recipient_avatar;
				name = c->name[0] ? c->name : (c->recipient_name[0] ? c->recipient_name : "Direct Message");
				sl->av_cutout[vi] = (c->type == 1 && id[0] != '\0');
			} else if (sl->tab == 1 && snap->guilds) {
				id = snap->guilds[row].id;
				hash = snap->guilds[row].icon;
				name = snap->guilds[row].name;
			} else if (sl->tab == 2 && snap->friends) {
				id = snap->friends[row].id;
				hash = snap->friends[row].avatar;
				display_name_pick(snap->friends[row].global_name, snap->friends[row].username, fnbuf, sizeof(fnbuf));
				name = fnbuf;
				sl->av_cutout[vi] = true;
			}

			sl->av_tex[vi] = media_avatar_tex(kind, id, hash, sl->av_uv[vi]);
			if (!sl->av_tex[vi] && sl->n_fb < PIV_MAX_VIS_ROWS) {
				struct piv_fb_av *fb = &sl->fb_avs[sl->n_fb++];
				fb->cx = sl->x_off + ZMC_MARGIN + 24.0;
				fb->cy = row_y + 10.0 + 24.0;
				fb->r = 24.0;
				fb->bg_rgb = hash_av_color(name);
				pick_initial(name, fb->initial);
				fb->pressed = pr;
				fb->p_y = row_y;
				push_row_tilt(pr, sl->x_off, row_y);
				gpu_batch_sdf_circle(fb->cx, fb->cy, fb->r, 0.0, fb->bg_rgb, 1.0f);
				pop_row_tilt(pr);
			}
			if (sl->tab == 0 && snap->dms) {
				const struct ztd_channel *c = &snap->dms[row];
				if (c->type == 1 && c->recipient_id[0] && sl->n_badges < PIV_MAX_VIS_ROWS) {
					const char *st = (snap->dm_status && snap->dm_status[row][0]) ? snap->dm_status[row] : "offline";
					snprintf(sl->badges[sl->n_badges].status, sizeof(sl->badges[0].status), "%.15s", st);
					sl->badges[sl->n_badges].x = sl->x_off + ZMC_MARGIN;
					sl->badges[sl->n_badges].y = row_y + 10.0;
					sl->badges[sl->n_badges].sz = 48.0;
					sl->badges[sl->n_badges].pressed = pr;
					sl->badges[sl->n_badges].p_y = row_y;
					sl->n_badges++;
				}
			} else if (sl->tab == 2 && snap->friends && sl->n_badges < PIV_MAX_VIS_ROWS) {
				const char *st = snap->friends[row].status[0] ? snap->friends[row].status : "offline";
				snprintf(sl->badges[sl->n_badges].status, sizeof(sl->badges[0].status), "%.15s", st);
				sl->badges[sl->n_badges].x = sl->x_off + ZMC_MARGIN;
				sl->badges[sl->n_badges].y = row_y + 10.0;
				sl->badges[sl->n_badges].sz = 48.0;
				sl->badges[sl->n_badges].pressed = pr;
				sl->badges[sl->n_badges].p_y = row_y;
				sl->n_badges++;
			}
		}
		for (int i = 0; i < sl->n_badges; i++) {
			push_row_tilt(sl->badges[i].pressed, sl->x_off, sl->badges[i].p_y);
			gpu_batch_status_badge(sl->badges[i].status, sl->badges[i].x, sl->badges[i].y, sl->badges[i].sz, bg_rgb);
			pop_row_tilt(sl->badges[i].pressed);
		}
		if (sl->squish_on) gpu_batch_pop_transform();
	}

	for (int s = 0; s < n_slices; s++) {
		struct piv_slice *sl = &slices[s];
		if (sl->r1 < sl->r0) continue;
		if (sl->squish_on) gpu_batch_push_squish(clip_top, clip_bot, g_piv_squish);
		for (int row = sl->r0; row <= sl->r1; row++) {
			int vi = row - sl->r0;
			if (!sl->av_tex[vi]) continue;
			double row_y = clip_top + row * PIV_ROW_H - sl->scr;
			bool pr = (sl->is_primary && fabs(g_piv_offset) < 0.5 &&
			           g_press_row == row && g_press_tab == sl->tab && g_press_val > 0.005);
			push_row_tilt(pr, sl->x_off, row_y);
			gpu_batch_avatar_quad(sl->av_tex[vi], sl->av_uv[vi][0], sl->av_uv[vi][1], sl->av_uv[vi][2], sl->av_uv[vi][3],
				sl->x_off + ZMC_MARGIN, row_y + 10.0, 48.0, sl->av_cutout[vi], 1.0f);
			pop_row_tilt(pr);
		}
		if (sl->squish_on) gpu_batch_pop_transform();
	}

	uint32_t sub_rgb = 0x949494u;
	for (int s = 0; s < n_slices; s++) {
		struct piv_slice *sl = &slices[s];
		if (sl->r1 < sl->r0) continue;
		if (sl->squish_on) gpu_batch_push_squish(clip_top, clip_bot, g_piv_squish);
		for (int row = sl->r0; row <= sl->r1; row++) {
			int vi = row - sl->r0;
			double row_y = clip_top + row * PIV_ROW_H - sl->scr;
			bool pr = (sl->is_primary && fabs(g_piv_offset) < 0.5 &&
			           g_press_row == row && g_press_tab == sl->tab && g_press_val > 0.005);
			double tx = sl->x_off + ZMC_MARGIN + 60.0;
			double tw_max = zmc.width - ZMC_MARGIN * 2.0 - 108.0;

			push_row_tilt(pr, sl->x_off, row_y);
			if (sl->tab == 0 && snap->dms) {
				const struct ztd_channel *c = &snap->dms[row];
				const char *title = c->name[0] ? c->name : (c->recipient_name[0] ? c->recipient_name : "Direct Message");
				gpu_text_draw_str(title, ZTD_FONT_SEMILIGHT, 19.0, tx, row_y + 12.0, tw_max, true, fg_rgb, 1.0f);
				gpu_text_draw_str(c->type == 3 ? "group chat" : "direct message",
					ZTD_FONT_REGULAR, 12.5, tx, row_y + 38.0, tw_max, true, sub_rgb, 1.0f);
				if (c->last_message_id[0]) {
					char hhmm[16];
					format_msg_hhmm(NULL, c->last_message_id, hhmm, sizeof(hhmm));
					gpu_text_draw_str(hhmm, ZTD_FONT_REGULAR, 11.5, sl->x_off + zmc.width - ZMC_MARGIN - g_hhmm_w,
						row_y + 16.0, 0.0, false, sub_rgb, 1.0f);
				}
				if (sl->unread_bw[vi] > 0.0) {
					double bx = sl->x_off + zmc.width - ZMC_MARGIN - sl->unread_bw[vi];
					gpu_text_draw_str_centred(sl->unread_txt[vi], ZTD_FONT_SEMIBOLD, 11.0,
						bx + sl->unread_bw[vi] * 0.5, row_y + 38.0, 0xFFFFFFu, 1.0f);
				}
			} else if (sl->tab == 1 && snap->guilds) {
				double gw = zmc.width - ZMC_MARGIN * 2.0 - 64.0;
				gpu_text_draw_str(snap->guilds[row].name, ZTD_FONT_SEMILIGHT, 19.0, tx, row_y + 20.0, gw, true, fg_rgb, 1.0f);
			} else if (sl->tab == 2 && snap->friends) {
				const struct ztd_user *u = &snap->friends[row];
				char name[96];
				display_name_pick(u->global_name, u->username, name, sizeof(name));
				double fw = zmc.width - ZMC_MARGIN * 2.0 - 64.0;
				gpu_text_draw_str(name, ZTD_FONT_SEMILIGHT, 19.0, tx, row_y + 12.0, fw, true, fg_rgb, 1.0f);
				const char *st = u->status[0] ? u->status : "offline";
				gpu_text_draw_str(st, ZTD_FONT_REGULAR, 12.5, tx, row_y + 38.0, fw, true, sub_rgb, 1.0f);
			}
			pop_row_tilt(pr);
		}
		for (int f = 0; f < sl->n_fb; f++) {
			const struct piv_fb_av *fb = &sl->fb_avs[f];
			push_row_tilt(fb->pressed, sl->x_off, fb->p_y);
			gpu_text_draw_str_centred(fb->initial, ZTD_FONT_SEMIBOLD, 19.0, fb->cx, fb->cy - 11.0, 0xFFFFFFu, 1.0f);
			pop_row_tilt(fb->pressed);
		}
		if (sl->squish_on) gpu_batch_pop_transform();
	}
}

static void render_header(double live_pos, uint32_t bg_rgb, uint32_t fg_rgb) {
	ensure_label_metrics();
	double hh = piv_header_h();
	bool light = (zmc.theme == ZMC_THEME_LIGHT);
	uint32_t dim_rgb = light ? 0x999999u : 0x787878u;

	gpu_text_draw_str("ZTDISCORD", ZTD_FONT_SEMIBOLD, 12.5, ZMC_MARGIN, zmc_landscape() ? 4.0 : 12.0,
		zmc.width - 2.0 * ZMC_MARGIN, false, fg_rgb, 1.0f);

	int base_idx = mod_pos((int)floor(live_pos), PIV_TAB_COUNT);
	double frac = live_pos - floor(live_pos);
	double span_step = g_lbl_w[base_idx] + PIV_LBL_GAP;
	double shift = g_lbl_x[base_idx] + frac * span_step;
	double ly = zmc_landscape() ? 18.0 : PIV_LBL_Y;
	int active_idx = mod_pos((int)lround(live_pos), PIV_TAB_COUNT);

	gpu_batch_scissor_push(0.0, 0.0, zmc.width, hh);
	for (int cyc = -1; cyc <= 2; cyc++) {
		for (int t = 0; t < PIV_TAB_COUNT; t++) {
			double x = ZMC_MARGIN + cyc * g_lbl_cycle_w + g_lbl_x[t] - shift;
			if (x + g_lbl_w[t] <= 0.0 || x >= zmc.width) continue;
			gpu_text_draw_str(k_piv_labels[t], ZTD_FONT_LIGHT, PIV_LBL_SIZE, x, ly, 0.0, false,
				(t == active_idx) ? fg_rgb : dim_rgb, 1.0f);
		}
	}
	gpu_batch_scissor_pop();
}

static void render_bottom_bar(const struct ztd_lists_snap *snap, uint32_t fg_rgb) {
	bool light = (zmc.theme == ZMC_THEME_LIGHT);
	uint32_t bar_bg = light ? 0xF0F0F0u : 0x141414u;
	uint32_t div_rgb = light ? 0xCCCCCCu : 0x383838u;
	double bar_y = zmc.height - ZTD_BOTTOM_BAR_H;
	double set_cx = zmc.width - ZMC_MARGIN - 20.0;
	double mnt_cx = set_cx - 48.0;
	double cy = bar_y + ZTD_BOTTOM_BAR_H * 0.5;
	double r = 17.0;
	int unread = snap ? snap->mentions_unread : 0;

	gpu_batch_rect(0.0, bar_y, zmc.width, ZTD_BOTTOM_BAR_H, bar_bg, 1.0f);
	gpu_batch_rect(0.0, bar_y, zmc.width, 1.0, div_rgb, 1.0f);

	gpu_batch_sdf_circle(mnt_cx, cy, r, 1.6, fg_rgb, 1.0f);
	if (unread > 0) {
		gpu_batch_sdf_circle(mnt_cx + 12.0, cy - 12.0, 5.0, 0.0, zmc.accent, 1.0f);
	}

	gpu_batch_sdf_circle(set_cx, cy, r, 1.6, fg_rgb, 1.0f);
	gpu_batch_sdf_circle(set_cx, cy, 4.5, 1.6, fg_rgb, 1.0f);
	for (int i = 0; i < 6; i++) {
		double a = i * (M_PI / 3.0);
		gpu_batch_sdf_line(set_cx + cos(a) * 6.5, cy + sin(a) * 6.5,
			set_cx + cos(a) * 9.5, cy + sin(a) * 9.5, 1.6, fg_rgb, 1.0f);
	}

	struct ztd_config cfg = config_snapshot();
	char name[96];
	display_name_pick(cfg.global_name, cfg.username, name, sizeof(name));
	const char *my_status = g_app.gateway_connected
		? (cfg.status[0] ? cfg.status : "online")
		: "offline";
	float my_uv[4] = { 0, 0, 1, 1 };
	gpu_tex_t my_av = media_avatar_tex("avatars", cfg.user_id, cfg.avatar, my_uv);
	if (!my_av) {
		gpu_batch_sdf_circle(ZMC_MARGIN + 19.0, bar_y + 30.0, 19.0, 0.0, zmc.accent, 1.0f);
	}
	gpu_batch_status_badge(my_status, ZMC_MARGIN, bar_y + 11.0, 38.0, bar_bg);

	if (my_av) {
		gpu_batch_avatar_quad(my_av, my_uv[0], my_uv[1], my_uv[2], my_uv[3],
			ZMC_MARGIN, bar_y + 11.0, 38.0, true, 1.0f);
	}

	const char *st_line = g_app.gateway_connected
		? (cfg.custom_status[0] ? cfg.custom_status : (cfg.status[0] ? cfg.status : "online"))
		: (g_app.gateway_status[0] ? g_app.gateway_status : "connecting...");

	gpu_text_draw_str(name, ZTD_FONT_SEMIBOLD, 14.5, ZMC_MARGIN + 48.0, bar_y + 12.0,
		zmc.width - 170.0, true, fg_rgb, 1.0f);
	gpu_text_draw_str(st_line, ZTD_FONT_REGULAR, 11.5, ZMC_MARGIN + 48.0, bar_y + 32.0,
		zmc.width - 170.0, true, 0x949494u, 1.0f);
	gpu_text_draw_str_centred("@", ZTD_FONT_SEMIBOLD, 15.0, mnt_cx, cy - 10.0, fg_rgb, 1.0f);
	if (!my_av) {
		char init[8];
		pick_initial(name, init);
		gpu_text_draw_str_centred(init, ZTD_FONT_SEMIBOLD, 15.0, ZMC_MARGIN + 19.0, bar_y + 21.0, 0xFFFFFFu, 1.0f);
	}
}

void ui_pivot_render(void) {
	struct ztd_lists_snap *snap = async_snap_acquire_lists();
	uint32_t bg_rgb = zmc_bg_color();
	uint32_t fg_rgb = zmc_fg_color();
	double clip_top = piv_header_h();
	double clip_bot = zmc.height - ZTD_BOTTOM_BAR_H;
	double live_pos = (double)g_piv_idx - g_piv_offset / fmax(1.0, (double)zmc.width);

	if (snap && clip_bot > clip_top) {
		struct piv_slice slices[2];
		int n_slices = 1;
		slices[0].tab = g_piv_idx;
		slices[0].x_off = g_piv_offset;
		slices[0].is_primary = true;
		if (fabs(g_piv_offset) > 0.5) {
			n_slices = 2;
			if (g_piv_offset < 0.0) {
				slices[1].tab = mod_pos(g_piv_idx + 1, PIV_TAB_COUNT);
				slices[1].x_off = g_piv_offset + zmc.width;
			} else {
				slices[1].tab = mod_pos(g_piv_idx - 1, PIV_TAB_COUNT);
				slices[1].x_off = g_piv_offset - zmc.width;
			}
			slices[1].is_primary = false;
		}
		gpu_batch_scissor_push(0.0, clip_top, zmc.width, clip_bot - clip_top);
		draw_tab_slices(snap, slices, n_slices, bg_rgb, fg_rgb);
		gpu_batch_scissor_pop();
	}

	render_header(live_pos, bg_rgb, fg_rgb);
	render_bottom_bar(snap, fg_rgb);
	if (snap) async_snap_release_lists(snap);
}

bool ui_pivot_wants_frame(void) {
	if (ztd_nav_page() != GPU_PAGE_PIVOT || ui_boards_covers_screen()) return false;
	return g_piv_snapping || g_tab_flinging ||
	       (!g_piv_dragging && fabs(g_piv_squish) > 0.002) ||
	       (g_press_row >= 0 && (fabs(g_press_val - g_press_to) > 0.005 || g_press_to == 0.0));
}

void ui_pivot_step_frame(void) {
	if (ztd_nav_page() != GPU_PAGE_PIVOT || ui_boards_covers_screen()) {
		g_piv_snapping = false;
		g_tab_flinging = false;
		perf_mark_steady_scroll(false);
		return;
	}
	uint64_t now_us = platform_now_us();

	if (g_piv_snapping) {
		double t = (double)(now_us - g_piv_snap_start_us) / (g_piv_snap_ms * 1000.0);
		if (t >= 1.0) {
			g_piv_snapping = false;
			g_piv_idx = mod_pos(g_piv_idx + g_piv_snap_step, PIV_TAB_COUNT);
			g_piv_offset = 0.0;
			g_piv_snap_step = 0;
		} else {
			double e = zb_swivel_ease(t, 1);
			g_piv_offset = g_piv_snap_from + (g_piv_snap_to - g_piv_snap_from) * e;
		}
	}
	if (g_tab_flinging) {
		double dt = (g_fling_us > 0 && now_us > g_fling_us) ? (double)(now_us - g_fling_us) / 1000000.0 : 0.016;
		if (dt < 0.001) dt = 0.001;
		else if (dt > 0.05) dt = 0.05;
		g_fling_us = now_us;
		g_tab_scroll[g_piv_idx] += g_tab_vel_y[g_piv_idx] * dt;
		struct ztd_lists_snap *snap = async_snap_acquire_lists();
		double ms = max_scroll_for_count(tab_count_from_snap(snap, g_piv_idx));
		async_snap_release_lists(snap);
		if (g_tab_scroll[g_piv_idx] < 0.0) {
			g_piv_squish = fmin(0.85, g_piv_squish + fabs(g_tab_vel_y[g_piv_idx]) / 2600.0);
			g_tab_scroll[g_piv_idx] = 0.0;
			g_tab_vel_y[g_piv_idx] = 0.0;
			g_tab_flinging = false;
			g_piv_squish_us = now_us;
		} else if (g_tab_scroll[g_piv_idx] > ms) {
			g_piv_squish = fmax(-0.85, g_piv_squish - fabs(g_tab_vel_y[g_piv_idx]) / 2600.0);
			g_tab_scroll[g_piv_idx] = ms;
			g_tab_vel_y[g_piv_idx] = 0.0;
			g_tab_flinging = false;
			g_piv_squish_us = now_us;
		} else {
			g_tab_vel_y[g_piv_idx] *= exp(-4.8 * dt);
			if (fabs(g_tab_vel_y[g_piv_idx]) < 12.0) {
				g_tab_vel_y[g_piv_idx] = 0.0;
				g_tab_flinging = false;
			}
		}
	}
	if (!g_piv_dragging && fabs(g_piv_squish) > 0.002) {
		double dt = (g_piv_squish_us > 0 && now_us > g_piv_squish_us) ? (double)(now_us - g_piv_squish_us) / 1000000.0 : 0.016;
		if (dt < 0.001) dt = 0.001;
		else if (dt > 0.05) dt = 0.05;
		g_piv_squish_us = now_us;
		double acc = -120.0 * g_piv_squish - 14.0 * g_piv_squish_vel;
		g_piv_squish_vel += acc * dt;
		g_piv_squish += g_piv_squish_vel * dt;
		if (fabs(g_piv_squish) < 0.003 && fabs(g_piv_squish_vel) < 0.02) {
			g_piv_squish = 0.0;
			g_piv_squish_vel = 0.0;
		}
	}
	if (g_press_row >= 0) {
		g_press_val = ui_tilt_ease((double)g_press_start_us / 1000.0, (double)now_us / 1000.0, g_press_from, g_press_to);
		if (fabs(g_press_val - g_press_to) <= 0.005 && g_press_to == 0.0) {
			g_press_row = -1;
			g_press_val = 0.0;
		}
	}
	perf_mark_steady_scroll(g_tab_flinging || g_piv_dragging || g_piv_snapping);
}

static void start_piv_snap(int step) {
	g_piv_snapping = true;
	g_piv_snap_from = g_piv_offset;
	g_piv_snap_step = step;
	if (step > 0) g_piv_snap_to = -(double)zmc.width;
	else if (step < 0) g_piv_snap_to = (double)zmc.width;
	else g_piv_snap_to = 0.0;
	g_piv_snap_start_us = platform_now_us();
	perf_mark_steady_scroll(true);
	ztd_frame_sync();
}

static void activate_piv_row(int tab, int row) {
	struct ztd_lists_snap *snap = async_snap_acquire_lists();
	if (!snap) return;

	if (tab == 0 && row >= 0 && row < snap->n_dms && snap->dms) {
		char cid[32], title[128];
		snprintf(cid, sizeof(cid), "%s", snap->dms[row].id);
		snprintf(title, sizeof(title), "%s", snap->dms[row].name[0] ? snap->dms[row].name : snap->dms[row].recipient_name);
		async_snap_release_lists(snap);
		zmc_haptic("click");
		ui_chat_open(cid, title, true);
		return;
	}
	if (tab == 1 && row >= 0 && row < snap->n_guilds && snap->guilds) {
		snprintf(g_app.active_guild_id, sizeof(g_app.active_guild_id), "%s", snap->guilds[row].id);
		snprintf(g_app.active_guild_name, sizeof(g_app.active_guild_name), "%s", snap->guilds[row].name);
		async_snap_release_lists(snap);
		zmc_haptic("click");
		async_snap_set_active_guild(g_app.active_guild_id);
		rest_fetch_guild_channels_async(g_app.active_guild_id);
		ztd_nav_go(GPU_PAGE_GUILD_CHANNELS, 1);
		return;
	}
	if (tab == 2 && row >= 0 && row < snap->n_friends && snap->friends && snap->dms) {
		const char *fid = snap->friends[row].id;
		char dm_id[32] = "";
		char title[96] = "";
		for (int i = 0; i < snap->n_dms; i++) {
			if (strcmp(snap->dms[i].recipient_id, fid) == 0) {
				snprintf(dm_id, sizeof(dm_id), "%s", snap->dms[i].id);
				display_name_pick(snap->friends[row].global_name, snap->friends[row].username, title, sizeof(title));
				break;
			}
		}
		async_snap_release_lists(snap);
		zmc_haptic("tap");
		if (dm_id[0]) ui_chat_open(dm_id, title, true);
		return;
	}
	async_snap_release_lists(snap);
}

bool ui_pivot_touch(int phase, int id, double x, double y, uint32_t time) {
	if (phase == 0 && y >= zmc.height - ZTD_BOTTOM_BAR_H) {
		double set_cx = zmc.width - ZMC_MARGIN - 20.0;
		double mnt_cx = set_cx - 48.0;
		if (fabs(x - set_cx) <= 24.0) {
			zmc_haptic("tap");
			rest_fetch_my_profile_async();
			ztd_nav_go(GPU_PAGE_SETTINGS, 1);
			return true;
		}
		if (fabs(x - mnt_cx) <= 24.0) {
			zmc_haptic("tap");
			async_db_mentions_mark_read();
			ztd_nav_go(GPU_PAGE_MENTIONS, 1);
			return true;
		}
		return true;
	}

	if (phase == 0) {
		g_tab_flinging = false;
		if (g_piv_snapping) {
			g_piv_snapping = false;
			double live_off = g_piv_offset;
			if (fabs(live_off) > zmc.width * 0.5) {
				int s = live_off < 0.0 ? 1 : -1;
				g_piv_idx = mod_pos(g_piv_idx + s, PIV_TAB_COUNT);
				live_off += (s > 0 ? (double)zmc.width : -(double)zmc.width);
			}
			g_piv_offset = live_off;
		}
		g_piv_dragging = true;
		g_piv_drag_id = id;
		g_piv_axis = 0;
		g_down_x = g_last_x = x;
		g_down_y = g_last_y = y;
		g_down_off = g_piv_offset;
		g_down_scroll = g_tab_scroll[g_piv_idx];
		g_vel_x = 0.0;
		g_tab_vel_y[g_piv_idx] = 0.0;
		g_piv_squish = 0.0;
		g_piv_squish_vel = 0.0;
		g_last_t = time;
		g_moved = false;
		if (y >= piv_header_h() && y < zmc.height - ZTD_BOTTOM_BAR_H) {
			double ly = y - piv_header_h() + g_tab_scroll[g_piv_idx];
			int row = (int)(ly / PIV_ROW_H);
			struct ztd_lists_snap *snap = async_snap_acquire_lists();
			int n = tab_count_from_snap(snap, g_piv_idx);
			async_snap_release_lists(snap);
			if (row >= 0 && row < n) {
				g_press_row = row;
				g_press_tab = g_piv_idx;
				g_press_fx = fmax(0.0, fmin(1.0, x / fmax(1.0, (double)zmc.width)));
				g_press_fy = fmax(0.0, fmin(1.0, fmod(ly, PIV_ROW_H) / PIV_ROW_H));
				g_press_from = g_press_val;
				g_press_to = 1.0;
				g_press_start_us = platform_now_us();
			}
		}
		perf_mark_steady_scroll(true);
		ztd_frame_sync();
		return true;
	}

	if (!g_piv_dragging || id != g_piv_drag_id) return true;
	if (phase == 1) {
		double dx = x - g_down_x;
		double dy = y - g_down_y;
		double dt_ms = (time > g_last_t) ? (double)(time - g_last_t) : 16.0;
		if (dt_ms < 4.0) dt_ms = 4.0;
		else if (dt_ms > 80.0) dt_ms = 80.0;
		if (g_piv_axis == 0 && (fabs(dx) > 9.0 || fabs(dy) > 9.0)) {
			g_moved = true;
			g_piv_axis = (fabs(dx) >= fabs(dy) * 0.9 || g_down_y < piv_header_h()) ? 1 : 2;
			if (g_press_row >= 0) {
				g_press_from = g_press_val;
				g_press_to = 0.0;
				g_press_start_us = platform_now_us();
			}
		}
		if (g_piv_axis == 1) {
			double iv = ((x - g_last_x) / dt_ms) * 1000.0;
			g_vel_x = g_vel_x * 0.35 + iv * 0.65;
			double off = g_down_off + dx;
			while (off <= -(double)zmc.width) {
				g_piv_idx = mod_pos(g_piv_idx + 1, PIV_TAB_COUNT);
				off += (double)zmc.width;
				g_down_off += (double)zmc.width;
			}
			while (off >= (double)zmc.width) {
				g_piv_idx = mod_pos(g_piv_idx - 1, PIV_TAB_COUNT);
				off -= (double)zmc.width;
				g_down_off -= (double)zmc.width;
			}
			g_piv_offset = off;
			ztd_frame_sync();
		} else if (g_piv_axis == 2) {
			double iv = -((y - g_last_y) / dt_ms) * 1000.0;
			g_tab_vel_y[g_piv_idx] = g_tab_vel_y[g_piv_idx] * 0.4 + iv * 0.6;
			double s = g_down_scroll - dy;
			struct ztd_lists_snap *snap = async_snap_acquire_lists();
			double ms = max_scroll_for_count(tab_count_from_snap(snap, g_piv_idx));
			async_snap_release_lists(snap);
			if (s < 0.0) {
				g_piv_squish = fmin(1.0, -s / 180.0);
				s = 0.0;
			} else if (s > ms) {
				g_piv_squish = fmax(-1.0, -(s - ms) / 180.0);
				s = ms;
			} else {
				g_piv_squish = 0.0;
			}
			g_tab_scroll[g_piv_idx] = s;
			ztd_frame_sync();
		}
		g_last_x = x;
		g_last_y = y;
		g_last_t = time;
		return true;
	}

	g_piv_dragging = false;
	if (g_press_row >= 0) {
		g_press_from = g_press_val;
		g_press_to = 0.0;
		g_press_start_us = platform_now_us();
	}
	if (fabs(g_piv_squish) > 0.002) {
		g_piv_squish_us = platform_now_us();
		g_piv_squish_vel = 0.0;
	}
	if (g_piv_axis == 1) {
		double thr = zmc.width * 0.25;
		int step = 0;
		if (g_piv_offset < -thr || g_vel_x < -300.0) step = 1;
		else if (g_piv_offset > thr || g_vel_x > 300.0) step = -1;
		start_piv_snap(step);
		return true;
	}
	if (g_piv_axis == 2 && fabs(g_tab_vel_y[g_piv_idx]) > 40.0) {
		g_tab_flinging = true;
		g_fling_us = platform_now_us();
		perf_mark_steady_scroll(true);
		ztd_frame_sync();
		return true;
	}
	perf_mark_steady_scroll(false);
	ztd_frame_sync();
	if (phase == 2 && !g_moved) {
		ensure_label_metrics();
		if (g_down_y < piv_header_h()) {
			if (g_down_x > ZMC_MARGIN + g_lbl_w[g_piv_idx] + 10.0) {
				start_piv_snap(1);
			}
			return true;
		}
		double ly = g_down_y - piv_header_h() + g_tab_scroll[g_piv_idx];
		int row = (int)(ly / PIV_ROW_H);
		activate_piv_row(g_piv_idx, row);
	}
	return true;
}

void ui_pivot_on_enter(void) {
	ztd_frame_sync();
}

void ui_pivot_on_leave(void) {
	g_tab_flinging = false;
	g_piv_snapping = false;
	g_piv_dragging = false;
	perf_mark_steady_scroll(false);
}

void ui_pivot_resized(void) {
	g_lbl_scale = 0;
	g_lbl_cycle_w = 0.0;
	ztd_frame_sync();
}

bool ui_pivot_back(void) {
	if (g_piv_idx != 0) {
		ztd_pivot_set_tab(0);
		ztd_frame_sync();
		return true;
	}
	return false;
}
