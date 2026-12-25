#include "ztdiscord.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define MAX_CHAT_MSGS 80

static struct ztd_message g_msgs[MAX_CHAT_MSGS];
static int g_n_msgs = 0;

static char g_composer[ZTD_MAX_COMPOSER];
static bool g_composer_focused = false;
static char g_reply_id[32];
static char g_reply_author[96];
static char g_edit_id[32];

static bool g_menu_open = false;
static int g_menu_idx = -1;
static double g_menu_y = 200;

static cairo_surface_t *g_hdr_surf = NULL;
static unsigned g_hdr_rev = 1;
static int g_hdr_w = 0, g_hdr_scale = 0, g_hdr_theme = -1;
static uint32_t g_hdr_accent = 0;
static char g_hdr_title[128];

static cairo_surface_t *g_comp_surf = NULL;
static unsigned g_comp_rev = 1;
static int g_comp_w = 0, g_comp_h = 0, g_comp_scale = 0, g_comp_theme = -1;
static uint32_t g_comp_accent = 0;
static char g_comp_text_cache[ZTD_MAX_COMPOSER];
static char g_comp_mode_cache[128];
static char g_comp_typing_cache[128];
static bool g_comp_focus_cache = false;

static double composer_overlay_h(void) {
	double h = ZTD_COMPOSER_H;
	if (g_reply_id[0] || g_edit_id[0]) h += 28;
	char typ[128];
	if (store_get_typing(g_app.active_channel_id, typ, sizeof(typ))) h += 20;
	return h;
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

static void draw_chat_bubble(cairo_t *cr, int idx, double *y_io, const char *my_id) {
	const struct ztd_message *m = &g_msgs[idx];
	bool mine = (my_id[0] && strcmp(my_id, m->author_id) == 0);
	double max_w = fmin(zmc.width - 2 * ZMC_MARGIN - 24, zmc.width * 0.78);
	double pad_x = 12, pad_y = 8;

	char hhmm[16];
	format_msg_hhmm(m->timestamp, m->id, hhmm, sizeof(hhmm));
	char meta[140];
	snprintf(meta, sizeof(meta), "%s  %s%s", m->author_name, hhmm, m->edited_at[0] ? " (edited)" : "");

	double text_w = max_w - pad_x * 2;
	double meta_w = zmc_text_width(meta, FONT_SEMIBOLD, 11.5);
	double body_w = zmc_text_width(m->content, FONT_REGULAR, 14.5);
	double bubble_w = fmin(max_w, fmax(meta_w, body_w) + pad_x * 2 + 4);
	if (bubble_w < 110) bubble_w = 110;

	cairo_surface_t *tmp = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
	cairo_t *tcr = cairo_create(tmp);
	double content_end = zmc_text(tcr, m->content[0] ? m->content : " ", FONT_REGULAR, 14.5, 0, 0, text_w);
	cairo_destroy(tcr);
	cairo_surface_destroy(tmp);
	if (content_end < 18) content_end = 18;

	double reply_h = m->reply_preview[0] ? 20 : 0;
	double bubble_h = pad_y + 18 + reply_h + content_end + pad_y;
	double bx = mine ? (zmc.width - ZMC_MARGIN - bubble_w) : ZMC_MARGIN;
	double by = *y_io;

	if (mine) {
		zmc_set_rgb(cr, zmc.accent);
	} else if (zmc.theme == ZMC_THEME_LIGHT) {
		cairo_set_source_rgb(cr, 0.90, 0.90, 0.90);
	} else {
		cairo_set_source_rgb(cr, 0.16, 0.16, 0.16);
	}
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

	if (mine) cairo_set_source_rgb(cr, 1, 1, 1);
	else zmc_fg(cr);
	zmc_text(cr, m->content[0] ? m->content : " ", FONT_REGULAR, 14.5, bx + pad_x, ty, bubble_w - pad_x * 2);

	zmc_add_hit(bx, by, bubble_w, bubble_h, ACT_MSG_ROW, idx);
	*y_io = by + bubble_h + 10;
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
		if (!dup && g_msgs[i].author_name[0]) {
			snprintf(seen[nseen++], sizeof(seen[0]), "%s", g_msgs[i].author_name);
		}
	}
	if (nseen > 0) {
		cairo_set_source_rgb(cr, 0.56, 0.56, 0.56);
		zmc_text(cr, "RECENT PARTICIPANTS", FONT_SEMIBOLD, 11.5, ZMC_MARGIN, y + 6, 0);
		y += 28;
		for (int i = 0; i < nseen; i++) {
			y = zmc_entry(cr, y, seen[i], "", ACT_NONE, 0);
		}
	}
	return y + 24;
}

