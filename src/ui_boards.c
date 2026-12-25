#include "ztdiscord.h"
#include "emoji_data.h"
#include "zrnboard.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_BOARD_ITEMS 2048
#define MAX_GIFS 32
#define MAX_REACT_USERS 64
#define MAX_MEMBERS 96
#define MAX_MENTIONS 64
#define BOARD_HDR_H 68.0
#define EMOJI_COLS 5
#define EMOJI_GAP 6.0
#define EMOJI_SEARCH_H 44.0
#define SET_PFP_SZ 84.0
#define SEC_HDR_H 62.0
#define GCHAN_ROW_H 58.0
#define MENTION_ROW_H 68.0
#define MEMBER_ROW_H 60.0

enum board_mode {
	BM_NONE = 0,
	BM_EMOJI_COMPOSER,
	BM_EMOJI_REACT,
	BM_STICKERS,
	BM_GIFS,
	BM_REACT_USERS,
};

struct board_item {
	char label[64];
	char display[64];
	char id[32];
	int animated;
	int format_type;
	char url[512];
	char preview_url[512];
};

static enum board_mode g_mode = BM_NONE;
static int g_tab = 0;
static bool g_super_react = false;
static char g_target_ch[32];
static char g_target_msg[32];
static char g_reply_id[32];

static struct board_item *g_items = NULL;
static int g_items_cap = 0;
static int g_n_items = 0;

static bool g_picker_open = false;
static bool g_picker_closing = false;
static uint64_t g_picker_anim_us = 0;
static double g_emo_squish = 0.0;
static double g_emo_squish_vel = 0.0;
static uint64_t g_emo_squish_us = 0;
static int g_press_row = -1, g_press_col = -1;
static double g_press_fx = 0.5, g_press_fy = 0.5;
static double g_press_from = 0.0, g_press_to = 0.0, g_press_val = 0.0;
static uint64_t g_press_start_us = 0;

static char g_emoji_query[96];
static bool g_emoji_typing = false;
static double g_grid_x0 = 16.0, g_grid_y0 = 76.0, g_grid_w = 320.0, g_grid_h = 300.0;
static double g_cell_w = 58.0, g_cell_h = 58.0, g_col_step = 64.0, g_row_step = 64.0;
static int g_cols = 5;
static double g_gap = 6.0;
static int g_n_rows = 0;
static double g_scroll = 0.0, g_max_scroll = 0.0;
static double g_vel_y = 0.0;
static bool g_flinging = false;
static uint64_t g_fling_us = 0;
static bool g_dragging = false;
static int g_drag_id = -1;
static double g_down_x = 0.0, g_down_y = 0.0, g_last_y = 0.0, g_down_scroll = 0.0;
static uint32_t g_last_t = 0;
static uint64_t g_last_move_us = 0;
static bool g_moved = false;
static bool g_has_visible_anim = false;

static char g_gif_query[128];
static bool g_gif_typing = false;
static bool g_gif_loading = false;
static pthread_mutex_t g_gif_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ztd_gif_item g_gif_buf[MAX_GIFS];
static int g_gif_buf_n = 0;
static bool g_gif_dirty = false;

static pthread_mutex_t g_ru_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ztd_reaction_user g_ru_buf[MAX_REACT_USERS];
static int g_ru_buf_n = 0;
static bool g_ru_dirty = false;
static char g_ru_title[128];

static bool g_set_status_open = false;
static bool g_set_status_closing = false;
static uint64_t g_set_status_us = 0;
static bool g_set_edit_open = false;
static bool g_set_custom_open = false;
static int g_set_focus = 0;
static char g_edit_name[96];
static char g_edit_pronouns[64];
static char g_edit_bio[512];
static char g_edit_custom[160];
static char g_set_msg[128];

static double g_sec_scroll = 0.0, g_sec_max_scroll = 0.0, g_sec_vel = 0.0;
static bool g_sec_flinging = false;
static uint64_t g_sec_fling_us = 0;
static bool g_sec_dragging = false;
static int g_sec_drag_id = -1;
static double g_sec_down_x = 0.0, g_sec_down_y = 0.0, g_sec_last_y = 0.0, g_sec_down_scroll = 0.0;
static uint64_t g_sec_last_us = 0;
static bool g_sec_moved = false;
static int g_sec_press_row = -1;
static double g_sec_press_fx = 0.5, g_sec_press_fy = 0.5;
static double g_sec_press_from = 0.0, g_sec_press_to = 0.0, g_sec_press_val = 0.0;
static uint64_t g_sec_press_us = 0;

struct sec_hit {
	double x, y, w, h;
	int action;
	int arg;
};
static struct sec_hit g_set_hits[32];
static int g_n_set_hits = 0;

static struct ztd_mention *g_mentions_buf = NULL;
static int g_mentions_n = 0;

struct member_entry {
	char id[32];
	char name[96];
	char avatar[96];
};
static struct member_entry g_members[MAX_MEMBERS];
static int g_n_members = 0;

static void board_rebuild_items(void);
static void picker_compute_layout(void);

static bool icontains(const char *hay, const char *needle) {
	if (!needle || !needle[0]) return true;
	if (!hay || !hay[0]) return false;
	size_t nlen = strlen(needle);
	for (const char *p = hay; *p; p++) {
		size_t i = 0;
		while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
		if (i == nlen) return true;
	}
	return false;
}

static bool is_emoji_mode(void) {
	return g_mode == BM_EMOJI_COMPOSER || g_mode == BM_EMOJI_REACT;
}

static struct board_item *items_push(void) {
	if (g_n_items >= MAX_BOARD_ITEMS) return NULL;
	if (g_n_items >= g_items_cap) {
		int ncap = g_items_cap ? g_items_cap * 2 : 64;
		if (ncap > MAX_BOARD_ITEMS) ncap = MAX_BOARD_ITEMS;
		struct board_item *ni = realloc(g_items, (size_t)ncap * sizeof(*ni));
		if (!ni) return NULL;
		g_items = ni;
		g_items_cap = ncap;
	}
	struct board_item *it = &g_items[g_n_items++];
	memset(it, 0, sizeof(*it));
	return it;
}

static void items_free(void) {
	free(g_items);
	g_items = NULL;
	g_items_cap = 0;
	g_n_items = 0;
}

static void *gif_fetch_thread(void *arg) {
	char *q = arg;
	struct ztd_gif_item tmp[MAX_GIFS];
	int n = (q && q[0]) ? rest_fetch_gifs_search(q, tmp, MAX_GIFS) : rest_fetch_gifs_trending(tmp, MAX_GIFS);
	pthread_mutex_lock(&g_gif_lock);
	g_gif_buf_n = n > 0 ? n : 0;
	for (int i = 0; i < g_gif_buf_n; i++) g_gif_buf[i] = tmp[i];
	g_gif_dirty = true;
	g_gif_loading = false;
	pthread_mutex_unlock(&g_gif_lock);
	free(q);
	store_wake_ui();
	return NULL;
}

static void start_gif_fetch(const char *query) {
	pthread_mutex_lock(&g_gif_lock);
	if (g_gif_loading) { pthread_mutex_unlock(&g_gif_lock); return; }
	g_gif_loading = true;
	pthread_mutex_unlock(&g_gif_lock);
	char *q = strdup(query ? query : "");
	pthread_t th;
	if (pthread_create(&th, NULL, gif_fetch_thread, q) == 0) pthread_detach(th);
	else {
		free(q);
		pthread_mutex_lock(&g_gif_lock);
		g_gif_loading = false;
		pthread_mutex_unlock(&g_gif_lock);
	}
}

struct ru_req {
	char ch[32];
	char mid[32];
	char enc[192];
	bool burst;
};

static void *ru_fetch_thread(void *arg) {
	struct ru_req *req = arg;
	struct ztd_reaction_user tmp[MAX_REACT_USERS];
	int n = rest_reaction_users(req->ch, req->mid, req->enc, req->burst, tmp, MAX_REACT_USERS);
	pthread_mutex_lock(&g_ru_lock);
	g_ru_buf_n = n > 0 ? n : 0;
	for (int i = 0; i < g_ru_buf_n; i++) g_ru_buf[i] = tmp[i];
	g_ru_dirty = true;
	pthread_mutex_unlock(&g_ru_lock);
	free(req);
	store_wake_ui();
	return NULL;
}

static void sync_async_results(void) {
	if (g_mode == BM_GIFS) {
		bool rebuild = false;
		pthread_mutex_lock(&g_gif_lock);
		if (g_gif_dirty) { g_gif_dirty = false; rebuild = true; }
		pthread_mutex_unlock(&g_gif_lock);
		if (rebuild) { board_rebuild_items(); picker_compute_layout(); }
	} else if (g_mode == BM_REACT_USERS) {
		bool rebuild = false;
		pthread_mutex_lock(&g_ru_lock);
		if (g_ru_dirty) { g_ru_dirty = false; rebuild = true; }
		pthread_mutex_unlock(&g_ru_lock);
		if (rebuild) { board_rebuild_items(); picker_compute_layout(); }
	}
}

static void board_rebuild_items(void) {
	g_n_items = 0;
	if (is_emoji_mode()) {
		if (g_emoji_query[0]) {
			for (int i = 0; i < k_n_discord_emojis; i++) {
				if (icontains(k_discord_emojis[i].shortcode, g_emoji_query) ||
				    icontains(k_discord_emojis[i].name, g_emoji_query)) {
					struct board_item *it = items_push();
					if (!it) break;
					snprintf(it->label, sizeof(it->label), "%s", k_discord_emojis[i].shortcode);
					snprintf(it->display, sizeof(it->display), "%s", k_discord_emojis[i].utf8);
				}
			}
			struct ztd_emoji em[160];
			int en = store_get_all_emojis(em, 160);
			for (int i = 0; i < en; i++) {
				if (icontains(em[i].name, g_emoji_query)) {
					struct board_item *it = items_push();
					if (!it) break;
					snprintf(it->label, sizeof(it->label), "%s", em[i].name);
					snprintf(it->display, sizeof(it->display), "%s", em[i].name);
					snprintf(it->id, sizeof(it->id), "%.31s", em[i].id);
					it->animated = em[i].animated;
					snprintf(it->url, sizeof(it->url), "https://cdn.discordapp.com/emojis/%.31s.%s?size=64",
						em[i].id, em[i].animated ? "gif" : "webp");
				}
			}
		} else if (g_tab == 0) {
			struct ztd_recent_emoji rec[100];
			int n = store_get_recent_emojis(rec, 100);
			for (int i = 0; i < n; i++) {
				struct board_item *it = items_push();
				if (!it) break;
				snprintf(it->label, sizeof(it->label), "%s", rec[i].display);
				snprintf(it->display, sizeof(it->display), "%s", rec[i].display);
				snprintf(it->id, sizeof(it->id), "%s", rec[i].emoji_id);
				it->animated = rec[i].animated;
				if (rec[i].emoji_id[0]) {
					snprintf(it->url, sizeof(it->url), "https://cdn.discordapp.com/emojis/%.31s.%s?size=64",
						rec[i].emoji_id, rec[i].animated ? "gif" : "webp");
				}
			}
			if (g_n_items == 0) {
				for (int i = 0; i < 40 && i < k_n_discord_emojis; i++) {
					struct board_item *it = items_push();
					if (!it) break;
					snprintf(it->label, sizeof(it->label), "%s", k_discord_emojis[i].shortcode);
					snprintf(it->display, sizeof(it->display), "%s", k_discord_emojis[i].utf8);
				}
			}
		} else if (g_tab == 1) {
			for (int i = 0; i < k_n_discord_emojis; i++) {
				struct board_item *it = items_push();
				if (!it) break;
				snprintf(it->label, sizeof(it->label), "%s", k_discord_emojis[i].shortcode);
				snprintf(it->display, sizeof(it->display), "%s", k_discord_emojis[i].utf8);
			}
		} else if (g_tab == 2) {
			struct ztd_emoji em[256];
			int n = g_app.active_guild_id[0] ? store_get_guild_emojis(g_app.active_guild_id, em, 256) : 0;
			if (n == 0) n = store_get_all_emojis(em, 256);
			for (int i = 0; i < n; i++) {
				struct board_item *it = items_push();
				if (!it) break;
				snprintf(it->label, sizeof(it->label), "%s", em[i].name);
				snprintf(it->display, sizeof(it->display), "%s", em[i].name);
				snprintf(it->id, sizeof(it->id), "%.31s", em[i].id);
				it->animated = em[i].animated;
				snprintf(it->url, sizeof(it->url), "https://cdn.discordapp.com/emojis/%.31s.%s?size=64",
					em[i].id, em[i].animated ? "gif" : "webp");
			}
		}
	} else if (g_mode == BM_STICKERS) {
		struct ztd_sticker stk[64];
		int n = store_get_stickers(g_app.active_guild_id, stk, 64);
		for (int i = 0; i < n; i++) {
			struct board_item *it = items_push();
			if (!it) break;
			snprintf(it->label, sizeof(it->label), "%s", stk[i].name);
			snprintf(it->display, sizeof(it->display), "%s", stk[i].name);
			snprintf(it->id, sizeof(it->id), "%s", stk[i].id);
			it->format_type = stk[i].format_type;
			snprintf(it->url, sizeof(it->url), "https://media.discordapp.net/stickers/%s.png?size=160", stk[i].id);
		}
	} else if (g_mode == BM_GIFS) {
		pthread_mutex_lock(&g_gif_lock);
		int n = g_gif_buf_n;
		for (int i = 0; i < n; i++) {
			struct board_item *it = items_push();
			if (!it) break;
			snprintf(it->label, sizeof(it->label), "%s", g_gif_buf[i].title);
			snprintf(it->url, sizeof(it->url), "%s", g_gif_buf[i].url);
			snprintf(it->preview_url, sizeof(it->preview_url), "%s",
				g_gif_buf[i].preview_url[0] ? g_gif_buf[i].preview_url : g_gif_buf[i].url);
		}
		pthread_mutex_unlock(&g_gif_lock);
	} else if (g_mode == BM_REACT_USERS) {
		pthread_mutex_lock(&g_ru_lock);
		int n = g_ru_buf_n;
		for (int i = 0; i < n; i++) {
			struct board_item *it = items_push();
			if (!it) break;
			snprintf(it->label, sizeof(it->label), "%s", g_ru_buf[i].name);
			snprintf(it->id, sizeof(it->id), "%s", g_ru_buf[i].id);
			snprintf(it->preview_url, sizeof(it->preview_url), "%s", g_ru_buf[i].avatar);
		}
		pthread_mutex_unlock(&g_ru_lock);
	}
}

