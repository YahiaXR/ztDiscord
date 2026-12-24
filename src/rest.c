#include "ztdiscord.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <curl/curl.h>
#include <json-c/json.h>

#define MAX_RL_BUCKETS 48
#define API_BASE "https://discord.com/api/v10"

struct rl_route {
	char route[96];
	char bucket[96];
};

struct rl_bucket {
	char bucket[96];
	int remaining;
	uint64_t reset_ms;
};

struct mem_buf {
	char *data;
	size_t len;
};

struct rl_hdr_state {
	char bucket[96];
	int remaining;
	double reset_after;
	double retry_after;
	bool has_remaining;
	bool has_reset;
};

static pthread_mutex_t g_rl_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rl_route g_routes[MAX_RL_BUCKETS];
static int g_n_routes = 0;
static struct rl_bucket g_buckets[MAX_RL_BUCKETS];
static int g_n_buckets = 0;
static char g_super_props[1024];

void rest_init(void) {
	platform_build_super_properties(g_super_props, sizeof(g_super_props));
}

void rest_shutdown(void) {}

static size_t write_cb(void *ptr, size_t size, size_t nmemb, void *ud) {
	size_t add = size * nmemb;
	struct mem_buf *mb = ud;
	if (mb->len + add > 4 * 1024 * 1024) return 0;
	char *np = realloc(mb->data, mb->len + add + 1);
	if (!np) return 0;
	mb->data = np;
	memcpy(mb->data + mb->len, ptr, add);
	mb->len += add;
	mb->data[mb->len] = '\0';
	return add;
}

static size_t hdr_cb(char *buf, size_t size, size_t nitems, void *ud) {
	size_t total = size * nitems;
	struct rl_hdr_state *st = ud;
	if (total < 4 || total > 512) return total;
	char line[516];
	memcpy(line, buf, total);
	line[total] = '\0';
	line[strcspn(line, "\r\n")] = '\0';
	char *colon = strchr(line, ':');
	if (!colon) return total;
	*colon = '\0';
	char *val = colon + 1;
	while (*val == ' ' || *val == '\t') val++;
	if (strcasecmp(line, "x-ratelimit-bucket") == 0) {
		snprintf(st->bucket, sizeof(st->bucket), "%s", val);
	} else if (strcasecmp(line, "x-ratelimit-remaining") == 0) {
		st->remaining = atoi(val);
		st->has_remaining = true;
	} else if (strcasecmp(line, "x-ratelimit-reset-after") == 0) {
		st->reset_after = atof(val);
		st->has_reset = true;
	} else if (strcasecmp(line, "retry-after") == 0) {
		st->retry_after = atof(val);
	}
	return total;
}

static void rl_wait_route(const char *route) {
	uint64_t wait_ms = 0;
	uint64_t now = platform_now_ms();
	pthread_mutex_lock(&g_rl_lock);
	const char *bname = NULL;
	for (int i = 0; i < g_n_routes; i++) {
		if (strcmp(g_routes[i].route, route) == 0) {
			bname = g_routes[i].bucket;
			break;
		}
	}
	if (bname) {
		for (int i = 0; i < g_n_buckets; i++) {
			if (strcmp(g_buckets[i].bucket, bname) == 0) {
				if (g_buckets[i].remaining <= 0 && g_buckets[i].reset_ms > now) {
					wait_ms = g_buckets[i].reset_ms - now;
					if (wait_ms > 10000) wait_ms = 10000;
				}
				break;
			}
		}
	}
	pthread_mutex_unlock(&g_rl_lock);
	if (wait_ms > 0) usleep((useconds_t)(wait_ms * 1000u));
}

