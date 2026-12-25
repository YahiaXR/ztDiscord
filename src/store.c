#include "ztdiscord.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sqlite3.h>
#include <json-c/json.h>

static pthread_mutex_t g_db_lock = PTHREAD_MUTEX_INITIALIZER;
static sqlite3 *g_db = NULL;
static int g_wake_fd = -1;
static uint64_t g_rev = 1;
static struct ztd_typing g_typing[16];

static void copy_col(sqlite3_stmt *st, int col, char *out, size_t n) {
	const unsigned char *s = sqlite3_column_text(st, col);
	if (s) snprintf(out, n, "%s", (const char *)s);
	else out[0] = '\0';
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

uint64_t store_revision(void) {
	pthread_mutex_lock(&g_db_lock);
	uint64_t r = g_rev;
	pthread_mutex_unlock(&g_db_lock);
	return r;
}

void store_bump_revision(void) {
	pthread_mutex_lock(&g_db_lock);
	g_rev++;
	pthread_mutex_unlock(&g_db_lock);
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
		"CREATE TABLE IF NOT EXISTS mentions ("
		"  id TEXT PRIMARY KEY, channel_id TEXT, author_name TEXT, content TEXT, timestamp TEXT, read INT DEFAULT 0);"
		"CREATE TABLE IF NOT EXISTS guild_emojis ("
		"  id TEXT PRIMARY KEY, guild_id TEXT, name TEXT, animated INT DEFAULT 0);"
		"CREATE TABLE IF NOT EXISTS stickers ("
		"  id TEXT PRIMARY KEY, guild_id TEXT, name TEXT, description TEXT, format_type INT DEFAULT 1);"
		"CREATE TABLE IF NOT EXISTS recent_emojis ("
		"  emoji_key TEXT PRIMARY KEY, display TEXT, emoji_id TEXT, animated INT DEFAULT 0, last_used INT DEFAULT 0);";
	char *err = NULL;
	sqlite3_exec(g_db, schema, NULL, NULL, &err);
	if (err) sqlite3_free(err);
	const char *alters[4] = {
		"ALTER TABLE messages ADD COLUMN flags INT DEFAULT 0;",
		"ALTER TABLE messages ADD COLUMN attachments_json TEXT DEFAULT '';",
		"ALTER TABLE messages ADD COLUMN stickers_json TEXT DEFAULT '';",
		"ALTER TABLE messages ADD COLUMN reactions_json TEXT DEFAULT '';",
	};
	for (int i = 0; i < 4; i++) {
		char *ae = NULL;
		sqlite3_exec(g_db, alters[i], NULL, NULL, &ae);
		if (ae) sqlite3_free(ae);
	}
	pthread_mutex_unlock(&g_db_lock);
	return 0;
}

void store_close(void) {
	pthread_mutex_lock(&g_db_lock);
	if (g_db) {
		sqlite3_close(g_db);
		g_db = NULL;
	}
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
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "INSERT OR REPLACE INTO guilds(id,name,icon,position) VALUES(?,?,?,?)", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, g->id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, g->name, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 3, g->icon, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 4, g->position);
		sqlite3_step(st);
		sqlite3_finalize(st);
		g_rev++;
	}
	pthread_mutex_unlock(&g_db_lock);
}

void store_upsert_channel(const struct ztd_channel *c) {
	if (!c || !c->id[0]) return;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	sqlite3_stmt *st = NULL;
	const char *sql =
		"INSERT INTO channels(id,guild_id,type,name,topic,position,last_message_id,recipient_id,recipient_name,recipient_avatar,unread_count,updated_at) "
		"VALUES(?,?,?,?,?,?,?,?,?,?,?,?) "
		"ON CONFLICT(id) DO UPDATE SET guild_id=excluded.guild_id, type=excluded.type, name=excluded.name, "
		"topic=excluded.topic, position=excluded.position, "
		"last_message_id=CASE WHEN excluded.last_message_id!='' THEN excluded.last_message_id ELSE channels.last_message_id END, "
		"recipient_id=CASE WHEN excluded.recipient_id!='' THEN excluded.recipient_id ELSE channels.recipient_id END, "
		"recipient_name=CASE WHEN excluded.recipient_name!='' THEN excluded.recipient_name ELSE channels.recipient_name END, "
		"recipient_avatar=CASE WHEN excluded.recipient_avatar!='' THEN excluded.recipient_avatar ELSE channels.recipient_avatar END, "
		"updated_at=CASE WHEN excluded.updated_at>channels.updated_at THEN excluded.updated_at ELSE channels.updated_at END";
	if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, c->id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, c->guild_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 3, c->type);
		sqlite3_bind_text(st, 4, c->name, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 5, c->topic, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 6, c->position);
		sqlite3_bind_text(st, 7, c->last_message_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 8, c->recipient_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 9, c->recipient_name, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 10, c->recipient_avatar, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 11, c->unread_count);
		sqlite3_bind_int64(st, 12, c->updated_at ? c->updated_at : (int64_t)snowflake_to_u64(c->last_message_id));
		sqlite3_step(st);
		sqlite3_finalize(st);
		g_rev++;
	}
	pthread_mutex_unlock(&g_db_lock);
}

