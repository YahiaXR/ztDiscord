#include "ztdiscord.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define MAX_LIST_ITEMS 512
#define MAX_TYPING 16
#define MAX_DB_OPS 128
#define COALESCE_MS 14
#define CONFIG_FLUSH_MS 30000

#define BUBBLE_PAD_X 12.0
#define BUBBLE_PAD_Y 8.0
#define AV_CHAT_SZ 32.0

enum db_op_kind {
	OP_NONE = 0,
	OP_RECENT_EMOJI,
	OP_CLEAR_UNREAD,
	OP_MENTIONS_READ,
};

struct db_op {
	int kind;
	char a[128];
	char b[64];
	char c[32];
	int animated;
};

static _Atomic(struct ztd_lists_snap *) g_pub_lists = NULL;
static _Atomic int g_lists_in_acquire = 0;

static _Atomic(struct ztd_chat_snap *) g_pub_chat = NULL;
static _Atomic int g_chat_in_acquire = 0;

static _Atomic uint64_t g_pub_rev = 0;
static uint64_t g_chat_seq = 0;

static pthread_mutex_t g_typing_wlock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_typing_seq = 0;
static struct ztd_typing g_typing[MAX_TYPING];

static pthread_mutex_t g_work_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_work_cond;
static bool g_work_cond_ready = false;
static bool g_started = false;
static bool g_stop = false;
static pthread_t g_worker;

static bool g_lists_dirty = false;
static bool g_presence_dirty = false;
static bool g_chat_dirty = false;
static bool g_chat_urgent = false;
static uint64_t g_dirty_since_ms = 0;

static char g_active_channel[32];
static int g_viewport_w_pt = 450;
static int g_viewport_scale = 1;
static char g_active_guild[32];
static bool g_has_older_req = false;
static char g_older_channel[32];
static int g_chat_limit = ZTD_CHAT_WIN_INIT;

static bool g_config_dirty = false;
static uint64_t g_config_due_ms = 0;

static struct db_op g_db_ops[MAX_DB_OPS];
static int g_op_head = 0;
static int g_op_tail = 0;
static int g_op_count = 0;

static void ensure_cond_locked(void) {
	if (g_work_cond_ready) return;
	pthread_condattr_t attr;
	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	pthread_cond_init(&g_work_cond, &attr);
	pthread_condattr_destroy(&attr);
	g_work_cond_ready = true;
}

static uint64_t fnv1a_bytes(uint64_t h, const void *data, size_t len) {
	const unsigned char *p = data;
	for (size_t i = 0; i < len; i++) {
		h ^= (uint64_t)p[i];
		h *= 1099511628211ULL;
	}
	return h;
}

static uint64_t fnv1a_cstr(uint64_t h, const char *s, size_t cap) {
	if (s && cap > 0) h = fnv1a_bytes(h, s, strnlen(s, cap));
	h ^= 0xffULL;
	h *= 1099511628211ULL;
	return h;
}

static void *shrink_buf(void *src, size_t used_bytes) {
	if (!src || used_bytes == 0) { free(src); return NULL; }
	void *dst = malloc(used_bytes);
	if (!dst) return src;
	memcpy(dst, src, used_bytes);
	free(src);
	return dst;
}

static void free_lists_snap(struct ztd_lists_snap *s) {
	if (!s) return;
	free(s->dms);
	free(s->dm_status);
	free(s->guilds);
	free(s->friends);
	free(s->gchans);
	free(s);
}

static void free_chat_snap(struct ztd_chat_snap *s) {
	if (!s) return;
	if (s->msgs) {
		for (int i = 0; i < s->count; i++) {
			gpu_text_run_free(s->msgs[i].meta_run);
			gpu_text_run_free(s->msgs[i].reply_run);
			gpu_text_run_free(s->msgs[i].body_run);
		}
		free(s->msgs);
	}
	free(s);
}

struct ztd_lists_snap *async_snap_acquire_lists(void) {
	atomic_fetch_add_explicit(&g_lists_in_acquire, 1, memory_order_seq_cst);
	struct ztd_lists_snap *s = atomic_load_explicit(&g_pub_lists, memory_order_seq_cst);
	if (s) atomic_fetch_add_explicit(&s->refcnt, 1, memory_order_relaxed);
	atomic_fetch_sub_explicit(&g_lists_in_acquire, 1, memory_order_seq_cst);
	return s;
}

