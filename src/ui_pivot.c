#include "ztdiscord.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define MAX_LIST_ITEMS 256

static struct ztd_channel g_dms[MAX_LIST_ITEMS];
static int g_n_dms = 0;
static struct ztd_guild g_guilds[MAX_LIST_ITEMS];
static int g_n_guilds = 0;
static struct ztd_channel g_gchans[MAX_LIST_ITEMS];
static int g_n_gchans = 0;
static struct ztd_user g_friends[MAX_LIST_ITEMS];
static int g_n_friends = 0;
static uint64_t g_snap_rev = 0;
static char g_snap_guild_id[32];

static cairo_surface_t *g_bar_surf = NULL;
static unsigned g_bar_rev = 1;
static int g_bar_w = 0, g_bar_scale = 0;
static uint64_t g_bar_data_rev = 0;
static uint32_t g_bar_accent = 0;
static int g_bar_theme = -1;

static void refresh_lists_if_needed(void) {
	uint64_t rev = store_revision() ^ (media_revision() << 32);
	if (rev == g_snap_rev && strcmp(g_snap_guild_id, g_app.active_guild_id) == 0) return;
	zmc_list_lock(true);
	g_n_dms = store_get_dms(g_dms, MAX_LIST_ITEMS);
	g_n_guilds = store_get_guilds(g_guilds, MAX_LIST_ITEMS);
	g_n_friends = store_get_friends(g_friends, MAX_LIST_ITEMS);
	if (g_app.active_guild_id[0]) {
		g_n_gchans = store_get_guild_channels(g_app.active_guild_id, g_gchans, MAX_LIST_ITEMS);
	} else {
		g_n_gchans = 0;
	}
	snprintf(g_snap_guild_id, sizeof(g_snap_guild_id), "%s", g_app.active_guild_id);
	g_snap_rev = rev;
	zmc_list_lock(false);
}

static void draw_app_glyph(cairo_t *cr, double x, double y, double s) {
	zmc_set_rgb(cr, zmc.accent);
	cairo_rectangle(cr, x, y, s, s * 0.72);
	cairo_fill(cr);
	cairo_move_to(cr, x + s * 0.16, y + s * 0.72);
	cairo_line_to(cr, x + s * 0.16, y + s * 0.94);
	cairo_line_to(cr, x + s * 0.42, y + s * 0.72);
	cairo_close_path(cr);
	cairo_fill(cr);
	zmc_bg(cr);
	cairo_rectangle(cr, x + s * 0.23, y + s * 0.24, s * 0.18, s * 0.18);
	cairo_rectangle(cr, x + s * 0.59, y + s * 0.24, s * 0.18, s * 0.18);
	cairo_fill(cr);
}

