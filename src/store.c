#include "ztdiscord.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sqlite3.h>

static pthread_mutex_t g_db_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
static sqlite3 *g_db = NULL;
static int g_wake_fd = -1;

static _Atomic uint64_t g_rev = 1;
static _Atomic uint64_t g_list_rev = 1;
static _Atomic uint64_t g_msg_rev = 1;
static _Atomic uint64_t g_pres_rev = 1;
static _Atomic uint64_t g_crev_seq = 0;
static struct { char id[32]; _Atomic uint64_t rev; } g_chan_rev[64];
static _Atomic int g_n_chan_rev = 0;

static struct ztd_typing g_typing[16];

static int g_tx_depth = 0;
static bool g_tx_lists_dirty = false;
static bool g_tx_pres_dirty = false;
static bool g_tx_chat_dirty = false;
static bool g_tx_chat_all = false;
static char g_tx_chat_ch[32];

static sqlite3_stmt *g_st_upsert_guild = NULL;
static sqlite3_stmt *g_st_upsert_channel = NULL;
static sqlite3_stmt *g_st_upsert_user = NULL;
static sqlite3_stmt *g_st_upsert_message = NULL;
static sqlite3_stmt *g_st_update_msg = NULL;
static sqlite3_stmt *g_st_delete_msg = NULL;
static sqlite3_stmt *g_st_get_user = NULL;
static sqlite3_stmt *g_st_get_dms = NULL;
static sqlite3_stmt *g_st_get_guilds = NULL;
static sqlite3_stmt *g_st_get_gchans = NULL;
static sqlite3_stmt *g_st_get_friends = NULL;
static sqlite3_stmt *g_st_get_msgs = NULL;
static sqlite3_stmt *g_st_get_msgs_before = NULL;
static sqlite3_stmt *g_st_touch_inc = NULL;
static sqlite3_stmt *g_st_touch_noinc = NULL;
static sqlite3_stmt *g_st_clear_unread = NULL;
static sqlite3_stmt *g_st_upsert_emoji = NULL;
static sqlite3_stmt *g_st_upsert_sticker = NULL;
static sqlite3_stmt *g_st_recent_emoji = NULL;
static sqlite3_stmt *g_st_get_reacts = NULL;
static sqlite3_stmt *g_st_set_reacts = NULL;
static sqlite3_stmt *g_st_mentions_unread = NULL;

static sqlite3_stmt *prep_cached_locked(sqlite3_stmt **slot, const char *sql) {
	if (!g_db) return NULL;
	if (!*slot) {
		if (sqlite3_prepare_v2(g_db, sql, -1, slot, NULL) != SQLITE_OK) {
			*slot = NULL;
			return NULL;
		}
	} else {
		sqlite3_reset(*slot);
		sqlite3_clear_bindings(*slot);
	}
	return *slot;
}

static void finalize_all_stmts_locked(void) {
	sqlite3_stmt **all[] = {
		&g_st_upsert_guild, &g_st_upsert_channel, &g_st_upsert_user,
		&g_st_upsert_message, &g_st_update_msg, &g_st_delete_msg,
		&g_st_get_user, &g_st_get_dms, &g_st_get_guilds,
		&g_st_get_gchans, &g_st_get_friends, &g_st_get_msgs,
		&g_st_get_msgs_before, &g_st_touch_inc, &g_st_touch_noinc,
		&g_st_clear_unread, &g_st_upsert_emoji, &g_st_upsert_sticker,
		&g_st_recent_emoji, &g_st_get_reacts, &g_st_set_reacts,
		&g_st_mentions_unread
	};
	for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		if (*all[i]) {
			sqlite3_finalize(*all[i]);
			*all[i] = NULL;
		}
	}
}

static void mark_lists_dirty_locked(bool *out_notify) {
	if (g_tx_depth > 0) {
		g_tx_lists_dirty = true;
		if (out_notify) *out_notify = false;
	} else {
		if (out_notify) *out_notify = true;
	}
}

static void mark_pres_dirty_locked(bool *out_notify) {
	if (g_tx_depth > 0) {
		g_tx_pres_dirty = true;
		if (out_notify) *out_notify = false;
	} else {
		if (out_notify) *out_notify = true;
	}
}

static void mark_chat_dirty_locked(const char *channel_id, bool *out_notify) {
	if (g_tx_depth > 0) {
		if (!channel_id || !channel_id[0]) {
			g_tx_chat_all = true;
		} else if (!g_tx_chat_all) {
			if (!g_tx_chat_dirty) snprintf(g_tx_chat_ch, sizeof(g_tx_chat_ch), "%.31s", channel_id);
			else if (strcmp(g_tx_chat_ch, channel_id) != 0) g_tx_chat_all = true;
		}
		g_tx_chat_dirty = true;
		if (out_notify) *out_notify = false;
	} else {
		if (out_notify) *out_notify = true;
	}
}

static void bump_chan_rev_locked(const char *channel_id) {
	uint64_t mr = atomic_fetch_add_explicit(&g_msg_rev, 1, memory_order_release) + 1;
	atomic_fetch_add_explicit(&g_rev, 1, memory_order_release);
	if (!channel_id || !channel_id[0]) return;
	int n = atomic_load_explicit(&g_n_chan_rev, memory_order_relaxed);
	for (int i = 0; i < n; i++) {
		if (strcmp(g_chan_rev[i].id, channel_id) == 0) {
			atomic_store_explicit(&g_chan_rev[i].rev, mr, memory_order_release);
			return;
		}
	}
	uint64_t seq = atomic_load_explicit(&g_crev_seq, memory_order_relaxed);
	atomic_store_explicit(&g_crev_seq, seq + 1, memory_order_release);
	int slot;
	if (n < 64) {
		slot = n;
		snprintf(g_chan_rev[slot].id, sizeof(g_chan_rev[slot].id), "%.31s", channel_id);
		atomic_store_explicit(&g_chan_rev[slot].rev, mr, memory_order_release);
		atomic_store_explicit(&g_n_chan_rev, n + 1, memory_order_release);
	} else {
		slot = (int)(mr & 63);
		snprintf(g_chan_rev[slot].id, sizeof(g_chan_rev[slot].id), "%.31s", channel_id);
		atomic_store_explicit(&g_chan_rev[slot].rev, mr, memory_order_release);
	}
	atomic_store_explicit(&g_crev_seq, seq + 2, memory_order_release);
}

static void copy_col(sqlite3_stmt *st, int col, char *out, size_t n) {
	const unsigned char *s = sqlite3_column_text(st, col);
	if (s) snprintf(out, n, "%s", (const char *)s);
	else if (n > 0) out[0] = '\0';
}

uint64_t snowflake_to_u64(const char *id) {
	if (!id || !id[0]) return 0;
	return strtoull(id, NULL, 10);
}

void format_msg_hhmm(const char *iso, const char *snowflake_id, char *out, size_t n) {
	if (iso && iso[0]) {
		const char *t = strchr(iso, 'T');
		if (t && strlen(t + 1) >= 5) {
			int hh = 0, mm = 0, ss = 0;
			int yy = 0, mo = 0, dd = 0;
			if (sscanf(iso, "%d-%d-%dT%d:%d:%d", &yy, &mo, &dd, &hh, &mm, &ss) == 6) {
				struct tm tm_utc;
				memset(&tm_utc, 0, sizeof(tm_utc));
				tm_utc.tm_year = yy - 1900;
				tm_utc.tm_mon = mo - 1;
				tm_utc.tm_mday = dd;
				tm_utc.tm_hour = hh;
				tm_utc.tm_min = mm;
				tm_utc.tm_sec = ss;
				time_t epoch = timegm(&tm_utc);
				struct tm lt;
				localtime_r(&epoch, &lt);
				snprintf(out, n, "%02d:%02d", lt.tm_hour, lt.tm_min);
				return;
			}
		}
	}
	uint64_t sf = snowflake_to_u64(snowflake_id);
	if (sf > 0) {
		time_t epoch = (time_t)(((sf >> 22) + 1420070400000ULL) / 1000ULL);
		struct tm lt;
		localtime_r(&epoch, &lt);
		snprintf(out, n, "%02d:%02d", lt.tm_hour, lt.tm_min);
		return;
	}
	snprintf(out, n, "--:--");
}