double ui_chat_render(cairo_t *cr, int page) {
	if (page == PAGE_MEMBERS) return render_members_page(cr);

	g_n_msgs = store_get_messages(g_app.active_channel_id, g_msgs, MAX_CHAT_MSGS);
	struct ztd_config cfg = config_snapshot();
	double y = ZTD_CHAT_HDR_H + 10;

	if (g_n_msgs == 0) {
		cairo_set_source_rgb(cr, 0.58, 0.58, 0.58);
		zmc_text(cr, "No messages cached yet.", FONT_SEMILIGHT, 18, ZMC_MARGIN, y + 20, zmc.width - 2 * ZMC_MARGIN);
		y += 120;
	} else {
		for (int i = 0; i < g_n_msgs; i++) {
			draw_chat_bubble(cr, i, &y, cfg.user_id);
		}
	}

	if (g_app.force_scroll_end) {
		g_app.force_scroll_end = false;
		zmc_scroll_end();
	}

	if (g_menu_open && g_menu_idx >= 0 && g_menu_idx < g_n_msgs) {
		static const char *const items_own[4] = { "reply", "edit", "delete", "copy" };
		static const char *const items_other[2] = { "reply", "copy" };
		bool mine = (cfg.user_id[0] && strcmp(cfg.user_id, g_msgs[g_menu_idx].author_id) == 0);
		if (mine) zmc_menu(cr, g_menu_y, items_own, 4, ACT_MENU_PICK, ACT_MENU_CANCEL);
		else zmc_menu(cr, g_menu_y, items_other, 2, ACT_MENU_PICK, ACT_MENU_CANCEL);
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
		g_hdr_w = pw;
		g_hdr_scale = scale;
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

	double mx = zmc.width - ZMC_MARGIN - 20;
	double my = ZTD_CHAT_HDR_H * 0.5;
	cairo_set_line_width(cr, 1.6);
	cairo_arc(cr, mx, my, 17, 0, 2 * M_PI);
	cairo_stroke(cr);
	cairo_arc(cr, mx, my - 4, 4, 0, 2 * M_PI);
	cairo_stroke(cr);
	cairo_arc(cr, mx, my + 8, 7, M_PI, 2 * M_PI);
	cairo_stroke(cr);

	cairo_destroy(cr);
	g_hdr_rev++;
	g_hdr_theme = zmc.theme;
	g_hdr_accent = zmc.accent;
	snprintf(g_hdr_title, sizeof(g_hdr_title), "%s", g_app.active_channel_title);
}

static void redraw_composer_surface(const char *typing, const char *mode) {
	int scale = zmc.scale > 0 ? zmc.scale : 1;
	double ch = composer_overlay_h();
	int pw = zmc.width * scale;
	int ph = (int)(ch * scale);
	if (pw <= 0 || ph <= 0) return;
	if (!g_comp_surf || g_comp_w != pw || g_comp_h != ph || g_comp_scale != scale) {
		if (g_comp_surf) cairo_surface_destroy(g_comp_surf);
		g_comp_surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
		g_comp_w = pw;
		g_comp_h = ph;
		g_comp_scale = scale;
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

	double box_x = ZMC_MARGIN;
	double box_y = y + 9;
	double box_w = zmc.width - ZMC_MARGIN * 2 - 50;
	double box_h = 40;
	if (g_composer_focused) {
		cairo_set_source_rgb(cr, 1, 1, 1);
	} else if (zmc.theme == ZMC_THEME_LIGHT) {
		cairo_set_source_rgb(cr, 1, 1, 1);
	} else {
		cairo_set_source_rgb(cr, 0.18, 0.18, 0.18);
	}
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

	double sx = zmc.width - ZMC_MARGIN - 20;
	double sy = box_y + box_h * 0.5;
	zmc_set_rgb(cr, zmc.accent);
	cairo_arc(cr, sx, sy, 18, 0, 2 * M_PI);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_move_to(cr, sx - 6, sy - 7);
	cairo_line_to(cr, sx + 8, sy);
	cairo_line_to(cr, sx - 6, sy + 7);
	cairo_close_path(cr);
	cairo_fill(cr);

	cairo_destroy(cr);
	g_comp_rev++;
	g_comp_theme = zmc.theme;
	g_comp_accent = zmc.accent;
	g_comp_focus_cache = g_composer_focused;
	snprintf(g_comp_text_cache, sizeof(g_comp_text_cache), "%s", g_composer);
	snprintf(g_comp_mode_cache, sizeof(g_comp_mode_cache), "%s", mode ? mode : "");
	snprintf(g_comp_typing_cache, sizeof(g_comp_typing_cache), "%s", typing ? typing : "");
}

void ui_chat_overlay(int page) {
	if (page != PAGE_CHAT) return;
	int scale = zmc.scale > 0 ? zmc.scale : 1;
	if (!g_hdr_surf || g_hdr_w != zmc.width * scale || g_hdr_scale != scale ||
	    g_hdr_theme != zmc.theme || g_hdr_accent != zmc.accent ||
	    strcmp(g_hdr_title, g_app.active_channel_title) != 0) {
		zmc_list_lock(true);
		redraw_hdr_surface();
		zmc_list_lock(false);
	}
	if (g_hdr_surf) {
		double hc[4][3] = {
			{ 0, 0, 0 },
			{ zmc.width, 0, 0 },
			{ 0, ZTD_CHAT_HDR_H, 0 },
			{ zmc.width, ZTD_CHAT_HDR_H, 0 },
		};
		zmc_gpu_quad(g_hdr_surf, g_hdr_rev, hc, 1.0);
	}

	char typing[128] = "";
	store_get_typing(g_app.active_channel_id, typing, sizeof(typing));
	char mode[128] = "";
	if (g_edit_id[0]) snprintf(mode, sizeof(mode), "Editing message");
	else if (g_reply_id[0]) snprintf(mode, sizeof(mode), "Replying to %s", g_reply_author);

	double ch = composer_overlay_h();
	if (!g_comp_surf || g_comp_w != zmc.width * scale || g_comp_h != (int)(ch * scale) ||
	    g_comp_scale != scale || g_comp_theme != zmc.theme || g_comp_accent != zmc.accent ||
	    g_comp_focus_cache != g_composer_focused ||
	    strcmp(g_comp_text_cache, g_composer) != 0 ||
	    strcmp(g_comp_mode_cache, mode) != 0 ||
	    strcmp(g_comp_typing_cache, typing) != 0) {
		zmc_list_lock(true);
		redraw_composer_surface(typing, mode);
		zmc_list_lock(false);
	}
	if (g_comp_surf) {
		double y0 = zmc.height - ch;
		double cc[4][3] = {
			{ 0, y0, 0 },
			{ zmc.width, y0, 0 },
			{ 0, zmc.height, 0 },
			{ zmc.width, zmc.height, 0 },
		};
		zmc_gpu_quad(g_comp_surf, g_comp_rev, cc, 1.0);
	}
}

static void submit_composer(void) {
	if (!g_composer[0] || !g_app.active_channel_id[0]) return;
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
		if (x <= 58) {
			zmc_haptic("tap");
			ui_chat_back();
			return true;
		}
		if (x >= zmc.width - 60) {
			zmc_haptic("tap");
			zmc_go(PAGE_MEMBERS, 1);
			return true;
		}
		return true;
	}

	double ch = composer_overlay_h();
	double y0 = zmc.height - ch;
	if (y >= y0) {
		if ((g_reply_id[0] || g_edit_id[0]) && y < zmc.height - ZTD_COMPOSER_H) {
			if (x >= zmc.width - 52) {
				g_reply_id[0] = g_reply_author[0] = g_edit_id[0] = '\0';
				ui_chat_invalidate_overlay();
				zmc_redraw();
			}
			return true;
		}
		if (x >= zmc.width - ZMC_MARGIN - 44) {
			zmc_haptic("tap");
			submit_composer();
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
	if (action == ACT_MENU_CANCEL) {
		g_menu_open = false;
		zmc_redraw();
		return;
	}
	if (action == ACT_MENU_PICK && g_menu_open && g_menu_idx >= 0 && g_menu_idx < g_n_msgs) {
		struct ztd_config cfg = config_snapshot();
		struct ztd_message *m = &g_msgs[g_menu_idx];
		bool mine = (cfg.user_id[0] && strcmp(cfg.user_id, m->author_id) == 0);
		g_menu_open = false;
		if (mine) {
			if (arg == 0) {
				snprintf(g_reply_id, sizeof(g_reply_id), "%s", m->id);
				snprintf(g_reply_author, sizeof(g_reply_author), "%s", m->author_name);
				g_edit_id[0] = '\0';
				g_composer_focused = true;
				zmc_keyboard(true);
				zmc_osk_box(zmc.height);
			} else if (arg == 1) {
				snprintf(g_edit_id, sizeof(g_edit_id), "%s", m->id);
				snprintf(g_composer, sizeof(g_composer), "%s", m->content);
				g_reply_id[0] = g_reply_author[0] = '\0';
				g_composer_focused = true;
				zmc_keyboard(true);
				zmc_osk_box(zmc.height);
			} else if (arg == 2) {
				rest_delete_async(g_app.active_channel_id, m->id);
			} else if (arg == 3) {
				platform_copy_text(m->content);
			}
		} else {
			if (arg == 0) {
				snprintf(g_reply_id, sizeof(g_reply_id), "%s", m->id);
				snprintf(g_reply_author, sizeof(g_reply_author), "%s", m->author_name);
				g_edit_id[0] = '\0';
				g_composer_focused = true;
				zmc_keyboard(true);
				zmc_osk_box(zmc.height);
			} else if (arg == 1) {
				platform_copy_text(m->content);
			}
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
	if (action != ACT_MSG_ROW || arg < 0 || arg >= g_n_msgs) return false;
	zmc_haptic("heavy");
	g_menu_open = true;
	g_menu_idx = arg;
	g_menu_y = fmax(ZTD_CHAT_HDR_H + 16, fmin(zmc.height - 260.0, zmc.down_y - 30.0));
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
	if (g_menu_open) {
		g_menu_open = false;
		zmc_redraw();
		return true;
	}
	if (g_composer_focused) {
		g_composer_focused = false;
		zmc_keyboard(false);
		ui_chat_invalidate_overlay();
		zmc_present();
		return true;
	}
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
	g_comp_w = 0;
}