static bool mru_bottom_right(void) {
	return is_emoji_mode() && g_tab == 0 && !g_emoji_query[0];
}

static int cell_to_item_index(int row, int col) {
	if (row < 0 || row >= g_n_rows || col < 0 || col >= g_cols) return -1;
	if (mru_bottom_right()) {
		int rev_row = (g_n_rows - 1) - row;
		int rev_col = (g_cols - 1) - col;
		int idx = rev_row * g_cols + rev_col;
		return (idx >= 0 && idx < g_n_items) ? idx : -1;
	}
	int idx = row * g_cols + col;
	return (idx >= 0 && idx < g_n_items) ? idx : -1;
}

static void picker_compute_layout(void) {
	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double h = zmc.height > 0 ? (double)zmc.height : 800.0;
	g_grid_x0 = ZMC_MARGIN;
	g_grid_w = fmax(100.0, w - 2.0 * ZMC_MARGIN);

	if (is_emoji_mode()) {
		g_cols = EMOJI_COLS;
		g_gap = EMOJI_GAP;
		g_cell_w = floor((g_grid_w - g_gap * (g_cols - 1)) / g_cols);
		if (g_cell_w < 36.0) g_cell_w = 36.0;
		g_cell_h = g_cell_w;
		g_grid_y0 = (g_mode == BM_EMOJI_REACT) ? (BOARD_HDR_H + 34.0) : (BOARD_HDR_H + 4.0);
		double bottom_reserve = EMOJI_SEARCH_H + 18.0;
		g_grid_h = fmax(g_cell_h * 2.0, h - g_grid_y0 - bottom_reserve);
	} else if (g_mode == BM_STICKERS) {
		g_cols = 3;
		g_gap = 8.0;
		g_cell_w = floor((g_grid_w - g_gap * (g_cols - 1)) / g_cols);
		g_cell_h = g_cell_w + 16.0;
		g_grid_y0 = BOARD_HDR_H - 12.0;
		g_grid_h = fmax(g_cell_h, h - g_grid_y0 - 12.0);
	} else if (g_mode == BM_GIFS) {
		g_cols = 2;
		g_gap = 8.0;
		g_cell_w = floor((g_grid_w - g_gap * (g_cols - 1)) / g_cols);
		g_cell_h = floor(g_cell_w * 0.65) + 16.0;
		g_grid_y0 = BOARD_HDR_H + 30.0;
		g_grid_h = fmax(g_cell_h, h - g_grid_y0 - 12.0);
	} else {
		g_cols = 1;
		g_gap = 4.0;
		g_cell_w = g_grid_w;
		g_cell_h = 52.0;
		g_grid_y0 = 56.0;
		g_grid_h = fmax(52.0, h - g_grid_y0 - 12.0);
	}

	g_col_step = g_cell_w + g_gap;
	g_row_step = g_cell_h + g_gap;
	g_n_rows = (g_n_items + g_cols - 1) / g_cols;
	double total_h = g_n_rows * g_row_step;
	g_max_scroll = fmax(0.0, total_h - g_grid_h);
	if (g_scroll > g_max_scroll) g_scroll = g_max_scroll;
	if (g_scroll < 0.0) g_scroll = 0.0;
}

static void picker_open_now(void) {
	board_rebuild_items();
	g_picker_open = true;
	g_picker_closing = false;
	g_picker_anim_us = platform_now_us();
	g_emo_squish = 0.0;
	g_emo_squish_vel = 0.0;
	g_press_row = -1;
	g_press_val = 0.0;
	g_flinging = false;
	g_dragging = false;
	g_vel_y = 0.0;
	picker_compute_layout();
	g_scroll = mru_bottom_right() ? g_max_scroll : 0.0;
	ztd_frame_sync();
	zmc_present();
}

static void close_picker(void) {
	if (g_emoji_typing || g_gif_typing) ztd_set_keyboard(false, 0);
	g_emoji_typing = false;
	g_gif_typing = false;
	g_flinging = false;
	g_dragging = false;
	g_press_row = -1;
	g_press_val = 0.0;
	if (g_picker_open && !g_picker_closing) {
		g_picker_closing = true;
		g_picker_anim_us = platform_now_us();
		ztd_frame_sync();
		zmc_present();
		return;
	}
	g_picker_open = false;
	g_picker_closing = false;
	g_mode = BM_NONE;
	g_has_visible_anim = false;
	items_free();
	ztd_frame_sync();
	zmc_present();
}

static void pick_item(int idx) {
	if (idx < 0 || idx >= g_n_items) return;
	const struct board_item *it = &g_items[idx];
	if (g_mode == BM_EMOJI_COMPOSER) {
		char ins[128];
		if (it->id[0]) {
			snprintf(ins, sizeof(ins), "<%s:%s:%s> ", it->animated ? "a" : "", it->display, it->id);
			char key[128];
			snprintf(key, sizeof(key), "%s:%s", it->display, it->id);
			async_db_recent_emoji_bump(key, it->display, it->id, it->animated);
		} else {
			snprintf(ins, sizeof(ins), "%s", it->display);
			async_db_recent_emoji_bump(it->display, it->display, "", 0);
		}
		ui_chat_insert_text(ins);
		close_picker();
	} else if (g_mode == BM_EMOJI_REACT) {
		char key[128];
		if (it->id[0]) snprintf(key, sizeof(key), "%s:%s", it->display, it->id);
		else snprintf(key, sizeof(key), "%s", it->display);
		async_db_recent_emoji_bump(key, it->display, it->id, it->animated);
		rest_reaction_async(g_target_ch, g_target_msg, it->display, it->id, it->animated, g_super_react, true);
		close_picker();
	} else if (g_mode == BM_STICKERS) {
		rest_send_sticker_async(g_target_ch, it->id, g_reply_id);
		g_app.force_scroll_end = true;
		close_picker();
	} else if (g_mode == BM_GIFS) {
		if (it->url[0]) {
			rest_send_async(g_target_ch, it->url, g_reply_id);
			g_app.force_scroll_end = true;
		}
		close_picker();
	} else if (g_mode == BM_REACT_USERS) {
		close_picker();
	}
}

void ui_boards_open_emoji_composer(void) {
	g_mode = BM_EMOJI_COMPOSER;
	g_tab = 0;
	g_super_react = false;
	g_emoji_query[0] = '\0';
	g_emoji_typing = false;
	g_gif_typing = false;
	picker_open_now();
}

void ui_boards_open_emoji_react(const char *channel_id, const char *msg_id) {
	snprintf(g_target_ch, sizeof(g_target_ch), "%s", channel_id ? channel_id : "");
	snprintf(g_target_msg, sizeof(g_target_msg), "%s", msg_id ? msg_id : "");
	g_mode = BM_EMOJI_REACT;
	g_tab = 0;
	g_super_react = false;
	g_emoji_query[0] = '\0';
	g_emoji_typing = false;
	g_gif_typing = false;
	picker_open_now();
}

void ui_boards_open_stickers(const char *channel_id, const char *reply_to_id) {
	snprintf(g_target_ch, sizeof(g_target_ch), "%s", channel_id ? channel_id : "");
	snprintf(g_reply_id, sizeof(g_reply_id), "%s", reply_to_id ? reply_to_id : "");
	g_mode = BM_STICKERS;
	g_emoji_typing = false;
	g_gif_typing = false;
	picker_open_now();
}

void ui_boards_open_gifs(const char *channel_id, const char *reply_to_id) {
	snprintf(g_target_ch, sizeof(g_target_ch), "%s", channel_id ? channel_id : "");
	snprintf(g_reply_id, sizeof(g_reply_id), "%s", reply_to_id ? reply_to_id : "");
	g_mode = BM_GIFS;
	g_emoji_typing = false;
	g_gif_typing = false;
	start_gif_fetch(g_gif_query);
	picker_open_now();
}

void ui_boards_open_reaction_users(const char *channel_id, const char *msg_id, const struct ztd_reaction *r, bool burst) {
	if (!r) return;
	g_mode = BM_REACT_USERS;
	g_emoji_typing = false;
	g_gif_typing = false;
	snprintf(g_ru_title, sizeof(g_ru_title), "%s %s", r->name, burst ? "super reactions" : "reactions");
	pthread_mutex_lock(&g_ru_lock);
	g_ru_buf_n = 0;
	g_ru_dirty = false;
	pthread_mutex_unlock(&g_ru_lock);
	struct ru_req *req = calloc(1, sizeof(*req));
	if (req) {
		snprintf(req->ch, sizeof(req->ch), "%s", channel_id ? channel_id : "");
		snprintf(req->mid, sizeof(req->mid), "%s", msg_id ? msg_id : "");
		req->burst = burst;
		char raw[128];
		if (r->id[0]) snprintf(raw, sizeof(raw), "%s:%s", r->name, r->id);
		else snprintf(raw, sizeof(raw), "%s", r->name);
		rest_url_encode(raw, req->enc, sizeof(req->enc));
		pthread_t th;
		if (pthread_create(&th, NULL, ru_fetch_thread, req) == 0) pthread_detach(th);
		else free(req);
	}
	picker_open_now();
}

bool ui_boards_covers_screen(void) {
	return g_mode != BM_NONE && g_picker_open;
}

bool ui_boards_wants_frame(void) {
	if (g_mode == BM_NONE || !g_picker_open) return false;
	if (g_picker_closing || g_flinging || fabs(g_emo_squish) > 0.002 ||
	    g_press_row >= 0 || g_has_visible_anim) {
		return true;
	}
	double t_ms = (double)(platform_now_us() - g_picker_anim_us) / 1000.0;
	return t_ms < ZB_SWIVEL_IN_MS;
}