void format_snowflake_date(const char *snowflake_id, char *out, size_t n) {
	uint64_t sf = snowflake_to_u64(snowflake_id);
	if (sf == 0) {
		snprintf(out, n, "Unknown");
		return;
	}
	time_t epoch = (time_t)(((sf >> 22) + 1420070400000ULL) / 1000ULL);
	struct tm lt;
	localtime_r(&epoch, &lt);
	strftime(out, n, "%b %d, %Y", &lt);
}

void display_name_pick(const char *global_name, const char *username, char *out, size_t n) {
	if (global_name && global_name[0]) snprintf(out, n, "%s", global_name);
	else if (username && username[0]) snprintf(out, n, "%s", username);
	else snprintf(out, n, "Unknown");
}

void store_wake_ui(void) {
	if (g_wake_fd >= 0) {
		char b = 1;
		(void)!write(g_wake_fd, &b, 1);
	}
}

void store_begin_tx(void) {
	pthread_mutex_lock(&g_db_lock);
	if (g_tx_depth == 0 && g_db) {
		sqlite3_exec(g_db, "BEGIN TRANSACTION;", NULL, NULL, NULL);
		g_tx_lists_dirty = false;
		g_tx_pres_dirty = false;
		g_tx_chat_dirty = false;
		g_tx_chat_all = false;
		g_tx_chat_ch[0] = '\0';
	}
	g_tx_depth++;
}

void store_commit_tx(void) {
	bool notify_lists = false;
	bool notify_pres = false;
	bool notify_chat = false;
	char chat_ch[32] = "";
	if (g_tx_depth > 0) {
		g_tx_depth--;
		if (g_tx_depth == 0) {
			if (g_db) sqlite3_exec(g_db, "COMMIT;", NULL, NULL, NULL);
			notify_lists = g_tx_lists_dirty;
			notify_pres = g_tx_pres_dirty;
			notify_chat = g_tx_chat_dirty;
			if (notify_chat && !g_tx_chat_all) snprintf(chat_ch, sizeof(chat_ch), "%.31s", g_tx_chat_ch);
			g_tx_lists_dirty = false;
			g_tx_pres_dirty = false;
			g_tx_chat_dirty = false;
			g_tx_chat_all = false;
			g_tx_chat_ch[0] = '\0';
		}
	}
	pthread_mutex_unlock(&g_db_lock);
	if (notify_lists) async_snap_notify_lists_dirty();
	if (notify_pres) async_snap_notify_presence_dirty();
	if (notify_chat) async_snap_notify_chat_dirty(chat_ch[0] ? chat_ch : NULL);
}

uint64_t store_revision(void) {
	return atomic_load_explicit(&g_rev, memory_order_acquire);
}

uint64_t store_list_revision(void) {
	return atomic_load_explicit(&g_list_rev, memory_order_acquire);
}

uint64_t store_msg_revision(void) {
	return atomic_load_explicit(&g_msg_rev, memory_order_acquire);
}

uint64_t store_chan_msg_revision(const char *channel_id) {
	if (!channel_id || !channel_id[0]) return 0;
	for (int attempt = 0; attempt < 4; attempt++) {
		uint64_t s1 = atomic_load_explicit(&g_crev_seq, memory_order_acquire);
		if (s1 & 1ULL) continue;
		uint64_t r = 1;
		int n = atomic_load_explicit(&g_n_chan_rev, memory_order_acquire);
		for (int i = 0; i < n; i++) {
			if (strcmp(g_chan_rev[i].id, channel_id) == 0) {
				r = atomic_load_explicit(&g_chan_rev[i].rev, memory_order_acquire);
				break;
			}
		}
		uint64_t s2 = atomic_load_explicit(&g_crev_seq, memory_order_acquire);
		if (s1 == s2) return r;
	}
	return atomic_load_explicit(&g_msg_rev, memory_order_acquire);
}

uint64_t store_presence_revision(void) {
	return atomic_load_explicit(&g_pres_rev, memory_order_acquire);
}

void store_bump_revision(void) {
	atomic_fetch_add_explicit(&g_rev, 1, memory_order_release);
	atomic_fetch_add_explicit(&g_list_rev, 1, memory_order_release);
	atomic_fetch_add_explicit(&g_msg_rev, 1, memory_order_release);
	async_snap_notify_lists_dirty();
	async_snap_notify_chat_dirty(NULL);
	store_wake_ui();
}

int store_init(int wake_fd) {
	pthread_mutex_lock(&g_db_lock);
	g_wake_fd = wake_fd;
	char path[544];
	platform_db_path(path, sizeof(path));
	if (sqlite3_open(path, &g_db) != SQLITE_OK) {
		pthread_mutex_unlock(&g_db_lock);
		return -1;
	}
	const char *schema =
		"PRAGMA journal_mode=WAL;"
		"PRAGMA synchronous=NORMAL;"
		"PRAGMA foreign_keys=OFF;"
		"PRAGMA temp_store=MEMORY;"
		"PRAGMA cache_size=-1024;"
		"PRAGMA busy_timeout=2000;"
		"PRAGMA wal_autocheckpoint=1000;"
		"CREATE TABLE IF NOT EXISTS kv (k TEXT PRIMARY KEY, v TEXT);"
		"CREATE TABLE IF NOT EXISTS guilds (id TEXT PRIMARY KEY, name TEXT, icon TEXT, position INT);"
		"CREATE TABLE IF NOT EXISTS channels ("
		"  id TEXT PRIMARY KEY, guild_id TEXT, type INT, name TEXT, topic TEXT,"
		"  position INT, last_message_id TEXT, recipient_id TEXT,"
		"  recipient_name TEXT, recipient_avatar TEXT, unread_count INT DEFAULT 0, updated_at INT DEFAULT 0);"
		"CREATE TABLE IF NOT EXISTS users ("
		"  id TEXT PRIMARY KEY, username TEXT, global_name TEXT, avatar TEXT, status TEXT, is_friend INT DEFAULT 0);"
		"CREATE TABLE IF NOT EXISTS messages ("
		"  id TEXT PRIMARY KEY, channel_id TEXT, author_id TEXT, author_name TEXT, author_avatar TEXT,"
		"  content TEXT, timestamp TEXT, edited_at TEXT, reply_to_id TEXT, reply_author TEXT,"
		"  reply_preview TEXT, snowflake INT);"
		"CREATE INDEX IF NOT EXISTS idx_msg_chan ON messages(channel_id, snowflake);"
		"CREATE INDEX IF NOT EXISTS idx_chan_guild ON channels(guild_id);"
		"CREATE INDEX IF NOT EXISTS idx_chan_type_upd ON channels(type, updated_at);"
		"CREATE INDEX IF NOT EXISTS idx_user_friend ON users(is_friend);"
		"CREATE TABLE IF NOT EXISTS mentions ("
		"  id TEXT PRIMARY KEY, channel_id TEXT, author_name TEXT, content TEXT, timestamp TEXT, read INT DEFAULT 0);"
		"CREATE INDEX IF NOT EXISTS idx_mention_read ON mentions(read);"
		"CREATE TABLE IF NOT EXISTS guild_emojis ("
		"  id TEXT PRIMARY KEY, guild_id TEXT, name TEXT, animated INT DEFAULT 0);"
		"CREATE INDEX IF NOT EXISTS idx_emoji_guild ON guild_emojis(guild_id);"
		"CREATE TABLE IF NOT EXISTS stickers ("
		"  id TEXT PRIMARY KEY, guild_id TEXT, name TEXT, description TEXT, format_type INT DEFAULT 1);"
		"CREATE INDEX IF NOT EXISTS idx_sticker_guild ON stickers(guild_id);"
		"CREATE TABLE IF NOT EXISTS recent_emojis ("
		"  emoji_key TEXT PRIMARY KEY, display TEXT, emoji_id TEXT, animated INT DEFAULT 0, last_used INT DEFAULT 0);";
	char *err = NULL;
	sqlite3_exec(g_db, schema, NULL, NULL, &err);
	if (err) sqlite3_free(err);
	const char *alters[5] = {
		"ALTER TABLE messages ADD COLUMN flags INT DEFAULT 0;",
		"ALTER TABLE messages ADD COLUMN attachments_json TEXT DEFAULT '';",
		"ALTER TABLE messages ADD COLUMN stickers_json TEXT DEFAULT '';",
		"ALTER TABLE messages ADD COLUMN reactions_json TEXT DEFAULT '';",
		"ALTER TABLE channels ADD COLUMN parent_id TEXT DEFAULT '';",
	};
	for (int i = 0; i < 5; i++) {
		char *ae = NULL;
		sqlite3_exec(g_db, alters[i], NULL, NULL, &ae);
		if (ae) sqlite3_free(ae);
	}
	pthread_mutex_unlock(&g_db_lock);
	return 0;
}