static void rl_update_route(const char *route, const struct rl_hdr_state *st) {
	if (!st->bucket[0]) return;
	uint64_t now = platform_now_ms();
	pthread_mutex_lock(&g_rl_lock);
	int ridx = -1;
	for (int i = 0; i < g_n_routes; i++) {
		if (strcmp(g_routes[i].route, route) == 0) { ridx = i; break; }
	}
	if (ridx < 0 && g_n_routes < MAX_RL_BUCKETS) ridx = g_n_routes++;
	if (ridx >= 0) {
		snprintf(g_routes[ridx].route, sizeof(g_routes[ridx].route), "%s", route);
		snprintf(g_routes[ridx].bucket, sizeof(g_routes[ridx].bucket), "%s", st->bucket);
	}
	int bidx = -1;
	for (int i = 0; i < g_n_buckets; i++) {
		if (strcmp(g_buckets[i].bucket, st->bucket) == 0) { bidx = i; break; }
	}
	if (bidx < 0 && g_n_buckets < MAX_RL_BUCKETS) bidx = g_n_buckets++;
	if (bidx >= 0) {
		snprintf(g_buckets[bidx].bucket, sizeof(g_buckets[bidx].bucket), "%s", st->bucket);
		if (st->has_remaining) g_buckets[bidx].remaining = st->remaining;
		if (st->has_reset) g_buckets[bidx].reset_ms = now + (uint64_t)(st->reset_after * 1000.0) + 50;
	}
	pthread_mutex_unlock(&g_rl_lock);
}

static char *api_request(const char *method, const char *path, const char *route_key, const char *body, bool use_auth, long *code_out) {
	struct ztd_config cfg = config_snapshot();
	if (use_auth && !cfg.token[0]) return NULL;
	char url[512];
	snprintf(url, sizeof(url), "%s%s", API_BASE, path);

	for (int attempt = 0; attempt < 3; attempt++) {
		rl_wait_route(route_key);
		CURL *c = curl_easy_init();
		if (!c) return NULL;
		struct mem_buf mb = { NULL, 0 };
		struct rl_hdr_state hdrs;
		memset(&hdrs, 0, sizeof(hdrs));
		struct curl_slist *list = NULL;
		list = curl_slist_append(list, "Accept: */*");
		list = curl_slist_append(list, "Accept-Language: en-US,en;q=0.9");
		list = curl_slist_append(list, "Origin: https://discord.com");
		list = curl_slist_append(list, "Referer: https://discord.com/channels/@me");
		if (g_super_props[0]) {
			char sp[1100];
			snprintf(sp, sizeof(sp), "X-Super-Properties: %s", g_super_props);
			list = curl_slist_append(list, sp);
		}
		if (use_auth && cfg.token[0]) {
			char auth[300];
			snprintf(auth, sizeof(auth), "Authorization: %s", cfg.token);
			list = curl_slist_append(list, auth);
		}
		if (body) list = curl_slist_append(list, "Content-Type: application/json");

		curl_easy_setopt(c, CURLOPT_URL, url);
		curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method);
		curl_easy_setopt(c, CURLOPT_HTTPHEADER, list);
		curl_easy_setopt(c, CURLOPT_USERAGENT, ZTD_WEB_UA);
		curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_cb);
		curl_easy_setopt(c, CURLOPT_WRITEDATA, &mb);
		curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, hdr_cb);
		curl_easy_setopt(c, CURLOPT_HEADERDATA, &hdrs);
		curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
		curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
		if (body) curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);

		CURLcode rc = curl_easy_perform(c);
		long code = 0;
		curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
		curl_slist_free_all(list);
		curl_easy_cleanup(c);
		rl_update_route(route_key, &hdrs);
		if (code_out) *code_out = code;

		if (rc == CURLE_OK && code == 429) {
			double wait_s = hdrs.retry_after > 0 ? hdrs.retry_after : 1.0;
			if (mb.data) {
				json_object *jr = json_tokener_parse(mb.data);
				if (jr) {
					json_object *ra = NULL;
					if (json_object_object_get_ex(jr, "retry_after", &ra)) {
						double v = json_object_get_double(ra);
						if (v > 0) wait_s = v;
					}
					json_object_put(jr);
				}
			}
			free(mb.data);
			if (wait_s > 10.0) wait_s = 10.0;
			usleep((useconds_t)((wait_s + 0.1) * 1000000.0));
			continue;
		}
		if (rc != CURLE_OK || code < 200 || code >= 300) {
			free(mb.data);
			return NULL;
		}
		return mb.data ? mb.data : strdup("");
	}
	return NULL;
}

static const char *jstr(json_object *o, const char *k) {
	json_object *v = NULL;
	if (!o || !json_object_object_get_ex(o, k, &v) || json_object_is_type(v, json_type_null)) return "";
	const char *s = json_object_get_string(v);
	return s ? s : "";
}