void store_upsert_user(const struct ztd_user *u) {
	if (!u || !u->id[0]) return;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	sqlite3_stmt *st = NULL;
	const char *sql =
		"INSERT INTO users(id,username,global_name,avatar,status,is_friend) VALUES(?,?,?,?,?,?) "
		"ON CONFLICT(id) DO UPDATE SET "
		"username=CASE WHEN excluded.username!='' THEN excluded.username ELSE users.username END, "
		"global_name=CASE WHEN excluded.global_name!='' THEN excluded.global_name ELSE users.global_name END, "
		"avatar=CASE WHEN excluded.avatar!='' THEN excluded.avatar ELSE users.avatar END, "
		"status=CASE WHEN excluded.status!='' THEN excluded.status ELSE users.status END, "
		"is_friend=MAX(users.is_friend, excluded.is_friend)";
	if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, u->id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, u->username, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 3, u->global_name, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 4, u->avatar, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 5, u->status, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 6, u->is_friend);
		sqlite3_step(st);
		sqlite3_finalize(st);
		g_rev++;
	}
	pthread_mutex_unlock(&g_db_lock);
}

void store_upsert_message(const struct ztd_message *m) {
	if (!m || !m->id[0] || !m->channel_id[0]) return;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	sqlite3_stmt *st = NULL;
	const char *sql =
		"INSERT OR REPLACE INTO messages(id,channel_id,author_id,author_name,author_avatar,content,timestamp,edited_at,reply_to_id,reply_author,reply_preview,snowflake,flags,attachments_json,stickers_json,reactions_json) "
		"VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)";
	if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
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
		sqlite3_finalize(st);
		g_rev++;
	}
	pthread_mutex_unlock(&g_db_lock);
}

void store_update_message_content(const char *channel_id, const char *msg_id, const char *content, const char *edited_at) {
	if (!msg_id || !msg_id[0]) return;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "UPDATE messages SET content=?, edited_at=? WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, content ? content : "", -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, edited_at ? edited_at : "", -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 3, msg_id, -1, SQLITE_TRANSIENT);
		sqlite3_step(st);
		sqlite3_finalize(st);
		g_rev++;
	}
	pthread_mutex_unlock(&g_db_lock);
	(void)channel_id;
}

void store_delete_message(const char *channel_id, const char *msg_id) {
	if (!msg_id || !msg_id[0]) return;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "DELETE FROM messages WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, msg_id, -1, SQLITE_TRANSIENT);
		sqlite3_step(st);
		sqlite3_finalize(st);
		g_rev++;
	}
	pthread_mutex_unlock(&g_db_lock);
	(void)channel_id;
}

void store_upsert_mention(const struct ztd_mention *mt) {
	if (!mt || !mt->id[0]) return;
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
		g_rev++;
	}
	pthread_mutex_unlock(&g_db_lock);
}

void store_channel_touch_message(const char *channel_id, const char *msg_id, int64_t ts, bool inc_unread) {
	if (!channel_id || !channel_id[0]) return;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	sqlite3_stmt *st = NULL;
	const char *sql = inc_unread
		? "UPDATE channels SET last_message_id=?, updated_at=?, unread_count=unread_count+1 WHERE id=?"
		: "UPDATE channels SET last_message_id=?, updated_at=? WHERE id=?";
	if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, msg_id ? msg_id : "", -1, SQLITE_TRANSIENT);
		sqlite3_bind_int64(st, 2, ts ? ts : (int64_t)snowflake_to_u64(msg_id));
		sqlite3_bind_text(st, 3, channel_id, -1, SQLITE_TRANSIENT);
		sqlite3_step(st);
		sqlite3_finalize(st);
		g_rev++;
	}
	pthread_mutex_unlock(&g_db_lock);
}