void store_close(void) {
	pthread_mutex_lock(&g_db_lock);
	finalize_all_stmts_locked();
	if (g_db) {
		sqlite3_close(g_db);
		g_db = NULL;
	}
	g_tx_depth = 0;
	pthread_mutex_unlock(&g_db_lock);
}

void store_set_kv(const char *k, const char *v) {
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "INSERT OR REPLACE INTO kv(k,v) VALUES(?,?)", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, k, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, v ? v : "", -1, SQLITE_TRANSIENT);
		sqlite3_step(st);
		sqlite3_finalize(st);
	}
	pthread_mutex_unlock(&g_db_lock);
}

bool store_get_kv(const char *k, char *out, size_t n) {
	bool ok = false;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return false; }
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "SELECT v FROM kv WHERE k=?", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, k, -1, SQLITE_TRANSIENT);
		if (sqlite3_step(st) == SQLITE_ROW) {
			copy_col(st, 0, out, n);
			ok = true;
		}
		sqlite3_finalize(st);
	}
	pthread_mutex_unlock(&g_db_lock);
	return ok;
}

void store_upsert_guild(const struct ztd_guild *g) {
	if (!g || !g->id[0]) return;
	bool notify = false;
	pthread_mutex_lock(&g_db_lock);
	sqlite3_stmt *st = prep_cached_locked(&g_st_upsert_guild,
		"INSERT OR REPLACE INTO guilds(id,name,icon,position) VALUES(?,?,?,?)");
	if (st) {
		sqlite3_bind_text(st, 1, g->id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, g->name, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 3, g->icon, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 4, g->position);
		sqlite3_step(st);
		sqlite3_reset(st);
		atomic_fetch_add_explicit(&g_rev, 1, memory_order_release);
		atomic_fetch_add_explicit(&g_list_rev, 1, memory_order_release);
		mark_lists_dirty_locked(&notify);
	}
	pthread_mutex_unlock(&g_db_lock);
	if (notify) async_snap_notify_lists_dirty();
}

void store_upsert_channel(const struct ztd_channel *c) {
	if (!c || !c->id[0]) return;
	bool notify = false;
	pthread_mutex_lock(&g_db_lock);
	static const char *sql =
		"INSERT INTO channels(id,guild_id,parent_id,type,name,topic,position,last_message_id,recipient_id,recipient_name,recipient_avatar,unread_count,updated_at) "
		"VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?) "
		"ON CONFLICT(id) DO UPDATE SET guild_id=excluded.guild_id, "
		"parent_id=CASE WHEN excluded.parent_id!='' THEN excluded.parent_id ELSE channels.parent_id END, "
		"type=excluded.type, name=excluded.name, "
		"topic=excluded.topic, position=excluded.position, "
		"last_message_id=CASE WHEN excluded.last_message_id!='' THEN excluded.last_message_id ELSE channels.last_message_id END, "
		"recipient_id=CASE WHEN excluded.recipient_id!='' THEN excluded.recipient_id ELSE channels.recipient_id END, "
		"recipient_name=CASE WHEN excluded.recipient_name!='' THEN excluded.recipient_name ELSE channels.recipient_name END, "
		"recipient_avatar=CASE WHEN excluded.recipient_avatar!='' THEN excluded.recipient_avatar ELSE channels.recipient_avatar END, "
		"updated_at=CASE WHEN excluded.updated_at>channels.updated_at THEN excluded.updated_at ELSE channels.updated_at END";
	sqlite3_stmt *st = prep_cached_locked(&g_st_upsert_channel, sql);
	if (st) {
		sqlite3_bind_text(st, 1, c->id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, c->guild_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 3, c->parent_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 4, c->type);
		sqlite3_bind_text(st, 5, c->name, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 6, c->topic, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 7, c->position);
		sqlite3_bind_text(st, 8, c->last_message_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 9, c->recipient_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 10, c->recipient_name, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 11, c->recipient_avatar, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 12, c->unread_count);
		sqlite3_bind_int64(st, 13, c->updated_at ? c->updated_at : (int64_t)snowflake_to_u64(c->last_message_id));
		sqlite3_step(st);
		sqlite3_reset(st);
		atomic_fetch_add_explicit(&g_rev, 1, memory_order_release);
		atomic_fetch_add_explicit(&g_list_rev, 1, memory_order_release);
		mark_lists_dirty_locked(&notify);
	}
	pthread_mutex_unlock(&g_db_lock);
	if (notify) async_snap_notify_lists_dirty();
}

void store_upsert_user(const struct ztd_user *u) {
	if (!u || !u->id[0]) return;
	bool notify_pres = false;
	bool notify_lists = false;
	pthread_mutex_lock(&g_db_lock);
	static const char *sql =
		"INSERT INTO users(id,username,global_name,avatar,status,is_friend) VALUES(?,?,?,?,?,?) "
		"ON CONFLICT(id) DO UPDATE SET "
		"username=CASE WHEN excluded.username!='' THEN excluded.username ELSE users.username END, "
		"global_name=CASE WHEN excluded.global_name!='' THEN excluded.global_name ELSE users.global_name END, "
		"avatar=CASE WHEN excluded.avatar!='' THEN excluded.avatar ELSE users.avatar END, "
		"status=CASE WHEN excluded.status!='' THEN excluded.status ELSE users.status END, "
		"is_friend=MAX(users.is_friend, excluded.is_friend)";
	sqlite3_stmt *st = prep_cached_locked(&g_st_upsert_user, sql);
	if (st) {
		sqlite3_bind_text(st, 1, u->id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, u->username, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 3, u->global_name, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 4, u->avatar, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 5, u->status, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 6, u->is_friend);
		sqlite3_step(st);
		sqlite3_reset(st);
		atomic_fetch_add_explicit(&g_pres_rev, 1, memory_order_release);
		mark_pres_dirty_locked(&notify_pres);
		if (u->is_friend || u->username[0] || u->global_name[0] || u->avatar[0]) {
			atomic_fetch_add_explicit(&g_rev, 1, memory_order_release);
			atomic_fetch_add_explicit(&g_list_rev, 1, memory_order_release);
			mark_lists_dirty_locked(&notify_lists);
		}
	}
	pthread_mutex_unlock(&g_db_lock);
	if (notify_lists) async_snap_notify_lists_dirty();
	else if (notify_pres) async_snap_notify_presence_dirty();
}