static int jint(json_object *o, const char *k, int def) {
	json_object *v = NULL;
	if (!o || !json_object_object_get_ex(o, k, &v) || json_object_is_type(v, json_type_null)) return def;
	return json_object_get_int(v);
}

bool rest_remote_auth_login(const char *ticket, char *enc_token_out, size_t out_n) {
	if (!ticket || !ticket[0]) return false;
	json_object *req = json_object_new_object();
	json_object_object_add(req, "ticket", json_object_new_string(ticket));
	const char *body = json_object_to_json_string(req);
	long code = 0;
	char *resp = api_request("POST", "/users/@me/remote-auth/login", "POST:/remote-auth/login", body, false, &code);
	json_object_put(req);
	if (!resp) return false;
	bool ok = false;
	json_object *jr = json_tokener_parse(resp);
	free(resp);
	if (jr) {
		const char *tok = jstr(jr, "encrypted_token");
		if (tok[0]) {
			snprintf(enc_token_out, out_n, "%s", tok);
			ok = true;
		}
		json_object_put(jr);
	}
	return ok;
}

bool rest_fetch_me(void) {
	long code = 0;
	char *resp = api_request("GET", "/users/@me", "GET:/users/@me", NULL, true, &code);
	if (!resp) return false;
	json_object *jr = json_tokener_parse(resp);
	free(resp);
	if (!jr) return false;
	struct ztd_config cfg = config_snapshot();
	snprintf(cfg.user_id, sizeof(cfg.user_id), "%s", jstr(jr, "id"));
	snprintf(cfg.username, sizeof(cfg.username), "%s", jstr(jr, "username"));
	snprintf(cfg.global_name, sizeof(cfg.global_name), "%s", jstr(jr, "global_name"));
	snprintf(cfg.avatar, sizeof(cfg.avatar), "%s", jstr(jr, "avatar"));
	config_set(&cfg);
	struct ztd_user u;
	memset(&u, 0, sizeof(u));
	snprintf(u.id, sizeof(u.id), "%s", cfg.user_id);
	snprintf(u.username, sizeof(u.username), "%s", cfg.username);
	snprintf(u.global_name, sizeof(u.global_name), "%s", cfg.global_name);
	snprintf(u.avatar, sizeof(u.avatar), "%s", cfg.avatar);
	snprintf(u.status, sizeof(u.status), "%s", cfg.status[0] ? cfg.status : "online");
	store_upsert_user(&u);
	json_object_put(jr);
	store_wake_ui();
	return true;
}

static void ingest_channel_obj(json_object *ch, const char *guild_id) {
	struct ztd_channel c;
	memset(&c, 0, sizeof(c));
	snprintf(c.id, sizeof(c.id), "%s", jstr(ch, "id"));
	if (!c.id[0]) return;
	const char *gid = jstr(ch, "guild_id");
	snprintf(c.guild_id, sizeof(c.guild_id), "%s", gid[0] ? gid : (guild_id ? guild_id : ""));
	c.type = jint(ch, "type", 0);
	snprintf(c.name, sizeof(c.name), "%s", jstr(ch, "name"));
	snprintf(c.topic, sizeof(c.topic), "%s", jstr(ch, "topic"));
	c.position = jint(ch, "position", 0);
	snprintf(c.last_message_id, sizeof(c.last_message_id), "%s", jstr(ch, "last_message_id"));
	c.updated_at = (int64_t)snowflake_to_u64(c.last_message_id);

	json_object *recips = NULL;
	if (json_object_object_get_ex(ch, "recipients", &recips) && json_object_is_type(recips, json_type_array)) {
		int len = (int)json_object_array_length(recips);
		if (len > 0) {
			json_object *r0 = json_object_array_get_idx(recips, 0);
			snprintf(c.recipient_id, sizeof(c.recipient_id), "%s", jstr(r0, "id"));
			display_name_pick(jstr(r0, "global_name"), jstr(r0, "username"), c.recipient_name, sizeof(c.recipient_name));
			snprintf(c.recipient_avatar, sizeof(c.recipient_avatar), "%s", jstr(r0, "avatar"));
			if (!c.name[0]) {
				if (len == 1) {
					snprintf(c.name, sizeof(c.name), "%s", c.recipient_name);
				} else {
					snprintf(c.name, sizeof(c.name), "%s +%d", c.recipient_name, len - 1);
				}
			}
			struct ztd_user u;
			memset(&u, 0, sizeof(u));
			snprintf(u.id, sizeof(u.id), "%s", c.recipient_id);
			snprintf(u.username, sizeof(u.username), "%s", jstr(r0, "username"));
			snprintf(u.global_name, sizeof(u.global_name), "%s", jstr(r0, "global_name"));
			snprintf(u.avatar, sizeof(u.avatar), "%s", c.recipient_avatar);
			store_upsert_user(&u);
		}
	}
	store_upsert_channel(&c);
}