void store_channel_clear_unread(const char *channel_id) {
	if (!channel_id || !channel_id[0]) return;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "UPDATE channels SET unread_count=0 WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, channel_id, -1, SQLITE_TRANSIENT);
		sqlite3_step(st);
		sqlite3_finalize(st);
		g_rev++;
	}
	pthread_mutex_unlock(&g_db_lock);
}

void store_mentions_mark_read(void) {
	pthread_mutex_lock(&g_db_lock);
	if (g_db) {
		sqlite3_exec(g_db, "UPDATE mentions SET read=1", NULL, NULL, NULL);
		g_rev++;
	}
	pthread_mutex_unlock(&g_db_lock);
}

int store_mentions_unread_count(void) {
	int cnt = 0;
	pthread_mutex_lock(&g_db_lock);
	if (g_db) {
		sqlite3_stmt *st = NULL;
		if (sqlite3_prepare_v2(g_db, "SELECT COUNT(*) FROM mentions WHERE read=0", -1, &st, NULL) == SQLITE_OK) {
			if (sqlite3_step(st) == SQLITE_ROW) cnt = sqlite3_column_int(st, 0);
			sqlite3_finalize(st);
		}
	}
	pthread_mutex_unlock(&g_db_lock);
	return cnt;
}

int store_get_dms(struct ztd_channel *out, int max) {
	int n = 0;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return 0; }
	sqlite3_stmt *st = NULL;
	const char *sql =
		"SELECT id,guild_id,type,name,topic,position,last_message_id,recipient_id,recipient_name,recipient_avatar,unread_count,updated_at "
		"FROM channels WHERE type IN (1,3) ORDER BY updated_at DESC LIMIT ?";
	if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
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
		sqlite3_finalize(st);
	}
	pthread_mutex_unlock(&g_db_lock);
	return n;
}

int store_get_guilds(struct ztd_guild *out, int max) {
	int n = 0;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return 0; }
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "SELECT id,name,icon,position FROM guilds ORDER BY position ASC, name COLLATE NOCASE ASC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_int(st, 1, max);
		while (sqlite3_step(st) == SQLITE_ROW && n < max) {
			struct ztd_guild *g = &out[n++];
			memset(g, 0, sizeof(*g));
			copy_col(st, 0, g->id, sizeof(g->id));
			copy_col(st, 1, g->name, sizeof(g->name));
			copy_col(st, 2, g->icon, sizeof(g->icon));
			g->position = sqlite3_column_int(st, 3);
		}
		sqlite3_finalize(st);
	}
	pthread_mutex_unlock(&g_db_lock);
	return n;
}

int store_get_guild_channels(const char *guild_id, struct ztd_channel *out, int max) {
	int n = 0;
	if (!guild_id || !guild_id[0]) return 0;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return 0; }
	sqlite3_stmt *st = NULL;
	const char *sql =
		"SELECT id,guild_id,type,name,topic,position,last_message_id,recipient_id,recipient_name,recipient_avatar,unread_count,updated_at "
		"FROM channels WHERE guild_id=? AND type IN (0,5) ORDER BY position ASC, name COLLATE NOCASE ASC LIMIT ?";
	if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, guild_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 2, max);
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
		sqlite3_finalize(st);
	}
	pthread_mutex_unlock(&g_db_lock);
	return n;
}

int store_get_friends(struct ztd_user *out, int max) {
	int n = 0;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return 0; }
	sqlite3_stmt *st = NULL;
	const char *sql =
		"SELECT id,username,global_name,avatar,status,is_friend FROM users WHERE is_friend=1 "
		"ORDER BY CASE status WHEN 'online' THEN 0 WHEN 'idle' THEN 1 WHEN 'dnd' THEN 2 ELSE 3 END, "
		"COALESCE(NULLIF(global_name,''),username) COLLATE NOCASE ASC LIMIT ?";
	if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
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
		sqlite3_finalize(st);
	}
	pthread_mutex_unlock(&g_db_lock);
	return n;
}