void store_upsert_message(const struct ztd_message *m) {
	if (!m || !m->id[0] || !m->channel_id[0]) return;
	bool notify = false;
	pthread_mutex_lock(&g_db_lock);
	static const char *sql =
		"INSERT OR REPLACE INTO messages(id,channel_id,author_id,author_name,author_avatar,content,timestamp,edited_at,reply_to_id,reply_author,reply_preview,snowflake,flags,attachments_json,stickers_json,reactions_json) "
		"VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)";
	sqlite3_stmt *st = prep_cached_locked(&g_st_upsert_message, sql);
	if (st) {
		int64_t sf = (int64_t)(m->snowflake ? m->snowflake : snowflake_to_u64(m->id));
		sqlite3_bind_text(st, 1, m->id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, m->channel_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 3, m->author_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 4, m->author_name, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 5, m->author_avatar, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 6, m->content, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 7, m->timestamp, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 8, m->edited_at, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 9, m->reply_to_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 10, m->reply_author, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 11, m->reply_preview, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int64(st, 12, sf);
		sqlite3_bind_int(st, 13, m->flags);
		sqlite3_bind_text(st, 14, m->attachments_json, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 15, m->stickers_json, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 16, m->reactions_json, -1, SQLITE_TRANSIENT);
		sqlite3_step(st);
		sqlite3_reset(st);
		bump_chan_rev_locked(m->channel_id);
		mark_chat_dirty_locked(m->channel_id, &notify);
	}
	pthread_mutex_unlock(&g_db_lock);
	if (notify) async_snap_notify_chat_dirty(m->channel_id);
}

void store_update_message_content(const char *channel_id, const char *msg_id, const char *content, const char *edited_at) {
	if (!msg_id || !msg_id[0]) return;
	bool notify = false;
	pthread_mutex_lock(&g_db_lock);
	sqlite3_stmt *st = prep_cached_locked(&g_st_update_msg,
		"UPDATE messages SET content=?, edited_at=? WHERE id=?");
	if (st) {
		sqlite3_bind_text(st, 1, content ? content : "", -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, edited_at ? edited_at : "", -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 3, msg_id, -1, SQLITE_TRANSIENT);
		sqlite3_step(st);
		sqlite3_reset(st);
		bump_chan_rev_locked(channel_id);
		mark_chat_dirty_locked(channel_id, &notify);
	}
	pthread_mutex_unlock(&g_db_lock);
	if (notify) async_snap_notify_chat_dirty(channel_id);
}

void store_delete_message(const char *channel_id, const char *msg_id) {
	if (!msg_id || !msg_id[0]) return;
	bool notify = false;
	pthread_mutex_lock(&g_db_lock);
	sqlite3_stmt *st = prep_cached_locked(&g_st_delete_msg, "DELETE FROM messages WHERE id=?");
	if (st) {
		sqlite3_bind_text(st, 1, msg_id, -1, SQLITE_TRANSIENT);
		sqlite3_step(st);
		sqlite3_reset(st);
		bump_chan_rev_locked(channel_id);
		mark_chat_dirty_locked(channel_id, &notify);
	}
	pthread_mutex_unlock(&g_db_lock);
	if (notify) async_snap_notify_chat_dirty(channel_id);
}

void store_upsert_mention(const struct ztd_mention *mt) {
	if (!mt || !mt->id[0]) return;
	bool notify = false;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "INSERT OR REPLACE INTO mentions(id,channel_id,author_name,content,timestamp,read) VALUES(?,?,?,?,?,?)", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, mt->id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, mt->channel_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 3, mt->author_name, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 4, mt->content, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 5, mt->timestamp, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 6, mt->read);
		sqlite3_step(st);
		sqlite3_finalize(st);
		atomic_fetch_add_explicit(&g_rev, 1, memory_order_release);
		mark_lists_dirty_locked(&notify);
	}
	pthread_mutex_unlock(&g_db_lock);
	if (notify) async_snap_notify_lists_dirty();
}

void store_channel_touch_message(const char *channel_id, const char *msg_id, int64_t ts, bool inc_unread) {
	if (!channel_id || !channel_id[0]) return;
	bool notify = false;
	pthread_mutex_lock(&g_db_lock);
	sqlite3_stmt *st = inc_unread
		? prep_cached_locked(&g_st_touch_inc, "UPDATE channels SET last_message_id=?, updated_at=?, unread_count=unread_count+1 WHERE id=?")
		: prep_cached_locked(&g_st_touch_noinc, "UPDATE channels SET last_message_id=?, updated_at=? WHERE id=?");
	if (st) {
		sqlite3_bind_text(st, 1, msg_id ? msg_id : "", -1, SQLITE_TRANSIENT);
		sqlite3_bind_int64(st, 2, ts ? ts : (int64_t)snowflake_to_u64(msg_id));
		sqlite3_bind_text(st, 3, channel_id, -1, SQLITE_TRANSIENT);
		sqlite3_step(st);
		sqlite3_reset(st);
		atomic_fetch_add_explicit(&g_rev, 1, memory_order_release);
		atomic_fetch_add_explicit(&g_list_rev, 1, memory_order_release);
		mark_lists_dirty_locked(&notify);
	}
	pthread_mutex_unlock(&g_db_lock);
	if (notify) async_snap_notify_lists_dirty();
}

void store_channel_clear_unread(const char *channel_id) {
	if (!channel_id || !channel_id[0]) return;
	bool notify = false;
	pthread_mutex_lock(&g_db_lock);
	sqlite3_stmt *st = prep_cached_locked(&g_st_clear_unread, "UPDATE channels SET unread_count=0 WHERE id=?");
	if (st) {
		sqlite3_bind_text(st, 1, channel_id, -1, SQLITE_TRANSIENT);
		sqlite3_step(st);
		sqlite3_reset(st);
		atomic_fetch_add_explicit(&g_rev, 1, memory_order_release);
		atomic_fetch_add_explicit(&g_list_rev, 1, memory_order_release);
		mark_lists_dirty_locked(&notify);
	}
	pthread_mutex_unlock(&g_db_lock);
	if (notify) async_snap_notify_lists_dirty();
}

void store_mentions_mark_read(void) {
	bool notify = false;
	pthread_mutex_lock(&g_db_lock);
	if (g_db) {
		sqlite3_exec(g_db, "UPDATE mentions SET read=1 WHERE read=0", NULL, NULL, NULL);
		atomic_fetch_add_explicit(&g_rev, 1, memory_order_release);
		mark_lists_dirty_locked(&notify);
	}
	pthread_mutex_unlock(&g_db_lock);
	if (notify) async_snap_notify_lists_dirty();
}

int store_mentions_unread_count(void) {
	int cnt = 0;
	pthread_mutex_lock(&g_db_lock);
	sqlite3_stmt *st = prep_cached_locked(&g_st_mentions_unread, "SELECT COUNT(*) FROM mentions WHERE read=0");
	if (st) {
		if (sqlite3_step(st) == SQLITE_ROW) cnt = sqlite3_column_int(st, 0);
		sqlite3_reset(st);
	}
	pthread_mutex_unlock(&g_db_lock);
	return cnt;
}

int store_get_dms(struct ztd_channel *out, int max) {
	int n = 0;
	if (!out || max <= 0) return 0;
	pthread_mutex_lock(&g_db_lock);
	static const char *sql =
		"SELECT id,guild_id,type,name,topic,position,last_message_id,recipient_id,recipient_name,recipient_avatar,unread_count,updated_at "
		"FROM channels WHERE type IN (1,3) ORDER BY updated_at DESC LIMIT ?";
	sqlite3_stmt *st = prep_cached_locked(&g_st_get_dms, sql);
	if (st) {
		sqlite3_bind_int(st, 1, max);
		while (sqlite3_step(st) == SQLITE_ROW && n < max) {
			struct ztd_channel *c = &out[n++];
			memset(c, 0, sizeof(*c));
			copy_col(st, 0, c->id, sizeof(c->id));
			copy_col(st, 1, c->guild_id, sizeof(c->guild_id));
			c->type = sqlite3_column_int(st, 2);
			copy_col(st, 3, c->name, sizeof(c->name));
			copy_col(st, 4, c->topic, sizeof(c->topic));
			c->position = sqlite3_column_int(st, 5);
			copy_col(st, 6, c->last_message_id, sizeof(c->last_message_id));
			copy_col(st, 7, c->recipient_id, sizeof(c->recipient_id));
			copy_col(st, 8, c->recipient_name, sizeof(c->recipient_name));
			copy_col(st, 9, c->recipient_avatar, sizeof(c->recipient_avatar));
			c->unread_count = sqlite3_column_int(st, 10);
			c->updated_at = sqlite3_column_int64(st, 11);
		}
		sqlite3_reset(st);
	}
	pthread_mutex_unlock(&g_db_lock);
	return n;
}

int store_get_guilds(struct ztd_guild *out, int max) {
	int n = 0;
	if (!out || max <= 0) return 0;
	pthread_mutex_lock(&g_db_lock);
	sqlite3_stmt *st = prep_cached_locked(&g_st_get_guilds,
		"SELECT id,name,icon,position FROM guilds ORDER BY position ASC, name COLLATE NOCASE ASC LIMIT ?");
	if (st) {
		sqlite3_bind_int(st, 1, max);
		while (sqlite3_step(st) == SQLITE_ROW && n < max) {
			struct ztd_guild *g = &out[n++];
			memset(g, 0, sizeof(*g));
			copy_col(st, 0, g->id, sizeof(g->id));
			copy_col(st, 1, g->name, sizeof(g->name));
			copy_col(st, 2, g->icon, sizeof(g->icon));
			g->position = sqlite3_column_int(st, 3);
		}
		sqlite3_reset(st);
	}
	pthread_mutex_unlock(&g_db_lock);
	return n;
}