bool rest_fetch_dms(void) {
	long code = 0;
	char *resp = api_request("GET", "/users/@me/channels", "GET:/users/@me/channels", NULL, true, &code);
	if (!resp) return false;
	json_object *arr = json_tokener_parse(resp);
	free(resp);
	if (!arr || !json_object_is_type(arr, json_type_array)) {
		if (arr) json_object_put(arr);
		return false;
	}
	int len = (int)json_object_array_length(arr);
	for (int i = 0; i < len; i++) ingest_channel_obj(json_object_array_get_idx(arr, i), "");
	json_object_put(arr);
	store_wake_ui();
	return true;
}

bool rest_fetch_guilds(void) {
	long code = 0;
	char *resp = api_request("GET", "/users/@me/guilds", "GET:/users/@me/guilds", NULL, true, &code);
	if (!resp) return false;
	json_object *arr = json_tokener_parse(resp);
	free(resp);
	if (!arr || !json_object_is_type(arr, json_type_array)) {
		if (arr) json_object_put(arr);
		return false;
	}
	int len = (int)json_object_array_length(arr);
	for (int i = 0; i < len; i++) {
		json_object *jo = json_object_array_get_idx(arr, i);
		struct ztd_guild g;
		memset(&g, 0, sizeof(g));
		snprintf(g.id, sizeof(g.id), "%s", jstr(jo, "id"));
		snprintf(g.name, sizeof(g.name), "%s", jstr(jo, "name"));
		snprintf(g.icon, sizeof(g.icon), "%s", jstr(jo, "icon"));
		g.position = i;
		store_upsert_guild(&g);
	}
	json_object_put(arr);
	store_wake_ui();
	return true;
}

bool rest_fetch_guild_channels(const char *guild_id) {
	if (!guild_id || !guild_id[0]) return false;
	char path[128], route[96];
	snprintf(path, sizeof(path), "/guilds/%s/channels", guild_id);
	snprintf(route, sizeof(route), "GET:/guilds/%s/channels", guild_id);
	long code = 0;
	char *resp = api_request("GET", path, route, NULL, true, &code);
	if (!resp) return false;
	json_object *arr = json_tokener_parse(resp);
	free(resp);
	if (!arr || !json_object_is_type(arr, json_type_array)) {
		if (arr) json_object_put(arr);
		return false;
	}
	int len = (int)json_object_array_length(arr);
	for (int i = 0; i < len; i++) ingest_channel_obj(json_object_array_get_idx(arr, i), guild_id);
	json_object_put(arr);
	store_wake_ui();
	return true;
}

bool rest_fetch_relationships(void) {
	long code = 0;
	char *resp = api_request("GET", "/users/@me/relationships", "GET:/users/@me/relationships", NULL, true, &code);
	if (!resp) return false;
	json_object *arr = json_tokener_parse(resp);
	free(resp);
	if (!arr || !json_object_is_type(arr, json_type_array)) {
		if (arr) json_object_put(arr);
		return false;
	}
	int len = (int)json_object_array_length(arr);
	for (int i = 0; i < len; i++) {
		json_object *rel = json_object_array_get_idx(arr, i);
		if (jint(rel, "type", 0) != 1) continue;
		json_object *ju = NULL;
		if (!json_object_object_get_ex(rel, "user", &ju)) continue;
		struct ztd_user u;
		memset(&u, 0, sizeof(u));
		snprintf(u.id, sizeof(u.id), "%s", jstr(ju, "id"));
		snprintf(u.username, sizeof(u.username), "%s", jstr(ju, "username"));
		snprintf(u.global_name, sizeof(u.global_name), "%s", jstr(ju, "global_name"));
		snprintf(u.avatar, sizeof(u.avatar), "%s", jstr(ju, "avatar"));
		u.is_friend = 1;
		store_upsert_user(&u);
	}
	json_object_put(arr);
	store_wake_ui();
	return true;
}