int store_get_messages(const char *channel_id, struct ztd_message *out, int max) {
	int n = 0;
	if (!channel_id || !channel_id[0]) return 0;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return 0; }
	sqlite3_stmt *st = NULL;
	const char *sql =
		"SELECT id,channel_id,author_id,author_name,author_avatar,content,timestamp,edited_at,reply_to_id,reply_author,reply_preview,snowflake,flags,attachments_json,stickers_json,reactions_json FROM ("
		"  SELECT * FROM messages WHERE channel_id=? ORDER BY snowflake DESC LIMIT ?"
		") ORDER BY snowflake ASC";
	if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, channel_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 2, max);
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
		sqlite3_finalize(st);
	}
	pthread_mutex_unlock(&g_db_lock);
	return n;
}

int store_get_mentions(struct ztd_mention *out, int max) {
	int n = 0;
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
	if (!id || !id[0]) return false;
	bool ok = false;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return false; }
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "SELECT id,username,global_name,avatar,status,is_friend FROM users WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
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
		sqlite3_finalize(st);
	}
	pthread_mutex_unlock(&g_db_lock);
	return ok;
}

void store_set_typing(const char *channel_id, const char *user_id, const char *username) {
	if (!channel_id || !user_id) return;
	uint64_t exp = platform_now_ms() + 8000;
	pthread_mutex_lock(&g_db_lock);
	int slot = -1;
	for (int i = 0; i < 16; i++) {
		if (strcmp(g_typing[i].channel_id, channel_id) == 0 && strcmp(g_typing[i].user_id, user_id) == 0) {
			slot = i;
			break;
		}
		if (slot < 0 && (!g_typing[i].channel_id[0] || g_typing[i].expires_ms < platform_now_ms())) slot = i;
	}
	if (slot < 0) slot = 0;
	snprintf(g_typing[slot].channel_id, sizeof(g_typing[slot].channel_id), "%s", channel_id);
	snprintf(g_typing[slot].user_id, sizeof(g_typing[slot].user_id), "%s", user_id);
	snprintf(g_typing[slot].username, sizeof(g_typing[slot].username), "%s", username && username[0] ? username : "Someone");
	g_typing[slot].expires_ms = exp;
	pthread_mutex_unlock(&g_db_lock);
}

bool store_get_typing(const char *channel_id, char *out, size_t n) {
	if (!channel_id || !channel_id[0]) return false;
	uint64_t now = platform_now_ms();
	char names[2][96];
	int count = 0;
	pthread_mutex_lock(&g_db_lock);
	for (int i = 0; i < 16; i++) {
		if (g_typing[i].channel_id[0] && g_typing[i].expires_ms > now &&
		    strcmp(g_typing[i].channel_id, channel_id) == 0) {
			if (count < 2) snprintf(names[count], sizeof(names[count]), "%s", g_typing[i].username);
			count++;
		}
	}
	pthread_mutex_unlock(&g_db_lock);
	if (count == 0) return false;
	if (count == 1) snprintf(out, n, "%s is typing...", names[0]);
	else if (count == 2) snprintf(out, n, "%s and %s are typing...", names[0], names[1]);
	else snprintf(out, n, "%d people are typing...", count);
	return true;
}

void store_clear_all(void) {
	pthread_mutex_lock(&g_db_lock);
	if (g_db) {
		sqlite3_exec(g_db, "DELETE FROM guilds; DELETE FROM channels; DELETE FROM users; DELETE FROM messages; DELETE FROM mentions; DELETE FROM kv;", NULL, NULL, NULL);
		g_rev++;
	}
	pthread_mutex_unlock(&g_db_lock);
}