void ui_boards_step_frame(void) {
	if (g_mode == BM_NONE || !g_picker_open) return;
	uint64_t now_us = platform_now_us();
	if (g_picker_closing) {
		double t = ((double)(now_us - g_picker_anim_us) / 1000.0) / ZB_SWIVEL_OUT_MS;
		if (t >= 1.0) {
			g_picker_closing = false;
			g_picker_open = false;
			g_mode = BM_NONE;
			g_has_visible_anim = false;
			items_free();
			ztd_frame_sync();
			zmc_present();
			return;
		}
	}
	if (g_flinging) {
		double dt = (g_fling_us > 0 && now_us > g_fling_us) ? (double)(now_us - g_fling_us) / 1e6 : 0.016;
		if (dt < 0.001) dt = 0.001;
		if (dt > 0.05) dt = 0.05;
		g_fling_us = now_us;
		g_scroll += g_vel_y * dt;
		g_vel_y *= exp(-5.0 * dt);
		if (g_scroll < 0.0) {
			g_emo_squish = fmin(0.85, g_emo_squish + fabs(g_vel_y) / 2400.0);
			g_scroll = 0.0;
			g_vel_y = 0.0;
			g_flinging = false;
			g_emo_squish_us = now_us;
		} else if (g_scroll > g_max_scroll) {
			g_emo_squish = fmax(-0.85, g_emo_squish - fabs(g_vel_y) / 2400.0);
			g_scroll = g_max_scroll;
			g_vel_y = 0.0;
			g_flinging = false;
			g_emo_squish_us = now_us;
		} else if (fabs(g_vel_y) < 12.0) {
			g_flinging = false;
			g_vel_y = 0.0;
		}
	}
	if (!g_dragging && fabs(g_emo_squish) > 0.002) {
		double dt = (g_emo_squish_us > 0 && now_us > g_emo_squish_us) ? (double)(now_us - g_emo_squish_us) / 1e6 : 0.016;
		if (dt < 0.001) dt = 0.001;
		if (dt > 0.05) dt = 0.05;
		g_emo_squish_us = now_us;
		double acc = -120.0 * g_emo_squish - 14.0 * g_emo_squish_vel;
		g_emo_squish_vel += acc * dt;
		g_emo_squish += g_emo_squish_vel * dt;
		if (fabs(g_emo_squish) < 0.003 && fabs(g_emo_squish_vel) < 0.02) {
			g_emo_squish = 0.0;
			g_emo_squish_vel = 0.0;
		}
	}
	if (g_press_row >= 0) {
		g_press_val = ui_tilt_ease((double)g_press_start_us / 1000.0, (double)now_us / 1000.0, g_press_from, g_press_to);
		if (fabs(g_press_val - g_press_to) <= 0.005 && g_press_to == 0.0) {
			g_press_row = -1;
			g_press_val = 0.0;
		}
	}
}

static double g_tab_w_cache[3];
static double g_sub_w_cache[3];
static bool g_tab_w_valid = false;

static void ensure_tab_w_cache(void) {
	if (g_tab_w_valid) return;
	static const char *const root_tabs[3] = { "emoji", "stickers", "gifs" };
	static const char *const sub[3] = { "recent", "unicode", "server" };
	for (int i = 0; i < 3; i++) {
		g_tab_w_cache[i] = gpu_text_measure_width(root_tabs[i], ZTD_FONT_SEMIBOLD, 21.0);
		g_sub_w_cache[i] = gpu_text_measure_width(sub[i], ZTD_FONT_SEMIBOLD, 12.5);
	}
	g_tab_w_valid = true;
}

static void draw_picker_header_sdf(double w, uint32_t fg, uint32_t acc, float alpha) {
	ensure_tab_w_cache();
	uint32_t close_bg = (zmc.theme == ZMC_THEME_LIGHT) ? 0xD8D8D8u : 0x383838u;

	if (g_mode == BM_REACT_USERS) {
		double cx = w - ZMC_MARGIN - 16.0, cy = 24.0;
		gpu_batch_rect(cx - 16.0, cy - 16.0, 32.0, 32.0, close_bg, alpha);
		gpu_batch_sdf_line(cx - 6.0, cy - 6.0, cx + 6.0, cy + 6.0, 2.0, fg, alpha);
		gpu_batch_sdf_line(cx + 6.0, cy - 6.0, cx - 6.0, cy + 6.0, 2.0, fg, alpha);
		return;
	}

	double tx = ZMC_MARGIN;
	for (int i = 0; i < 3; i++) {
		if (g_mode == BM_EMOJI_REACT && i > 0) break;
		bool active = is_emoji_mode() ? (i == 0) : (g_mode == BM_STICKERS ? (i == 1) : (i == 2));
		double tw = g_tab_w_cache[i];
		if (active) gpu_batch_rect(tx, 36.0, tw, 3.0, acc, alpha);
		tx += tw + 22.0;
	}

	double cx = w - ZMC_MARGIN - 16.0, cy = 22.0;
	gpu_batch_rect(cx - 16.0, cy - 16.0, 32.0, 32.0, close_bg, alpha);
	gpu_batch_sdf_line(cx - 6.0, cy - 6.0, cx + 6.0, cy + 6.0, 2.0, fg, alpha);
	gpu_batch_sdf_line(cx + 6.0, cy - 6.0, cx - 6.0, cy + 6.0, 2.0, fg, alpha);

	if (is_emoji_mode()) {
		double sx = ZMC_MARGIN;
		for (int i = 0; i < 3; i++) {
			bool sa = (g_tab == i && !g_emoji_query[0]);
			if (sa) gpu_batch_rect(sx, 62.0, g_sub_w_cache[i], 2.0, acc, alpha);
			sx += 72.0;
		}
		if (g_mode == BM_EMOJI_REACT) {
			uint32_t sbg = g_super_react ? acc : 0x333333u;
			gpu_batch_rect(ZMC_MARGIN, 68.0, 166.0, 26.0, sbg, alpha);
		}
	} else if (g_mode == BM_GIFS) {
		double bw = fmax(80.0, w - 2.0 * ZMC_MARGIN - 74.0);
		uint32_t ibg = g_gif_typing ? 0xFFFFFFu : (zmc.theme == ZMC_THEME_LIGHT ? 0xEEEEEEu : 0x262626u);
		gpu_batch_rect(ZMC_MARGIN, 50.0, bw, 38.0, ibg, alpha);
		gpu_batch_sdf_rect(ZMC_MARGIN, 50.0, bw, 38.0, 0.0, 1.5, acc, alpha);
		gpu_batch_rect(w - ZMC_MARGIN - 66.0, 50.0, 66.0, 38.0, acc, alpha);
	}
}

static void draw_picker_header_text(double w, uint32_t fg, uint32_t acc, float alpha) {
	ensure_tab_w_cache();
	uint32_t muted = (zmc.theme == ZMC_THEME_LIGHT) ? 0x666666u : 0xC6C6C6u;

	if (g_mode == BM_REACT_USERS) {
		gpu_text_draw_str(g_ru_title, ZTD_FONT_SEMILIGHT, 21.0, ZMC_MARGIN, 16.0, w - 2.0 * ZMC_MARGIN - 44.0, true, fg, alpha);
		return;
	}

	static const char *const root_tabs[3] = { "emoji", "stickers", "gifs" };
	double tx = ZMC_MARGIN;
	for (int i = 0; i < 3; i++) {
		if (g_mode == BM_EMOJI_REACT && i > 0) break;
		bool active = is_emoji_mode() ? (i == 0) : (g_mode == BM_STICKERS ? (i == 1) : (i == 2));
		int fid = active ? ZTD_FONT_SEMIBOLD : ZTD_FONT_SEMILIGHT;
		gpu_text_draw_str(root_tabs[i], fid, 21.0, tx, 8.0, 0.0, false, active ? fg : muted, alpha);
		tx += g_tab_w_cache[i] + 22.0;
	}

	if (is_emoji_mode()) {
		static const char *const sub[3] = { "recent", "unicode", "server" };
		double sx = ZMC_MARGIN;
		for (int i = 0; i < 3; i++) {
			bool sa = (g_tab == i && !g_emoji_query[0]);
			gpu_text_draw_str(sub[i], ZTD_FONT_SEMIBOLD, 12.5, sx, 44.0, 0.0, false, sa ? acc : muted, alpha);
			sx += 72.0;
		}
		if (g_mode == BM_EMOJI_REACT) {
			gpu_text_draw_str(g_super_react ? "* super reaction ON" : "o super reaction",
				ZTD_FONT_SEMIBOLD, 11.5, ZMC_MARGIN + 10.0, 74.0, 146.0, true, 0xFFFFFFu, alpha);
		}
	} else if (g_mode == BM_GIFS) {
		double bw = fmax(80.0, w - 2.0 * ZMC_MARGIN - 74.0);
		uint32_t ifg = g_gif_typing ? 0x000000u : fg;
		if (g_gif_query[0]) {
			gpu_text_draw_str(g_gif_query, ZTD_FONT_REGULAR, 14.0, ZMC_MARGIN + 10.0, 60.0, bw - 20.0, true, ifg, alpha);
		} else {
			gpu_text_draw_str("search tenor gifs...", ZTD_FONT_REGULAR, 14.0, ZMC_MARGIN + 10.0, 60.0, bw - 20.0, true, 0x8F8F8Fu, alpha);
		}
		gpu_text_draw_str_centred(g_gif_loading ? "..." : "go", ZTD_FONT_SEMIBOLD, 13.0, w - ZMC_MARGIN - 33.0, 60.0, 0xFFFFFFu, alpha);
	}
}