static void ingest_message_obj(json_object *jm) {
	struct ztd_message m;
	memset(&m, 0, sizeof(m));
	snprintf(m.id, sizeof(m.id), "%s", jstr(jm, "id"));
	snprintf(m.channel_id, sizeof(m.channel_id), "%s", jstr(jm, "channel_id"));
	if (!m.id[0] || !m.channel_id[0]) return;
	snprintf(m.content, sizeof(m.content), "%s", jstr(jm, "content"));
	snprintf(m.timestamp, sizeof(m.timestamp), "%s", jstr(jm, "timestamp"));
	snprintf(m.edited_at, sizeof(m.edited_at), "%s", jstr(jm, "edited_timestamp"));
	m.snowflake = snowflake_to_u64(m.id);

	json_object *au = NULL;
	if (json_object_object_get_ex(jm, "author", &au)) {
		snprintf(m.author_id, sizeof(m.author_id), "%s", jstr(au, "id"));
		display_name_pick(jstr(au, "global_name"), jstr(au, "username"), m.author_name, sizeof(m.author_name));
		snprintf(m.author_avatar, sizeof(m.author_avatar), "%s", jstr(au, "avatar"));
	}
	json_object *ref = NULL;
	if (json_object_object_get_ex(jm, "referenced_message", &ref) && !json_object_is_type(ref, json_type_null)) {
		snprintf(m.reply_to_id, sizeof(m.reply_to_id), "%s", jstr(ref, "id"));
		snprintf(m.reply_preview, sizeof(m.reply_preview), "%s", jstr(ref, "content"));
		json_object *ra = NULL;
		if (json_object_object_get_ex(ref, "author", &ra)) {
			display_name_pick(jstr(ra, "global_name"), jstr(ra, "username"), m.reply_author, sizeof(m.reply_author));
		}
	}
	store_upsert_message(&m);
}

bool rest_fetch_messages(const char *channel_id, const char *before_id, int limit) {
	if (!channel_id || !channel_id[0]) return false;
	if (limit <= 0 || limit > 100) limit = 50;
	char path[192], route[96];
	if (before_id && before_id[0]) {
		snprintf(path, sizeof(path), "/channels/%s/messages?limit=%d&before=%s", channel_id, limit, before_id);
	} else {
		snprintf(path, sizeof(path), "/channels/%s/messages?limit=%d", channel_id, limit);
	}
	snprintf(route, sizeof(route), "GET:/channels/%s/messages", channel_id);
	long code = 0;
	char *resp = api_request("GET", path, route, NULL, true, &code);
	if (!resp) return false;
	json_object *arr = json_tokener_parse(resp);
	free(resp);
	if (!arr || !json_object_is_type(arr, json_type_array)) {
		if (arr) json_object_put(arr);
		return false;
	}
	int len = (int)json_object_array_length(arr);
	for (int i = 0; i < len; i++) ingest_message_obj(json_object_array_get_idx(arr, i));
	json_object_put(arr);
	store_wake_ui();
	return true;
}

bool rest_send_message(const char *channel_id, const char *content, const char *reply_to_id) {
	if (!channel_id || !channel_id[0] || !content || !content[0]) return false;
	char path[128], route[96];
	snprintf(path, sizeof(path), "/channels/%s/messages", channel_id);
	snprintf(route, sizeof(route), "POST:/channels/%s/messages", channel_id);
	json_object *obj = json_object_new_object();
	json_object_object_add(obj, "content", json_object_new_string(content));
	if (reply_to_id && reply_to_id[0]) {
		json_object *ref = json_object_new_object();
		json_object_object_add(ref, "message_id", json_object_new_string(reply_to_id));
		json_object_object_add(obj, "message_reference", ref);
	}
	const char *body = json_object_to_json_string(obj);
	long code = 0;
	char *resp = api_request("POST", path, route, body, true, &code);
	json_object_put(obj);
	if (!resp) return false;
	json_object *jr = json_tokener_parse(resp);
	free(resp);
	if (jr) {
		ingest_message_obj(jr);
		store_channel_touch_message(channel_id, jstr(jr, "id"), 0, false);
		json_object_put(jr);
	}
	store_wake_ui();
	return true;
}