static void utf8_initial(const char *s, char out[8]) {
	if (!s || !s[0]) {
		out[0] = '#';
		out[1] = '\0';
		return;
	}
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

static void draw_avatar_box(cairo_t *cr, const char *kind, const char *id, const char *hash,
                            const char *name, double x, double y, double sz) {
	if (media_draw_avatar(cr, kind, id, hash, x, y, sz)) return;
	if (zmc.theme == ZMC_THEME_LIGHT) cairo_set_source_rgb(cr, 0.84, 0.84, 0.84);
	else cairo_set_source_rgb(cr, 0.18, 0.18, 0.18);
	cairo_rectangle(cr, x, y, sz, sz);
	cairo_fill(cr);
	char init[8];
	utf8_initial(name, init);
	zmc_fg(cr);
	zmc_text_centred(cr, init, FONT_SEMILIGHT, sz * 0.44, x + sz * 0.5, y + sz * 0.22);
}

static void draw_status_dot(cairo_t *cr, const char *status, double x, double y, double sz) {
	if (strcmp(status, "online") == 0) zmc_set_rgb(cr, 0x23A55A);
	else if (strcmp(status, "idle") == 0) zmc_set_rgb(cr, 0xF0B232);
	else if (strcmp(status, "dnd") == 0) zmc_set_rgb(cr, 0xF23F43);
	else cairo_set_source_rgb(cr, 0.48, 0.48, 0.48);
	cairo_rectangle(cr, x, y, sz, sz);
	cairo_fill(cr);
}

static void draw_dm_row(cairo_t *cr, int row) {
	if (row < 0 || row >= g_n_dms) return;
	const struct ztd_channel *c = &g_dms[row];
	const char *title = c->name[0] ? c->name : (c->recipient_name[0] ? c->recipient_name : "Direct Message");
	draw_avatar_box(cr, "avatars", c->recipient_id, c->recipient_avatar, title, ZMC_MARGIN, 10, 48);

	zmc_fg(cr);
	zmc_text_line(cr, title, FONT_SEMILIGHT, 19, ZMC_MARGIN + 60, 12, zmc.width - ZMC_MARGIN * 2 - 108);

	if (c->last_message_id[0]) {
		char hhmm[16];
		format_msg_hhmm(NULL, c->last_message_id, hhmm, sizeof(hhmm));
		cairo_set_source_rgb(cr, 0.55, 0.55, 0.55);
		double tw = zmc_text_width(hhmm, FONT_REGULAR, 11.5);
		zmc_text(cr, hhmm, FONT_REGULAR, 11.5, zmc.width - ZMC_MARGIN - tw, 16, 0);
	}

	cairo_set_source_rgb(cr, 0.58, 0.58, 0.58);
	zmc_text_line(cr, c->type == 3 ? "group chat" : "direct message",
		FONT_REGULAR, 12.5, ZMC_MARGIN + 60, 38, zmc.width - ZMC_MARGIN * 2 - 108);

	if (c->unread_count > 0) {
		char badge[16];
		snprintf(badge, sizeof(badge), "%d", c->unread_count > 99 ? 99 : c->unread_count);
		double bw = fmax(22.0, zmc_text_width(badge, FONT_SEMIBOLD, 11) + 10);
		double bx = zmc.width - ZMC_MARGIN - bw;
		zmc_set_rgb(cr, zmc.accent);
		cairo_rectangle(cr, bx, 36, bw, 18);
		cairo_fill(cr);
		cairo_set_source_rgb(cr, 1, 1, 1);
		zmc_text_centred(cr, badge, FONT_SEMIBOLD, 11, bx + bw * 0.5, 38);
	}
}

static bool hit_dm_row(int row, double x, double y, struct zmc_hit *hit) {
	(void)x; (void)y;
	if (row < 0 || row >= g_n_dms) return false;
	*hit = (struct zmc_hit){ .x = 0, .y = 0, .w = zmc.width, .h = 68, .action = ACT_OPEN_DM, .arg = row };
	return true;
}

static void draw_guild_row(cairo_t *cr, int row) {
	if (row < 0 || row >= g_n_guilds) return;
	const struct ztd_guild *g = &g_guilds[row];
	draw_avatar_box(cr, "icons", g->id, g->icon, g->name, ZMC_MARGIN, 10, 48);
	zmc_fg(cr);
	zmc_text_line(cr, g->name, FONT_SEMILIGHT, 19, ZMC_MARGIN + 60, 20, zmc.width - ZMC_MARGIN * 2 - 64);
}

static bool hit_guild_row(int row, double x, double y, struct zmc_hit *hit) {
	(void)x; (void)y;
	if (row < 0 || row >= g_n_guilds) return false;
	*hit = (struct zmc_hit){ .x = 0, .y = 0, .w = zmc.width, .h = 68, .action = ACT_OPEN_GUILD, .arg = row };
	return true;
}

static void draw_gchan_row(cairo_t *cr, int row) {
	if (row < 0 || row >= g_n_gchans) return;
	const struct ztd_channel *c = &g_gchans[row];
	char title[140];
	snprintf(title, sizeof(title), "# %s", c->name[0] ? c->name : "channel");
	zmc_fg(cr);
	zmc_text_line(cr, title, FONT_SEMILIGHT, 19, ZMC_MARGIN, 10, zmc.width - ZMC_MARGIN * 2);
	if (c->topic[0]) {
		cairo_set_source_rgb(cr, 0.56, 0.56, 0.56);
		zmc_text_line(cr, c->topic, FONT_REGULAR, 12, ZMC_MARGIN, 36, zmc.width - ZMC_MARGIN * 2);
	}
}

static bool hit_gchan_row(int row, double x, double y, struct zmc_hit *hit) {
	(void)x; (void)y;
	if (row < 0 || row >= g_n_gchans) return false;
	*hit = (struct zmc_hit){ .x = 0, .y = 0, .w = zmc.width, .h = 60, .action = ACT_OPEN_CHANNEL, .arg = row };
	return true;
}

static void draw_friend_row(cairo_t *cr, int row) {
	if (row < 0 || row >= g_n_friends) return;
	const struct ztd_user *u = &g_friends[row];
	char name[96];
	display_name_pick(u->global_name, u->username, name, sizeof(name));
	draw_avatar_box(cr, "avatars", u->id, u->avatar, name, ZMC_MARGIN, 10, 48);
	draw_status_dot(cr, u->status, ZMC_MARGIN + 38, 48, 10);
	zmc_fg(cr);
	zmc_text_line(cr, name, FONT_SEMILIGHT, 19, ZMC_MARGIN + 60, 12, zmc.width - ZMC_MARGIN * 2 - 64);
	cairo_set_source_rgb(cr, 0.56, 0.56, 0.56);
	zmc_text_line(cr, u->status[0] ? u->status : "offline", FONT_REGULAR, 12.5,
		ZMC_MARGIN + 60, 38, zmc.width - ZMC_MARGIN * 2 - 64);
}

static bool hit_friend_row(int row, double x, double y, struct zmc_hit *hit) {
	(void)x; (void)y;
	if (row < 0 || row >= g_n_friends) return false;
	*hit = (struct zmc_hit){ .x = 0, .y = 0, .w = zmc.width, .h = 68, .action = ACT_OPEN_FRIEND, .arg = row };
	return true;
}

static double render_mentions_page(cairo_t *cr) {
	double y = zmc_header(cr, "mentions");
	struct ztd_mention items[64];
	int n = store_get_mentions(items, 64);
	if (n == 0) {
		cairo_set_source_rgb(cr, 0.58, 0.58, 0.58);
		zmc_text(cr, "No mentions yet.", FONT_SEMILIGHT, 18, ZMC_MARGIN, y + 12, zmc.width - 2 * ZMC_MARGIN);
		return y + 100;
	}
	for (int i = 0; i < n; i++) {
		char hhmm[16];
		format_msg_hhmm(items[i].timestamp, items[i].id, hhmm, sizeof(hhmm));
		char title[128];
		snprintf(title, sizeof(title), "%s  •  %s", items[i].author_name, hhmm);
		y = zmc_entry(cr, y, title, items[i].content, ACT_OPEN_MENTION, i);
	}
	return y + ZTD_BOTTOM_BAR_H + 16;
}

static double render_settings_page(cairo_t *cr) {
	double y = zmc_header(cr, "settings");
	struct ztd_config cfg = config_snapshot();
	char name[96];
	display_name_pick(cfg.global_name, cfg.username, name, sizeof(name));
	y = zmc_field(cr, y, "ACCOUNT", name);
	y = zmc_field(cr, y, "GATEWAY", g_app.gateway_connected ? "connected" : (g_app.gateway_status[0] ? g_app.gateway_status : "connecting..."));
	y = zmc_field(cr, y, "PLATFORM MODE", platform_ztos_live_tiles_enabled() ? "ztOS (Live Tiles + theme)" : "Standalone Linux (D-Bus + local config)");
	y = zmc_choice(cr, y, "theme", zmc.theme == ZMC_THEME_LIGHT ? "light" : "dark", ACT_TOGGLE_THEME);
	char acc[24];
	snprintf(acc, sizeof(acc), "#%06X", zmc.accent & 0xFFFFFFu);
	y = zmc_field(cr, y, "ACCENT", acc);
	y += 12;
	y = zmc_button(cr, ZMC_MARGIN, y, 160, "sign out", ACT_LOGOUT, 0);
	return y + 32;
}

double ui_pivot_render(cairo_t *cr, int page) {
	if (page == PAGE_MENTIONS) return render_mentions_page(cr);
	if (page == PAGE_SETTINGS) return render_settings_page(cr);

	refresh_lists_if_needed();
	double y = 0;

	if (page == PAGE_GUILD_CHANNELS) {
		y = zmc_header(cr, g_app.active_guild_name[0] ? g_app.active_guild_name : "channels");
		if (g_n_gchans == 0) {
			cairo_set_source_rgb(cr, 0.58, 0.58, 0.58);
			zmc_text(cr, "Loading channels...", FONT_SEMILIGHT, 18, ZMC_MARGIN, y + 12, zmc.width - 2 * ZMC_MARGIN);
			return y + 120;
		}
		struct zmc_list list = {
			.count = g_n_gchans,
			.row_h = 60,
			.revision = g_snap_rev,
			.draw_row = draw_gchan_row,
			.row_hit = hit_gchan_row,
		};
		return zmc_list(cr, y, &list) + ZTD_BOTTOM_BAR_H + 12;
	}

	if (page == PAGE_MESSAGES) {
		zmc.pivot_after = "friends";
		y = zmc_pivot_next(cr, "messages", "servers", ZMC_ACT_PIVOT, PAGE_SERVERS);
		draw_app_glyph(cr, zmc.width - ZMC_MARGIN - 20, 14, 18);
		if (g_n_dms == 0) {
			cairo_set_source_rgb(cr, 0.58, 0.58, 0.58);
			zmc_text(cr, g_app.gateway_connected ? "No direct messages yet." : "Syncing direct messages...",
				FONT_SEMILIGHT, 18, ZMC_MARGIN, y + 12, zmc.width - 2 * ZMC_MARGIN);
			return y + ZTD_BOTTOM_BAR_H + 120;
		}
		struct zmc_list list = {
			.count = g_n_dms,
			.row_h = 68,
			.revision = g_snap_rev,
			.draw_row = draw_dm_row,
			.row_hit = hit_dm_row,
		};
		return zmc_list(cr, y, &list) + ZTD_BOTTOM_BAR_H + 12;
	}

	if (page == PAGE_SERVERS) {
		zmc.pivot_after = "messages";
		y = zmc_pivot_next(cr, "servers", "friends", ZMC_ACT_PIVOT, PAGE_FRIENDS);
		draw_app_glyph(cr, zmc.width - ZMC_MARGIN - 20, 14, 18);
		if (g_n_guilds == 0) {
			cairo_set_source_rgb(cr, 0.58, 0.58, 0.58);
			zmc_text(cr, g_app.gateway_connected ? "No servers found." : "Syncing servers...",
				FONT_SEMILIGHT, 18, ZMC_MARGIN, y + 12, zmc.width - 2 * ZMC_MARGIN);
			return y + ZTD_BOTTOM_BAR_H + 120;
		}
		struct zmc_list list = {
			.count = g_n_guilds,
			.row_h = 68,
			.revision = g_snap_rev,
			.draw_row = draw_guild_row,
			.row_hit = hit_guild_row,
		};
		return zmc_list(cr, y, &list) + ZTD_BOTTOM_BAR_H + 12;
	}

	zmc.pivot_after = "servers";
	y = zmc_pivot_next(cr, "friends", "messages", ZMC_ACT_PIVOT, PAGE_MESSAGES);
	draw_app_glyph(cr, zmc.width - ZMC_MARGIN - 20, 14, 18);
	if (g_n_friends == 0) {
		cairo_set_source_rgb(cr, 0.58, 0.58, 0.58);
		zmc_text(cr, g_app.gateway_connected ? "No friends loaded yet." : "Syncing friends...",
			FONT_SEMILIGHT, 18, ZMC_MARGIN, y + 12, zmc.width - 2 * ZMC_MARGIN);
		return y + ZTD_BOTTOM_BAR_H + 120;
	}
	struct zmc_list list = {
		.count = g_n_friends,
		.row_h = 68,
		.revision = g_snap_rev,
		.draw_row = draw_friend_row,
		.row_hit = hit_friend_row,
	};
	return zmc_list(cr, y, &list) + ZTD_BOTTOM_BAR_H + 12;
}

static void redraw_bottom_bar_surface(void) {
	int scale = zmc.scale > 0 ? zmc.scale : 1;
	int pw = zmc.width * scale;
	int ph = (int)(ZTD_BOTTOM_BAR_H * scale);
	if (pw <= 0 || ph <= 0) return;
	if (!g_bar_surf || g_bar_w != pw || g_bar_scale != scale) {
		if (g_bar_surf) cairo_surface_destroy(g_bar_surf);
		g_bar_surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
		g_bar_w = pw;
		g_bar_scale = scale;
	}
	cairo_t *cr = cairo_create(g_bar_surf);
	cairo_scale(cr, scale, scale);
	if (zmc.theme == ZMC_THEME_LIGHT) cairo_set_source_rgb(cr, 0.94, 0.94, 0.94);
	else cairo_set_source_rgb(cr, 0.08, 0.08, 0.08);
	cairo_paint(cr);

	if (zmc.theme == ZMC_THEME_LIGHT) cairo_set_source_rgb(cr, 0.80, 0.80, 0.80);
	else cairo_set_source_rgb(cr, 0.22, 0.22, 0.22);
	cairo_set_line_width(cr, 1.0);
	cairo_move_to(cr, 0, 0.5);
	cairo_line_to(cr, zmc.width, 0.5);
	cairo_stroke(cr);

	struct ztd_config cfg = config_snapshot();
	char name[96];
	display_name_pick(cfg.global_name, cfg.username, name, sizeof(name));
	draw_avatar_box(cr, "avatars", cfg.user_id, cfg.avatar, name, ZMC_MARGIN, 11, 38);
	draw_status_dot(cr, g_app.gateway_connected ? (cfg.status[0] ? cfg.status : "online") : "offline",
		ZMC_MARGIN + 30, 41, 9);

	zmc_fg(cr);
	zmc_text_line(cr, name, FONT_SEMIBOLD, 14.5, ZMC_MARGIN + 48, 12, zmc.width - 170);
	cairo_set_source_rgb(cr, 0.58, 0.58, 0.58);
	const char *st = g_app.gateway_connected ? (cfg.status[0] ? cfg.status : "online") : (g_app.gateway_status[0] ? g_app.gateway_status : "connecting...");
	zmc_text_line(cr, st, FONT_REGULAR, 11.5, ZMC_MARGIN + 48, 32, zmc.width - 170);

	double set_cx = zmc.width - ZMC_MARGIN - 20;
	double mnt_cx = set_cx - 48;
	double cy = ZTD_BOTTOM_BAR_H * 0.5;
	double r = 17;

	zmc_fg(cr);
	cairo_set_line_width(cr, 1.6);
	cairo_arc(cr, mnt_cx, cy, r, 0, 2 * M_PI);
	cairo_stroke(cr);
	zmc_text_centred(cr, "@", FONT_SEMIBOLD, 15, mnt_cx, cy - 10);

	int unread = store_mentions_unread_count();
	if (unread > 0) {
		zmc_set_rgb(cr, zmc.accent);
		cairo_rectangle(cr, mnt_cx + 8, cy - 18, 10, 10);
		cairo_fill(cr);
	}

	zmc_fg(cr);
	cairo_set_line_width(cr, 1.6);
	cairo_arc(cr, set_cx, cy, r, 0, 2 * M_PI);
	cairo_stroke(cr);
	cairo_arc(cr, set_cx, cy, 4.5, 0, 2 * M_PI);
	cairo_stroke(cr);
	for (int i = 0; i < 6; i++) {
		double a = i * (M_PI / 3.0);
		cairo_move_to(cr, set_cx + cos(a) * 6.5, cy + sin(a) * 6.5);
		cairo_line_to(cr, set_cx + cos(a) * 9.5, cy + sin(a) * 9.5);
	}
	cairo_stroke(cr);

	cairo_destroy(cr);
	g_bar_rev++;
	g_bar_data_rev = store_revision() ^ (media_revision() << 32) ^ (g_app.gateway_connected ? 1ULL : 0ULL);
	g_bar_accent = zmc.accent;
	g_bar_theme = zmc.theme;
}

void ui_pivot_overlay(int page) {
	if (page != PAGE_MESSAGES && page != PAGE_SERVERS && page != PAGE_FRIENDS && page != PAGE_GUILD_CHANNELS) return;
	uint64_t drev = store_revision() ^ (media_revision() << 32) ^ (g_app.gateway_connected ? 1ULL : 0ULL);
	if (!g_bar_surf || g_bar_w != zmc.width * (zmc.scale > 0 ? zmc.scale : 1) ||
	    g_bar_scale != (zmc.scale > 0 ? zmc.scale : 1) ||
	    g_bar_data_rev != drev || g_bar_accent != zmc.accent || g_bar_theme != zmc.theme) {
		zmc_list_lock(true);
		redraw_bottom_bar_surface();
		zmc_list_lock(false);
	}
	if (!g_bar_surf) return;
	double y0 = zmc.height - ZTD_BOTTOM_BAR_H;
	double corners[4][3] = {
		{ 0, y0, 0 },
		{ zmc.width, y0, 0 },
		{ 0, zmc.height, 0 },
		{ zmc.width, zmc.height, 0 },
	};
	zmc_gpu_quad(g_bar_surf, g_bar_rev, corners, 1.0);
}

bool ui_pivot_touch(int phase, int id, double x, double y, uint32_t time) {
	(void)id; (void)time;
	if (phase != 0) return false;
	if (y < zmc.height - ZTD_BOTTOM_BAR_H) return false;
	double set_cx = zmc.width - ZMC_MARGIN - 20;
	double mnt_cx = set_cx - 48;
	if (fabs(x - set_cx) <= 24) {
		zmc_haptic("tap");
		zmc_go(PAGE_SETTINGS, 1);
		return true;
	}
	if (fabs(x - mnt_cx) <= 24) {
		zmc_haptic("tap");
		store_mentions_mark_read();
		zmc_go(PAGE_MENTIONS, 1);
		return true;
	}
	return true;
}

void ui_pivot_resized(void) {
	g_bar_w = 0;
}

void ui_pivot_invalidate_overlay(void) {
	g_bar_data_rev = 0;
}

void ui_pivot_activate(int action, int arg) {
	if (action == ACT_OPEN_DM && arg >= 0 && arg < g_n_dms) {
		zmc_haptic("click");
		const struct ztd_channel *c = &g_dms[arg];
		ui_chat_open(c->id, c->name[0] ? c->name : c->recipient_name, true);
		return;
	}
	if (action == ACT_OPEN_GUILD && arg >= 0 && arg < g_n_guilds) {
		zmc_haptic("click");
		snprintf(g_app.active_guild_id, sizeof(g_app.active_guild_id), "%s", g_guilds[arg].id);
		snprintf(g_app.active_guild_name, sizeof(g_app.active_guild_name), "%s", g_guilds[arg].name);
		rest_fetch_guild_channels_async(g_app.active_guild_id);
		zmc_go(PAGE_GUILD_CHANNELS, 1);
		return;
	}
	if (action == ACT_OPEN_CHANNEL && arg >= 0 && arg < g_n_gchans) {
		zmc_haptic("click");
		char title[140];
		snprintf(title, sizeof(title), "#%s", g_gchans[arg].name);
		ui_chat_open(g_gchans[arg].id, title, false);
		return;
	}
	if (action == ACT_OPEN_FRIEND && arg >= 0 && arg < g_n_friends) {
		zmc_haptic("tap");
		const char *fid = g_friends[arg].id;
		for (int i = 0; i < g_n_dms; i++) {
			if (strcmp(g_dms[i].recipient_id, fid) == 0) {
				char title[96];
				display_name_pick(g_friends[arg].global_name, g_friends[arg].username, title, sizeof(title));
				ui_chat_open(g_dms[i].id, title, true);
				return;
			}
		}
		return;
	}
	if (action == ACT_OPEN_MENTION) {
		struct ztd_mention items[64];
		int n = store_get_mentions(items, 64);
		if (arg >= 0 && arg < n) {
			zmc_haptic("click");
			ui_chat_open(items[arg].channel_id, items[arg].author_name, false);
		}
		return;
	}
	if (action == ACT_TOGGLE_THEME) {
		zmc_haptic("tap");
		struct ztd_config cfg = config_snapshot();
		if (zmc.theme == ZMC_THEME_LIGHT) {
			zmc.theme = ZMC_THEME_DARK;
			snprintf(cfg.theme, sizeof(cfg.theme), "dark");
		} else {
			zmc.theme = ZMC_THEME_LIGHT;
			snprintf(cfg.theme, sizeof(cfg.theme), "light");
		}
		config_set(&cfg);
		ui_pivot_invalidate_overlay();
		ui_chat_invalidate_overlay();
		zmc_redraw();
		return;
	}
	if (action == ACT_LOGOUT) {
		zmc_haptic("heavy");
		gateway_stop();
		struct ztd_config cfg = config_snapshot();
		config_clear_token(&cfg);
		store_clear_all();
		platform_clear_live_tile();
		auth_qr_start();
		zmc_go(PAGE_LOGIN, -1);
	}
}
