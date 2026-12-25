#include "ztdiscord.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_BOARD_ITEMS 256
#define MAX_GIFS 32
#define MAX_REACT_USERS 64
#define BOARD_HDR_H 64.0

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

static const char *const k_unicode_emojis[] = {
	"😀","😃","😄","😁","😆","😅","🤣","😂","🙂","😉","😊","😇","🥰","😍","😘","😋",
	"😎","🤔","🤨","😐","😑","😶","🙄","😏","😣","😥","😮","🤐","😯","😪","😫","😴",
	"😌","😛","😜","😝","🤤","😒","😓","😔","😕","🙃","🤑","😲","☹","🙁","😖","😞",
	"😟","😤","😢","😭","😦","😧","😨","😩","🤯","😬","😰","😱","🥵","🥶","😳","🤪",
	"👍","👎","👌","✌","🤞","🤟","🤘","🤙","👏","🙌","👐","🙏","🤝","💪","❤","🧡",
	"💛","💚","💙","💜","🖤","🤍","💔","🔥","⭐","🌟","✨","💯","🎉","🎊","💀","☠",
	"👀","🧠","🚀","🎵","🎶","🎮","📱","💻","📷","🎥","🎤","🎧","☕","🍕","🍺","✅",
	"❌","⚠","❗","❓","💤","💥","💦","💨","🌈","☀","🌙","⚡","❄","🍀","🌹","🐱",
};
static const int k_n_unicode = (int)(sizeof(k_unicode_emojis) / sizeof(k_unicode_emojis[0]));

static enum board_mode g_mode = BM_NONE;
static int g_tab = 0; /* emoji: 0=recent 1=unicode 2=server | picker: 0=emoji 1=stickers 2=gifs */
static int g_root_tab = 0;
static bool g_super_react = false;
static char g_target_ch[32];
static char g_target_msg[32];
static char g_reply_id[32];

static struct board_item g_items[MAX_BOARD_ITEMS];
static int g_n_items = 0;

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

static cairo_surface_t *g_hdr_surf = NULL;
static unsigned g_hdr_rev = 1;
static int g_hdr_w = 0, g_hdr_scale = 0;
static char g_hdr_sig[256];

static struct zmc_board g_board;
static int g_board_cols = 5;
static double g_board_cell_w = 60, g_board_cell_h = 60, g_board_x0 = 12, g_board_top = 80, g_board_gap = 6;
static int g_anim_active = 0;

static void board_rebuild_items(void);
static void board_open_now(void);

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
		if (g_gif_dirty) {
			g_gif_dirty = false;
			rebuild = true;
		}
		pthread_mutex_unlock(&g_gif_lock);
		if (rebuild) {
			board_rebuild_items();
			if (zmc_board_up()) zmc_board_redraw();
		}
	} else if (g_mode == BM_REACT_USERS) {
		bool rebuild = false;
		pthread_mutex_lock(&g_ru_lock);
		if (g_ru_dirty) {
			g_ru_dirty = false;
			rebuild = true;
		}
		pthread_mutex_unlock(&g_ru_lock);
		if (rebuild) {
			board_rebuild_items();
			if (zmc_board_up()) zmc_board_redraw();
		}
	}
}