void ui_boards_overlay(void) {
	if (g_mode == BM_NONE || !g_picker_open) return;
	sync_async_results();
	picker_compute_layout();

	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double h = zmc.height > 0 ? (double)zmc.height : 800.0;
	uint32_t bg = (zmc.theme == ZMC_THEME_LIGHT) ? 0xF5F5F5u : 0x0D0D0Du;
	uint32_t tile_bg = (zmc.theme == ZMC_THEME_LIGHT) ? 0xE6E6E6u : 0x242424u;
	uint32_t fg = zmc_fg_color();
	uint32_t acc = zmc.accent & 0xFFFFFFu;

	uint64_t now_us = platform_now_us();
	uint64_t now_ms = now_us / 1000ULL;
	double swiv_deg = 0.0;
	float swiv_alpha = 1.0f;
	bool swiv_active = false;
	if (g_picker_closing) {
		double t = fmin(1.0, ((double)(now_us - g_picker_anim_us) / 1000.0) / ZB_SWIVEL_OUT_MS);
		double e = zb_swivel_ease(t, 0);
		swiv_deg = ZB_SWIVEL_OUT_DEG * e;
		swiv_alpha = (float)fmax(0.0, 1.0 - t);
		swiv_active = true;
	} else {
		double t = ((double)(now_us - g_picker_anim_us) / 1000.0) / ZB_SWIVEL_IN_MS;
		if (t < 1.0) {
			double e = zb_swivel_ease(t, 1);
			swiv_deg = ZB_SWIVEL_IN_DEG * (1.0 - e);
			swiv_alpha = (float)fmin(1.0, fmax(0.15, t / 0.12));
			swiv_active = true;
		}
	}

	g_has_visible_anim = false;
	gpu_batch_rect(0.0, 0.0, w, h, bg, 1.0f);

	if (swiv_active) {
		gpu_batch_push_swivel(0.0, h, swiv_deg * 0.65);
		gpu_batch_push_alpha(swiv_alpha);
	}

	/* Single non-scissored SDF pass for header + search bar */
	draw_picker_header_sdf(w, fg, acc, 1.0f);
	if (is_emoji_mode()) {
		double sy0 = g_grid_y0 + g_grid_h;
		double sh = EMOJI_SEARCH_H + 14.0;
		gpu_batch_rect(0.0, sy0, w, sh, bg, 1.0f);
		double bx = ZMC_MARGIN, by = sy0 + 6.0, bw = w - 2.0 * ZMC_MARGIN, bh = EMOJI_SEARCH_H - 4.0;
		uint32_t sbg = (g_emoji_typing || zmc.theme == ZMC_THEME_LIGHT) ? 0xFFFFFFu : 0x242424u;
		uint32_t sbd = g_emoji_typing ? acc : 0x737373u;
		gpu_batch_rect(bx, by, bw, bh, sbg, 1.0f);
		gpu_batch_sdf_rect(bx, by, bw, bh, 0.0, g_emoji_typing ? 2.0 : 1.0, sbd, 1.0f);
	}

	/* Single non-scissored mono text pass for header + search bar */
	draw_picker_header_text(w, fg, acc, 1.0f);
	if (is_emoji_mode()) {
		double sy0 = g_grid_y0 + g_grid_h;
		double bx = ZMC_MARGIN, by = sy0 + 6.0, bw = w - 2.0 * ZMC_MARGIN;
		if (g_emoji_query[0]) {
			uint32_t sfg = (g_emoji_typing || zmc.theme == ZMC_THEME_LIGHT) ? 0x000000u : 0xFFFFFFu;
			gpu_text_draw_str(g_emoji_query, ZTD_FONT_REGULAR, 14.5, bx + 12.0, by + 9.0, bw - 52.0, true, sfg, 1.0f);
			gpu_text_draw_str_centred("x", ZTD_FONT_SEMIBOLD, 14.0, bx + bw - 20.0, by + 9.0, 0xB8B8B8u, 1.0f);
		} else {
			gpu_text_draw_str("search emoji (:shortcode: or name)...", ZTD_FONT_REGULAR, 13.5, bx + 12.0, by + 10.0, bw - 24.0, true, 0x9E9E9Eu, 1.0f);
		}
	}

	double clip_top = g_grid_y0;
	double clip_bot = g_grid_y0 + g_grid_h;
	int r0 = (int)floor(g_scroll / g_row_step);
	int r1 = (int)ceil((g_scroll + g_grid_h) / g_row_step);
	if (r0 < 0) r0 = 0;
	if (r1 >= g_n_rows) r1 = g_n_rows - 1;

	gpu_batch_scissor_push(g_grid_x0, clip_top, g_grid_w, g_grid_h);
	bool do_squish = (fabs(g_emo_squish) > 0.002);
	if (do_squish) gpu_batch_push_squish(clip_top, clip_bot, g_emo_squish);

	/* Pass 1: SDF tile backgrounds */
	for (int row = r0; row <= r1; row++) {
		double ry = clip_top + row * g_row_step - g_scroll;
		if (ry + g_cell_h <= clip_top || ry >= clip_bot) continue;
		for (int col = 0; col < g_cols; col++) {
			int idx = cell_to_item_index(row, col);
			if (idx < 0) continue;
			double cx = g_grid_x0 + col * g_col_step;
			bool tilt = (g_press_row == row && g_press_col == col && g_press_val > 0.005);
			if (tilt) gpu_batch_push_tilt(cx, ry, g_cell_w, g_cell_h, g_press_val, g_press_fx, g_press_fy);
			gpu_batch_rect(cx, ry, g_cell_w, g_cell_h, tile_bg, 1.0f);
			if (tilt) gpu_batch_pop_transform();
		}
	}

	if (is_emoji_mode()) {
		/* Pass 2: Color Unicode emojis (single batched draw call) */
		double esz = fmin(30.0, g_cell_w * 0.54);
		for (int row = r0; row <= r1; row++) {
			double ry = clip_top + row * g_row_step - g_scroll;
			if (ry + g_cell_h <= clip_top || ry >= clip_bot) continue;
			for (int col = 0; col < g_cols; col++) {
				int idx = cell_to_item_index(row, col);
				if (idx < 0) continue;
				const struct board_item *it = &g_items[idx];
				if (it->id[0]) continue;
				double cx = g_grid_x0 + col * g_col_step;
				bool tilt = (g_press_row == row && g_press_col == col && g_press_val > 0.005);
				if (tilt) gpu_batch_push_tilt(cx, ry, g_cell_w, g_cell_h, g_press_val, g_press_fx, g_press_fy);
				gpu_text_draw_emoji(it->display, cx + g_cell_w * 0.5, ry + g_cell_h * 0.5, esz, 1.0f);
				if (tilt) gpu_batch_pop_transform();
			}
		}

		/* Pass 3: Custom/animated emoji quads */
		for (int row = r0; row <= r1; row++) {
			double ry = clip_top + row * g_row_step - g_scroll;
			if (ry + g_cell_h <= clip_top || ry >= clip_bot) continue;
			for (int col = 0; col < g_cols; col++) {
				int idx = cell_to_item_index(row, col);
				if (idx < 0) continue;
				const struct board_item *it = &g_items[idx];
				if (!it->id[0]) continue;
				double cx = g_grid_x0 + col * g_col_step;
				double pad = 8.0;
				double qw = g_cell_w - pad * 2.0;
				if (it->animated) {
					struct ztd_anim a;
					if (media_anim_tex(it->url, 64, 16, &a) && a.tex) {
						float uv[4] = { 0, 0, 1, 1 };
						if (media_anim_uv(&a, now_ms, uv)) {
							gpu_batch_quad(a.tex, uv[0], uv[1], uv[2], uv[3], cx + pad, ry + pad, qw, qw, 1.0f);
						}
						if (a.n_frames > 1) g_has_visible_anim = true;
					}
				} else {
					int tw = 0, th = 0;
					gpu_tex_t tex = media_image_tex(it->url, 64, &tw, &th);
					if (tex) gpu_batch_quad(tex, 0, 0, 1, 1, cx + pad, ry + pad, qw, qw, 1.0f);
				}
			}
		}

		/* Pass 4: Fallback shortcodes for custom emojis not yet loaded */
		for (int row = r0; row <= r1; row++) {
			double ry = clip_top + row * g_row_step - g_scroll;
			if (ry + g_cell_h <= clip_top || ry >= clip_bot) continue;
			for (int col = 0; col < g_cols; col++) {
				int idx = cell_to_item_index(row, col);
				if (idx < 0) continue;
				const struct board_item *it = &g_items[idx];
				if (!it->id[0]) continue;
				double cx = g_grid_x0 + col * g_col_step;
				int tw = 0, th = 0;
				bool ready = false;
				if (it->animated) {
					struct ztd_anim a;
					ready = media_anim_tex(it->url, 64, 16, &a) && a.tex;
				} else {
					ready = (media_image_tex(it->url, 64, &tw, &th) != 0);
				}
				if (!ready) {
					gpu_text_draw_str_centred(it->label, ZTD_FONT_MONO, 9.0, cx + g_cell_w * 0.5, ry + g_cell_h * 0.5 - 5.0, fg, 0.85f);
				}
			}
		}
	} else if (g_mode == BM_STICKERS) {
		for (int row = r0; row <= r1; row++) {
			double ry = clip_top + row * g_row_step - g_scroll;
			if (ry + g_cell_h <= clip_top || ry >= clip_bot) continue;
			for (int col = 0; col < g_cols; col++) {
				int idx = cell_to_item_index(row, col);
				if (idx < 0) continue;
				const struct board_item *it = &g_items[idx];
				double cx = g_grid_x0 + col * g_col_step;
				double dw = g_cell_w - 8.0, dh = g_cell_h - 24.0;
				if (it->format_type == 1) {
					int tw = 0, th = 0;
					gpu_tex_t tex = media_image_tex(it->url, 128, &tw, &th);
					if (tex && tw > 0 && th > 0) {
						double sc = fmin(dw / tw, dh / th);
						double rw = tw * sc, rh = th * sc;
						gpu_batch_quad(tex, 0, 0, 1, 1, cx + 4.0 + (dw - rw) * 0.5, ry + 4.0 + (dh - rh) * 0.5, rw, rh, 1.0f);
					}
				} else {
					struct ztd_sticker s;
					memset(&s, 0, sizeof(s));
					snprintf(s.id, sizeof(s.id), "%s", it->id);
					s.format_type = it->format_type;
					struct ztd_anim a;
					if (media_anim_sticker_tex(&s, 112, &a) && a.tex) {
						float uv[4] = { 0, 0, 1, 1 };
						if (media_anim_uv(&a, now_ms, uv)) {
							double sc = fmin(dw / fmax(1, a.frame_w), dh / fmax(1, a.frame_h));
							double rw = a.frame_w * sc, rh = a.frame_h * sc;
							gpu_batch_quad(a.tex, uv[0], uv[1], uv[2], uv[3], cx + 4.0 + (dw - rw) * 0.5, ry + 4.0 + (dh - rh) * 0.5, rw, rh, 1.0f);
						}
						if (a.n_frames > 1) g_has_visible_anim = true;
					}
				}
				gpu_text_draw_str(it->label, ZTD_FONT_REGULAR, 10.0, cx + 4.0, ry + g_cell_h - 17.0, g_cell_w - 8.0, true, fg, 1.0f);
			}
		}
	} else if (g_mode == BM_GIFS) {
		for (int row = r0; row <= r1; row++) {
			double ry = clip_top + row * g_row_step - g_scroll;
			if (ry + g_cell_h <= clip_top || ry >= clip_bot) continue;
			for (int col = 0; col < g_cols; col++) {
				int idx = cell_to_item_index(row, col);
				if (idx < 0) continue;
				const struct board_item *it = &g_items[idx];
				double cx = g_grid_x0 + col * g_col_step;
				double dw = g_cell_w - 8.0, dh = g_cell_h - 24.0;
				const char *purl = it->preview_url[0] ? it->preview_url : it->url;
				struct ztd_anim a;
				if (purl[0] && media_anim_tex(purl, 180, 14, &a) && a.tex) {
					float uv[4] = { 0, 0, 1, 1 };
					if (media_anim_uv(&a, now_ms, uv)) {
						double sc = fmin(dw / fmax(1, a.frame_w), dh / fmax(1, a.frame_h));
						double rw = a.frame_w * sc, rh = a.frame_h * sc;
						gpu_batch_quad(a.tex, uv[0], uv[1], uv[2], uv[3], cx + 4.0 + (dw - rw) * 0.5, ry + 4.0 + (dh - rh) * 0.5, rw, rh, 1.0f);
					}
					if (a.n_frames > 1) g_has_visible_anim = true;
				}
				gpu_text_draw_str(it->label[0] ? it->label : "GIF", ZTD_FONT_REGULAR, 10.0, cx + 6.0, ry + g_cell_h - 17.0, g_cell_w - 12.0, true, fg, 1.0f);
			}
		}
	} else if (g_mode == BM_REACT_USERS) {
		for (int row = r0; row <= r1; row++) {
			double ry = clip_top + row * g_row_step - g_scroll;
			if (ry + g_cell_h <= clip_top || ry >= clip_bot) continue;
			int idx = cell_to_item_index(row, 0);
			if (idx < 0) continue;
			const struct board_item *it = &g_items[idx];
			double av = g_cell_h - 12.0;
			ui_gpu_avatar("avatars", it->id, it->preview_url, it->label, g_grid_x0 + 6.0, ry + 6.0, av, NULL, tile_bg);
			gpu_text_draw_str(it->label, ZTD_FONT_SEMILIGHT, 16.0, g_grid_x0 + av + 16.0, ry + g_cell_h * 0.5 - 10.0, g_grid_w - av - 24.0, true, fg, 1.0f);
		}
	}

	if (do_squish) gpu_batch_pop_transform();
	gpu_batch_scissor_pop();

	if (swiv_active) {
		gpu_batch_pop_alpha();
		gpu_batch_pop_transform();
	}
}