void format_bytes(int64_t bytes, char *out, size_t n) {
	if (bytes >= 1024LL * 1024LL) snprintf(out, n, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
	else if (bytes >= 1024LL) snprintf(out, n, "%.1f KB", (double)bytes / 1024.0);
	else snprintf(out, n, "%lld B", (long long)bytes);
}

static const char *sjstr(json_object *o, const char *k) {
	json_object *v = NULL;
	if (!o || !json_object_object_get_ex(o, k, &v) || json_object_is_type(v, json_type_null)) return "";
	const char *s = json_object_get_string(v);
	return s ? s : "";
}

int msg_parse_attachments(const char *json, struct ztd_attachment *out, int max) {
	if (!json || !json[0] || !out || max <= 0) return 0;
	json_object *arr = json_tokener_parse(json);
	if (!arr || !json_object_is_type(arr, json_type_array)) { if (arr) json_object_put(arr); return 0; }
	int len = (int)json_object_array_length(arr);
	int n = 0;
	for (int i = 0; i < len && n < max; i++) {
		json_object *o = json_object_array_get_idx(arr, i);
		struct ztd_attachment *a = &out[n++];
		memset(a, 0, sizeof(*a));
		snprintf(a->id, sizeof(a->id), "%s", sjstr(o, "id"));
		snprintf(a->filename, sizeof(a->filename), "%s", sjstr(o, "filename"));
		snprintf(a->content_type, sizeof(a->content_type), "%s", sjstr(o, "content_type"));
		snprintf(a->url, sizeof(a->url), "%s", sjstr(o, "url"));
		snprintf(a->proxy_url, sizeof(a->proxy_url), "%s", sjstr(o, "proxy_url"));
		json_object *v = NULL;
		if (json_object_object_get_ex(o, "size", &v)) a->size = json_object_get_int64(v);
		if (json_object_object_get_ex(o, "width", &v)) a->width = json_object_get_int(v);
		if (json_object_object_get_ex(o, "height", &v)) a->height = json_object_get_int(v);
		if (json_object_object_get_ex(o, "duration_secs", &v)) a->duration_secs = json_object_get_double(v);
		snprintf(a->waveform_b64, sizeof(a->waveform_b64), "%s", sjstr(o, "waveform"));
	}
	json_object_put(arr);
	return n;
}

int msg_parse_stickers(const char *json, struct ztd_sticker *out, int max) {
	if (!json || !json[0] || !out || max <= 0) return 0;
	json_object *arr = json_tokener_parse(json);
	if (!arr || !json_object_is_type(arr, json_type_array)) { if (arr) json_object_put(arr); return 0; }
	int len = (int)json_object_array_length(arr);
	int n = 0;
	for (int i = 0; i < len && n < max; i++) {
		json_object *o = json_object_array_get_idx(arr, i);
		struct ztd_sticker *s = &out[n++];
		memset(s, 0, sizeof(*s));
		snprintf(s->id, sizeof(s->id), "%s", sjstr(o, "id"));
		snprintf(s->name, sizeof(s->name), "%s", sjstr(o, "name"));
		json_object *v = NULL;
		if (json_object_object_get_ex(o, "format_type", &v)) s->format_type = json_object_get_int(v);
		else s->format_type = 1;
	}
	json_object_put(arr);
	return n;
}

int msg_parse_reactions(const char *json, struct ztd_reaction *out, int max) {
	if (!json || !json[0] || !out || max <= 0) return 0;
	json_object *arr = json_tokener_parse(json);
	if (!arr || !json_object_is_type(arr, json_type_array)) { if (arr) json_object_put(arr); return 0; }
	int len = (int)json_object_array_length(arr);
	int n = 0;
	for (int i = 0; i < len && n < max; i++) {
		json_object *o = json_object_array_get_idx(arr, i);
		struct ztd_reaction *r = &out[n++];
		memset(r, 0, sizeof(*r));
		json_object *em = NULL;
		if (json_object_object_get_ex(o, "emoji", &em)) {
			snprintf(r->id, sizeof(r->id), "%s", sjstr(em, "id"));
			snprintf(r->name, sizeof(r->name), "%s", sjstr(em, "name"));
			json_object *an = NULL;
			if (json_object_object_get_ex(em, "animated", &an)) r->animated = json_object_get_boolean(an) ? 1 : 0;
		}
		if (r->id[0]) snprintf(r->key, sizeof(r->key), "%s:%s", r->name, r->id);
		else snprintf(r->key, sizeof(r->key), "%s", r->name);
		json_object *v = NULL;
		if (json_object_object_get_ex(o, "count", &v)) r->count = json_object_get_int(v);
		if (json_object_object_get_ex(o, "me", &v)) r->me = json_object_get_boolean(v) ? 1 : 0;
		if (json_object_object_get_ex(o, "me_burst", &v)) r->me_burst = json_object_get_boolean(v) ? 1 : 0;
		json_object *cd = NULL;
		if (json_object_object_get_ex(o, "count_details", &cd)) {
			if (json_object_object_get_ex(cd, "normal", &v)) r->count_normal = json_object_get_int(v);
			if (json_object_object_get_ex(cd, "burst", &v)) r->count_burst = json_object_get_int(v);
		} else {
			r->count_normal = r->count;
		}
	}
	json_object_put(arr);
	return n;
}

void store_upsert_emoji(const struct ztd_emoji *e) {
	if (!e || !e->id[0]) return;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "INSERT OR REPLACE INTO guild_emojis(id,guild_id,name,animated) VALUES(?,?,?,?)", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, e->id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, e->guild_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 3, e->name, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 4, e->animated);
		sqlite3_step(st);
		sqlite3_finalize(st);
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
	if (!guild_id || !guild_id[0]) return 0;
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
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "INSERT OR REPLACE INTO stickers(id,guild_id,name,description,format_type) VALUES(?,?,?,?,?)", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, s->id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, s->guild_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 3, s->name, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 4, s->description, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 5, s->format_type ? s->format_type : 1);
		sqlite3_step(st);
		sqlite3_finalize(st);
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
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "INSERT OR REPLACE INTO recent_emojis(emoji_key,display,emoji_id,animated,last_used) VALUES(?,?,?,?,?)", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, display ? display : "", -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 3, emoji_id ? emoji_id : "", -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(st, 4, animated);
		sqlite3_bind_int64(st, 5, (int64_t)platform_now_ms());
		sqlite3_step(st);
		sqlite3_finalize(st);
	}
	pthread_mutex_unlock(&g_db_lock);
}