void async_snap_release_lists(struct ztd_lists_snap *s) {
	if (!s) return;
	if (atomic_fetch_sub_explicit(&s->refcnt, 1, memory_order_acq_rel) == 1) {
		free_lists_snap(s);
	}
}

struct ztd_chat_snap *async_snap_acquire_chat(void) {
	atomic_fetch_add_explicit(&g_chat_in_acquire, 1, memory_order_seq_cst);
	struct ztd_chat_snap *s = atomic_load_explicit(&g_pub_chat, memory_order_seq_cst);
	if (s) atomic_fetch_add_explicit(&s->refcnt, 1, memory_order_relaxed);
	atomic_fetch_sub_explicit(&g_chat_in_acquire, 1, memory_order_seq_cst);
	return s;
}

void async_snap_release_chat(struct ztd_chat_snap *s) {
	if (!s) return;
	if (atomic_fetch_sub_explicit(&s->refcnt, 1, memory_order_acq_rel) == 1) {
		free_chat_snap(s);
	}
}

static void publish_lists(struct ztd_lists_snap *next) {
	struct ztd_lists_snap *old = atomic_exchange_explicit(&g_pub_lists, next, memory_order_seq_cst);
	atomic_fetch_add_explicit(&g_pub_rev, 1, memory_order_release);
	if (old) {
		while (atomic_load_explicit(&g_lists_in_acquire, memory_order_seq_cst) > 0) {
			sched_yield();
		}
		async_snap_release_lists(old);
	}
}

static void publish_chat(struct ztd_chat_snap *next) {
	struct ztd_chat_snap *old = atomic_exchange_explicit(&g_pub_chat, next, memory_order_seq_cst);
	atomic_fetch_add_explicit(&g_pub_rev, 1, memory_order_release);
	if (old) {
		while (atomic_load_explicit(&g_chat_in_acquire, memory_order_seq_cst) > 0) {
			sched_yield();
		}
		async_snap_release_chat(old);
	}
}

uint64_t async_snap_revision(void) {
	return atomic_load_explicit(&g_pub_rev, memory_order_acquire);
}

void async_snap_notify_typing(const char *channel_id, const char *user_id, const char *username, uint64_t expires_ms) {
	if (!channel_id || !channel_id[0] || !user_id || !user_id[0]) return;
	uint64_t now = platform_now_ms();
	uint64_t exp = expires_ms > 0 ? expires_ms : (now + 8000);
	pthread_mutex_lock(&g_typing_wlock);
	uint64_t seq = atomic_load_explicit(&g_typing_seq, memory_order_relaxed);
	atomic_store_explicit(&g_typing_seq, seq + 1, memory_order_release);
	int slot = -1;
	uint64_t oldest = UINT64_MAX;
	int oldest_slot = 0;
	for (int i = 0; i < MAX_TYPING; i++) {
		if (strcmp(g_typing[i].channel_id, channel_id) == 0 && strcmp(g_typing[i].user_id, user_id) == 0) {
			slot = i;
			break;
		}
		if (slot < 0 && (!g_typing[i].channel_id[0] || g_typing[i].expires_ms <= now)) {
			slot = i;
		}
		if (g_typing[i].expires_ms < oldest) {
			oldest = g_typing[i].expires_ms;
			oldest_slot = i;
		}
	}
	if (slot < 0) slot = oldest_slot;
	snprintf(g_typing[slot].channel_id, sizeof(g_typing[slot].channel_id), "%.31s", channel_id);
	snprintf(g_typing[slot].user_id, sizeof(g_typing[slot].user_id), "%.31s", user_id);
	snprintf(g_typing[slot].username, sizeof(g_typing[slot].username), "%.95s", username && username[0] ? username : "Someone");
	g_typing[slot].expires_ms = exp;
	atomic_store_explicit(&g_typing_seq, seq + 2, memory_order_release);
	pthread_mutex_unlock(&g_typing_wlock);
}