int store_get_guild_channels(const char *guild_id, struct ztd_channel *out, int max) {
	int n = 0;
	if (!guild_id || !guild_id[0] || !out || max <= 0) return 0;
	pthread_mutex_lock(&g_db_lock);
	static const char *sql =
		"SELECT id,guild_id,parent_id,type,name,topic,position,last_message_id,recipient_id,recipient_name,recipient_avatar,unread_count,updated_at "
		"FROM channels WHERE guild_id=? AND type IN (0,2,5,10,11,12,15,16) "
		"ORDER BY CASE type WHEN 5 THEN 0 WHEN 0 THEN 1 WHEN 15 THEN 2 WHEN 16 THEN 3 WHEN 10 THEN 4 WHEN 11 THEN 4 WHEN 12 THEN 4 WHEN 2 THEN 5 ELSE 6 END, "
		"position ASC, name COLLATE NOCASE ASC LIMIT ?";
	sqlite3_stmt *st = prep_cached_locked(&g_st_get_gchans, sql);
	if (st) {
		sqlite3_bind_text(st, 1, guild_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 2, max);
		while (sqlite3_step(st) == SQLITE_ROW && n < max) {
			struct ztd_channel *c = &out[n++];
			memset(c, 0, sizeof(*c));
			copy_col(st, 0, c->id, sizeof(c->id));
			copy_col(st, 1, c->guild_id, sizeof(c->guild_id));
			copy_col(st, 2, c->parent_id, sizeof(c->parent_id));
			c->type = sqlite3_column_int(st, 3);
			copy_col(st, 4, c->name, sizeof(c->name));
			copy_col(st, 5, c->topic, sizeof(c->topic));
			c->position = sqlite3_column_int(st, 6);
			copy_col(st, 7, c->last_message_id, sizeof(c->last_message_id));
			copy_col(st, 8, c->recipient_id, sizeof(c->recipient_id));
			copy_col(st, 9, c->recipient_name, sizeof(c->recipient_name));
			copy_col(st, 10, c->recipient_avatar, sizeof(c->recipient_avatar));
			c->unread_count = sqlite3_column_int(st, 11);
			c->updated_at = sqlite3_column_int64(st, 12);
		}
		sqlite3_reset(st);
	}
	pthread_mutex_unlock(&g_db_lock);
	return n;
}

int store_get_friends(struct ztd_user *out, int max) {
	int n = 0;
	if (!out || max <= 0) return 0;
	pthread_mutex_lock(&g_db_lock);
	static const char *sql =
		"SELECT id,username,global_name,avatar,status,is_friend FROM users WHERE is_friend=1 "
		"ORDER BY CASE status WHEN 'online' THEN 0 WHEN 'idle' THEN 1 WHEN 'dnd' THEN 2 ELSE 3 END, "
		"COALESCE(NULLIF(global_name,''),username) COLLATE NOCASE ASC LIMIT ?";
	sqlite3_stmt *st = prep_cached_locked(&g_st_get_friends, sql);
	if (st) {
		sqlite3_bind_int(st, 1, max);
		while (sqlite3_step(st) == SQLITE_ROW && n < max) {
			struct ztd_user *u = &out[n++];
			memset(u, 0, sizeof(*u));
			copy_col(st, 0, u->id, sizeof(u->id));
			copy_col(st, 1, u->username, sizeof(u->username));
			copy_col(st, 2, u->global_name, sizeof(u->global_name));
			copy_col(st, 3, u->avatar, sizeof(u->avatar));
			copy_col(st, 4, u->status, sizeof(u->status));
			u->is_friend = sqlite3_column_int(st, 5);
		}
		sqlite3_reset(st);
	}
	pthread_mutex_unlock(&g_db_lock);
	return n;
}

static int read_msg_rows(sqlite3_stmt *st, struct ztd_message *out, int max) {
	int n = 0;
	while (sqlite3_step(st) == SQLITE_ROW && n < max) {
		struct ztd_message *m = &out[n++];
		memset(m, 0, sizeof(*m));
		copy_col(st, 0, m->id, sizeof(m->id));
		copy_col(st, 1, m->channel_id, sizeof(m->channel_id));
		copy_col(st, 2, m->author_id, sizeof(m->author_id));
		copy_col(st, 3, m->author_name, sizeof(m->author_name));
		copy_col(st, 4, m->author_avatar, sizeof(m->author_avatar));
		copy_col(st, 5, m->content, sizeof(m->content));
		copy_col(st, 6, m->timestamp, sizeof(m->timestamp));
		copy_col(st, 7, m->edited_at, sizeof(m->edited_at));
		copy_col(st, 8, m->reply_to_id, sizeof(m->reply_to_id));
		copy_col(st, 9, m->reply_author, sizeof(m->reply_author));
		copy_col(st, 10, m->reply_preview, sizeof(m->reply_preview));
		m->snowflake = (uint64_t)sqlite3_column_int64(st, 11);
		m->flags = sqlite3_column_int(st, 12);
		copy_col(st, 13, m->attachments_json, sizeof(m->attachments_json));
		copy_col(st, 14, m->stickers_json, sizeof(m->stickers_json));
		copy_col(st, 15, m->reactions_json, sizeof(m->reactions_json));
	}
	return n;
}

int store_get_messages_window(const char *channel_id, uint64_t before_sf, struct ztd_message *out, int max) {
	int n = 0;
	if (!channel_id || !channel_id[0] || !out || max <= 0) return 0;
	pthread_mutex_lock(&g_db_lock);
	if (before_sf == 0) {
		static const char *sql =
			"SELECT id,channel_id,author_id,author_name,author_avatar,content,timestamp,edited_at,reply_to_id,reply_author,reply_preview,snowflake,flags,attachments_json,stickers_json,reactions_json FROM ("
			"  SELECT * FROM messages WHERE channel_id=? ORDER BY snowflake DESC LIMIT ?"
			") ORDER BY snowflake ASC";
		sqlite3_stmt *st = prep_cached_locked(&g_st_get_msgs, sql);
		if (st) {
			sqlite3_bind_text(st, 1, channel_id, -1, SQLITE_TRANSIENT);
			sqlite3_bind_int(st, 2, max);
			n = read_msg_rows(st, out, max);
			sqlite3_reset(st);
		}
	} else {
		static const char *sql_b =
			"SELECT id,channel_id,author_id,author_name,author_avatar,content,timestamp,edited_at,reply_to_id,reply_author,reply_preview,snowflake,flags,attachments_json,stickers_json,reactions_json FROM ("
			"  SELECT * FROM messages WHERE channel_id=? AND snowflake<? ORDER BY snowflake DESC LIMIT ?"
			") ORDER BY snowflake ASC";
		sqlite3_stmt *st = prep_cached_locked(&g_st_get_msgs_before, sql_b);
		if (st) {
			sqlite3_bind_text(st, 1, channel_id, -1, SQLITE_TRANSIENT);
			sqlite3_bind_int64(st, 2, (int64_t)before_sf);
			sqlite3_bind_int(st, 3, max);
			n = read_msg_rows(st, out, max);
			sqlite3_reset(st);
		}
	}
	pthread_mutex_unlock(&g_db_lock);
	return n;
}

int store_get_messages(const char *channel_id, struct ztd_message *out, int max) {
	return store_get_messages_window(channel_id, 0, out, max);
}

int store_get_mentions(struct ztd_mention *out, int max) {
	int n = 0;
	if (!out || max <= 0) return 0;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return 0; }
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "SELECT id,channel_id,author_name,content,timestamp,read FROM mentions ORDER BY CAST(id AS INTEGER) DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_int(st, 1, max);
		while (sqlite3_step(st) == SQLITE_ROW && n < max) {
			struct ztd_mention *mt = &out[n++];
			memset(mt, 0, sizeof(*mt));
			copy_col(st, 0, mt->id, sizeof(mt->id));
			copy_col(st, 1, mt->channel_id, sizeof(mt->channel_id));
			copy_col(st, 2, mt->author_name, sizeof(mt->author_name));
			copy_col(st, 3, mt->content, sizeof(mt->content));
			copy_col(st, 4, mt->timestamp, sizeof(mt->timestamp));
			mt->read = sqlite3_column_int(st, 5);
		}
		sqlite3_finalize(st);
	}
	pthread_mutex_unlock(&g_db_lock);
	return n;
}