bool ui_boards_touch(int phase, int id, double x, double y, uint32_t time) {
	if (g_mode == BM_NONE || !g_picker_open) return false;
	double w = zmc.width > 0 ? (double)zmc.width : 360.0;

	if (phase == 0) {
		uint64_t now_us = platform_now_us();
		g_flinging = false;
		g_dragging = true;
		g_drag_id = id;
		g_down_x = x;
		g_down_y = y;
		g_last_y = y;
		g_down_scroll = g_scroll;
		g_emo_squish = 0.0;
		g_emo_squish_vel = 0.0;
		g_last_t = time;
		g_last_move_us = now_us;
		g_vel_y = 0.0;
		g_moved = false;
		if (y >= g_grid_y0 && y < g_grid_y0 + g_grid_h && x >= g_grid_x0 && x < g_grid_x0 + g_grid_w) {
			int col = (int)((x - g_grid_x0) / g_col_step);
			int row = (int)((y - g_grid_y0 + g_scroll) / g_row_step);
			if (cell_to_item_index(row, col) >= 0) {
				g_press_row = row;
				g_press_col = col;
				g_press_fx = fmax(0.0, fmin(1.0, fmod(x - g_grid_x0, g_col_step) / g_cell_w));
				g_press_fy = fmax(0.0, fmin(1.0, fmod(y - g_grid_y0 + g_scroll, g_row_step) / g_cell_h));
				g_press_from = g_press_val;
				g_press_to = 1.0;
				g_press_start_us = now_us;
				ztd_frame_sync();
			}
		}
		return true;
	}
	if (!g_dragging || id != g_drag_id) return true;
	if (phase == 1) {
		uint64_t now_us = platform_now_us();
		double dy = y - g_last_y;
		double dt_ms = (time > g_last_t) ? (double)(time - g_last_t) : ((double)(now_us - g_last_move_us) / 1000.0);
		if (dt_ms < 4.0) dt_ms = 4.0;
		if (dt_ms > 80.0) dt_ms = 80.0;
		if (fabs(y - g_down_y) > 8.0 || fabs(x - g_down_x) > 8.0) {
			g_moved = true;
			if (g_press_row >= 0) {
				g_press_from = g_press_val;
				g_press_to = 0.0;
				g_press_start_us = now_us;
			}
		}
		if (g_moved && g_down_y >= g_grid_y0 && g_down_y <= g_grid_y0 + g_grid_h) {
			g_scroll = g_down_scroll - (y - g_down_y);
			if (g_scroll < 0.0) { g_emo_squish = fmin(1.0, -g_scroll / 140.0); g_scroll = 0.0; }
			else if (g_scroll > g_max_scroll) { g_emo_squish = fmax(-1.0, -(g_scroll - g_max_scroll) / 140.0); g_scroll = g_max_scroll; }
			else { g_emo_squish = 0.0; }
			double iv = -(dy / dt_ms) * 1000.0;
			g_vel_y = g_vel_y * 0.4 + iv * 0.6;
			zmc_present();
		}
		g_last_y = y;
		g_last_t = time;
		g_last_move_us = now_us;
		return true;
	}
	uint64_t now_us = platform_now_us();
	g_dragging = false;
	if (g_press_row >= 0) {
		g_press_from = g_press_val;
		g_press_to = 0.0;
		g_press_start_us = now_us;
	}
	if (fabs(g_emo_squish) > 0.002) {
		g_emo_squish_us = now_us;
		g_emo_squish_vel = 0.0;
	}
	if (phase == 2 && !g_moved) {
		double tx = g_down_x, ty = g_down_y;
		if (tx >= w - ZMC_MARGIN - 40.0 && ty < 46.0) {
			zmc_haptic("tap");
			close_picker();
			return true;
		}
		if (g_mode != BM_REACT_USERS && g_mode != BM_EMOJI_REACT && ty < 42.0) {
			double lx = ZMC_MARGIN;
			double w0 = gpu_text_measure_width("emoji", ZTD_FONT_SEMIBOLD, 21.0) + 22.0;
			double w1 = gpu_text_measure_width("stickers", ZTD_FONT_SEMIBOLD, 21.0) + 22.0;
			if (tx >= lx && tx < lx + w0) {
				g_mode = BM_EMOJI_COMPOSER;
				g_tab = 0;
				g_gif_typing = false;
				ztd_set_keyboard(false, 0);
				picker_open_now();
			} else if (tx >= lx + w0 && tx < lx + w0 + w1) {
				g_mode = BM_STICKERS;
				g_emoji_typing = false;
				g_gif_typing = false;
				ztd_set_keyboard(false, 0);
				picker_open_now();
			} else if (tx >= lx + w0 + w1 && tx < w - 52.0) {
				g_mode = BM_GIFS;
				g_emoji_typing = false;
				g_gif_typing = false;
				ztd_set_keyboard(false, 0);
				start_gif_fetch(g_gif_query);
				picker_open_now();
			}
			return true;
		}
		if (is_emoji_mode() && ty >= 42.0 && ty < 66.0) {
			int nt = (int)((tx - ZMC_MARGIN) / 72.0);
			if (nt >= 0 && nt < 3) {
				g_tab = nt;
				g_emoji_query[0] = '\0';
				g_emoji_typing = false;
				ztd_set_keyboard(false, 0);
				board_rebuild_items();
				picker_compute_layout();
				g_scroll = mru_bottom_right() ? g_max_scroll : 0.0;
				zmc_present();
			}
			return true;
		}
		if (g_mode == BM_EMOJI_REACT && ty >= 66.0 && ty < g_grid_y0) {
			g_super_react = !g_super_react;
			zmc_present();
			return true;
		}
		if (g_mode == BM_GIFS && ty >= 48.0 && ty < 92.0) {
			if (tx >= w - ZMC_MARGIN - 68.0) {
				g_gif_typing = false;
				ztd_set_keyboard(false, 0);
				start_gif_fetch(g_gif_query);
			} else {
				g_gif_typing = true;
				ztd_set_keyboard(true, 92);
			}
			zmc_present();
			return true;
		}
		if (is_emoji_mode() && ty >= g_grid_y0 + g_grid_h && ty <= g_grid_y0 + g_grid_h + EMOJI_SEARCH_H + 14.0) {
			if (g_emoji_query[0] && tx >= w - ZMC_MARGIN - 36.0) {
				g_emoji_query[0] = '\0';
				board_rebuild_items();
				picker_compute_layout();
				g_scroll = mru_bottom_right() ? g_max_scroll : 0.0;
				zmc_present();
				return true;
			}
			g_emoji_typing = true;
			ztd_set_keyboard(true, (int)(g_grid_y0 + g_grid_h + EMOJI_SEARCH_H + 14.0));
			zmc_present();
			return true;
		}
		if (ty >= g_grid_y0 && ty < g_grid_y0 + g_grid_h && tx >= g_grid_x0 && tx < g_grid_x0 + g_grid_w) {
			int col = (int)((tx - g_grid_x0) / g_col_step);
			int row = (int)((ty - g_grid_y0 + g_scroll) / g_row_step);
			int idx = cell_to_item_index(row, col);
			if (idx >= 0) {
				zmc_haptic("tap");
				pick_item(idx);
			}
			return true;
		}
	} else if (phase == 2 && g_moved && fabs(g_vel_y) > 40.0) {
		g_flinging = true;
		g_fling_us = now_us;
	}
	ztd_frame_sync();
	return true;
}

bool ui_boards_is_typing(void) {
	if (g_mode == BM_NONE || !g_picker_open) return false;
	return (is_emoji_mode() && g_emoji_typing) || (g_mode == BM_GIFS && g_gif_typing);
}

void ui_boards_text(const char *typed) {
	if (!typed) return;
	if (is_emoji_mode() && g_emoji_typing) {
		size_t len = strlen(g_emoji_query);
		if (strcmp(typed, "\b") == 0) {
			while (len > 0 && (g_emoji_query[len - 1] & 0xC0) == 0x80) len--;
			if (len > 0) g_emoji_query[len - 1] = '\0';
		} else if (strcmp(typed, "\n") == 0 || strcmp(typed, "\r") == 0) {
			g_emoji_typing = false;
			ztd_set_keyboard(false, 0);
		} else if ((unsigned char)typed[0] >= 32 && len + strlen(typed) + 1 < sizeof(g_emoji_query)) {
			strcat(g_emoji_query, typed);
		}
		board_rebuild_items();
		picker_compute_layout();
		g_scroll = mru_bottom_right() ? g_max_scroll : 0.0;
		zmc_present();
		return;
	}
	if (g_mode == BM_GIFS && g_gif_typing) {
		size_t len = strlen(g_gif_query);
		if (strcmp(typed, "\b") == 0) {
			while (len > 0 && (g_gif_query[len - 1] & 0xC0) == 0x80) len--;
			if (len > 0) g_gif_query[len - 1] = '\0';
		} else if (strcmp(typed, "\n") == 0 || strcmp(typed, "\r") == 0) {
			g_gif_typing = false;
			ztd_set_keyboard(false, 0);
			start_gif_fetch(g_gif_query);
		} else if ((unsigned char)typed[0] >= 32 && len + strlen(typed) + 1 < sizeof(g_gif_query)) {
			strcat(g_gif_query, typed);
		}
		zmc_present();
	}
}

bool ui_boards_back(void) {
	if (g_mode == BM_NONE || !g_picker_open) return false;
	if (g_emoji_typing) {
		g_emoji_typing = false;
		ztd_set_keyboard(false, 0);
		zmc_present();
		return true;
	}
	if (g_gif_typing) {
		g_gif_typing = false;
		ztd_set_keyboard(false, 0);
		zmc_present();
		return true;
	}
	close_picker();
	return true;
}

static void add_set_hit(double x, double y, double w, double h, int action, int arg) {
	if (g_n_set_hits >= 32) return;
	g_set_hits[g_n_set_hits++] = (struct sec_hit){ x, y, w, h, action, arg };
}

static void *patch_profile_thread(void *arg) {
	(void)arg;
	char err[128] = "";
	bool ok = rest_patch_me(g_edit_name, g_edit_bio, g_edit_pronouns, err, sizeof(err));
	snprintf(g_set_msg, sizeof(g_set_msg), "%s", ok ? "Profile saved." : (err[0] ? err : "Save failed"));
	store_wake_ui();
	return NULL;
}

struct status_job { char status[24]; char custom[160]; };
static void *patch_status_thread(void *arg) {
	struct status_job *j = arg;
	gateway_send_presence(j->status, j->custom);
	rest_patch_custom_status(j->status, j->custom);
	free(j);
	store_wake_ui();
	return NULL;
}

static void apply_status(const char *st, const char *custom) {
	struct ztd_config cfg = config_snapshot();
	snprintf(cfg.status, sizeof(cfg.status), "%s", st && st[0] ? st : "online");
	snprintf(cfg.custom_status, sizeof(cfg.custom_status), "%s", custom ? custom : "");
	config_set(&cfg);
	struct status_job *j = calloc(1, sizeof(*j));
	if (j) {
		snprintf(j->status, sizeof(j->status), "%s", cfg.status);
		snprintf(j->custom, sizeof(j->custom), "%s", cfg.custom_status);
		pthread_t th;
		if (pthread_create(&th, NULL, patch_status_thread, j) == 0) pthread_detach(th);
		else free(j);
	}
	zmc_present();
}

static const char *chan_prefix(int type) {
	if (type == 2 || type == 13) return "vol";
	if (type == 5) return "ann";
	if (type == 15 || type == 16) return "frm";
	return "#";
}

static void rebuild_members(void) {
	g_n_members = 0;
	struct ztd_chat_snap *snap = async_snap_acquire_chat();
	if (!snap || !snap->msgs) {
		async_snap_release_chat(snap);
		return;
	}
	for (int i = snap->count - 1; i >= 0 && g_n_members < MAX_MEMBERS; i--) {
		const struct ztd_msg_view *m = &snap->msgs[i];
		if (!m->author_id[0]) continue;
		bool dup = false;
		for (int j = 0; j < g_n_members; j++) {
			if (strcmp(g_members[j].id, m->author_id) == 0) { dup = true; break; }
		}
		if (dup) continue;
		struct member_entry *e = &g_members[g_n_members++];
		snprintf(e->id, sizeof(e->id), "%s", m->author_id);
		snprintf(e->name, sizeof(e->name), "%s", m->author_name[0] ? m->author_name : "User");
		snprintf(e->avatar, sizeof(e->avatar), "%s", m->author_avatar);
	}
	async_snap_release_chat(snap);
}

static void draw_sec_header(const char *title, double w, uint32_t bg, uint32_t fg) {
	gpu_batch_rect(0.0, 0.0, w, SEC_HDR_H, bg, 1.0f);
	gpu_text_draw_str("<-", ZTD_FONT_SEMILIGHT, 22.0, ZMC_MARGIN, 18.0, 36.0, false, fg, 1.0f);
	gpu_text_draw_str(title ? title : "", ZTD_FONT_LIGHT, 30.0, ZMC_MARGIN + 34.0, 12.0,
		fmax(40.0, w - ZMC_MARGIN - 50.0), true, fg, 1.0f);
	uint32_t div = (zmc.theme == ZMC_THEME_LIGHT) ? 0xDCDCDCu : 0x262626u;
	gpu_batch_rect(0.0, SEC_HDR_H - 1.0, w, 1.0, div, 1.0f);
}

static double draw_gpu_textbox(double y, double w, const char *caption, const char *val, bool focused, int action) {
	uint32_t muted = (zmc.theme == ZMC_THEME_LIGHT) ? 0x666666u : 0x999999u;
	uint32_t acc = zmc.accent & 0xFFFFFFu;
	uint32_t fg = zmc_fg_color();
	gpu_text_draw_str(caption, ZTD_FONT_SEMIBOLD, 11.0, ZMC_MARGIN, y, w - 2.0 * ZMC_MARGIN, true, muted, 1.0f);
	y += 18.0;
	double bw = w - 2.0 * ZMC_MARGIN;
	uint32_t bbg = focused ? 0xFFFFFFu : (zmc.theme == ZMC_THEME_LIGHT ? 0xEAEAEAu : 0x222222u);
	uint32_t bfg = focused ? 0x000000u : fg;
	gpu_batch_rect(ZMC_MARGIN, y, bw, 38.0, bbg, 1.0f);
	gpu_batch_sdf_rect(ZMC_MARGIN, y, bw, 38.0, 0.0, focused ? 2.0 : 1.0, focused ? acc : 0x666666u, 1.0f);
	gpu_text_draw_str(val[0] ? val : " ", ZTD_FONT_REGULAR, 14.5, ZMC_MARGIN + 10.0, y + 9.0, bw - 20.0, true, bfg, 1.0f);
	add_set_hit(ZMC_MARGIN, y, bw, 38.0, action, 0);
	return y + 48.0;
}