bool async_snap_get_typing(const char *channel_id, char *out, size_t n) {
	if (!channel_id || !channel_id[0] || !out || n == 0) return false;
	uint64_t now = platform_now_ms();
	char names[2][96];
	int count = 0;
	bool ok = false;
	for (int attempt = 0; attempt < 4; attempt++) {
		uint64_t s1 = atomic_load_explicit(&g_typing_seq, memory_order_acquire);
		if (s1 & 1ULL) continue;
		count = 0;
		for (int i = 0; i < MAX_TYPING; i++) {
			if (g_typing[i].channel_id[0] && g_typing[i].expires_ms > now &&
			    strcmp(g_typing[i].channel_id, channel_id) == 0) {
				if (count < 2) {
					memcpy(names[count], g_typing[i].username, sizeof(names[count]));
					names[count][95] = '\0';
				}
				count++;
			}
		}
		uint64_t s2 = atomic_load_explicit(&g_typing_seq, memory_order_acquire);
		if (s1 == s2) {
			ok = true;
			break;
		}
	}
	if (!ok || count == 0) return false;
	if (count == 1) snprintf(out, n, "%s is typing...", names[0]);
	else if (count == 2) snprintf(out, n, "%s and %s are typing...", names[0], names[1]);
	else snprintf(out, n, "%d people are typing...", count);
	return true;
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

static bool parse_custom_emoji(const char *p, size_t *used_out) {
	if (p[0] != '<') return false;
	const char *s = p + 1;
	if (*s == 'a') s++;
	if (*s != ':') return false;
	s++;
	const char *n0 = s;
	while (*s && (isalnum((unsigned char)*s) || *s == '_')) s++;
	if (s == n0 || *s != ':') return false;
	s++;
	const char *i0 = s;
	while (*s && isdigit((unsigned char)*s)) s++;
	if ((s - i0) < 15 || *s != '>') return false;
	if (used_out) *used_out = (size_t)((s + 1) - p);
	return true;
}

static bool has_custom_emoji(const char *s) {
	if (!s) return false;
	for (const char *p = s; *p; p++) {
		if (*p == '<' && parse_custom_emoji(p, NULL)) return true;
	}
	return false;
}

static double rich_height_measure(const char *s, double max_w) {
	if (!s || !s[0]) return 0.0;
	double x = 0.0, y = 0.0, line_h = 21.0, em_sz = 20.0;
	const char *p = s;
	while (*p) {
		if (*p == '\n') { x = 0.0; y += line_h; p++; continue; }
		size_t used = 0;
		if (parse_custom_emoji(p, &used)) {
			if (x > 0.0 && x + em_sz + 2.0 > max_w) { x = 0.0; y += line_h; }
			x += em_sz + 2.0;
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
		memcpy(tok, p, tlen);
		tok[tlen] = '\0';
		double tw = gpu_text_measure_width(tok, ZTD_FONT_REGULAR, 14.5);
		if (x > 0.0 && x + tw > max_w) { x = 0.0; y += line_h; }
		x += tw;
		p += tlen;
	}
	return y + line_h;
}

static void shape_msg_view(struct ztd_msg_view *mv, const char *my_id, int vw, int scale) {
	if (vw < 200) vw = 450;
	if (scale < 1) scale = 1;
	bool mine = (my_id[0] && strcmp(my_id, mv->author_id) == 0);
	bool is_voice = (mv->flags & ZTD_MSG_FLAG_VOICE) != 0;
	double av_gutter = mine ? 0.0 : (AV_CHAT_SZ + 8.0);
	double max_w = fmin((double)vw - 2.0 * ZMC_MARGIN - av_gutter - 12.0, (double)vw * 0.76);
	if (max_w < 120.0) max_w = 120.0;

	mv->has_custom_emoji = has_custom_emoji(mv->content);

	char meta[160];
	snprintf(meta, sizeof(meta), "%s  %s%s", mv->author_name, mv->hhmm, mv->edited_at[0] ? " (edited)" : "");
	mv->meta_run = gpu_text_shape_line(meta, ZTD_FONT_SEMIBOLD, 11.5, max_w - BUBBLE_PAD_X * 2.0, true, scale);
	double meta_w = mv->meta_run ? (double)mv->meta_run->width_pt : gpu_text_measure_width(meta, ZTD_FONT_SEMIBOLD, 11.5);

	double bubble_w = fmin(max_w, meta_w + BUBBLE_PAD_X * 2.0 + 12.0);
	if (mv->content[0]) {
		double cw = gpu_text_measure_width(mv->content, ZTD_FONT_REGULAR, 14.5) + BUBBLE_PAD_X * 2.0 + 10.0;
		if (cw > bubble_w) bubble_w = fmin(max_w, cw);
	}
	if (mv->n_atts > 0 || mv->n_stks > 0) bubble_w = max_w;
	if (bubble_w < 120.0) bubble_w = 120.0;

	double reply_h = 0.0;
	if (mv->reply_preview[0]) {
		char reply_line[280];
		snprintf(reply_line, sizeof(reply_line), "\xe2\x86\xaa %s: %s",
			mv->reply_author[0] ? mv->reply_author : "reply", mv->reply_preview);
		mv->reply_run = gpu_text_shape_line(reply_line, ZTD_FONT_REGULAR, 11.5, bubble_w - BUBBLE_PAD_X * 2.0 - 8.0, true, scale);
		reply_h = 20.0;
	}

	double content_h = 0.0;
	if (mv->content[0]) {
		double inner_w = bubble_w - BUBBLE_PAD_X * 2.0;
		if (!mv->has_custom_emoji) {
			mv->body_run = gpu_text_shape_wrapped(mv->content, ZTD_FONT_REGULAR, 14.5, inner_w, scale);
			content_h = fmax(20.0, mv->body_run ? (double)mv->body_run->height_pt : 20.0);
		} else {
			mv->body_run = NULL;
			content_h = fmax(20.0, rich_height_measure(mv->content, inner_w));
		}
	}

	double att_h = 0.0;
	double aw = bubble_w - BUBBLE_PAD_X * 2.0;
	for (int i = 0; i < mv->n_atts; i++) {
		const struct ztd_attachment *a = &mv->atts[i];
		if (is_voice) att_h += 54.0;
		else if (is_image_att(a) || is_video_att(a)) {
			double ah = 180.0;
			if (a->width > 0 && a->height > 0) {
				ah = fmin(260.0, fmax(90.0, aw * ((double)a->height / (double)a->width)));
			}
			att_h += ah + 8.0;
		} else {
			att_h += 50.0;
		}
	}
	double stk_h = mv->n_stks > 0 ? (double)mv->n_stks * (ZTD_STICKER_PX + 8.0) : 0.0;
	double bubble_h = BUBBLE_PAD_Y + 18.0 + reply_h + content_h + att_h + stk_h + BUBBLE_PAD_Y;

	mv->bubble_w = bubble_w;
	mv->bubble_h = bubble_h;
	mv->content_h = content_h;

	double react_h = 0.0;
	if (mv->n_reacts > 0) {
		double rx = 0.0, ry = bubble_h + 4.0;
		for (int i = 0; i < mv->n_reacts; i++) {
			const struct ztd_reaction *r = &mv->reacts[i];
			char plbl[96];
			if (r->id[0]) snprintf(plbl, sizeof(plbl), "   %d", r->count);
			else snprintf(plbl, sizeof(plbl), "%s %d", r->name, r->count);
			if (r->count_burst > 0) {
				char btmp[24];
				snprintf(btmp, sizeof(btmp), " \xe2\x98\x85%d", r->count_burst);
				size_t used = strlen(plbl);
				if (used + strlen(btmp) < sizeof(plbl)) memcpy(plbl + used, btmp, strlen(btmp) + 1);
			}
			double pw = fmax(42.0, gpu_text_measure_width(plbl, ZTD_FONT_SEMIBOLD, 11.5) + 16.0);
			mv->react_w[i] = pw;
			if (rx > 0.0 && rx + pw > bubble_w) { rx = 0.0; ry += 28.0; }
			rx += pw + 6.0;
		}
		react_h = (ry + 28.0) - bubble_h;
	}
	mv->layout_h = ceil(fmax(mine ? 0.0 : AV_CHAT_SZ + 4.0, bubble_h + react_h) + 8.0);
	mv->layout_w_key = vw;
}

static struct ztd_lists_snap *build_lists_snap(const char *guild_id) {
	struct ztd_lists_snap *s = calloc(1, sizeof(*s));
	if (!s) return NULL;
	atomic_init(&s->refcnt, 1);
	s->rev = store_list_revision();
	s->pres_rev = store_presence_revision();
	if (guild_id && guild_id[0]) snprintf(s->guild_id, sizeof(s->guild_id), "%.31s", guild_id);

	struct ztd_channel *dms = calloc(MAX_LIST_ITEMS, sizeof(*dms));
	struct ztd_guild *guilds = calloc(MAX_LIST_ITEMS, sizeof(*guilds));
	struct ztd_user *friends = calloc(MAX_LIST_ITEMS, sizeof(*friends));
	struct ztd_channel *gchans = (guild_id && guild_id[0]) ? calloc(MAX_LIST_ITEMS, sizeof(*gchans)) : NULL;

	if (dms) {
		s->n_dms = store_get_dms(dms, MAX_LIST_ITEMS);
		if (s->n_dms > 0) {
			s->dms = shrink_buf(dms, (size_t)s->n_dms * sizeof(*dms));
			s->dm_status = calloc((size_t)s->n_dms, sizeof(*s->dm_status));
			if (s->dm_status) {
				for (int i = 0; i < s->n_dms; i++) {
					if (s->dms[i].recipient_id[0]) {
						struct ztd_user u;
						if (store_get_user(s->dms[i].recipient_id, &u) && u.status[0]) {
							snprintf(s->dm_status[i], 16, "%.15s", u.status);
						} else {
							snprintf(s->dm_status[i], 16, "offline");
						}
					} else {
						snprintf(s->dm_status[i], 16, "offline");
					}
				}
			}
		} else {
			free(dms);
		}
	}
	if (guilds) {
		s->n_guilds = store_get_guilds(guilds, MAX_LIST_ITEMS);
		if (s->n_guilds > 0) {
			s->guilds = shrink_buf(guilds, (size_t)s->n_guilds * sizeof(*guilds));
		} else {
			free(guilds);
		}
	}
	if (friends) {
		s->n_friends = store_get_friends(friends, MAX_LIST_ITEMS);
		if (s->n_friends > 0) {
			s->friends = shrink_buf(friends, (size_t)s->n_friends * sizeof(*friends));
		} else {
			free(friends);
		}
	}
	if (gchans) {
		s->n_gchans = store_get_guild_channels(guild_id, gchans, MAX_LIST_ITEMS);
		if (s->n_gchans > 0) {
			s->gchans = shrink_buf(gchans, (size_t)s->n_gchans * sizeof(*gchans));
		} else {
			free(gchans);
		}
	}
	s->mentions_unread = store_mentions_unread_count();
	return s;
}

static struct ztd_chat_snap *build_chat_snap(const char *channel_id, int limit, int vw, int scale) {
	struct ztd_chat_snap *s = calloc(1, sizeof(*s));
	if (!s) return NULL;
	atomic_init(&s->refcnt, 1);
	s->layout_w_pt = vw;
	s->layout_scale = scale > 0 ? scale : 1;
	s->snap_seq = ++g_chat_seq;
	if (!channel_id || !channel_id[0]) return s;
	snprintf(s->channel_id, sizeof(s->channel_id), "%.31s", channel_id);
	s->rev = store_chan_msg_revision(channel_id);

	if (limit < ZTD_CHAT_WIN_INIT) limit = ZTD_CHAT_WIN_INIT;
	if (limit > ZTD_CHAT_WIN_MAX) limit = ZTD_CHAT_WIN_MAX;
	int cap = limit + 1;
	struct ztd_message *raw = calloc((size_t)cap, sizeof(*raw));
	if (!raw) return s;
	int got = store_get_messages_window(channel_id, 0, raw, cap);
	int start = 0;
	int count = got;
	if (got > limit) {
		s->has_older = true;
		start = got - limit;
		count = limit;
	}
	if (count > 0) {
		struct ztd_config cfg = config_snapshot();
		s->msgs = calloc((size_t)count, sizeof(*s->msgs));
		if (s->msgs) {
			s->count = count;
			for (int i = 0; i < count; i++) {
				const struct ztd_message *m = &raw[start + i];
				struct ztd_msg_view *mv = &s->msgs[i];
				snprintf(mv->id, sizeof(mv->id), "%.31s", m->id);
				snprintf(mv->channel_id, sizeof(mv->channel_id), "%.31s", m->channel_id);
				snprintf(mv->author_id, sizeof(mv->author_id), "%.31s", m->author_id);
				snprintf(mv->author_name, sizeof(mv->author_name), "%.95s", m->author_name);
				snprintf(mv->author_avatar, sizeof(mv->author_avatar), "%.95s", m->author_avatar);
				snprintf(mv->content, sizeof(mv->content), "%s", m->content);
				snprintf(mv->timestamp, sizeof(mv->timestamp), "%.39s", m->timestamp);
				snprintf(mv->edited_at, sizeof(mv->edited_at), "%.39s", m->edited_at);
				format_msg_hhmm(m->timestamp, m->id, mv->hhmm, sizeof(mv->hhmm));
				snprintf(mv->reply_to_id, sizeof(mv->reply_to_id), "%.31s", m->reply_to_id);
				snprintf(mv->reply_author, sizeof(mv->reply_author), "%.95s", m->reply_author);
				snprintf(mv->reply_preview, sizeof(mv->reply_preview), "%.159s", m->reply_preview);
				mv->snowflake = m->snowflake ? m->snowflake : snowflake_to_u64(m->id);
				mv->flags = m->flags;
				mv->n_atts = msg_parse_attachments(m->attachments_json, mv->atts, ZTD_MSG_MAX_ATTS);
				mv->n_stks = msg_parse_stickers(m->stickers_json, mv->stks, ZTD_MSG_MAX_STKS);
				mv->n_reacts = msg_parse_reactions(m->reactions_json, mv->reacts, ZTD_MSG_MAX_REACTS);

				uint64_t h = 14695981039346656037ULL;
				h = fnv1a_cstr(h, m->id, sizeof(m->id));
				h = fnv1a_cstr(h, m->author_name, sizeof(m->author_name));
				h = fnv1a_cstr(h, m->author_avatar, sizeof(m->author_avatar));
				h = fnv1a_cstr(h, m->content, sizeof(m->content));
				h = fnv1a_cstr(h, m->edited_at, sizeof(m->edited_at));
				h = fnv1a_cstr(h, m->reply_preview, sizeof(m->reply_preview));
				h = fnv1a_bytes(h, &m->flags, sizeof(m->flags));
				h = fnv1a_cstr(h, m->attachments_json, sizeof(m->attachments_json));
				h = fnv1a_cstr(h, m->stickers_json, sizeof(m->stickers_json));
				h = fnv1a_cstr(h, m->reactions_json, sizeof(m->reactions_json));
				mv->content_hash = h;

				shape_msg_view(mv, cfg.user_id, vw, s->layout_scale);
			}
			s->oldest_snowflake = s->msgs[0].snowflake;
		}
	}
	free(raw);
	return s;
}

static void drain_db_ops(struct db_op *ops, int count) {
	if (count <= 0) return;
	if (count > 1) store_begin_tx();
	for (int i = 0; i < count; i++) {
		if (ops[i].kind == OP_RECENT_EMOJI) {
			store_recent_emoji_bump(ops[i].a, ops[i].b, ops[i].c, ops[i].animated);
		} else if (ops[i].kind == OP_CLEAR_UNREAD) {
			store_channel_clear_unread(ops[i].a);
		} else if (ops[i].kind == OP_MENTIONS_READ) {
			store_mentions_mark_read();
		}
	}
	if (count > 1) store_commit_tx();
}

static struct timespec ms_to_timespec(uint64_t monotonic_ms) {
	struct timespec ts;
	ts.tv_sec = (time_t)(monotonic_ms / 1000ULL);
	ts.tv_nsec = (long)((monotonic_ms % 1000ULL) * 1000000ULL);
	return ts;
}

static void *snap_worker(void *arg) {
	(void)arg;
	struct db_op local_ops[MAX_DB_OPS];
	for (;;) {
		bool do_lists = false;
		bool do_chat = false;
		bool do_config = false;
		int n_ops = 0;
		char ch[32] = "";
		char gid[32] = "";
		int vw = 450;
		int sc = 1;
		int limit = ZTD_CHAT_WIN_INIT;

		pthread_mutex_lock(&g_work_lock);
		for (;;) {
			if (g_stop) break;
			uint64_t now = platform_now_ms();
			bool has_snap_dirty = g_lists_dirty || g_presence_dirty || g_chat_dirty || g_has_older_req;
			bool cfg_due = g_config_dirty && now >= g_config_due_ms;

			if (g_op_count > 0 || g_chat_urgent || cfg_due) break;
			if (has_snap_dirty) {
				uint64_t deadline = g_dirty_since_ms + COALESCE_MS;
				if (now >= deadline) break;
				struct timespec ts = ms_to_timespec(deadline);
				pthread_cond_timedwait(&g_work_cond, &g_work_lock, &ts);
				continue;
			}
			if (g_config_dirty) {
				struct timespec ts = ms_to_timespec(g_config_due_ms);
				pthread_cond_timedwait(&g_work_cond, &g_work_lock, &ts);
				continue;
			}
			pthread_cond_wait(&g_work_cond, &g_work_lock);
		}

		if (g_op_count > 0) {
			while (g_op_count > 0 && n_ops < MAX_DB_OPS) {
				local_ops[n_ops++] = g_db_ops[g_op_head];
				g_op_head = (g_op_head + 1) % MAX_DB_OPS;
				g_op_count--;
			}
		}

		if (g_stop) {
			pthread_mutex_unlock(&g_work_lock);
			if (n_ops > 0) drain_db_ops(local_ops, n_ops);
			break;
		}

		if (g_lists_dirty || g_presence_dirty) {
			do_lists = true;
			g_lists_dirty = false;
			g_presence_dirty = false;
			snprintf(gid, sizeof(gid), "%.31s", g_active_guild);
		}
		if (g_has_older_req) {
			g_has_older_req = false;
			if (strcmp(g_older_channel, g_active_channel) == 0 && g_chat_limit < ZTD_CHAT_WIN_MAX) {
				g_chat_limit += ZTD_CHAT_WIN_STEP;
				if (g_chat_limit > ZTD_CHAT_WIN_MAX) g_chat_limit = ZTD_CHAT_WIN_MAX;
				do_chat = true;
			}
		}
		if (g_chat_dirty || g_chat_urgent) {
			do_chat = true;
			g_chat_dirty = false;
			g_chat_urgent = false;
		}
		if (do_chat) {
			snprintf(ch, sizeof(ch), "%.31s", g_active_channel);
			vw = g_viewport_w_pt;
			sc = g_viewport_scale;
			limit = g_chat_limit;
		}
		g_dirty_since_ms = 0;

		uint64_t now = platform_now_ms();
		if (g_config_dirty && now >= g_config_due_ms) {
			g_config_dirty = false;
			do_config = true;
		}
		pthread_mutex_unlock(&g_work_lock);

		if (n_ops > 0) drain_db_ops(local_ops, n_ops);

		bool published = false;
		if (do_lists) {
			struct ztd_lists_snap *ls = build_lists_snap(gid);
			if (ls) {
				publish_lists(ls);
				published = true;
			}
		}
		if (do_chat && ch[0]) {
			struct ztd_chat_snap *cs = build_chat_snap(ch, limit, vw, sc);
			if (cs) {
				publish_chat(cs);
				published = true;
			}
		}
		if (do_config) config_flush_now();
		if (published) store_wake_ui();
	}

	return NULL;
}

void async_snap_init(void) {
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	if (g_started) {
		pthread_mutex_unlock(&g_work_lock);
		return;
	}
	g_stop = false;
	g_lists_dirty = true;
	g_dirty_since_ms = platform_now_ms();
	if (pthread_create(&g_worker, NULL, snap_worker, NULL) == 0) {
		g_started = true;
	}
	pthread_mutex_unlock(&g_work_lock);
}

void async_snap_shutdown(void) {
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	bool was_started = g_started;
	g_stop = true;
	pthread_cond_broadcast(&g_work_cond);
	pthread_mutex_unlock(&g_work_lock);

	if (was_started) {
		pthread_join(g_worker, NULL);
		pthread_mutex_lock(&g_work_lock);
		g_started = false;
		pthread_mutex_unlock(&g_work_lock);
	}

	struct db_op rem[MAX_DB_OPS];
	int n = 0;
	bool flush_cfg = false;
	pthread_mutex_lock(&g_work_lock);
	while (g_op_count > 0 && n < MAX_DB_OPS) {
		rem[n++] = g_db_ops[g_op_head];
		g_op_head = (g_op_head + 1) % MAX_DB_OPS;
		g_op_count--;
	}
	if (g_config_dirty) {
		g_config_dirty = false;
		flush_cfg = true;
	}
	pthread_mutex_unlock(&g_work_lock);

	if (n > 0) drain_db_ops(rem, n);
	if (flush_cfg) config_flush_now();

	publish_lists(NULL);
	publish_chat(NULL);
}

void async_snap_set_active_channel(const char *channel_id, int viewport_w_pt, int scale) {
	const char *cid = channel_id ? channel_id : "";
	int vw = viewport_w_pt > 0 ? viewport_w_pt : 450;
	int sc = scale > 0 ? scale : 1;
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	bool id_changed = (strcmp(g_active_channel, cid) != 0);
	bool changed = id_changed || (g_viewport_w_pt != vw) || (g_viewport_scale != sc);
	if (id_changed) {
		g_chat_limit = ZTD_CHAT_WIN_INIT;
		g_has_older_req = false;
	}
	snprintf(g_active_channel, sizeof(g_active_channel), "%.31s", cid);
	g_viewport_w_pt = vw;
	g_viewport_scale = sc;
	if (changed && cid[0]) {
		g_chat_dirty = true;
		g_chat_urgent = true;
		if (g_dirty_since_ms == 0) g_dirty_since_ms = platform_now_ms();
		if (g_started) pthread_cond_signal(&g_work_cond);
	}
	pthread_mutex_unlock(&g_work_lock);
}

void async_snap_set_active_guild(const char *guild_id) {
	const char *gid = guild_id ? guild_id : "";
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	if (strcmp(g_active_guild, gid) != 0) {
		snprintf(g_active_guild, sizeof(g_active_guild), "%.31s", gid);
		g_lists_dirty = true;
		if (g_dirty_since_ms == 0) g_dirty_since_ms = platform_now_ms();
		if (g_started) pthread_cond_signal(&g_work_cond);
	}
	pthread_mutex_unlock(&g_work_lock);
}

void async_snap_request_older_messages(const char *channel_id, uint64_t before_snowflake) {
	(void)before_snowflake;
	if (!channel_id || !channel_id[0]) return;
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	if (strcmp(channel_id, g_active_channel) == 0 && g_chat_limit < ZTD_CHAT_WIN_MAX) {
		snprintf(g_older_channel, sizeof(g_older_channel), "%.31s", channel_id);
		g_has_older_req = true;
		g_chat_urgent = true;
		if (g_dirty_since_ms == 0) g_dirty_since_ms = platform_now_ms();
		if (g_started) pthread_cond_signal(&g_work_cond);
	}
	pthread_mutex_unlock(&g_work_lock);
}

void async_snap_notify_lists_dirty(void) {
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	g_lists_dirty = true;
	if (g_dirty_since_ms == 0) g_dirty_since_ms = platform_now_ms();
	if (g_started) pthread_cond_signal(&g_work_cond);
	pthread_mutex_unlock(&g_work_lock);
}

void async_snap_notify_chat_dirty(const char *channel_id) {
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	if (!g_active_channel[0]) {
		pthread_mutex_unlock(&g_work_lock);
		return;
	}
	if (!channel_id || !channel_id[0] || strcmp(channel_id, g_active_channel) == 0) {
		g_chat_dirty = true;
		if (g_dirty_since_ms == 0) g_dirty_since_ms = platform_now_ms();
		if (g_started) pthread_cond_signal(&g_work_cond);
	}
	pthread_mutex_unlock(&g_work_lock);
}

void async_snap_notify_presence_dirty(void) {
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	g_presence_dirty = true;
	if (g_dirty_since_ms == 0) g_dirty_since_ms = platform_now_ms();
	if (g_started) pthread_cond_signal(&g_work_cond);
	pthread_mutex_unlock(&g_work_lock);
}

static void enqueue_db_op(int kind, const char *a, const char *b, const char *c, int animated) {
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	if (g_op_count >= MAX_DB_OPS) {
		g_op_head = (g_op_head + 1) % MAX_DB_OPS;
		g_op_count--;
	}
	struct db_op *op = &g_db_ops[g_op_tail];
	op->kind = kind;
	snprintf(op->a, sizeof(op->a), "%.127s", a ? a : "");
	snprintf(op->b, sizeof(op->b), "%.63s", b ? b : "");
	snprintf(op->c, sizeof(op->c), "%.31s", c ? c : "");
	op->animated = animated;
	g_op_tail = (g_op_tail + 1) % MAX_DB_OPS;
	g_op_count++;
	if (g_started) pthread_cond_signal(&g_work_cond);
	pthread_mutex_unlock(&g_work_lock);
}

void async_db_recent_emoji_bump(const char *key, const char *display, const char *emoji_id, int animated) {
	if (!key || !key[0]) return;
	enqueue_db_op(OP_RECENT_EMOJI, key, display, emoji_id, animated);
}

void async_db_channel_clear_unread(const char *channel_id) {
	if (!channel_id || !channel_id[0]) return;
	enqueue_db_op(OP_CLEAR_UNREAD, channel_id, NULL, NULL, 0);
}

void async_db_mentions_mark_read(void) {
	enqueue_db_op(OP_MENTIONS_READ, NULL, NULL, NULL, 0);
}

void async_config_save_deferred(void) {
	uint64_t now = platform_now_ms();
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	if (!g_config_dirty) {
		g_config_dirty = true;
		g_config_due_ms = now + CONFIG_FLUSH_MS;
		if (g_started) pthread_cond_signal(&g_work_cond);
	}
	pthread_mutex_unlock(&g_work_lock);
}