bool store_get_user(const char *id, struct ztd_user *out) {
	if (!id || !id[0] || !out) return false;
	bool ok = false;
	pthread_mutex_lock(&g_db_lock);
	sqlite3_stmt *st = prep_cached_locked(&g_st_get_user,
		"SELECT id,username,global_name,avatar,status,is_friend FROM users WHERE id=?");
	if (st) {
		sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
		if (sqlite3_step(st) == SQLITE_ROW) {
			memset(out, 0, sizeof(*out));
			copy_col(st, 0, out->id, sizeof(out->id));
			copy_col(st, 1, out->username, sizeof(out->username));
			copy_col(st, 2, out->global_name, sizeof(out->global_name));
			copy_col(st, 3, out->avatar, sizeof(out->avatar));
			copy_col(st, 4, out->status, sizeof(out->status));
			out->is_friend = sqlite3_column_int(st, 5);
			ok = true;
		}
		sqlite3_reset(st);
	}
	pthread_mutex_unlock(&g_db_lock);
	return ok;
}

void store_set_typing(const char *channel_id, const char *user_id, const char *username) {
	if (!channel_id || !user_id) return;
	uint64_t now = platform_now_ms();
	uint64_t exp = now + 8000;
	pthread_mutex_lock(&g_db_lock);
	int slot = -1;
	for (int i = 0; i < 16; i++) {
		if (strcmp(g_typing[i].channel_id, channel_id) == 0 && strcmp(g_typing[i].user_id, user_id) == 0) {
			slot = i;
			break;
		}
		if (slot < 0 && (!g_typing[i].channel_id[0] || g_typing[i].expires_ms < now)) slot = i;
	}
	if (slot < 0) slot = 0;
	snprintf(g_typing[slot].channel_id, sizeof(g_typing[slot].channel_id), "%.31s", channel_id);
	snprintf(g_typing[slot].user_id, sizeof(g_typing[slot].user_id), "%.31s", user_id);
	snprintf(g_typing[slot].username, sizeof(g_typing[slot].username), "%.95s", username && username[0] ? username : "Someone");
	g_typing[slot].expires_ms = exp;
	pthread_mutex_unlock(&g_db_lock);
	async_snap_notify_typing(channel_id, user_id, username, exp);
}

bool store_get_typing(const char *channel_id, char *out, size_t n) {
	return async_snap_get_typing(channel_id, out, n);
}

void store_clear_all(void) {
	pthread_mutex_lock(&g_db_lock);
	if (g_db) {
		sqlite3_exec(g_db, "DELETE FROM guilds; DELETE FROM channels; DELETE FROM users; DELETE FROM messages; DELETE FROM mentions; DELETE FROM kv;", NULL, NULL, NULL);
		atomic_fetch_add_explicit(&g_rev, 1, memory_order_release);
		atomic_fetch_add_explicit(&g_list_rev, 1, memory_order_release);
		atomic_fetch_add_explicit(&g_msg_rev, 1, memory_order_release);
	}
	pthread_mutex_unlock(&g_db_lock);
	async_snap_notify_lists_dirty();
	async_snap_notify_chat_dirty(NULL);
}

void format_bytes(int64_t bytes, char *out, size_t n) {
	if (bytes >= 1024LL * 1024LL) snprintf(out, n, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
	else if (bytes >= 1024LL) snprintf(out, n, "%.1f KB", (double)bytes / 1024.0);
	else snprintf(out, n, "%lld B", (long long)bytes);
}

static size_t sjson_append_raw(char *dst, size_t cap, size_t pos, const char *lit) {
	size_t n = strlen(lit);
	if (pos >= cap || n >= cap - pos) return pos;
	memcpy(dst + pos, lit, n);
	pos += n;
	dst[pos] = '\0';
	return pos;
}

static size_t sjson_append_str(char *dst, size_t cap, size_t pos, const char *s) {
	if (pos + 2 >= cap) return pos;
	dst[pos++] = '"';
	for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p && pos + 8 < cap; p++) {
		unsigned char c = *p;
		if (c == '"' || c == '\\') { dst[pos++] = '\\'; dst[pos++] = (char)c; }
		else if (c == '\b') { dst[pos++] = '\\'; dst[pos++] = 'b'; }
		else if (c == '\f') { dst[pos++] = '\\'; dst[pos++] = 'f'; }
		else if (c == '\n') { dst[pos++] = '\\'; dst[pos++] = 'n'; }
		else if (c == '\r') { dst[pos++] = '\\'; dst[pos++] = 'r'; }
		else if (c == '\t') { dst[pos++] = '\\'; dst[pos++] = 't'; }
		else if (c < 0x20) pos += (size_t)snprintf(dst + pos, cap - pos, "\\u%04x", c);
		else dst[pos++] = (char)c;
	}
	if (pos + 1 < cap) dst[pos++] = '"';
	dst[pos] = '\0';
	return pos;
}

int msg_parse_attachments(const char *json, struct ztd_attachment *out, int max) {
	if (!json || !json[0] || !out || max <= 0) return 0;
	const char *p = json, *end = json + strlen(json);
	p = jscan_ws(p, end);
	if (p >= end || *p != '[') return 0;
	struct jscan_val elem;
	int n = 0;
	while (n < max && jscan_arr_next(&p, end, &elem)) {
		if (elem.type != 'o') continue;
		struct ztd_attachment *a = &out[n++];
		memset(a, 0, sizeof(*a));
		const char *op = elem.ptr, *oend = elem.ptr + elem.len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, a->id, sizeof(a->id));
			else if (jscan_key_eq(k, kl, "filename")) jscan_str_unescape(&v, a->filename, sizeof(a->filename));
			else if (jscan_key_eq(k, kl, "content_type")) jscan_str_unescape(&v, a->content_type, sizeof(a->content_type));
			else if (jscan_key_eq(k, kl, "url")) jscan_str_unescape(&v, a->url, sizeof(a->url));
			else if (jscan_key_eq(k, kl, "proxy_url")) jscan_str_unescape(&v, a->proxy_url, sizeof(a->proxy_url));
			else if (jscan_key_eq(k, kl, "size")) a->size = jscan_i64(&v, 0);
			else if (jscan_key_eq(k, kl, "width")) a->width = (int)jscan_i64(&v, 0);
			else if (jscan_key_eq(k, kl, "height")) a->height = (int)jscan_i64(&v, 0);
			else if (jscan_key_eq(k, kl, "duration_secs")) a->duration_secs = jscan_f64(&v, 0.0);
			else if (jscan_key_eq(k, kl, "waveform")) jscan_str_unescape(&v, a->waveform_b64, sizeof(a->waveform_b64));
		}
	}
	return n;
}

int msg_parse_stickers(const char *json, struct ztd_sticker *out, int max) {
	if (!json || !json[0] || !out || max <= 0) return 0;
	const char *p = json, *end = json + strlen(json);
	p = jscan_ws(p, end);
	if (p >= end || *p != '[') return 0;
	struct jscan_val elem;
	int n = 0;
	while (n < max && jscan_arr_next(&p, end, &elem)) {
		if (elem.type != 'o') continue;
		struct ztd_sticker *s = &out[n++];
		memset(s, 0, sizeof(*s));
		s->format_type = 1;
		const char *op = elem.ptr, *oend = elem.ptr + elem.len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, s->id, sizeof(s->id));
			else if (jscan_key_eq(k, kl, "name")) jscan_str_unescape(&v, s->name, sizeof(s->name));
			else if (jscan_key_eq(k, kl, "format_type")) s->format_type = (int)jscan_i64(&v, 1);
		}
	}
	return n;
}