static double draw_gpu_field(double y, double w, const char *caption, const char *val) {
	uint32_t muted = (zmc.theme == ZMC_THEME_LIGHT) ? 0x666666u : 0x999999u;
	uint32_t fg = zmc_fg_color();
	gpu_text_draw_str(caption, ZTD_FONT_SEMIBOLD, 11.0, ZMC_MARGIN, y, w - 2.0 * ZMC_MARGIN, true, muted, 1.0f);
	y += 18.0;
	gpu_text_draw_str(val && val[0] ? val : "-", ZTD_FONT_SEMILIGHT, 16.0, ZMC_MARGIN, y, w - 2.0 * ZMC_MARGIN, true, fg, 1.0f);
	return y + 32.0;
}

static double draw_gpu_button(double x, double y, double bw, const char *label, int action, uint32_t fg) {
	gpu_batch_sdf_rect(x, y, bw, 38.0, 0.0, 1.8, fg, 1.0f);
	gpu_text_draw_str_centred(label, ZTD_FONT_SEMIBOLD, 13.5, x + bw * 0.5, y + 10.0, fg, 1.0f);
	add_set_hit(x, y, bw, 38.0, action, 0);
	return y + 46.0;
}

static void render_settings_gpu(void) {
	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double h = zmc.height > 0 ? (double)zmc.height : 800.0;
	uint32_t bg = zmc_bg_color();
	uint32_t fg = zmc_fg_color();
	uint32_t acc = zmc.accent & 0xFFFFFFu;
	uint32_t muted = (zmc.theme == ZMC_THEME_LIGHT) ? 0x666666u : 0x9E9E9Eu;

	g_n_set_hits = 0;
	gpu_batch_rect(0.0, 0.0, w, h, bg, 1.0f);
	draw_sec_header("settings", w, bg, fg);

	struct ztd_config cfg = config_snapshot();
	char name[96];
	display_name_pick(cfg.global_name, cfg.username, name, sizeof(name));
	const char *status = g_app.gateway_connected ? (cfg.status[0] ? cfg.status : "online") : "offline";

	double vh = fmax(0.0, h - SEC_HDR_H);
	gpu_batch_scissor_push(0.0, SEC_HDR_H, w, vh);

	double y = SEC_HDR_H + 20.0 - g_sec_scroll;
	double pfp_x = floor((w - SET_PFP_SZ) * 0.5);
	double pfp_y = y;

	ui_gpu_avatar("avatars", cfg.user_id, cfg.avatar, name, pfp_x, pfp_y, SET_PFP_SZ, status, bg);
	add_set_hit(pfp_x, pfp_y, SET_PFP_SZ, SET_PFP_SZ, ACT_SETTINGS_STATUS_OPEN, 0);

	/* Circular WP8.1 pen edit button to the right of centered PFP */
	double pen_cx = w - ZMC_MARGIN - 22.0;
	double pen_cy = pfp_y + SET_PFP_SZ * 0.5;
	gpu_batch_sdf_circle(pen_cx, pen_cy, 17.0, 1.6, fg, 1.0f);
	gpu_batch_sdf_line(pen_cx - 6.0, pen_cy + 5.0, pen_cx + 5.0, pen_cy - 6.0, 2.6, fg, 1.0f);
	gpu_batch_sdf_tri(pen_cx - 7.5, pen_cy + 6.5, pen_cx - 7.0, pen_cy + 2.5, pen_cx - 3.5, pen_cy + 6.0, fg, 1.0f);
	add_set_hit(pen_cx - 24.0, pen_cy - 24.0, 48.0, 48.0, ACT_SETTINGS_EDIT_PROFILE, 0);

	y = pfp_y + SET_PFP_SZ + 14.0;
	gpu_text_draw_str_centred(name, ZTD_FONT_SEMILIGHT, 24.0, w * 0.5, y, fg, 1.0f);
	y += 32.0;

	char subline[180];
	snprintf(subline, sizeof(subline), "@%s%s%s", cfg.username[0] ? cfg.username : "user",
		cfg.pronouns[0] ? " • " : "", cfg.pronouns[0] ? cfg.pronouns : "");
	gpu_text_draw_str_centred(subline, ZTD_FONT_REGULAR, 13.0, w * 0.5, y, muted, 1.0f);
	y += 22.0;

	if (cfg.clan_tag[0]) {
		double tag_w = gpu_text_measure_width(cfg.clan_tag, ZTD_FONT_SEMIBOLD, 10.5) + 14.0;
		double tag_x = (w - tag_w) * 0.5;
		gpu_batch_rect(tag_x, y, tag_w, 18.0, 0x383D4Cu, 1.0f);
		gpu_text_draw_str_centred(cfg.clan_tag, ZTD_FONT_SEMIBOLD, 10.5, w * 0.5, y + 2.0, 0xF0F0F5u, 1.0f);
		y += 24.0;
	}

	if (cfg.custom_status[0]) {
		gpu_text_draw_str_centred(cfg.custom_status, ZTD_FONT_REGULAR, 13.0, w * 0.5, y, acc, 1.0f);
		y += 24.0;
	}
	y += 10.0;

	if (g_set_status_open || g_set_status_closing) {
		uint64_t now_us = platform_now_us();
		double deg = 0.0;
		float al = 1.0f;
		if (g_set_status_closing) {
			double t = fmin(1.0, ((double)(now_us - g_set_status_us) / 1000.0) / ZB_SWIVEL_OUT_MS);
			double e = zb_swivel_ease(t, 0);
			deg = ZB_SWIVEL_OUT_DEG * e;
			al = (float)fmax(0.0, 1.0 - t);
		} else {
			double t = ((double)(now_us - g_set_status_us) / 1000.0) / ZB_SWIVEL_IN_MS;
			if (t < 1.0) {
				double e = zb_swivel_ease(t, 1);
				deg = ZB_SWIVEL_IN_DEG * (1.0 - e);
				al = (float)fmin(1.0, fmax(0.15, t / 0.12));
			}
		}
		double card_h = 224.0;
		uint32_t cbg = (zmc.theme == ZMC_THEME_LIGHT) ? 0xEBEBEBu : 0x1C1C1Cu;
		gpu_batch_push_swivel(y, card_h, deg);
		gpu_batch_push_alpha(al);
		gpu_batch_rect(ZMC_MARGIN, y, w - 2.0 * ZMC_MARGIN, card_h, cbg, 1.0f);
		static const char *const st_keys[4] = { "online", "idle", "dnd", "invisible" };
		static const char *const st_labels[4] = { "Online", "Idle", "Do Not Disturb", "Invisible" };
		double sy = y + 8.0;
		for (int i = 0; i < 4; i++) {
			bool act = (strcmp(cfg.status, st_keys[i]) == 0);
			if (act) gpu_batch_rect(ZMC_MARGIN, sy, w - 2.0 * ZMC_MARGIN, 40.0, acc, 1.0f);
			gpu_batch_status_badge(strcmp(st_keys[i], "invisible") == 0 ? "offline" : st_keys[i],
				ZMC_MARGIN + 10.0, sy + 6.0, 28.0, act ? acc : cbg);
			gpu_text_draw_str(st_labels[i], ZTD_FONT_SEMILIGHT, 17.0, ZMC_MARGIN + 48.0, sy + 9.0,
				w - 2.0 * ZMC_MARGIN - 56.0, true, act ? 0xFFFFFFu : fg, 1.0f);
			add_set_hit(ZMC_MARGIN, sy, w - 2.0 * ZMC_MARGIN, 40.0, ACT_SETTINGS_STATUS_SET, i);
			sy += 42.0;
		}
		gpu_batch_rect(ZMC_MARGIN + 10.0, sy + 4.0, w - 2.0 * ZMC_MARGIN - 20.0, 1.0, 0x404040u, 1.0f);
		gpu_text_draw_str("Set a custom Status", ZTD_FONT_SEMIBOLD, 15.0, ZMC_MARGIN + 16.0, sy + 16.0,
			w - 2.0 * ZMC_MARGIN - 24.0, true, acc, 1.0f);
		add_set_hit(ZMC_MARGIN, sy + 6.0, w - 2.0 * ZMC_MARGIN, 40.0, ACT_SETTINGS_CUSTOM_STATUS_OPEN, 0);
		gpu_batch_pop_alpha();
		gpu_batch_pop_transform();
		y += card_h + 14.0;
	}

	if (g_set_custom_open) {
		y = draw_gpu_textbox(y, w, "CUSTOM STATUS", g_edit_custom, g_set_focus == 4, ACT_SETTINGS_CUSTOM_STATUS_FIELD);
		double after = draw_gpu_button(ZMC_MARGIN, y, 120.0, "save", ACT_SETTINGS_CUSTOM_STATUS_SAVE, fg);
		draw_gpu_button(ZMC_MARGIN + 132.0, y, 120.0, "clear", ACT_SETTINGS_CUSTOM_STATUS_CLEAR, fg);
		y = after + 10.0;
	}

	if (g_set_edit_open) {
		y = draw_gpu_textbox(y, w, "DISPLAY NAME", g_edit_name, g_set_focus == 1, ACT_SETTINGS_FIELD_NAME);
		y = draw_gpu_textbox(y, w, "PRONOUNS", g_edit_pronouns, g_set_focus == 2, ACT_SETTINGS_FIELD_PRONOUNS);
		y = draw_gpu_textbox(y, w, "BIO", g_edit_bio, g_set_focus == 3, ACT_SETTINGS_FIELD_BIO);
		double after = draw_gpu_button(ZMC_MARGIN, y, 120.0, "save", ACT_SETTINGS_SAVE_PROFILE, fg);
		draw_gpu_button(ZMC_MARGIN + 132.0, y, 120.0, "cancel", ACT_SETTINGS_CANCEL_EDIT, fg);
		y = after + 10.0;
	}

	if (g_set_msg[0]) {
		gpu_text_draw_str(g_set_msg, ZTD_FONT_SEMIBOLD, 13.0, ZMC_MARGIN, y, w - 2.0 * ZMC_MARGIN, true, acc, 1.0f);
		y += 24.0;
	}

	y = draw_gpu_field(y, w, "BIO", cfg.bio[0] ? cfg.bio : "No bio set.");
	char joined[48];
	format_snowflake_date(cfg.user_id, joined, sizeof(joined));
	y = draw_gpu_field(y, w, "MEMBER SINCE", joined);
	y = draw_gpu_field(y, w, "GATEWAY", g_app.gateway_connected ? "connected" : (g_app.gateway_status[0] ? g_app.gateway_status : "connecting..."));
	y = draw_gpu_field(y, w, "PLATFORM MODE", platform_ztos_live_tiles_enabled() ? "ztOS (Live Tiles + theme)" : "Standalone Linux (D-Bus + local config)");

	gpu_text_draw_str("THEME", ZTD_FONT_SEMIBOLD, 11.0, ZMC_MARGIN, y, w - 2.0 * ZMC_MARGIN, true, muted, 1.0f);
	y += 18.0;
	gpu_text_draw_str(zmc.theme == ZMC_THEME_LIGHT ? "light" : "dark", ZTD_FONT_SEMILIGHT, 18.0, ZMC_MARGIN, y, w - 2.0 * ZMC_MARGIN, true, acc, 1.0f);
	add_set_hit(ZMC_MARGIN, y - 18.0, w - 2.0 * ZMC_MARGIN, 50.0, ACT_TOGGLE_THEME, 0);
	y += 38.0;

	char acc_hex[24];
	snprintf(acc_hex, sizeof(acc_hex), "#%06X", acc);
	y = draw_gpu_field(y, w, "ACCENT", acc_hex);
	y += 10.0;
	y = draw_gpu_button(ZMC_MARGIN, y, 160.0, "sign out", ACT_LOGOUT, fg);

	double content_h = (y + g_sec_scroll) - SEC_HDR_H + 40.0;
	g_sec_max_scroll = fmax(0.0, content_h - vh);
	if (g_sec_scroll > g_sec_max_scroll) g_sec_scroll = g_sec_max_scroll;
	gpu_batch_scissor_pop();
}