int store_get_recent_emojis(struct ztd_recent_emoji *out, int max) {
	int n = 0;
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

static bool reaction_matches(json_object *ro, const char *name, const char *id) {
	json_object *em = NULL;
	if (!json_object_object_get_ex(ro, "emoji", &em)) return false;
	const char *rn = sjstr(em, "name");
	const char *rid = sjstr(em, "id");
	if (id && id[0]) return strcmp(rid, id) == 0;
	return !rid[0] && strcmp(rn, name ? name : "") == 0;
}

static json_object *load_reactions_locked(const char *msg_id) {
	sqlite3_stmt *st = NULL;
	char buf[2048] = "";
	if (sqlite3_prepare_v2(g_db, "SELECT reactions_json FROM messages WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, msg_id, -1, SQLITE_TRANSIENT);
		if (sqlite3_step(st) == SQLITE_ROW) copy_col(st, 0, buf, sizeof(buf));
		sqlite3_finalize(st);
	}
	if (!buf[0]) return json_object_new_array();
	json_object *arr = json_tokener_parse(buf);
	if (!arr || !json_object_is_type(arr, json_type_array)) {
		if (arr) json_object_put(arr);
		return json_object_new_array();
	}
	return arr;
}

static void save_reactions_locked(const char *msg_id, json_object *arr) {
	const char *s = (arr && json_object_array_length(arr) > 0)
		? json_object_to_json_string_ext(arr, JSON_C_TO_STRING_PLAIN) : "";
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(g_db, "UPDATE messages SET reactions_json=? WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, s, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, msg_id, -1, SQLITE_TRANSIENT);
		sqlite3_step(st);
		sqlite3_finalize(st);
		g_rev++;
	}
}

void store_reaction_add(const char *channel_id, const char *msg_id, const char *emoji_name, const char *emoji_id, int animated, bool burst, bool is_me) {
	(void)channel_id;
	if (!msg_id || !msg_id[0]) return;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	json_object *arr = load_reactions_locked(msg_id);
	int len = (int)json_object_array_length(arr);
	json_object *found = NULL;
	for (int i = 0; i < len; i++) {
		json_object *o = json_object_array_get_idx(arr, i);
		if (reaction_matches(o, emoji_name, emoji_id)) { found = o; break; }
	}
	if (!found) {
		found = json_object_new_object();
		json_object *em = json_object_new_object();
		json_object_object_add(em, "name", json_object_new_string(emoji_name ? emoji_name : ""));
		if (emoji_id && emoji_id[0]) json_object_object_add(em, "id", json_object_new_string(emoji_id));
		if (animated) json_object_object_add(em, "animated", json_object_new_boolean(1));
		json_object_object_add(found, "emoji", em);
		json_object_object_add(found, "count", json_object_new_int(0));
		json_object_object_add(found, "me", json_object_new_boolean(0));
		json_object_object_add(found, "me_burst", json_object_new_boolean(0));
		json_object *cd = json_object_new_object();
		json_object_object_add(cd, "normal", json_object_new_int(0));
		json_object_object_add(cd, "burst", json_object_new_int(0));
		json_object_object_add(found, "count_details", cd);
		json_object_array_add(arr, found);
	}
	json_object *v = NULL;
	int cnt = json_object_object_get_ex(found, "count", &v) ? json_object_get_int(v) : 0;
	json_object_object_add(found, "count", json_object_new_int(cnt + 1));
	json_object *cd = NULL;
	if (!json_object_object_get_ex(found, "count_details", &cd)) {
		cd = json_object_new_object();
		json_object_object_add(found, "count_details", cd);
	}
	const char *dk = burst ? "burst" : "normal";
	int dc = json_object_object_get_ex(cd, dk, &v) ? json_object_get_int(v) : 0;
	json_object_object_add(cd, dk, json_object_new_int(dc + 1));
	if (is_me) json_object_object_add(found, burst ? "me_burst" : "me", json_object_new_boolean(1));
	save_reactions_locked(msg_id, arr);
	json_object_put(arr);
	pthread_mutex_unlock(&g_db_lock);
}

void store_reaction_remove(const char *channel_id, const char *msg_id, const char *emoji_name, const char *emoji_id, bool burst, bool is_me) {
	(void)channel_id;
	if (!msg_id || !msg_id[0]) return;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	json_object *arr = load_reactions_locked(msg_id);
	json_object *out = json_object_new_array();
	int len = (int)json_object_array_length(arr);
	for (int i = 0; i < len; i++) {
		json_object *o = json_object_array_get_idx(arr, i);
		if (reaction_matches(o, emoji_name, emoji_id)) {
			json_object *v = NULL;
			int cnt = json_object_object_get_ex(o, "count", &v) ? json_object_get_int(v) : 0;
			cnt--;
			if (cnt <= 0) continue;
			json_object_object_add(o, "count", json_object_new_int(cnt));
			json_object *cd = NULL;
			if (json_object_object_get_ex(o, "count_details", &cd)) {
				const char *dk = burst ? "burst" : "normal";
				int dc = json_object_object_get_ex(cd, dk, &v) ? json_object_get_int(v) : 0;
				if (dc > 0) dc--;
				json_object_object_add(cd, dk, json_object_new_int(dc));
			}
			if (is_me) json_object_object_add(o, burst ? "me_burst" : "me", json_object_new_boolean(0));
		}
		json_object_array_add(out, json_object_get(o));
	}
	save_reactions_locked(msg_id, out);
	json_object_put(out);
	json_object_put(arr);
	pthread_mutex_unlock(&g_db_lock);
}

void store_reaction_remove_all(const char *channel_id, const char *msg_id) {
	(void)channel_id;
	if (!msg_id || !msg_id[0]) return;
	pthread_mutex_lock(&g_db_lock);
	if (g_db) {
		sqlite3_stmt *st = NULL;
		if (sqlite3_prepare_v2(g_db, "UPDATE messages SET reactions_json='' WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
			sqlite3_bind_text(st, 1, msg_id, -1, SQLITE_TRANSIENT);
			sqlite3_step(st);
			sqlite3_finalize(st);
			g_rev++;
		}
	}
	pthread_mutex_unlock(&g_db_lock);
}

void store_reaction_remove_emoji(const char *channel_id, const char *msg_id, const char *emoji_name, const char *emoji_id) {
	(void)channel_id;
	if (!msg_id || !msg_id[0]) return;
	pthread_mutex_lock(&g_db_lock);
	if (!g_db) { pthread_mutex_unlock(&g_db_lock); return; }
	json_object *arr = load_reactions_locked(msg_id);
	json_object *out = json_object_new_array();
	int len = (int)json_object_array_length(arr);
	for (int i = 0; i < len; i++) {
		json_object *o = json_object_array_get_idx(arr, i);
		if (reaction_matches(o, emoji_name, emoji_id)) continue;
		json_object_array_add(out, json_object_get(o));
	}
	save_reactions_locked(msg_id, out);
	json_object_put(out);
	json_object_put(arr);
	pthread_mutex_unlock(&g_db_lock);
}

int64_t store_upload_limit_bytes(void) {
	struct ztd_config cfg = config_snapshot();
	if (cfg.premium_type == 2) return 500LL * 1024LL * 1024LL;
	if (cfg.premium_type == 1) return 50LL * 1024LL * 1024LL;
	return 20LL * 1024LL * 1024LL;
}