int msg_parse_reactions(const char *json, struct ztd_reaction *out, int max) {
	if (!json || !json[0] || !out || max <= 0) return 0;
	const char *p = json, *end = json + strlen(json);
	p = jscan_ws(p, end);
	if (p >= end || *p != '[') return 0;
	struct jscan_val elem;
	int n = 0;
	while (n < max && jscan_arr_next(&p, end, &elem)) {
		if (elem.type != 'o') continue;
		struct ztd_reaction *r = &out[n++];
		memset(r, 0, sizeof(*r));
		bool has_cd = false;
		const char *op = elem.ptr, *oend = elem.ptr + elem.len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "emoji") && v.type == 'o') {
				const char *ep = v.ptr, *eend = v.ptr + v.len, *ek = NULL;
				size_t ekl = 0;
				struct jscan_val ev;
				while (jscan_obj_next(&ep, eend, &ek, &ekl, &ev)) {
					if (jscan_key_eq(ek, ekl, "id")) jscan_str_unescape(&ev, r->id, sizeof(r->id));
					else if (jscan_key_eq(ek, ekl, "name")) jscan_str_unescape(&ev, r->name, sizeof(r->name));
					else if (jscan_key_eq(ek, ekl, "animated")) r->animated = jscan_bool(&ev, false) ? 1 : 0;
				}
			} else if (jscan_key_eq(k, kl, "count")) {
				r->count = (int)jscan_i64(&v, 0);
			} else if (jscan_key_eq(k, kl, "me")) {
				r->me = jscan_bool(&v, false) ? 1 : 0;
			} else if (jscan_key_eq(k, kl, "me_burst")) {
				r->me_burst = jscan_bool(&v, false) ? 1 : 0;
			} else if (jscan_key_eq(k, kl, "count_details") && v.type == 'o') {
				has_cd = true;
				const char *cp = v.ptr, *cend = v.ptr + v.len, *ck = NULL;
				size_t ckl = 0;
				struct jscan_val cv;
				while (jscan_obj_next(&cp, cend, &ck, &ckl, &cv)) {
					if (jscan_key_eq(ck, ckl, "normal")) r->count_normal = (int)jscan_i64(&cv, 0);
					else if (jscan_key_eq(ck, ckl, "burst")) r->count_burst = (int)jscan_i64(&cv, 0);
				}
			}
		}
		if (!has_cd) r->count_normal = r->count;
		if (r->id[0]) snprintf(r->key, sizeof(r->key), "%s:%s", r->name, r->id);
		else snprintf(r->key, sizeof(r->key), "%s", r->name);
	}
	return n;
}

void store_upsert_emoji(const struct ztd_emoji *e) {
	if (!e || !e->id[0]) return;
	pthread_mutex_lock(&g_db_lock);
	sqlite3_stmt *st = prep_cached_locked(&g_st_upsert_emoji,
		"INSERT OR REPLACE INTO guild_emojis(id,guild_id,name,animated) VALUES(?,?,?,?)");
	if (st) {
		sqlite3_bind_text(st, 1, e->id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, e->guild_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 3, e->name, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 4, e->animated);
		sqlite3_step(st);
		sqlite3_reset(st);
	}
	pthread_mutex_unlock(&g_db_lock);
}

void store_clear_guild_emojis(const char *guild_id) {
	if (!guild_id || !guild_id[0]) return;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "DELETE FROM guild_emojis WHERE guild_id=?", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, guild_id, -1, SQLITE_TRANSIENT);
		sqlite3_step(st);
		sqlite3_finalize(st);
	}
	pthread_mutex_unlock(&g_db_lock);
}

int store_get_guild_emojis(const char *guild_id, struct ztd_emoji *out, int max) {
	int n = 0;
	if (!guild_id || !guild_id[0] || !out || max <= 0) return 0;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return 0; }
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "SELECT id,guild_id,name,animated FROM guild_emojis WHERE guild_id=? ORDER BY name LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, guild_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 2, max);
		while (sqlite3_step(st) == SQLITE_ROW && n < max) {
			copy_col(st, 0, out[n].id, sizeof(out[n].id));
			copy_col(st, 1, out[n].guild_id, sizeof(out[n].guild_id));
			copy_col(st, 2, out[n].name, sizeof(out[n].name));
			out[n].animated = sqlite3_column_int(st, 3);
			n++;
		}
		sqlite3_finalize(st);
	}
	pthread_mutex_unlock(&g_db_lock);
	return n;
}

int store_get_all_emojis(struct ztd_emoji *out, int max) {
	int n = 0;
	if (!out || max <= 0) return 0;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return 0; }
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "SELECT id,guild_id,name,animated FROM guild_emojis ORDER BY name LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_int(st, 1, max);
		while (sqlite3_step(st) == SQLITE_ROW && n < max) {
			copy_col(st, 0, out[n].id, sizeof(out[n].id));
			copy_col(st, 1, out[n].guild_id, sizeof(out[n].guild_id));
			copy_col(st, 2, out[n].name, sizeof(out[n].name));
			out[n].animated = sqlite3_column_int(st, 3);
			n++;
		}
		sqlite3_finalize(st);
	}
	pthread_mutex_unlock(&g_db_lock);
	return n;
}

void store_upsert_sticker(const struct ztd_sticker *s) {
	if (!s || !s->id[0]) return;
	pthread_mutex_lock(&g_db_lock);
	sqlite3_stmt *st = prep_cached_locked(&g_st_upsert_sticker,
		"INSERT OR REPLACE INTO stickers(id,guild_id,name,description,format_type) VALUES(?,?,?,?,?)");
	if (st) {
		sqlite3_bind_text(st, 1, s->id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, s->guild_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 3, s->name, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 4, s->description, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 5, s->format_type ? s->format_type : 1);
		sqlite3_step(st);
		sqlite3_reset(st);
	}
	pthread_mutex_unlock(&g_db_lock);
}

void store_clear_guild_stickers(const char *guild_id) {
	if (!guild_id || !guild_id[0]) return;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "DELETE FROM stickers WHERE guild_id=?", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, guild_id, -1, SQLITE_TRANSIENT);
		sqlite3_step(st);
		sqlite3_finalize(st);
	}
	pthread_mutex_unlock(&g_db_lock);
}

int store_get_stickers(const char *guild_id, struct ztd_sticker *out, int max) {
	int n = 0;
	if (!out || max <= 0) return 0;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return 0; }
	sqlite3_stmt *st = NULL;
	const char *sql = (guild_id && guild_id[0])
		? "SELECT id,guild_id,name,description,format_type FROM stickers WHERE guild_id=? OR guild_id='' ORDER BY (CASE WHEN guild_id=? THEN 0 ELSE 1 END), name LIMIT ?"
		: "SELECT id,guild_id,name,description,format_type FROM stickers ORDER BY name LIMIT ?";
	if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
		if (guild_id && guild_id[0]) {
			sqlite3_bind_text(st, 1, guild_id, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(st, 2, guild_id, -1, SQLITE_TRANSIENT);
			sqlite3_bind_int(st, 3, max);
		} else {
			sqlite3_bind_int(st, 1, max);
		}
		while (sqlite3_step(st) == SQLITE_ROW && n < max) {
			copy_col(st, 0, out[n].id, sizeof(out[n].id));
			copy_col(st, 1, out[n].guild_id, sizeof(out[n].guild_id));
			copy_col(st, 2, out[n].name, sizeof(out[n].name));
			copy_col(st, 3, out[n].description, sizeof(out[n].description));
			out[n].format_type = sqlite3_column_int(st, 4);
			n++;
		}
		sqlite3_finalize(st);
	}
	pthread_mutex_unlock(&g_db_lock);
	return n;
}

void store_recent_emoji_bump(const char *key, const char *display, const char *emoji_id, int animated) {
	if (!key || !key[0]) return;
	pthread_mutex_lock(&g_db_lock);
	sqlite3_stmt *st = prep_cached_locked(&g_st_recent_emoji,
		"INSERT OR REPLACE INTO recent_emojis(emoji_key,display,emoji_id,animated,last_used) VALUES(?,?,?,?,?)");
	if (st) {
		sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, display ? display : "", -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 3, emoji_id ? emoji_id : "", -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 4, animated);
		sqlite3_bind_int64(st, 5, platform_wall_ms());
		sqlite3_step(st);
		sqlite3_reset(st);
	}
	pthread_mutex_unlock(&g_db_lock);
}