static void render_guild_channels_gpu(void) {
	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double h = zmc.height > 0 ? (double)zmc.height : 800.0;
	uint32_t bg = zmc_bg_color();
	uint32_t fg = zmc_fg_color();
	uint32_t muted = (zmc.theme == ZMC_THEME_LIGHT) ? 0x666666u : 0x8F8F8Fu;
	uint32_t acc = zmc.accent & 0xFFFFFFu;

	gpu_batch_rect(0.0, 0.0, w, h, bg, 1.0f);
	draw_sec_header(g_app.active_guild_name[0] ? g_app.active_guild_name : "channels", w, bg, fg);

	struct ztd_lists_snap *snap = async_snap_acquire_lists();
	int n = (snap && snap->gchans) ? snap->n_gchans : 0;
	double vh = fmax(0.0, h - SEC_HDR_H);
	g_sec_max_scroll = fmax(0.0, n * GCHAN_ROW_H + 24.0 - vh);
	if (g_sec_scroll > g_sec_max_scroll) g_sec_scroll = g_sec_max_scroll;

	if (n == 0) {
		async_snap_release_lists(snap);
		gpu_text_draw_str("Loading channels...", ZTD_FONT_SEMILIGHT, 18.0, ZMC_MARGIN, SEC_HDR_H + 18.0, w - 2.0 * ZMC_MARGIN, true, muted, 1.0f);
		return;
	}

	gpu_batch_scissor_push(0.0, SEC_HDR_H, w, vh);
	int r0 = (int)floor(g_sec_scroll / GCHAN_ROW_H);
	int r1 = (int)ceil((g_sec_scroll + vh) / GCHAN_ROW_H);
	if (r0 < 0) r0 = 0;
	if (r1 >= n) r1 = n - 1;

	for (int i = r0; i <= r1; i++) {
		const struct ztd_channel *c = &snap->gchans[i];
		double ry = SEC_HDR_H + i * GCHAN_ROW_H - g_sec_scroll;
		if (c->type == 4) {
			gpu_text_draw_str(c->name, ZTD_FONT_SEMIBOLD, 11.5, ZMC_MARGIN, ry + 24.0, w - 2.0 * ZMC_MARGIN, true, muted, 1.0f);
			gpu_batch_rect(ZMC_MARGIN, ry + 42.0, w - 2.0 * ZMC_MARGIN, 1.0, 0x303030u, 1.0f);
		} else {
			bool tilt = (g_sec_press_row == i && g_sec_press_val > 0.005);
			if (tilt) gpu_batch_push_tilt(ZMC_MARGIN, ry, w - 2.0 * ZMC_MARGIN, GCHAN_ROW_H, g_sec_press_val, g_sec_press_fx, g_sec_press_fy);
			const char *pfx = chan_prefix(c->type);
			gpu_text_draw_str(pfx, ZTD_FONT_SEMIBOLD, 14.0, ZMC_MARGIN, ry + 16.0, 34.0, false, c->unread_count > 0 ? acc : muted, 1.0f);
			gpu_text_draw_str(c->name, c->unread_count > 0 ? ZTD_FONT_SEMIBOLD : ZTD_FONT_SEMILIGHT, 18.0,
				ZMC_MARGIN + 34.0, ry + 13.0, w - ZMC_MARGIN - 54.0, true, fg, 1.0f);
			if (c->topic[0]) {
				gpu_text_draw_str(c->topic, ZTD_FONT_REGULAR, 11.5, ZMC_MARGIN + 34.0, ry + 36.0,
					w - ZMC_MARGIN - 54.0, true, muted, 1.0f);
			}
			if (tilt) gpu_batch_pop_transform();
		}
	}
	gpu_batch_scissor_pop();
	async_snap_release_lists(snap);
}

static void render_mentions_gpu(void) {
	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double h = zmc.height > 0 ? (double)zmc.height : 800.0;
	uint32_t bg = zmc_bg_color();
	uint32_t fg = zmc_fg_color();
	uint32_t muted = (zmc.theme == ZMC_THEME_LIGHT) ? 0x666666u : 0x8F8F8Fu;
	uint32_t acc = zmc.accent & 0xFFFFFFu;

	gpu_batch_rect(0.0, 0.0, w, h, bg, 1.0f);
	draw_sec_header("mentions", w, bg, fg);

	if (g_mentions_n == 0) {
		gpu_text_draw_str("No mentions yet.", ZTD_FONT_SEMILIGHT, 18.0, ZMC_MARGIN, SEC_HDR_H + 18.0, w - 2.0 * ZMC_MARGIN, true, muted, 1.0f);
		return;
	}

	double vh = fmax(0.0, h - SEC_HDR_H);
	g_sec_max_scroll = fmax(0.0, g_mentions_n * MENTION_ROW_H + 24.0 - vh);
	if (g_sec_scroll > g_sec_max_scroll) g_sec_scroll = g_sec_max_scroll;

	gpu_batch_scissor_push(0.0, SEC_HDR_H, w, vh);
	int r0 = (int)floor(g_sec_scroll / MENTION_ROW_H);
	int r1 = (int)ceil((g_sec_scroll + vh) / MENTION_ROW_H);
	if (r0 < 0) r0 = 0;
	if (r1 >= g_mentions_n) r1 = g_mentions_n - 1;

	for (int i = r0; i <= r1; i++) {
		const struct ztd_mention *m = &g_mentions_buf[i];
		double ry = SEC_HDR_H + i * MENTION_ROW_H - g_sec_scroll;
		bool tilt = (g_sec_press_row == i && g_sec_press_val > 0.005);
		if (tilt) gpu_batch_push_tilt(ZMC_MARGIN, ry, w - 2.0 * ZMC_MARGIN, MENTION_ROW_H, g_sec_press_val, g_sec_press_fx, g_sec_press_fy);
		if (!m->read) gpu_batch_rect(ZMC_MARGIN, ry + 12.0, 4.0, MENTION_ROW_H - 24.0, acc, 1.0f);
		double tx = ZMC_MARGIN + 12.0;
		gpu_text_draw_str(m->author_name, ZTD_FONT_SEMIBOLD, 15.0, tx, ry + 10.0, w - tx - ZMC_MARGIN, true, fg, 1.0f);
		gpu_text_draw_str(m->content, ZTD_FONT_REGULAR, 13.0, tx, ry + 34.0, w - tx - ZMC_MARGIN, true, muted, 1.0f);
		gpu_batch_rect(ZMC_MARGIN, ry + MENTION_ROW_H - 1.0, w - 2.0 * ZMC_MARGIN, 1.0, 0x262626u, 1.0f);
		if (tilt) gpu_batch_pop_transform();
	}
	gpu_batch_scissor_pop();
}

static void render_members_gpu(void) {
	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double h = zmc.height > 0 ? (double)zmc.height : 800.0;
	uint32_t bg = zmc_bg_color();
	uint32_t fg = zmc_fg_color();
	uint32_t muted = (zmc.theme == ZMC_THEME_LIGHT) ? 0x666666u : 0x8F8F8Fu;

	gpu_batch_rect(0.0, 0.0, w, h, bg, 1.0f);
	draw_sec_header("members", w, bg, fg);

	double vh = fmax(0.0, h - SEC_HDR_H);
	double hdr_info_h = 58.0;
	g_sec_max_scroll = fmax(0.0, hdr_info_h + g_n_members * MEMBER_ROW_H + 24.0 - vh);
	if (g_sec_scroll > g_sec_max_scroll) g_sec_scroll = g_sec_max_scroll;

	gpu_batch_scissor_push(0.0, SEC_HDR_H, w, vh);
	double y0 = SEC_HDR_H + 10.0 - g_sec_scroll;
	gpu_text_draw_str(g_app.active_channel_title[0] ? g_app.active_channel_title : "channel",
		ZTD_FONT_SEMILIGHT, 19.0, ZMC_MARGIN, y0, w - 2.0 * ZMC_MARGIN, true, fg, 1.0f);
	gpu_text_draw_str(g_app.active_channel_is_dm ? "Direct Message" : "Channel",
		ZTD_FONT_REGULAR, 12.0, ZMC_MARGIN, y0 + 26.0, w - 2.0 * ZMC_MARGIN, true, muted, 1.0f);

	double list_y = y0 + hdr_info_h;
	for (int i = 0; i < g_n_members; i++) {
		double ry = list_y + i * MEMBER_ROW_H;
		if (ry + MEMBER_ROW_H < SEC_HDR_H || ry > h) continue;
		const struct member_entry *e = &g_members[i];
		struct ztd_user u;
		const char *st = (store_get_user(e->id, &u) && u.status[0]) ? u.status : "offline";
		ui_gpu_avatar("avatars", e->id, e->avatar, e->name, ZMC_MARGIN, ry + 8.0, 44.0, st, bg);
		gpu_text_draw_str(e->name, ZTD_FONT_SEMILIGHT, 17.5, ZMC_MARGIN + 56.0, ry + 18.0, w - ZMC_MARGIN - 68.0, true, fg, 1.0f);
	}
	gpu_batch_scissor_pop();
}

void ui_secondary_render(enum ztd_gpu_page page) {
	if (page == GPU_PAGE_SETTINGS) render_settings_gpu();
	else if (page == GPU_PAGE_GUILD_CHANNELS) render_guild_channels_gpu();
	else if (page == GPU_PAGE_MENTIONS) render_mentions_gpu();
	else if (page == GPU_PAGE_MEMBERS) render_members_gpu();
}

static void activate_settings_hit(int action, int arg) {
	if (action == ACT_SETTINGS_STATUS_OPEN) {
		zmc_haptic("tap");
		if (g_set_status_open) {
			g_set_status_open = false;
			g_set_status_closing = true;
		} else {
			g_set_status_open = true;
			g_set_status_closing = false;
		}
		g_set_status_us = platform_now_us();
		g_set_edit_open = false;
		g_set_custom_open = false;
		g_set_focus = 0;
		ztd_set_keyboard(false, 0);
		ztd_frame_sync();
		zmc_present();
		return;
	}
	if (action == ACT_SETTINGS_STATUS_SET && arg >= 0 && arg < 4) {
		static const char *const st_keys[4] = { "online", "idle", "dnd", "invisible" };
		zmc_haptic("tap");
		struct ztd_config cfg = config_snapshot();
		g_set_status_open = false;
		g_set_status_closing = true;
		g_set_status_us = platform_now_us();
		apply_status(st_keys[arg], cfg.custom_status);
		return;
	}
	if (action == ACT_SETTINGS_CUSTOM_STATUS_OPEN) {
		zmc_haptic("tap");
		struct ztd_config cfg = config_snapshot();
		snprintf(g_edit_custom, sizeof(g_edit_custom), "%s", cfg.custom_status);
		g_set_status_open = false;
		g_set_status_closing = false;
		g_set_custom_open = true;
		g_set_edit_open = false;
		g_set_focus = 4;
		ztd_set_keyboard(true, 340);
		zmc_present();
		return;
	}
	if (action == ACT_SETTINGS_CUSTOM_STATUS_FIELD) {
		g_set_focus = 4;
		ztd_set_keyboard(true, 340);
		zmc_present();
		return;
	}
	if (action == ACT_SETTINGS_CUSTOM_STATUS_SAVE) {
		zmc_haptic("tap");
		struct ztd_config cfg = config_snapshot();
		g_set_custom_open = false;
		g_set_focus = 0;
		ztd_set_keyboard(false, 0);
		apply_status(cfg.status[0] ? cfg.status : "online", g_edit_custom);
		return;
	}
	if (action == ACT_SETTINGS_CUSTOM_STATUS_CLEAR) {
		zmc_haptic("tap");
		struct ztd_config cfg = config_snapshot();
		g_edit_custom[0] = '\0';
		g_set_custom_open = false;
		g_set_focus = 0;
		ztd_set_keyboard(false, 0);
		apply_status(cfg.status[0] ? cfg.status : "online", "");
		return;
	}
	if (action == ACT_SETTINGS_EDIT_PROFILE) {
		zmc_haptic("tap");
		struct ztd_config cfg = config_snapshot();
		snprintf(g_edit_name, sizeof(g_edit_name), "%s", cfg.global_name);
		snprintf(g_edit_pronouns, sizeof(g_edit_pronouns), "%s", cfg.pronouns);
		snprintf(g_edit_bio, sizeof(g_edit_bio), "%s", cfg.bio);
		g_set_edit_open = !g_set_edit_open;
		g_set_status_open = false;
		g_set_status_closing = false;
		g_set_custom_open = false;
		g_set_focus = 0;
		g_set_msg[0] = '\0';
		ztd_set_keyboard(false, 0);
		zmc_present();
		return;
	}
	if (action == ACT_SETTINGS_FIELD_NAME) { g_set_focus = 1; ztd_set_keyboard(true, 340); zmc_present(); return; }
	if (action == ACT_SETTINGS_FIELD_PRONOUNS) { g_set_focus = 2; ztd_set_keyboard(true, 400); zmc_present(); return; }
	if (action == ACT_SETTINGS_FIELD_BIO) { g_set_focus = 3; ztd_set_keyboard(true, 460); zmc_present(); return; }
	if (action == ACT_SETTINGS_CANCEL_EDIT) {
		g_set_edit_open = false;
		g_set_focus = 0;
		ztd_set_keyboard(false, 0);
		zmc_present();
		return;
	}
	if (action == ACT_SETTINGS_SAVE_PROFILE) {
		zmc_haptic("tap");
		g_set_edit_open = false;
		g_set_focus = 0;
		ztd_set_keyboard(false, 0);
		snprintf(g_set_msg, sizeof(g_set_msg), "Saving...");
		pthread_t th;
		if (pthread_create(&th, NULL, patch_profile_thread, NULL) == 0) pthread_detach(th);
		zmc_present();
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
		zmc.page_solid = true;
		zmc.page_rgb = zmc_bg_color();
		config_set(&cfg);
		async_config_save_deferred();
		zmc_present();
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
		ztd_nav_go(GPU_PAGE_LOGIN, -1);
	}
}