bool rest_edit_message(const char *channel_id, const char *msg_id, const char *content) {
	if (!channel_id || !msg_id || !content) return false;
	char path[160], route[96];
	snprintf(path, sizeof(path), "/channels/%s/messages/%s", channel_id, msg_id);
	snprintf(route, sizeof(route), "PATCH:/channels/%s/messages", channel_id);
	json_object *obj = json_object_new_object();
	json_object_object_add(obj, "content", json_object_new_string(content));
	const char *body = json_object_to_json_string(obj);
	long code = 0;
	char *resp = api_request("PATCH", path, route, body, true, &code);
	json_object_put(obj);
	if (!resp) return false;
	json_object *jr = json_tokener_parse(resp);
	free(resp);
	if (jr) {
		ingest_message_obj(jr);
		json_object_put(jr);
	}
	store_wake_ui();
	return true;
}

bool rest_delete_message(const char *channel_id, const char *msg_id) {
	if (!channel_id || !msg_id) return false;
	char path[160], route[96];
	snprintf(path, sizeof(path), "/channels/%s/messages/%s", channel_id, msg_id);
	snprintf(route, sizeof(route), "DELETE:/channels/%s/messages", channel_id);
	long code = 0;
	char *resp = api_request("DELETE", path, route, NULL, true, &code);
	if (!resp) return false;
	free(resp);
	store_delete_message(channel_id, msg_id);
	store_wake_ui();
	return true;
}

static void *bootstrap_thread(void *arg) {
	(void)arg;
	rest_fetch_me();
	rest_fetch_dms();
	rest_fetch_guilds();
	rest_fetch_relationships();
	return NULL;
}

void rest_bootstrap_async(void) {
	pthread_t th;
	if (pthread_create(&th, NULL, bootstrap_thread, NULL) == 0) pthread_detach(th);
}

struct async_job {
	int kind;
	char channel_id[32];
	char msg_id[32];
	char content[ZTD_MAX_COMPOSER];
};

static void *async_job_thread(void *arg) {
	struct async_job *j = arg;
	if (j->kind == 1) rest_fetch_guild_channels(j->channel_id);
	else if (j->kind == 2) rest_fetch_messages(j->channel_id, NULL, 50);
	else if (j->kind == 3) rest_send_message(j->channel_id, j->content, j->msg_id);
	else if (j->kind == 4) rest_edit_message(j->channel_id, j->msg_id, j->content);
	else if (j->kind == 5) rest_delete_message(j->channel_id, j->msg_id);
	free(j);
	return NULL;
}

static void spawn_job(int kind, const char *ch, const char *mid, const char *content) {
	struct async_job *j = calloc(1, sizeof(*j));
	if (!j) return;
	j->kind = kind;
	if (ch) snprintf(j->channel_id, sizeof(j->channel_id), "%s", ch);
	if (mid) snprintf(j->msg_id, sizeof(j->msg_id), "%s", mid);
	if (content) snprintf(j->content, sizeof(j->content), "%s", content);
	pthread_t th;
	if (pthread_create(&th, NULL, async_job_thread, j) == 0) pthread_detach(th);
	else free(j);
}

void rest_fetch_guild_channels_async(const char *guild_id) { spawn_job(1, guild_id, NULL, NULL); }
void rest_fetch_messages_async(const char *channel_id) { spawn_job(2, channel_id, NULL, NULL); }
void rest_send_async(const char *channel_id, const char *content, const char *reply_to_id) { spawn_job(3, channel_id, reply_to_id, content); }
void rest_edit_async(const char *channel_id, const char *msg_id, const char *content) { spawn_job(4, channel_id, msg_id, content); }
void rest_delete_async(const char *channel_id, const char *msg_id) { spawn_job(5, channel_id, msg_id, NULL); }