int store_get_recent_emojis(struct ztd_recent_emoji *out, int max) {
	int n = 0;
	if (!out || max <= 0) return 0;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return 0; }
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "SELECT emoji_key,display,emoji_id,animated,last_used FROM recent_emojis ORDER BY last_used DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_int(st, 1, max);
		while (sqlite3_step(st) == SQLITE_ROW && n < max) {
			copy_col(st, 0, out[n].key, sizeof(out[n].key));
			copy_col(st, 1, out[n].display, sizeof(out[n].display));
			copy_col(st, 2, out[n].emoji_id, sizeof(out[n].emoji_id));
			out[n].animated = sqlite3_column_int(st, 3);
			out[n].last_used = sqlite3_column_int64(st, 4);
			n++;
		}
		sqlite3_finalize(st);
	}
	pthread_mutex_unlock(&g_db_lock);
	return n;
}

#define MAX_STORE_REACTS 32

static bool reaction_matches(const struct ztd_reaction *r, const char *name, const char *id) {
	if (id && id[0]) return strcmp(r->id, id) == 0;
	return !r->id[0] && strcmp(r->name, name ? name : "") == 0;
}

static int load_reactions_locked(const char *msg_id, struct ztd_reaction out[MAX_STORE_REACTS]) {
	char buf[4096] = "";
	sqlite3_stmt *st = prep_cached_locked(&g_st_get_reacts, "SELECT reactions_json FROM messages WHERE id=?");
	if (st) {
		sqlite3_bind_text(st, 1, msg_id, -1, SQLITE_TRANSIENT);
		if (sqlite3_step(st) == SQLITE_ROW) copy_col(st, 0, buf, sizeof(buf));
		sqlite3_reset(st);
	}
	if (!buf[0]) return 0;
	return msg_parse_reactions(buf, out, MAX_STORE_REACTS);
}

static void save_reactions_locked(const char *channel_id, const char *msg_id,
	const struct ztd_reaction *arr, int count, bool *out_notify) {
	char buf[4096];
	buf[0] = '\0';
	if (count > 0) {
		size_t pos = 0;
		buf[pos++] = '[';
		buf[pos] = '\0';
		int written = 0;
		for (int i = 0; i < count; i++) {
			const struct ztd_reaction *r = &arr[i];
			size_t save = pos;
			if (written > 0 && pos + 2 < sizeof(buf)) { buf[pos++] = ','; buf[pos] = '\0'; }
			pos = sjson_append_raw(buf, sizeof(buf), pos, "{\"emoji\":{\"name\":");
			pos = sjson_append_str(buf, sizeof(buf), pos, r->name);
			if (r->id[0]) {
				pos = sjson_append_raw(buf, sizeof(buf), pos, ",\"id\":");
				pos = sjson_append_str(buf, sizeof(buf), pos, r->id);
			}
			if (r->animated) pos = sjson_append_raw(buf, sizeof(buf), pos, ",\"animated\":true");
			char tail[128];
			snprintf(tail, sizeof(tail), "},\"count\":%d,\"me\":%s,\"me_burst\":%s,\"count_details\":{\"normal\":%d,\"burst\":%d}}",
				r->count, r->me ? "true" : "false", r->me_burst ? "true" : "false",
				r->count_normal, r->count_burst);
			pos = sjson_append_raw(buf, sizeof(buf), pos, tail);
			if (pos + 2 >= sizeof(buf)) { pos = save; buf[pos] = '\0'; break; }
			written++;
		}
		if (written > 0 && pos + 1 < sizeof(buf)) { buf[pos++] = ']'; buf[pos] = '\0'; }
		else buf[0] = '\0';
	}
	sqlite3_stmt *st = prep_cached_locked(&g_st_set_reacts, "UPDATE messages SET reactions_json=? WHERE id=?");
	if (st) {
		sqlite3_bind_text(st, 1, buf, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, msg_id, -1, SQLITE_TRANSIENT);
		sqlite3_step(st);
		sqlite3_reset(st);
		bump_chan_rev_locked(channel_id);
		mark_chat_dirty_locked(channel_id, out_notify);
	}
}

void store_reaction_add(const char *channel_id, const char *msg_id, const char *emoji_name, const char *emoji_id, int animated, bool burst, bool is_me) {
	if (!msg_id || !msg_id[0]) return;
	bool notify = false;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	struct ztd_reaction arr[MAX_STORE_REACTS];
	int len = load_reactions_locked(msg_id, arr);
	int found = -1;
	for (int i = 0; i < len; i++) {
		if (reaction_matches(&arr[i], emoji_name, emoji_id)) { found = i; break; }
	}
	if (found < 0) {
		if (len >= MAX_STORE_REACTS) { pthread_mutex_unlock(&g_db_lock); return; }
		found = len++;
		memset(&arr[found], 0, sizeof(arr[found]));
		snprintf(arr[found].name, sizeof(arr[found].name), "%s", emoji_name ? emoji_name : "");
		if (emoji_id && emoji_id[0]) snprintf(arr[found].id, sizeof(arr[found].id), "%s", emoji_id);
		arr[found].animated = animated ? 1 : 0;
	}
	arr[found].count++;
	if (burst) arr[found].count_burst++;
	else arr[found].count_normal++;
	if (is_me) {
		if (burst) arr[found].me_burst = 1;
		else arr[found].me = 1;
	}
	save_reactions_locked(channel_id, msg_id, arr, len, &notify);
	pthread_mutex_unlock(&g_db_lock);
	if (notify) async_snap_notify_chat_dirty(channel_id);
}

void store_reaction_remove(const char *channel_id, const char *msg_id, const char *emoji_name, const char *emoji_id, bool burst, bool is_me) {
	if (!msg_id || !msg_id[0]) return;
	bool notify = false;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	struct ztd_reaction arr[MAX_STORE_REACTS];
	struct ztd_reaction out[MAX_STORE_REACTS];
	int len = load_reactions_locked(msg_id, arr);
	int olen = 0;
	for (int i = 0; i < len; i++) {
		if (reaction_matches(&arr[i], emoji_name, emoji_id)) {
			arr[i].count--;
			if (arr[i].count <= 0) continue;
			if (burst) { if (arr[i].count_burst > 0) arr[i].count_burst--; }
			else { if (arr[i].count_normal > 0) arr[i].count_normal--; }
			if (is_me) {
				if (burst) arr[i].me_burst = 0;
				else arr[i].me = 0;
			}
		}
		out[olen++] = arr[i];
	}
	save_reactions_locked(channel_id, msg_id, out, olen, &notify);
	pthread_mutex_unlock(&g_db_lock);
	if (notify) async_snap_notify_chat_dirty(channel_id);
}

void store_reaction_remove_all(const char *channel_id, const char *msg_id) {
	if (!msg_id || !msg_id[0]) return;
	bool notify = false;
	pthread_mutex_lock(&g_db_lock);
	if (g_db) {
		sqlite3_stmt *st = prep_cached_locked(&g_st_set_reacts, "UPDATE messages SET reactions_json=? WHERE id=?");
		if (st) {
			sqlite3_bind_text(st, 1, "", -1, SQLITE_STATIC);
			sqlite3_bind_text(st, 2, msg_id, -1, SQLITE_TRANSIENT);
			sqlite3_step(st);
			sqlite3_reset(st);
			bump_chan_rev_locked(channel_id);
			mark_chat_dirty_locked(channel_id, &notify);
		}
	}
	pthread_mutex_unlock(&g_db_lock);
	if (notify) async_snap_notify_chat_dirty(channel_id);
}

void store_reaction_remove_emoji(const char *channel_id, const char *msg_id, const char *emoji_name, const char *emoji_id) {
	if (!msg_id || !msg_id[0]) return;
	bool notify = false;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	struct ztd_reaction arr[MAX_STORE_REACTS];
	struct ztd_reaction out[MAX_STORE_REACTS];
	int len = load_reactions_locked(msg_id, arr);
	int olen = 0;
	for (int i = 0; i < len; i++) {
		if (reaction_matches(&arr[i], emoji_name, emoji_id)) continue;
		out[olen++] = arr[i];
	}
	save_reactions_locked(channel_id, msg_id, out, olen, &notify);
	pthread_mutex_unlock(&g_db_lock);
	if (notify) async_snap_notify_chat_dirty(channel_id);
}

int64_t store_upload_limit_bytes(void) {
	struct ztd_config cfg = config_snapshot();
	if (cfg.premium_type == 2) return 500LL * 1024LL * 1024LL;
	if (cfg.premium_type == 1) return 50LL * 1024LL * 1024LL;
	return 20LL * 1024LL * 1024LL;
}