bool ui_secondary_touch(enum ztd_gpu_page page, int phase, int id, double x, double y, uint32_t time) {
	(void)time;
	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	uint64_t now_us = platform_now_us();

	if (phase == 0) {
		g_sec_flinging = false;
		g_sec_dragging = true;
		g_sec_drag_id = id;
		g_sec_down_x = x;
		g_sec_down_y = y;
		g_sec_last_y = y;
		g_sec_down_scroll = g_sec_scroll;
		g_sec_last_us = now_us;
		g_sec_vel = 0.0;
		g_sec_moved = false;
		if ((page == GPU_PAGE_GUILD_CHANNELS || page == GPU_PAGE_MENTIONS) && y >= SEC_HDR_H) {
			double rh = (page == GPU_PAGE_GUILD_CHANNELS) ? GCHAN_ROW_H : MENTION_ROW_H;
			int row = (int)((y - SEC_HDR_H + g_sec_scroll) / rh);
			if (row >= 0) {
				g_sec_press_row = row;
				g_sec_press_fx = fmax(0.0, fmin(1.0, x / fmax(1.0, w)));
				g_sec_press_fy = fmax(0.0, fmin(1.0, fmod(y - SEC_HDR_H + g_sec_scroll, rh) / rh));
				g_sec_press_from = g_sec_press_val;
				g_sec_press_to = 1.0;
				g_sec_press_us = now_us;
				ztd_frame_sync();
			}
		}
		return true;
	}
	if (!g_sec_dragging || id != g_sec_drag_id) return true;
	if (phase == 1) {
		double dy = y - g_sec_last_y;
		double dt_ms = (g_sec_last_us > 0 && now_us > g_sec_last_us) ? (double)(now_us - g_sec_last_us) / 1000.0 : 16.0;
		if (dt_ms < 4.0) dt_ms = 4.0;
		if (dt_ms > 80.0) dt_ms = 80.0;
		if (fabs(y - g_sec_down_y) > 8.0 || fabs(x - g_sec_down_x) > 8.0) {
			g_sec_moved = true;
			if (g_sec_press_row >= 0) {
				g_sec_press_from = g_sec_press_val;
				g_sec_press_to = 0.0;
				g_sec_press_us = now_us;
			}
		}
		if (g_sec_moved && g_sec_down_y >= SEC_HDR_H) {
			g_sec_scroll = g_sec_down_scroll - (y - g_sec_down_y);
			if (g_sec_scroll < 0.0) g_sec_scroll = 0.0;
			if (g_sec_scroll > g_sec_max_scroll) g_sec_scroll = g_sec_max_scroll;
			double iv = -(dy / dt_ms) * 1000.0;
			g_sec_vel = g_sec_vel * 0.4 + iv * 0.6;
			zmc_present();
		}
		g_sec_last_y = y;
		g_sec_last_us = now_us;
		return true;
	}
	g_sec_dragging = false;
	if (g_sec_press_row >= 0) {
		g_sec_press_from = g_sec_press_val;
		g_sec_press_to = 0.0;
		g_sec_press_us = now_us;
	}
	if (phase == 2 && !g_sec_moved) {
		double tx = g_sec_down_x, ty = g_sec_down_y;
		if (ty < SEC_HDR_H && tx < 90.0) {
			zmc_haptic("tap");
			ui_secondary_back(page);
			return true;
		}
		if (page == GPU_PAGE_SETTINGS) {
			for (int i = g_n_set_hits - 1; i >= 0; i--) {
				const struct sec_hit *ht = &g_set_hits[i];
				if (tx >= ht->x && tx <= ht->x + ht->w && ty >= ht->y && ty <= ht->y + ht->h) {
					activate_settings_hit(ht->action, ht->arg);
					return true;
				}
			}
			return true;
		}
		if (page == GPU_PAGE_GUILD_CHANNELS && ty >= SEC_HDR_H) {
			int idx = (int)((ty - SEC_HDR_H + g_sec_scroll) / GCHAN_ROW_H);
			struct ztd_lists_snap *snap = async_snap_acquire_lists();
			if (snap && snap->gchans && idx >= 0 && idx < snap->n_gchans && snap->gchans[idx].type != 4) {
				char gid[32], cid[32], name[128];
				int ctype = snap->gchans[idx].type;
				snprintf(gid, sizeof(gid), "%s", snap->gchans[idx].guild_id);
				snprintf(cid, sizeof(cid), "%s", snap->gchans[idx].id);
				snprintf(name, sizeof(name), "%s", snap->gchans[idx].name);
				async_snap_release_lists(snap);
				zmc_haptic("click");
				if (ctype == 15 || ctype == 16) rest_fetch_forum_threads_async(gid, cid);
				char title[148];
				snprintf(title, sizeof(title), "%s %s", chan_prefix(ctype), name);
				ui_chat_open(cid, title, false);
			} else {
				async_snap_release_lists(snap);
			}
			return true;
		}
		if (page == GPU_PAGE_MENTIONS && ty >= SEC_HDR_H) {
			int idx = (int)((ty - SEC_HDR_H + g_sec_scroll) / MENTION_ROW_H);
			if (idx >= 0 && idx < g_mentions_n) {
				zmc_haptic("click");
				ui_chat_open(g_mentions_buf[idx].channel_id, g_mentions_buf[idx].author_name, false);
			}
			return true;
		}
	} else if (phase == 2 && g_sec_moved && fabs(g_sec_vel) > 40.0) {
		g_sec_flinging = true;
		g_sec_fling_us = now_us;
	}
	ztd_frame_sync();
	return true;
}

bool ui_secondary_is_typing(enum ztd_gpu_page page) {
	return page == GPU_PAGE_SETTINGS && g_set_focus != 0;
}

void ui_secondary_text(enum ztd_gpu_page page, const char *typed) {
	if (!ui_secondary_is_typing(page) || !typed) return;
	char *dst = NULL;
	size_t cap = 0;
	if (g_set_focus == 1) { dst = g_edit_name; cap = sizeof(g_edit_name); }
	else if (g_set_focus == 2) { dst = g_edit_pronouns; cap = sizeof(g_edit_pronouns); }
	else if (g_set_focus == 3) { dst = g_edit_bio; cap = sizeof(g_edit_bio); }
	else if (g_set_focus == 4) { dst = g_edit_custom; cap = sizeof(g_edit_custom); }
	if (!dst) return;
	size_t len = strlen(dst);
	if (strcmp(typed, "\b") == 0) {
		while (len > 0 && (dst[len - 1] & 0xC0) == 0x80) len--;
		if (len > 0) dst[len - 1] = '\0';
	} else if (strcmp(typed, "\n") == 0 || strcmp(typed, "\r") == 0) {
		g_set_focus = 0;
		ztd_set_keyboard(false, 0);
	} else if ((unsigned char)typed[0] >= 32 && len + strlen(typed) + 1 < cap) {
		strcat(dst, typed);
	}
	zmc_present();
}

bool ui_secondary_back(enum ztd_gpu_page page) {
	if (page == GPU_PAGE_SETTINGS) {
		if (g_set_focus != 0) {
			g_set_focus = 0;
			ztd_set_keyboard(false, 0);
			zmc_present();
			return true;
		}
		if (g_set_edit_open || g_set_custom_open || g_set_status_open) {
			g_set_edit_open = false;
			g_set_custom_open = false;
			if (g_set_status_open) {
				g_set_status_open = false;
				g_set_status_closing = true;
				g_set_status_us = platform_now_us();
			}
			ztd_frame_sync();
			zmc_present();
			return true;
		}
		ztd_nav_go(GPU_PAGE_PIVOT, -1);
		return true;
	}
	if (page == GPU_PAGE_MEMBERS) {
		ztd_nav_go(GPU_PAGE_CHAT, -1);
		return true;
	}
	ztd_nav_go(GPU_PAGE_PIVOT, -1);
	return true;
}

void ui_secondary_on_enter(enum ztd_gpu_page page) {
	g_sec_scroll = 0.0;
	g_sec_vel = 0.0;
	g_sec_flinging = false;
	g_sec_dragging = false;
	g_sec_press_row = -1;
	g_sec_press_val = 0.0;
	if (page == GPU_PAGE_SETTINGS) {
		g_set_msg[0] = '\0';
		rest_fetch_my_profile_async();
	} else if (page == GPU_PAGE_GUILD_CHANNELS) {
		if (g_app.active_guild_id[0]) {
			async_snap_set_active_guild(g_app.active_guild_id);
			rest_fetch_guild_channels_async(g_app.active_guild_id);
		}
	} else if (page == GPU_PAGE_MENTIONS) {
		if (!g_mentions_buf) g_mentions_buf = calloc(MAX_MENTIONS, sizeof(*g_mentions_buf));
		g_mentions_n = g_mentions_buf ? store_get_mentions(g_mentions_buf, MAX_MENTIONS) : 0;
		async_db_mentions_mark_read();
	} else if (page == GPU_PAGE_MEMBERS) {
		rebuild_members();
	}
}

void ui_secondary_on_leave(enum ztd_gpu_page page) {
	if (page == GPU_PAGE_SETTINGS && g_set_focus != 0) {
		g_set_focus = 0;
		ztd_set_keyboard(false, 0);
	}
	g_sec_flinging = false;
	g_sec_dragging = false;
	g_sec_press_row = -1;
	g_sec_press_val = 0.0;
}

bool ui_secondary_wants_frame(enum ztd_gpu_page page) {
	if (g_sec_flinging || g_sec_press_row >= 0) return true;
	if (page == GPU_PAGE_SETTINGS && (g_set_status_open || g_set_status_closing)) {
		double t_ms = (double)(platform_now_us() - g_set_status_us) / 1000.0;
		return g_set_status_closing ? (t_ms < ZB_SWIVEL_OUT_MS) : (t_ms < ZB_SWIVEL_IN_MS);
	}
	return false;
}

void ui_secondary_step_frame(enum ztd_gpu_page page) {
	uint64_t now_us = platform_now_us();
	if (page == GPU_PAGE_SETTINGS && g_set_status_closing) {
		double t_ms = (double)(now_us - g_set_status_us) / 1000.0;
		if (t_ms >= ZB_SWIVEL_OUT_MS) g_set_status_closing = false;
	}
	if (g_sec_flinging) {
		double dt = (g_sec_fling_us > 0 && now_us > g_sec_fling_us)
			? (double)(now_us - g_sec_fling_us) / 1e6 : 0.016;
		if (dt < 0.001) dt = 0.001;
		if (dt > 0.05) dt = 0.05;
		g_sec_fling_us = now_us;
		g_sec_scroll += g_sec_vel * dt;
		g_sec_vel *= exp(-4.8 * dt);
		if (g_sec_scroll < 0.0) { g_sec_scroll = 0.0; g_sec_vel = 0.0; g_sec_flinging = false; }
		else if (g_sec_scroll > g_sec_max_scroll) { g_sec_scroll = g_sec_max_scroll; g_sec_vel = 0.0; g_sec_flinging = false; }
		else if (fabs(g_sec_vel) < 12.0) { g_sec_vel = 0.0; g_sec_flinging = false; }
	}
	if (g_sec_press_row >= 0) {
		g_sec_press_val = ui_tilt_ease((double)g_sec_press_us / 1000.0,
			(double)now_us / 1000.0, g_sec_press_from, g_sec_press_to);
		if (fabs(g_sec_press_val - g_sec_press_to) <= 0.005 && g_sec_press_to == 0.0) {
			g_sec_press_row = -1;
			g_sec_press_val = 0.0;
		}
	}
}