static void board_rebuild_items(void) {
	g_n_items = 0;
	if (g_mode == BM_EMOJI_COMPOSER || g_mode == BM_EMOJI_REACT) {
		if (g_tab == 0) {
			struct ztd_recent_emoji rec[40];
			int n = store_get_recent_emojis(rec, 40);
			for (int i = 0; i < n && g_n_items < MAX_BOARD_ITEMS; i++) {
				struct board_item *it = &g_items[g_n_items++];
				memset(it, 0, sizeof(*it));
				snprintf(it->label, sizeof(it->label), "%s", rec[i].display);
				snprintf(it->display, sizeof(it->display), "%s", rec[i].display);
				snprintf(it->id, sizeof(it->id), "%s", rec[i].emoji_id);
				it->animated = rec[i].animated;
				if (rec[i].emoji_id[0]) {
					snprintf(it->url, sizeof(it->url), "https://cdn.discordapp.com/emojis/%.31s.%s?size=64",
						rec[i].emoji_id, rec[i].animated ? "gif" : "webp");
				}
			}
			if (g_n_items == 0) g_tab = 1;
		}
		if (g_tab == 1) {
			for (int i = 0; i < k_n_unicode && g_n_items < MAX_BOARD_ITEMS; i++) {
				struct board_item *it = &g_items[g_n_items++];
				memset(it, 0, sizeof(*it));
				snprintf(it->label, sizeof(it->label), "%s", k_unicode_emojis[i]);
				snprintf(it->display, sizeof(it->display), "%s", k_unicode_emojis[i]);
			}
		} else if (g_tab == 2) {
			struct ztd_emoji em[160];
			int n = g_app.active_guild_id[0] ? store_get_guild_emojis(g_app.active_guild_id, em, 160) : 0;
			if (n == 0) n = store_get_all_emojis(em, 160);
			for (int i = 0; i < n && g_n_items < MAX_BOARD_ITEMS; i++) {
				struct board_item *it = &g_items[g_n_items++];
				memset(it, 0, sizeof(*it));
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
		for (int i = 0; i < n && g_n_items < MAX_BOARD_ITEMS; i++) {
			struct board_item *it = &g_items[g_n_items++];
			memset(it, 0, sizeof(*it));
			snprintf(it->label, sizeof(it->label), "%s", stk[i].name);
			snprintf(it->display, sizeof(it->display), "%s", stk[i].name);
			snprintf(it->id, sizeof(it->id), "%s", stk[i].id);
			it->format_type = stk[i].format_type;
			snprintf(it->url, sizeof(it->url), "https://media.discordapp.net/stickers/%s.png?size=160", stk[i].id);
		}
	} else if (g_mode == BM_GIFS) {
		pthread_mutex_lock(&g_gif_lock);
		int n = g_gif_buf_n;
		for (int i = 0; i < n && g_n_items < MAX_BOARD_ITEMS; i++) {
			struct board_item *it = &g_items[g_n_items++];
			memset(it, 0, sizeof(*it));
			snprintf(it->label, sizeof(it->label), "%s", g_gif_buf[i].title);
			snprintf(it->url, sizeof(it->url), "%s", g_gif_buf[i].url);
			snprintf(it->preview_url, sizeof(it->preview_url), "%s",
				g_gif_buf[i].preview_url[0] ? g_gif_buf[i].preview_url : g_gif_buf[i].url);
		}
		pthread_mutex_unlock(&g_gif_lock);
	} else if (g_mode == BM_REACT_USERS) {
		pthread_mutex_lock(&g_ru_lock);
		int n = g_ru_buf_n;
		for (int i = 0; i < n && g_n_items < MAX_BOARD_ITEMS; i++) {
			struct board_item *it = &g_items[g_n_items++];
			memset(it, 0, sizeof(*it));
			snprintf(it->label, sizeof(it->label), "%s", g_ru_buf[i].name);
			snprintf(it->id, sizeof(it->id), "%s", g_ru_buf[i].id);
			snprintf(it->preview_url, sizeof(it->preview_url), "%s", g_ru_buf[i].avatar);
		}
		pthread_mutex_unlock(&g_ru_lock);
	}
}

static void draw_cell(cairo_t *cr, int i, double w, double h) {
	if (i < 0 || i >= g_n_items) return;
	const struct board_item *it = &g_items[i];

	if (zmc.theme == ZMC_THEME_LIGHT) cairo_set_source_rgb(cr, 0.90, 0.90, 0.90);
	else cairo_set_source_rgb(cr, 0.14, 0.14, 0.14);
	cairo_rectangle(cr, 0, 0, w, h);
	cairo_fill(cr);

	if (g_mode == BM_EMOJI_COMPOSER || g_mode == BM_EMOJI_REACT) {
		if (it->id[0]) {
			if (!it->animated) {
				unsigned rev = 0;
				cairo_surface_t *s = media_image_get(it->url, 64, &rev);
				if (s) {
					double pad = 8;
					zmc_picture(cr, s, pad, pad, fmin(w, h) - pad * 2);
					return;
				}
			}
			zmc_fg(cr);
			zmc_text_centred(cr, it->label, FONT_REGULAR, 10, w * 0.5, h * 0.5 - 6);
		} else {
			zmc_fg(cr);
			zmc_text_centred(cr, it->display, FONT_REGULAR, 24, w * 0.5, h * 0.5 - 15);
		}
	} else if (g_mode == BM_STICKERS) {
		struct ztd_sticker s;
		memset(&s, 0, sizeof(s));
		snprintf(s.id, sizeof(s.id), "%s", it->id);
		s.format_type = it->format_type;
		if (it->format_type == 1) {
			unsigned rev = 0;
			cairo_surface_t *surf = media_image_get(it->url, 128, &rev);
			if (surf) {
				zmc_picture(cr, surf, 4, 4, fmin(w, h) - 24);
			}
		} else {
			cairo_set_source_rgb(cr, 0.24, 0.24, 0.24);
			cairo_rectangle(cr, 4, 4, w - 8, h - 24);
			cairo_fill(cr);
		}
		zmc_fg(cr);
		zmc_text_line(cr, it->label, FONT_REGULAR, 10, 4, h - 18, w - 8);
	} else if (g_mode == BM_GIFS) {
		zmc_fg(cr);
		zmc_text_line(cr, it->label[0] ? it->label : "GIF", FONT_REGULAR, 10, 6, h - 18, w - 12);
	} else if (g_mode == BM_REACT_USERS) {
		double av = h - 12;
		if (!media_draw_avatar(cr, "avatars", it->id, it->preview_url, 6, 6, av)) {
			zmc_set_rgb(cr, zmc.accent);
			cairo_rectangle(cr, 6, 6, av, av);
			cairo_fill(cr);
		}
		zmc_fg(cr);
		zmc_text_line(cr, it->label, FONT_SEMILIGHT, 16, av + 16, h * 0.5 - 10, w - av - 24);
	}
}

static void board_closed_cb(void) {
	g_mode = BM_NONE;
	g_gif_typing = false;
	g_anim_active = 0;
	zmc_on_frame(NULL);
}

static void anim_board_step(void) {
	if (g_mode == BM_GIFS || g_mode == BM_STICKERS || g_mode == BM_EMOJI_COMPOSER || g_mode == BM_EMOJI_REACT) {
		zmc_present();
	} else {
		zmc_on_frame(NULL);
	}
}

static void board_open_now(void) {
	board_rebuild_items();
	int cols = 5, max_show = 35;
	double gap = 6, top = BOARD_HDR_H + 14;
	if (g_mode == BM_EMOJI_COMPOSER || g_mode == BM_EMOJI_REACT) {
		cols = 5; max_show = 35; gap = 6;
		if (g_mode == BM_EMOJI_REACT) top = BOARD_HDR_H + 40;
	} else if (g_mode == BM_STICKERS) {
		cols = 3; max_show = 12; gap = 8;
	} else if (g_mode == BM_GIFS) {
		cols = 2; max_show = 10; gap = 8; top = BOARD_HDR_H + 54;
	} else if (g_mode == BM_REACT_USERS) {
		cols = 1; max_show = 10; gap = 4;
	}

	int count = g_n_items;
	if (count > max_show) count = max_show;
	if (count == 0) count = 1;
	double avail_w = zmc.width - 2 * ZMC_MARGIN;
	double cw = (avail_w - gap * (cols - 1)) / cols;
	double ch = cw;
	if (g_mode == BM_GIFS) ch = cw * 0.62;
	else if (g_mode == BM_REACT_USERS) ch = 50;
	else if (g_mode == BM_STICKERS) ch = cw + 12;

	g_board_cols = cols;
	g_board_cell_w = cw;
	g_board_cell_h = ch;
	g_board_x0 = ZMC_MARGIN;
	g_board_top = top;
	g_board_gap = gap;

	memset(&g_board, 0, sizeof(g_board));
	g_board.count = count;
	g_board.cols = cols;
	g_board.x0 = ZMC_MARGIN;
	g_board.top = top;
	g_board.cell_w = cw;
	g_board.cell_h = ch;
	g_board.gap = gap;
	g_board.draw_cell = draw_cell;
	g_board.action = ACT_BOARD_CELL;
	g_board.closed = board_closed_cb;
	g_hdr_sig[0] = '\0';
	zmc_board_open(&g_board);
}

void ui_boards_open_emoji_composer(void) {
	g_mode = BM_EMOJI_COMPOSER;
	g_root_tab = 0;
	g_tab = 0;
	g_super_react = false;
	g_gif_typing = false;
	board_open_now();
}

void ui_boards_open_emoji_react(const char *channel_id, const char *msg_id) {
	snprintf(g_target_ch, sizeof(g_target_ch), "%s", channel_id ? channel_id : "");
	snprintf(g_target_msg, sizeof(g_target_msg), "%s", msg_id ? msg_id : "");
	g_mode = BM_EMOJI_REACT;
	g_tab = 0;
	g_super_react = false;
	g_gif_typing = false;
	board_open_now();
}

void ui_boards_open_stickers(const char *channel_id, const char *reply_to_id) {
	snprintf(g_target_ch, sizeof(g_target_ch), "%s", channel_id ? channel_id : "");
	snprintf(g_reply_id, sizeof(g_reply_id), "%s", reply_to_id ? reply_to_id : "");
	g_mode = BM_STICKERS;
	g_root_tab = 1;
	g_gif_typing = false;
	board_open_now();
}

void ui_boards_open_gifs(const char *channel_id, const char *reply_to_id) {
	snprintf(g_target_ch, sizeof(g_target_ch), "%s", channel_id ? channel_id : "");
	snprintf(g_reply_id, sizeof(g_reply_id), "%s", reply_to_id ? reply_to_id : "");
	g_mode = BM_GIFS;
	g_root_tab = 2;
	g_gif_typing = false;
	start_gif_fetch(g_gif_query);
	board_open_now();
}

void ui_boards_open_reaction_users(const char *channel_id, const char *msg_id, const struct ztd_reaction *r, bool burst) {
	if (!r) return;
	g_mode = BM_REACT_USERS;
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
	board_open_now();
}

void ui_boards_activate(int action, int arg) {
	if (action != ACT_BOARD_CELL) return;
	if (arg < 0 || arg >= g_n_items) {
		zmc_board_close();
		return;
	}
	const struct board_item *it = &g_items[arg];
	if (g_mode == BM_EMOJI_COMPOSER) {
		char ins[128];
		if (it->id[0]) {
			snprintf(ins, sizeof(ins), "<%s:%s:%s> ", it->animated ? "a" : "", it->display, it->id);
			char key[128];
			snprintf(key, sizeof(key), "%s:%s", it->display, it->id);
			store_recent_emoji_bump(key, it->display, it->id, it->animated);
		} else {
			snprintf(ins, sizeof(ins), "%s", it->display);
			store_recent_emoji_bump(it->display, it->display, "", 0);
		}
		ui_chat_insert_text(ins);
		zmc_board_close();
	} else if (g_mode == BM_EMOJI_REACT) {
		char key[128];
		if (it->id[0]) snprintf(key, sizeof(key), "%s:%s", it->display, it->id);
		else snprintf(key, sizeof(key), "%s", it->display);
		store_recent_emoji_bump(key, it->display, it->id, it->animated);
		rest_reaction_async(g_target_ch, g_target_msg, it->display, it->id, it->animated, g_super_react, true);
		zmc_board_close();
	} else if (g_mode == BM_STICKERS) {
		rest_send_sticker_async(g_target_ch, it->id, g_reply_id);
		g_app.force_scroll_end = true;
		zmc_board_close();
	} else if (g_mode == BM_GIFS) {
		if (it->url[0]) {
			rest_send_async(g_target_ch, it->url, g_reply_id);
			g_app.force_scroll_end = true;
		}
		zmc_board_close();
	} else if (g_mode == BM_REACT_USERS) {
		zmc_board_close();
	}
}

static void redraw_hdr(void) {
	int scale = zmc.scale > 0 ? zmc.scale : 1;
	double hh = g_board_top - 4;
	int pw = zmc.width * scale;
	int ph = (int)(hh * scale);
	if (pw <= 0 || ph <= 0) return;
	if (!g_hdr_surf || g_hdr_w != pw || g_hdr_scale != scale || cairo_image_surface_get_height(g_hdr_surf) != ph) {
		if (g_hdr_surf) cairo_surface_destroy(g_hdr_surf);
		g_hdr_surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
		g_hdr_w = pw;
		g_hdr_scale = scale;
	}
	cairo_t *cr = cairo_create(g_hdr_surf);
	cairo_scale(cr, scale, scale);
	zmc_bg(cr);
	cairo_paint(cr);

	if (g_mode == BM_REACT_USERS) {
		zmc_fg(cr);
		zmc_text_line(cr, g_ru_title, FONT_SEMILIGHT, 22, ZMC_MARGIN, 18, zmc.width - 2 * ZMC_MARGIN - 40);
		zmc_text(cr, "x", FONT_SEMILIGHT, 22, zmc.width - ZMC_MARGIN - 20, 18, 0);
	} else {
		static const char *const root_tabs[3] = { "emoji", "stickers", "gifs" };
		double tx = ZMC_MARGIN;
		for (int i = 0; i < 3; i++) {
			bool active = (g_mode == BM_EMOJI_COMPOSER || g_mode == BM_EMOJI_REACT) ? (i == 0)
				: (g_mode == BM_STICKERS) ? (i == 1) : (i == 2);
			if (g_mode == BM_EMOJI_REACT && i > 0) break;
			if (active) zmc_fg(cr);
			else cairo_set_source_rgb(cr, 0.45, 0.45, 0.45);
			zmc_text(cr, root_tabs[i], FONT_SEMILIGHT, 22, tx, 8, 0);
			if (active) {
				zmc_set_rgb(cr, zmc.accent);
				cairo_rectangle(cr, tx, 38, zmc_text_width(root_tabs[i], FONT_SEMILIGHT, 22), 3);
				cairo_fill(cr);
			}
			tx += zmc_text_width(root_tabs[i], FONT_SEMILIGHT, 22) + 22;
		}
		zmc_fg(cr);
		zmc_text(cr, "x", FONT_SEMILIGHT, 20, zmc.width - ZMC_MARGIN - 20, 10, 0);

		if (g_mode == BM_EMOJI_COMPOSER || g_mode == BM_EMOJI_REACT) {
			static const char *const sub[3] = { "recent", "unicode", "server" };
			double sx = ZMC_MARGIN;
			for (int i = 0; i < 3; i++) {
				if (g_tab == i) zmc_set_rgb(cr, zmc.accent);
				else cairo_set_source_rgb(cr, 0.55, 0.55, 0.55);
				zmc_text(cr, sub[i], FONT_SEMIBOLD, 12, sx, 44, 0);
				sx += 70;
			}
			if (g_mode == BM_EMOJI_REACT) {
				if (g_super_react) zmc_set_rgb(cr, zmc.accent);
				else cairo_set_source_rgb(cr, 0.18, 0.18, 0.18);
				cairo_rectangle(cr, ZMC_MARGIN, 66, 154, 28);
				cairo_fill(cr);
				cairo_set_source_rgb(cr, 1, 1, 1);
				zmc_text(cr, g_super_react ? "★ super reaction ON" : "☆ super reaction", FONT_SEMIBOLD, 11.5, ZMC_MARGIN + 10, 72, 0);
			}
		} else if (g_mode == BM_GIFS) {
			cairo_set_source_rgb(cr, g_gif_typing ? 1 : 0.18, g_gif_typing ? 1 : 0.18, g_gif_typing ? 1 : 0.18);
			cairo_rectangle(cr, ZMC_MARGIN, 50, zmc.width - 2 * ZMC_MARGIN - 74, 38);
			cairo_fill(cr);
			cairo_set_line_width(cr, 1.5);
			zmc_set_rgb(cr, zmc.accent);
			cairo_rectangle(cr, ZMC_MARGIN + 0.5, 50.5, zmc.width - 2 * ZMC_MARGIN - 75, 37);
			cairo_stroke(cr);
			if (g_gif_query[0]) {
				cairo_set_source_rgb(cr, g_gif_typing ? 0 : 1, g_gif_typing ? 0 : 1, g_gif_typing ? 0 : 1);
				zmc_text_line(cr, g_gif_query, FONT_REGULAR, 14, ZMC_MARGIN + 10, 60, zmc.width - 2 * ZMC_MARGIN - 94);
			} else {
				cairo_set_source_rgb(cr, 0.52, 0.52, 0.52);
				zmc_text(cr, "search tenor gifs...", FONT_REGULAR, 14, ZMC_MARGIN + 10, 60, 0);
			}
			zmc_set_rgb(cr, zmc.accent);
			cairo_rectangle(cr, zmc.width - ZMC_MARGIN - 66, 50, 66, 38);
			cairo_fill(cr);
			cairo_set_source_rgb(cr, 1, 1, 1);
			zmc_text_centred(cr, g_gif_loading ? "..." : "go", FONT_SEMIBOLD, 13, zmc.width - ZMC_MARGIN - 33, 60);
		}
	}

	cairo_destroy(cr);
	g_hdr_rev++;
	snprintf(g_hdr_sig, sizeof(g_hdr_sig), "%d:%d:%d:%d:%s:%d",
		g_mode, g_tab, g_super_react ? 1 : 0, g_gif_loading ? 1 : 0, g_gif_query, g_gif_typing ? 1 : 0);
}

void ui_boards_overlay(void) {
	if (g_mode == BM_NONE || !zmc_board_up()) return;
	sync_async_results();

	char sig[256];
	snprintf(sig, sizeof(sig), "%d:%d:%d:%d:%s:%d",
		g_mode, g_tab, g_super_react ? 1 : 0, g_gif_loading ? 1 : 0, g_gif_query, g_gif_typing ? 1 : 0);
	int scale = zmc.scale > 0 ? zmc.scale : 1;
	if (!g_hdr_surf || g_hdr_w != zmc.width * scale || g_hdr_scale != scale || strcmp(g_hdr_sig, sig) != 0) {
		zmc_list_lock(true);
		redraw_hdr();
		zmc_list_lock(false);
	}
	if (g_hdr_surf) {
		double hh = g_board_top - 4;
		double hc[4][3] = {
			{ 0, 0, 0 },
			{ zmc.width, 0, 0 },
			{ 0, hh, 0 },
			{ zmc.width, hh, 0 },
		};
		zmc_gpu_quad(g_hdr_surf, g_hdr_rev, hc, 1.0);
	}

	uint64_t now = platform_now_ms();
	int visible_anim = 0;
	int count = g_board.count < g_n_items ? g_board.count : g_n_items;
	for (int i = 0; i < count; i++) {
		const struct board_item *it = &g_items[i];
		int col = i % g_board_cols;
		int row = i / g_board_cols;
		double cx = g_board_x0 + col * (g_board_cell_w + g_board_gap);
		double cy = g_board_top + row * (g_board_cell_h + g_board_gap);
		if (cy + g_board_cell_h < 0 || cy > zmc.height) continue;

		struct ztd_anim a;
		bool has_anim = false;
		double dx = cx + 4, dy = cy + 4, dw = g_board_cell_w - 8, dh = g_board_cell_h - 8;
		if ((g_mode == BM_EMOJI_COMPOSER || g_mode == BM_EMOJI_REACT) && it->id[0] && it->animated) {
			has_anim = media_anim_get(it->url, 64, 16, &a);
		} else if (g_mode == BM_STICKERS && it->format_type != 1) {
			struct ztd_sticker s;
			memset(&s, 0, sizeof(s));
			snprintf(s.id, sizeof(s.id), "%s", it->id);
			s.format_type = it->format_type;
			dh -= 18;
			has_anim = media_anim_sticker_get(&s, 112, &a);
		} else if (g_mode == BM_GIFS && it->preview_url[0]) {
			dh -= 18;
			has_anim = media_anim_get(it->preview_url, 180, 14, &a);
		}
		if (has_anim && a.atlas) {
			double ox = 0, oy = 0, ow = 0, oh = 0;
			if (media_anim_rect(&a, now, &ox, &oy, &ow, &oh)) {
				double scale_fit = fmin(dw / ow, dh / oh);
				double rw = ow * scale_fit, rh = oh * scale_fit;
				double rx = dx + (dw - rw) * 0.5, ry = dy + (dh - rh) * 0.5;
				double q[4][3] = {
					{ rx, ry, 0 },
					{ rx + rw, ry, 0 },
					{ rx, ry + rh, 0 },
					{ rx + rw, ry + rh, 0 },
				};
				zmc_gpu_quad_region(a.atlas, a.rev, ox, oy, ow, oh, q, 1.0);
				if (a.n_frames > 1) visible_anim++;
			}
		}
	}
	if (visible_anim > 0 && !g_anim_active) {
		g_anim_active = 1;
		zmc_on_frame(anim_board_step);
	} else if (visible_anim == 0 && g_anim_active) {
		g_anim_active = 0;
		zmc_on_frame(NULL);
	}
}

bool ui_boards_touch(int phase, int id, double x, double y, uint32_t time) {
	(void)id; (void)time;
	if (g_mode == BM_NONE || !zmc_board_up()) return false;
	if (phase != 0) return false;
	if (y >= g_board_top - 4) return false;

	if (x >= zmc.width - ZMC_MARGIN - 36 && y < 44) {
		zmc_haptic("tap");
		zmc_board_close();
		return true;
	}
	if (g_mode == BM_REACT_USERS) return true;

	if (y < 42 && g_mode != BM_EMOJI_REACT) {
		double tx = ZMC_MARGIN;
		double w0 = zmc_text_width("emoji", FONT_SEMILIGHT, 22) + 22;
		double w1 = zmc_text_width("stickers", FONT_SEMILIGHT, 22) + 22;
		if (x >= tx && x < tx + w0) {
			g_mode = BM_EMOJI_COMPOSER; g_tab = 0; g_gif_typing = false; board_open_now();
		} else if (x >= tx + w0 && x < tx + w0 + w1) {
			g_mode = BM_STICKERS; g_gif_typing = false; board_open_now();
		} else if (x >= tx + w0 + w1 && x < zmc.width - 50) {
			g_mode = BM_GIFS; g_gif_typing = false; start_gif_fetch(g_gif_query); board_open_now();
		}
		return true;
	}
	if (g_mode == BM_EMOJI_COMPOSER || g_mode == BM_EMOJI_REACT) {
		if (y >= 42 && y < 66) {
			int nt = (int)((x - ZMC_MARGIN) / 70.0);
			if (nt >= 0 && nt < 3) {
				g_tab = nt;
				board_rebuild_items();
				board_open_now();
			}
			return true;
		}
		if (g_mode == BM_EMOJI_REACT && y >= 66 && y < 98) {
			g_super_react = !g_super_react;
			g_hdr_sig[0] = '\0';
			zmc_present();
			return true;
		}
	} else if (g_mode == BM_GIFS && y >= 48 && y < 92) {
		if (x >= zmc.width - ZMC_MARGIN - 68) {
			g_gif_typing = false;
			zmc_keyboard(false);
			start_gif_fetch(g_gif_query);
			g_hdr_sig[0] = '\0';
			zmc_present();
		} else {
			g_gif_typing = true;
			zmc_keyboard(true);
			zmc_osk_box(92);
			g_hdr_sig[0] = '\0';
			zmc_present();
		}
		return true;
	}
	return true;
}

bool ui_boards_is_typing(void) {
	return g_mode == BM_GIFS && g_gif_typing && zmc_board_up();
}

void ui_boards_text(const char *typed) {
	if (!ui_boards_is_typing() || !typed) return;
	size_t len = strlen(g_gif_query);
	if (strcmp(typed, "\b") == 0) {
		while (len > 0 && (g_gif_query[len - 1] & 0xC0) == 0x80) len--;
		if (len > 0) g_gif_query[len - 1] = '\0';
		g_hdr_sig[0] = '\0';
		zmc_present();
	} else if (strcmp(typed, "\n") == 0 || strcmp(typed, "\r") == 0) {
		g_gif_typing = false;
		zmc_keyboard(false);
		start_gif_fetch(g_gif_query);
		g_hdr_sig[0] = '\0';
		zmc_present();
	} else if ((unsigned char)typed[0] >= 32 && len + strlen(typed) + 1 < sizeof(g_gif_query)) {
		strcat(g_gif_query, typed);
		g_hdr_sig[0] = '\0';
		zmc_present();
	}
}

bool ui_boards_back(void) {
	if (g_mode == BM_NONE || !zmc_board_up()) return false;
	if (g_gif_typing) {
		g_gif_typing = false;
		zmc_keyboard(false);
		g_hdr_sig[0] = '\0';
		zmc_present();
		return true;
	}
	zmc_board_close();
	return true;
}
