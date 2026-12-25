#include "ztdiscord.h"

#include <ctype.h>
#include <malloc.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <curl/curl.h>

#define MAX_RL_BUCKETS 48
#define MAX_CH_STATES 64
#define REST_WORKERS 2
#define REST_QUEUE_CAP 64
#define API_BASE "https://discord.com/api/v10"

struct rl_route {
	char route[96];
	char bucket[96];
	uint64_t last_used;
};

struct rl_bucket {
	char bucket[96];
	int remaining;
	uint64_t reset_ms;
	uint64_t last_used;
};

struct mem_buf {
	char *data;
	size_t len;
	size_t cap;
};

struct ch_state_entry {
	char id[32];
	int state;
	char msg[160];
	uint64_t last_used;
};

struct rl_hdr_state {
	char bucket[96];
	int remaining;
	double reset_after;
	double retry_after;
	bool has_remaining;
	bool has_reset;
};

enum rest_job_kind {
	RJ_NONE = 0,
	RJ_BOOTSTRAP,
	RJ_MY_PROFILE,
	RJ_GUILD_CHANNELS,
	RJ_FORUM_THREADS,
	RJ_MESSAGES,
	RJ_SEND,
	RJ_EDIT,
	RJ_DELETE,
	RJ_STICKER,
	RJ_REACTION,
};

struct rest_job {
	int kind;
	char ch[32];
	char mid[32];
	char val[ZTD_MAX_COMPOSER];
	char eid[32];
	int animated;
	bool burst;
	bool add;
};

static pthread_mutex_t g_cs_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ch_state_entry g_ch_states[MAX_CH_STATES];
static int g_n_ch_states = 0;

static pthread_mutex_t g_rl_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rl_route g_routes[MAX_RL_BUCKETS];
static int g_n_routes = 0;
static struct rl_bucket g_buckets[MAX_RL_BUCKETS];
static int g_n_buckets = 0;
static _Atomic uint64_t g_lru_clock = 1;
static char g_super_props[1024];

static pthread_mutex_t g_share_locks[CURL_LOCK_DATA_LAST];
static CURLSH *g_curl_share = NULL;
static pthread_key_t g_tls_curl_key;
static pthread_once_t g_tls_once = PTHREAD_ONCE_INIT;

static pthread_mutex_t g_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pool_cond = PTHREAD_COND_INITIALIZER;
static struct rest_job g_queue[REST_QUEUE_CAP];
static int g_q_head = 0;
static int g_q_tail = 0;
static int g_q_count = 0;
static struct rest_job g_active[REST_WORKERS];
static pthread_t g_workers[REST_WORKERS];
static bool g_pool_started = false;
static bool g_pool_stop = false;

static size_t rjson_append_raw(char *dst, size_t cap, size_t pos, const char *lit) {
	size_t n = strlen(lit);
	if (pos >= cap || n >= cap - pos) return pos;
	memcpy(dst + pos, lit, n);
	pos += n;
	dst[pos] = '\0';
	return pos;
}

static size_t rjson_append_str(char *dst, size_t cap, size_t pos, const char *s) {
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

static void share_lock_cb(CURL *handle, curl_lock_data data, curl_lock_access access, void *userptr) {
	(void)handle; (void)access; (void)userptr;
	if ((int)data >= 0 && (int)data < CURL_LOCK_DATA_LAST) pthread_mutex_lock(&g_share_locks[data]);
}

static void share_unlock_cb(CURL *handle, curl_lock_data data, void *userptr) {
	(void)handle; (void)userptr;
	if ((int)data >= 0 && (int)data < CURL_LOCK_DATA_LAST) pthread_mutex_unlock(&g_share_locks[data]);
}

static void tls_curl_dtor(void *ptr) {
	if (ptr) curl_easy_cleanup((CURL *)ptr);
}

static void tls_key_init(void) {
	pthread_key_create(&g_tls_curl_key, tls_curl_dtor);
}

static CURL *get_thread_curl(void) {
	pthread_once(&g_tls_once, tls_key_init);
	CURL *c = pthread_getspecific(g_tls_curl_key);
	if (!c) {
		c = curl_easy_init();
		if (c) pthread_setspecific(g_tls_curl_key, c);
	}
	return c;
}

static void set_ch_state(const char *channel_id, int state, const char *msg) {
	if (!channel_id || !channel_id[0]) return;
	pthread_mutex_lock(&g_cs_lock);
	uint64_t tick = atomic_fetch_add_explicit(&g_lru_clock, 1, memory_order_relaxed) + 1;
	int slot = -1;
	uint64_t oldest = UINT64_MAX;
	int oldest_slot = 0;
	for (int i = 0; i < g_n_ch_states; i++) {
		if (strcmp(g_ch_states[i].id, channel_id) == 0) { slot = i; break; }
		if (g_ch_states[i].last_used < oldest) { oldest = g_ch_states[i].last_used; oldest_slot = i; }
	}
	if (slot < 0) slot = (g_n_ch_states < MAX_CH_STATES) ? g_n_ch_states++ : oldest_slot;
	snprintf(g_ch_states[slot].id, sizeof(g_ch_states[slot].id), "%.31s", channel_id);
	g_ch_states[slot].state = state;
	g_ch_states[slot].last_used = tick;
	snprintf(g_ch_states[slot].msg, sizeof(g_ch_states[slot].msg), "%s", msg ? msg : "");
	pthread_mutex_unlock(&g_cs_lock);
}

int rest_get_channel_state(const char *channel_id, char *msg_out, size_t msg_n) {
	if (!channel_id || !channel_id[0]) return CH_STATE_UNKNOWN;
	int st = CH_STATE_UNKNOWN;
	pthread_mutex_lock(&g_cs_lock);
	for (int i = 0; i < g_n_ch_states; i++) {
		if (strcmp(g_ch_states[i].id, channel_id) == 0) {
			st = g_ch_states[i].state;
			g_ch_states[i].last_used = atomic_fetch_add_explicit(&g_lru_clock, 1, memory_order_relaxed) + 1;
			if (msg_out && msg_n > 0) snprintf(msg_out, msg_n, "%s", g_ch_states[i].msg);
			break;
		}
	}
	pthread_mutex_unlock(&g_cs_lock);
	return st;
}

static size_t write_cb(void *ptr, size_t size, size_t nmemb, void *ud) {
	size_t add = size * nmemb;
	struct mem_buf *mb = ud;
	if (mb->len + add > 16u * 1024u * 1024u) return 0;
	if (mb->len + add + 1 > mb->cap) {
		size_t ncap = mb->cap ? mb->cap * 2 : 16384;
		while (ncap < mb->len + add + 1) ncap *= 2;
		if (ncap > 16u * 1024u * 1024u + 1) ncap = 16u * 1024u * 1024u + 1;
		char *np = realloc(mb->data, ncap);
		if (!np) return 0;
		mb->data = np;
		mb->cap = ncap;
	}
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
		snprintf(st->bucket, sizeof(st->bucket), "%.95s", val);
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
	uint64_t tick = atomic_fetch_add_explicit(&g_lru_clock, 1, memory_order_relaxed) + 1;
	const char *bname = NULL;
	for (int i = 0; i < g_n_routes; i++) {
		if (strcmp(g_routes[i].route, route) == 0) {
			g_routes[i].last_used = tick;
			bname = g_routes[i].bucket;
			break;
		}
	}
	if (bname) {
		for (int i = 0; i < g_n_buckets; i++) {
			if (strcmp(g_buckets[i].bucket, bname) == 0) {
				g_buckets[i].last_used = tick;
				if (g_buckets[i].remaining <= 0 && g_buckets[i].reset_ms > now) {
					wait_ms = g_buckets[i].reset_ms - now;
					if (wait_ms > 10000) wait_ms = 10000;
				} else if (g_buckets[i].remaining > 0) {
					g_buckets[i].remaining--;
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
	uint64_t tick = atomic_fetch_add_explicit(&g_lru_clock, 1, memory_order_relaxed) + 1;
	int ridx = -1;
	uint64_t r_oldest = UINT64_MAX;
	int r_evict = 0;
	for (int i = 0; i < g_n_routes; i++) {
		if (strcmp(g_routes[i].route, route) == 0) { ridx = i; break; }
		if (g_routes[i].last_used < r_oldest) { r_oldest = g_routes[i].last_used; r_evict = i; }
	}
	if (ridx < 0) ridx = (g_n_routes < MAX_RL_BUCKETS) ? g_n_routes++ : r_evict;
	snprintf(g_routes[ridx].route, sizeof(g_routes[ridx].route), "%.95s", route);
	snprintf(g_routes[ridx].bucket, sizeof(g_routes[ridx].bucket), "%.95s", st->bucket);
	g_routes[ridx].last_used = tick;

	int bidx = -1;
	uint64_t b_oldest = UINT64_MAX;
	int b_evict = 0;
	for (int i = 0; i < g_n_buckets; i++) {
		if (strcmp(g_buckets[i].bucket, st->bucket) == 0) { bidx = i; break; }
		if (g_buckets[i].last_used < b_oldest) { b_oldest = g_buckets[i].last_used; b_evict = i; }
	}
	if (bidx < 0) bidx = (g_n_buckets < MAX_RL_BUCKETS) ? g_n_buckets++ : b_evict;
	snprintf(g_buckets[bidx].bucket, sizeof(g_buckets[bidx].bucket), "%.95s", st->bucket);
	if (st->has_remaining) g_buckets[bidx].remaining = st->remaining;
	if (st->has_reset) g_buckets[bidx].reset_ms = now + (uint64_t)(st->reset_after * 1000.0) + 50;
	g_buckets[bidx].last_used = tick;
	pthread_mutex_unlock(&g_rl_lock);
}

static char *api_request_err(const char *method, const char *path, const char *route_key, const char *body,
	bool use_auth, long *code_out, size_t *len_out, char *err_out, size_t err_n) {
	struct ztd_config cfg = config_snapshot();
	if (use_auth && !cfg.token[0]) return NULL;
	char url[512];
	snprintf(url, sizeof(url), "%s%s", API_BASE, path);
	if (err_out && err_n > 0) err_out[0] = '\0';
	if (len_out) *len_out = 0;

	for (int attempt = 0; attempt < 4; attempt++) {
		rl_wait_route(route_key);
		CURL *c = get_thread_curl();
		if (!c) return NULL;
		curl_easy_reset(c);
		struct mem_buf mb = { NULL, 0, 0 };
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

		if (g_curl_share) curl_easy_setopt(c, CURLOPT_SHARE, g_curl_share);
		curl_easy_setopt(c, CURLOPT_URL, url);
		curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method);
		curl_easy_setopt(c, CURLOPT_HTTPHEADER, list);
		curl_easy_setopt(c, CURLOPT_USERAGENT, ZTD_WEB_UA);
		curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
		curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_cb);
		curl_easy_setopt(c, CURLOPT_WRITEDATA, &mb);
		curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, hdr_cb);
		curl_easy_setopt(c, CURLOPT_HEADERDATA, &hdrs);
		curl_easy_setopt(c, CURLOPT_TIMEOUT, 25L);
		curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
		if (body) curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);

		CURLcode rc = curl_easy_perform(c);
		long code = 0;
		curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
		curl_slist_free_all(list);
		rl_update_route(route_key, &hdrs);
		if (code_out) *code_out = code;

		if (rc == CURLE_OK && code == 429) {
			double wait_s = hdrs.retry_after > 0 ? hdrs.retry_after : 1.0;
			if (mb.data && mb.len > 0) {
				const char *p = mb.data, *end = mb.data + mb.len, *k = NULL;
				size_t kl = 0;
				struct jscan_val v;
				while (jscan_obj_next(&p, end, &k, &kl, &v)) {
					if (jscan_key_eq(k, kl, "retry_after")) {
						double dv = jscan_f64(&v, 0.0);
						if (dv > 0.0) wait_s = dv;
					}
				}
			}
			fprintf(stderr, "[ztdiscord:rest] 429 %s %s retry_after=%.2fs\n", method, path, wait_s);
			free(mb.data);
			if (wait_s > 10.0) wait_s = 10.0;
			usleep((useconds_t)((wait_s + 0.15) * 1000000.0));
			continue;
		}
		if (rc != CURLE_OK || code < 200 || code >= 300) {
			const char *b = (mb.data && mb.data[0]) ? mb.data : curl_easy_strerror(rc);
			fprintf(stderr, "[ztdiscord:rest] %s %s -> HTTP %ld (rc=%d) body=%.300s\n", method, path, code, (int)rc, b ? b : "");
			if (err_out && err_n > 0) snprintf(err_out, err_n, "HTTP %ld: %.120s", code, b ? b : "error");
			free(mb.data);
			return NULL;
		}
		if (len_out) *len_out = mb.len;
		return mb.data ? mb.data : strdup("");
	}
	if (err_out && err_n > 0) snprintf(err_out, err_n, "Rate limited (429)");
	return NULL;
}

static char *api_request(const char *method, const char *path, const char *route_key, const char *body,
	bool use_auth, long *code_out, size_t *len_out) {
	return api_request_err(method, path, route_key, body, use_auth, code_out, len_out, NULL, 0);
}

static bool job_dup_matches(const struct rest_job *a, const struct rest_job *b) {
	if (a->kind != b->kind) return false;
	if (a->kind == RJ_MESSAGES || a->kind == RJ_GUILD_CHANNELS) return strcmp(a->ch, b->ch) == 0;
	if (a->kind == RJ_FORUM_THREADS) return strcmp(a->ch, b->ch) == 0 && strcmp(a->mid, b->mid) == 0;
	if (a->kind == RJ_BOOTSTRAP || a->kind == RJ_MY_PROFILE) return true;
	return false;
}

static void execute_job(const struct rest_job *j) {
	switch (j->kind) {
	case RJ_BOOTSTRAP:
		rest_fetch_me();
		rest_fetch_my_profile();
		rest_fetch_dms();
		rest_fetch_guilds();
		rest_fetch_relationships();
		rest_fetch_sticker_packs();
		break;
	case RJ_MY_PROFILE:
		rest_fetch_my_profile();
		break;
	case RJ_GUILD_CHANNELS:
		rest_fetch_guild_channels(j->ch);
		break;
	case RJ_FORUM_THREADS:
		rest_fetch_forum_threads(j->ch, j->mid);
		break;
	case RJ_MESSAGES:
		rest_fetch_messages(j->ch, NULL, 50);
		break;
	case RJ_SEND:
		rest_send_message(j->ch, j->val, j->mid);
		break;
	case RJ_EDIT:
		rest_edit_message(j->ch, j->mid, j->val);
		break;
	case RJ_DELETE:
		rest_delete_message(j->ch, j->mid);
		break;
	case RJ_STICKER: {
		const char *sids[1] = { j->val };
		rest_send_message_ex(j->ch, "", j->mid, 0, NULL, 0, sids, 1);
		break;
	}
	case RJ_REACTION: {
		struct ztd_reaction r;
		memset(&r, 0, sizeof(r));
		snprintf(r.name, sizeof(r.name), "%.63s", j->val);
		snprintf(r.id, sizeof(r.id), "%.31s", j->eid);
		r.animated = j->animated;
		rest_reaction_toggle(j->ch, j->mid, &r, j->burst, j->add);
		break;
	}
	default:
		break;
	}
}

static void *rest_worker(void *arg) {
	int idx = (int)(uintptr_t)arg;
	for (;;) {
		struct rest_job j;
		pthread_mutex_lock(&g_pool_lock);
		while (g_q_count == 0 && !g_pool_stop) pthread_cond_wait(&g_pool_cond, &g_pool_lock);
		if (g_pool_stop && g_q_count == 0) {
			g_active[idx].kind = RJ_NONE;
			pthread_mutex_unlock(&g_pool_lock);
			break;
		}
		j = g_queue[g_q_head];
		g_q_head = (g_q_head + 1) % REST_QUEUE_CAP;
		g_q_count--;
		g_active[idx] = j;
		pthread_mutex_unlock(&g_pool_lock);

		execute_job(&j);

		pthread_mutex_lock(&g_pool_lock);
		g_active[idx].kind = RJ_NONE;
		pthread_mutex_unlock(&g_pool_lock);
	}
	return NULL;
}

static void enqueue_job(const struct rest_job *j) {
	pthread_mutex_lock(&g_pool_lock);
	if (g_pool_stop || !g_pool_started) {
		pthread_mutex_unlock(&g_pool_lock);
		return;
	}
	if (j->kind == RJ_MESSAGES || j->kind == RJ_GUILD_CHANNELS ||
	    j->kind == RJ_FORUM_THREADS || j->kind == RJ_BOOTSTRAP || j->kind == RJ_MY_PROFILE) {
		for (int i = 0; i < REST_WORKERS; i++) {
			if (job_dup_matches(&g_active[i], j)) { pthread_mutex_unlock(&g_pool_lock); return; }
		}
		for (int i = 0; i < g_q_count; i++) {
			int qidx = (g_q_head + i) % REST_QUEUE_CAP;
			if (job_dup_matches(&g_queue[qidx], j)) { pthread_mutex_unlock(&g_pool_lock); return; }
		}
	}
	if (g_q_count >= REST_QUEUE_CAP) { pthread_mutex_unlock(&g_pool_lock); return; }
	g_queue[g_q_tail] = *j;
	g_q_tail = (g_q_tail + 1) % REST_QUEUE_CAP;
	g_q_count++;
	pthread_cond_signal(&g_pool_cond);
	pthread_mutex_unlock(&g_pool_lock);
}

void rest_init(void) {
	platform_build_super_properties(g_super_props, sizeof(g_super_props));
	pthread_mutex_lock(&g_pool_lock);
	if (g_pool_started) { pthread_mutex_unlock(&g_pool_lock); return; }
	for (int i = 0; i < CURL_LOCK_DATA_LAST; i++) pthread_mutex_init(&g_share_locks[i], NULL);
	g_curl_share = curl_share_init();
	if (g_curl_share) {
		curl_share_setopt(g_curl_share, CURLSHOPT_LOCKFUNC, share_lock_cb);
		curl_share_setopt(g_curl_share, CURLSHOPT_UNLOCKFUNC, share_unlock_cb);
		curl_share_setopt(g_curl_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
		curl_share_setopt(g_curl_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
	}
	g_pool_stop = false;
	g_q_head = g_q_tail = g_q_count = 0;
	memset(g_active, 0, sizeof(g_active));
	g_pool_started = true;
	for (int i = 0; i < REST_WORKERS; i++) {
		pthread_create(&g_workers[i], NULL, rest_worker, (void *)(uintptr_t)i);
	}
	pthread_mutex_unlock(&g_pool_lock);
}

void rest_shutdown(void) {
	pthread_mutex_lock(&g_pool_lock);
	if (!g_pool_started) { pthread_mutex_unlock(&g_pool_lock); return; }
	g_pool_stop = true;
	g_q_head = g_q_tail = g_q_count = 0;
	pthread_cond_broadcast(&g_pool_cond);
	pthread_mutex_unlock(&g_pool_lock);

	for (int i = 0; i < REST_WORKERS; i++) pthread_join(g_workers[i], NULL);

	pthread_mutex_lock(&g_pool_lock);
	g_pool_started = false;
	if (g_curl_share) {
		curl_share_cleanup(g_curl_share);
		g_curl_share = NULL;
	}
	for (int i = 0; i < CURL_LOCK_DATA_LAST; i++) pthread_mutex_destroy(&g_share_locks[i]);
	pthread_mutex_unlock(&g_pool_lock);

	pthread_once(&g_tls_once, tls_key_init);
	CURL *c = pthread_getspecific(g_tls_curl_key);
	if (c) {
		curl_easy_cleanup(c);
		pthread_setspecific(g_tls_curl_key, NULL);
	}
}

static void parse_user_slice(const struct jscan_val *u, char *id, size_t id_n,
	char *uname, size_t un_n, char *gname, size_t gn_n, char *av, size_t av_n) {
	if (!u || u->type != 'o') return;
	const char *p = u->ptr, *end = u->ptr + u->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (id && jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, id, id_n);
		else if (uname && jscan_key_eq(k, kl, "username")) jscan_str_unescape(&v, uname, un_n);
		else if (gname && jscan_key_eq(k, kl, "global_name")) jscan_str_unescape(&v, gname, gn_n);
		else if (av && jscan_key_eq(k, kl, "avatar")) jscan_str_unescape(&v, av, av_n);
	}
}

static void parse_clan_tag_slice(const struct jscan_val *pg, char *tag, size_t tag_n, bool allow_empty) {
	if (!pg || pg->type != 'o') return;
	const char *p = pg->ptr, *end = pg->ptr + pg->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "tag")) {
			char tmp[32];
			jscan_str_unescape(&v, tmp, sizeof(tmp));
			if (allow_empty || tmp[0]) snprintf(tag, tag_n, "%s", tmp);
		}
	}
}

bool rest_remote_auth_login(const char *ticket, char *enc_token_out, size_t out_n) {
	if (!ticket || !ticket[0]) return false;
	char body[1024];
	size_t pos = 0;
	pos = rjson_append_raw(body, sizeof(body), pos, "{\"ticket\":");
	pos = rjson_append_str(body, sizeof(body), pos, ticket);
	pos = rjson_append_raw(body, sizeof(body), pos, "}");
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("POST", "/users/@me/remote-auth/login", "POST:/remote-auth/login", body, false, &code, &rlen);
	if (!resp) return false;
	bool ok = false;
	const char *p = resp, *end = resp + rlen, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "encrypted_token")) {
			jscan_str_unescape(&v, enc_token_out, out_n);
			if (enc_token_out[0]) ok = true;
		}
	}
	free(resp);
	return ok;
}

bool rest_fetch_me(void) {
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", "/users/@me", "GET:/users/@me", NULL, true, &code, &rlen);
	if (!resp) return false;
	struct ztd_config cfg = config_snapshot();
	const char *p = resp, *end = resp + rlen, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	bool saw_obj = false;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		saw_obj = true;
		if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, cfg.user_id, sizeof(cfg.user_id));
		else if (jscan_key_eq(k, kl, "username")) jscan_str_unescape(&v, cfg.username, sizeof(cfg.username));
		else if (jscan_key_eq(k, kl, "global_name")) jscan_str_unescape(&v, cfg.global_name, sizeof(cfg.global_name));
		else if (jscan_key_eq(k, kl, "avatar")) jscan_str_unescape(&v, cfg.avatar, sizeof(cfg.avatar));
		else if (jscan_key_eq(k, kl, "premium_type")) cfg.premium_type = (int)jscan_i64(&v, cfg.premium_type);
		else if (jscan_key_eq(k, kl, "bio")) {
			char bio[512];
			jscan_str_unescape(&v, bio, sizeof(bio));
			if (bio[0]) snprintf(cfg.bio, sizeof(cfg.bio), "%s", bio);
		} else if ((jscan_key_eq(k, kl, "primary_guild") || jscan_key_eq(k, kl, "clan")) && v.type == 'o') {
			parse_clan_tag_slice(&v, cfg.clan_tag, sizeof(cfg.clan_tag), false);
		}
	}
	free(resp);
	if (!saw_obj) return false;
	config_set(&cfg);
	async_config_save_deferred();
	struct ztd_user u;
	memset(&u, 0, sizeof(u));
	snprintf(u.id, sizeof(u.id), "%s", cfg.user_id);
	snprintf(u.username, sizeof(u.username), "%s", cfg.username);
	snprintf(u.global_name, sizeof(u.global_name), "%s", cfg.global_name);
	snprintf(u.avatar, sizeof(u.avatar), "%s", cfg.avatar);
	snprintf(u.status, sizeof(u.status), "%s", cfg.status[0] ? cfg.status : "online");
	store_upsert_user(&u);
	async_snap_notify_lists_dirty();
	store_wake_ui();
	return true;
}

bool rest_fetch_my_profile(void) {
	struct ztd_config cfg = config_snapshot();
	if (!cfg.user_id[0]) {
		if (!rest_fetch_me()) return false;
		cfg = config_snapshot();
	}
	if (!cfg.user_id[0]) return false;
	char path[160];
	snprintf(path, sizeof(path), "/users/%s/profile?with_mutual_guilds=false", cfg.user_id);
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", path, "GET:/users/profile", NULL, true, &code, &rlen);
	if (!resp) return false;
	cfg = config_snapshot();
	const char *p = resp, *end = resp + rlen, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	bool saw_obj = false;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		saw_obj = true;
		if (jscan_key_eq(k, kl, "user_profile") && v.type == 'o') {
			const char *up = v.ptr, *uend = v.ptr + v.len, *uk = NULL;
			size_t ukl = 0;
			struct jscan_val uv;
			while (jscan_obj_next(&up, uend, &uk, &ukl, &uv)) {
				if (jscan_key_eq(uk, ukl, "bio")) jscan_str_unescape(&uv, cfg.bio, sizeof(cfg.bio));
				else if (jscan_key_eq(uk, ukl, "pronouns")) jscan_str_unescape(&uv, cfg.pronouns, sizeof(cfg.pronouns));
			}
		} else if (jscan_key_eq(k, kl, "user") && v.type == 'o') {
			const char *up = v.ptr, *uend = v.ptr + v.len, *uk = NULL;
			size_t ukl = 0;
			struct jscan_val uv;
			while (jscan_obj_next(&up, uend, &uk, &ukl, &uv)) {
				if (jscan_key_eq(uk, ukl, "global_name")) {
					char gn[96];
					jscan_str_unescape(&uv, gn, sizeof(gn));
					if (gn[0]) snprintf(cfg.global_name, sizeof(cfg.global_name), "%s", gn);
				} else if ((jscan_key_eq(uk, ukl, "primary_guild") || jscan_key_eq(uk, ukl, "clan")) && uv.type == 'o') {
					parse_clan_tag_slice(&uv, cfg.clan_tag, sizeof(cfg.clan_tag), true);
				}
			}
		}
	}
	free(resp);
	if (!saw_obj) return false;
	config_set(&cfg);
	async_config_save_deferred();
	store_bump_revision();
	return true;
}

bool rest_patch_me(const char *global_name, const char *bio, const char *pronouns, char *err_out, size_t err_n) {
	if (err_out && err_n > 0) err_out[0] = '\0';
	bool ok = true;
	if (global_name) {
		char body[512];
		size_t pos = 0;
		pos = rjson_append_raw(body, sizeof(body), pos, "{\"global_name\":");
		pos = rjson_append_str(body, sizeof(body), pos, global_name);
		pos = rjson_append_raw(body, sizeof(body), pos, "}");
		long code = 0;
		char *resp = api_request_err("PATCH", "/users/@me", "PATCH:/users/@me", body, true, &code, NULL, err_out, err_n);
		if (resp) {
			free(resp);
			struct ztd_config cfg = config_snapshot();
			snprintf(cfg.global_name, sizeof(cfg.global_name), "%s", global_name);
			config_set(&cfg);
			async_config_save_deferred();
		} else ok = false;
	}
	if (bio || pronouns) {
		char body[2048];
		size_t pos = 0;
		pos = rjson_append_raw(body, sizeof(body), pos, "{");
		bool first = true;
		if (bio) {
			pos = rjson_append_raw(body, sizeof(body), pos, "\"bio\":");
			pos = rjson_append_str(body, sizeof(body), pos, bio);
			first = false;
		}
		if (pronouns) {
			if (!first) pos = rjson_append_raw(body, sizeof(body), pos, ",");
			pos = rjson_append_raw(body, sizeof(body), pos, "\"pronouns\":");
			pos = rjson_append_str(body, sizeof(body), pos, pronouns);
		}
		pos = rjson_append_raw(body, sizeof(body), pos, "}");
		long code = 0;
		char *resp = api_request_err("PATCH", "/users/@me/profile", "PATCH:/users/@me/profile", body, true, &code, NULL, err_out, err_n);
		if (resp) {
			free(resp);
			struct ztd_config cfg = config_snapshot();
			if (bio) snprintf(cfg.bio, sizeof(cfg.bio), "%s", bio);
			if (pronouns) snprintf(cfg.pronouns, sizeof(cfg.pronouns), "%s", pronouns);
			config_set(&cfg);
			async_config_save_deferred();
		} else ok = false;
	}
	store_bump_revision();
	return ok;
}

bool rest_patch_custom_status(const char *status, const char *custom_text) {
	char body[1024];
	size_t pos = 0;
	pos = rjson_append_raw(body, sizeof(body), pos, "{");
	bool first = true;
	if (status && status[0]) {
		pos = rjson_append_raw(body, sizeof(body), pos, "\"status\":");
		pos = rjson_append_str(body, sizeof(body), pos, status);
		first = false;
	}
	if (!first) pos = rjson_append_raw(body, sizeof(body), pos, ",");
	if (custom_text && custom_text[0]) {
		pos = rjson_append_raw(body, sizeof(body), pos, "\"custom_status\":{\"text\":");
		pos = rjson_append_str(body, sizeof(body), pos, custom_text);
		pos = rjson_append_raw(body, sizeof(body), pos, "}");
	} else {
		pos = rjson_append_raw(body, sizeof(body), pos, "\"custom_status\":null");
	}
	pos = rjson_append_raw(body, sizeof(body), pos, "}");
	long code = 0;
	char *resp = api_request("PATCH", "/users/@me/settings", "PATCH:/users/@me/settings", body, true, &code, NULL);
	if (resp) { free(resp); return true; }
	return false;
}

static void ingest_channel_slice(const struct jscan_val *ch, const char *guild_id) {
	if (!ch || ch->type != 'o') return;
	struct ztd_channel c;
	memset(&c, 0, sizeof(c));
	struct ztd_user r0_user;
	memset(&r0_user, 0, sizeof(r0_user));
	int recip_count = 0;

	const char *p = ch->ptr, *end = ch->ptr + ch->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, c.id, sizeof(c.id));
		else if (jscan_key_eq(k, kl, "guild_id")) jscan_str_unescape(&v, c.guild_id, sizeof(c.guild_id));
		else if (jscan_key_eq(k, kl, "parent_id")) jscan_str_unescape(&v, c.parent_id, sizeof(c.parent_id));
		else if (jscan_key_eq(k, kl, "type")) c.type = (int)jscan_i64(&v, 0);
		else if (jscan_key_eq(k, kl, "name")) jscan_str_unescape(&v, c.name, sizeof(c.name));
		else if (jscan_key_eq(k, kl, "topic")) jscan_str_unescape(&v, c.topic, sizeof(c.topic));
		else if (jscan_key_eq(k, kl, "position")) c.position = (int)jscan_i64(&v, 0);
		else if (jscan_key_eq(k, kl, "last_message_id")) jscan_str_unescape(&v, c.last_message_id, sizeof(c.last_message_id));
		else if (jscan_key_eq(k, kl, "recipients") && v.type == 'a') {
			const char *rp = v.ptr, *rend = v.ptr + v.len;
			struct jscan_val r;
			while (jscan_arr_next(&rp, rend, &r)) {
				if (recip_count == 0 && r.type == 'o') {
					parse_user_slice(&r, r0_user.id, sizeof(r0_user.id), r0_user.username, sizeof(r0_user.username),
						r0_user.global_name, sizeof(r0_user.global_name), r0_user.avatar, sizeof(r0_user.avatar));
				}
				recip_count++;
			}
		}
	}
	if (!c.id[0]) return;
	if (!c.guild_id[0] && guild_id && guild_id[0]) snprintf(c.guild_id, sizeof(c.guild_id), "%s", guild_id);
	c.updated_at = (int64_t)snowflake_to_u64(c.last_message_id);
	if (recip_count > 0) {
		snprintf(c.recipient_id, sizeof(c.recipient_id), "%s", r0_user.id);
		display_name_pick(r0_user.global_name, r0_user.username, c.recipient_name, sizeof(c.recipient_name));
		snprintf(c.recipient_avatar, sizeof(c.recipient_avatar), "%s", r0_user.avatar);
		if (!c.name[0]) {
			if (recip_count == 1) snprintf(c.name, sizeof(c.name), "%s", c.recipient_name);
			else snprintf(c.name, sizeof(c.name), "%s +%d", c.recipient_name, recip_count - 1);
		}
		if (r0_user.id[0]) store_upsert_user(&r0_user);
	}
	store_upsert_channel(&c);
}

bool rest_fetch_dms(void) {
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", "/users/@me/channels", "GET:/users/@me/channels", NULL, true, &code, &rlen);
	if (!resp) return false;
	const char *p = jscan_ws(resp, resp + rlen), *end = resp + rlen;
	if (p >= end || *p != '[') { free(resp); return false; }
	struct jscan_val ch;
	store_begin_tx();
	while (jscan_arr_next(&p, end, &ch)) ingest_channel_slice(&ch, "");
	store_commit_tx();
	free(resp);
	async_snap_notify_lists_dirty();
	store_wake_ui();
	return true;
}

bool rest_fetch_guilds(void) {
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", "/users/@me/guilds", "GET:/users/@me/guilds", NULL, true, &code, &rlen);
	if (!resp) return false;
	const char *p = jscan_ws(resp, resp + rlen), *end = resp + rlen;
	if (p >= end || *p != '[') { free(resp); return false; }
	struct jscan_val jo;
	int pos = 0;
	store_begin_tx();
	while (jscan_arr_next(&p, end, &jo)) {
		if (jo.type != 'o') continue;
		struct ztd_guild g;
		memset(&g, 0, sizeof(g));
		g.position = pos++;
		const char *op = jo.ptr, *oend = jo.ptr + jo.len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, g.id, sizeof(g.id));
			else if (jscan_key_eq(k, kl, "name")) jscan_str_unescape(&v, g.name, sizeof(g.name));
			else if (jscan_key_eq(k, kl, "icon")) jscan_str_unescape(&v, g.icon, sizeof(g.icon));
		}
		if (g.id[0]) store_upsert_guild(&g);
	}
	store_commit_tx();
	free(resp);
	async_snap_notify_lists_dirty();
	store_wake_ui();
	return true;
}

bool rest_fetch_guild_channels(const char *guild_id) {
	if (!guild_id || !guild_id[0]) return false;
	char path[128], route[96];
	snprintf(path, sizeof(path), "/guilds/%s/channels", guild_id);
	snprintf(route, sizeof(route), "GET:/guilds/%s/channels", guild_id);
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", path, route, NULL, true, &code, &rlen);
	if (!resp) return false;
	const char *p = jscan_ws(resp, resp + rlen), *end = resp + rlen;
	if (p >= end || *p != '[') { free(resp); return false; }
	struct jscan_val ch;
	store_begin_tx();
	while (jscan_arr_next(&p, end, &ch)) ingest_channel_slice(&ch, guild_id);
	store_commit_tx();
	free(resp);
	malloc_trim(0);
	async_snap_notify_lists_dirty();
	store_wake_ui();
	return true;
}

bool rest_fetch_relationships(void) {
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", "/users/@me/relationships", "GET:/users/@me/relationships", NULL, true, &code, &rlen);
	if (!resp) return false;
	const char *p = jscan_ws(resp, resp + rlen), *end = resp + rlen;
	if (p >= end || *p != '[') { free(resp); return false; }
	struct jscan_val rel;
	store_begin_tx();
	while (jscan_arr_next(&p, end, &rel)) {
		if (rel.type != 'o') continue;
		int rtype = 0;
		struct jscan_val ju = {0};
		const char *op = rel.ptr, *oend = rel.ptr + rel.len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "type")) rtype = (int)jscan_i64(&v, 0);
			else if (jscan_key_eq(k, kl, "user") && v.type == 'o') ju = v;
		}
		if (rtype != 1 || !ju.ptr) continue;
		struct ztd_user u;
		memset(&u, 0, sizeof(u));
		parse_user_slice(&ju, u.id, sizeof(u.id), u.username, sizeof(u.username),
			u.global_name, sizeof(u.global_name), u.avatar, sizeof(u.avatar));
		u.is_friend = 1;
		if (u.id[0]) store_upsert_user(&u);
	}
	store_commit_tx();
	free(resp);
	async_snap_notify_lists_dirty();
	store_wake_ui();
	return true;
}

static bool ingest_threads_resp(const char *resp, size_t rlen, const char *guild_id) {
	const char *p = resp, *end = resp + rlen, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	bool any = false;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "threads") && v.type == 'a') {
			const char *ap = v.ptr, *aend = v.ptr + v.len;
			struct jscan_val ch;
			store_begin_tx();
			while (jscan_arr_next(&ap, aend, &ch)) ingest_channel_slice(&ch, guild_id);
			store_commit_tx();
			any = true;
		}
	}
	return any;
}

bool rest_fetch_forum_threads(const char *guild_id, const char *channel_id) {
	bool any = false;
	long code = 0;
	size_t rlen = 0;
	if (guild_id && guild_id[0]) {
		char path[128], route[96];
		snprintf(path, sizeof(path), "/guilds/%s/threads/active", guild_id);
		snprintf(route, sizeof(route), "GET:/guilds/%s/threads", guild_id);
		char *resp = api_request("GET", path, route, NULL, true, &code, &rlen);
		if (resp) {
			if (ingest_threads_resp(resp, rlen, guild_id)) any = true;
			free(resp);
		}
	}
	if (channel_id && channel_id[0]) {
		char path[160], route[96];
		snprintf(path, sizeof(path), "/channels/%s/threads/archived/public?limit=50", channel_id);
		snprintf(route, sizeof(route), "GET:/channels/%s/threads", channel_id);
		char *resp = api_request("GET", path, route, NULL, true, &code, &rlen);
		if (resp) {
			if (ingest_threads_resp(resp, rlen, guild_id)) any = true;
			free(resp);
		}
	}
	if (any) {
		async_snap_notify_lists_dirty();
		store_wake_ui();
	}
	return any;
}

static void compact_attachments_slice(const struct jscan_val *arr, char *out, size_t cap) {
	out[0] = '\0';
	if (!arr || arr->type != 'a' || cap < 4) return;
	const char *ap = arr->ptr, *aend = arr->ptr + arr->len;
	struct jscan_val elem;
	size_t pos = 0;
	out[pos++] = '[';
	out[pos] = '\0';
	int count = 0;
	while (count < 8 && jscan_arr_next(&ap, aend, &elem)) {
		if (elem.type != 'o') continue;
		char id[32] = "", fn[160] = "", ct[96] = "", url[512] = "", pu[512] = "", wf[512] = "";
		int64_t sz = 0;
		int w = 0, h = 0;
		double dur = 0.0;
		bool has_sz = false, has_w = false, has_h = false, has_dur = false;
		const char *op = elem.ptr, *oend = elem.ptr + elem.len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, id, sizeof(id));
			else if (jscan_key_eq(k, kl, "filename")) jscan_str_unescape(&v, fn, sizeof(fn));
			else if (jscan_key_eq(k, kl, "content_type")) jscan_str_unescape(&v, ct, sizeof(ct));
			else if (jscan_key_eq(k, kl, "url")) jscan_str_unescape(&v, url, sizeof(url));
			else if (jscan_key_eq(k, kl, "proxy_url")) jscan_str_unescape(&v, pu, sizeof(pu));
			else if (jscan_key_eq(k, kl, "waveform")) jscan_str_unescape(&v, wf, sizeof(wf));
			else if (jscan_key_eq(k, kl, "size")) { sz = jscan_i64(&v, 0); has_sz = true; }
			else if (jscan_key_eq(k, kl, "width")) { w = (int)jscan_i64(&v, 0); has_w = true; }
			else if (jscan_key_eq(k, kl, "height")) { h = (int)jscan_i64(&v, 0); has_h = true; }
			else if (jscan_key_eq(k, kl, "duration_secs")) { dur = jscan_f64(&v, 0.0); has_dur = true; }
		}
		if (count > 0 && pos + 2 < cap) { out[pos++] = ','; out[pos] = '\0'; }
		size_t save = pos;
		pos = rjson_append_raw(out, cap, pos, "{\"id\":");
		pos = rjson_append_str(out, cap, pos, id);
		pos = rjson_append_raw(out, cap, pos, ",\"filename\":");
		pos = rjson_append_str(out, cap, pos, fn);
		if (ct[0]) {
			pos = rjson_append_raw(out, cap, pos, ",\"content_type\":");
			pos = rjson_append_str(out, cap, pos, ct);
		}
		pos = rjson_append_raw(out, cap, pos, ",\"url\":");
		pos = rjson_append_str(out, cap, pos, url);
		if (pu[0]) {
			pos = rjson_append_raw(out, cap, pos, ",\"proxy_url\":");
			pos = rjson_append_str(out, cap, pos, pu);
		}
		char nbuf[64];
		if (has_sz) { snprintf(nbuf, sizeof(nbuf), ",\"size\":%lld", (long long)sz); pos = rjson_append_raw(out, cap, pos, nbuf); }
		if (has_w) { snprintf(nbuf, sizeof(nbuf), ",\"width\":%d", w); pos = rjson_append_raw(out, cap, pos, nbuf); }
		if (has_h) { snprintf(nbuf, sizeof(nbuf), ",\"height\":%d", h); pos = rjson_append_raw(out, cap, pos, nbuf); }
		if (has_dur) { snprintf(nbuf, sizeof(nbuf), ",\"duration_secs\":%.3f", dur); pos = rjson_append_raw(out, cap, pos, nbuf); }
		if (wf[0]) {
			pos = rjson_append_raw(out, cap, pos, ",\"waveform\":");
			pos = rjson_append_str(out, cap, pos, wf);
		}
		if (pos + 2 >= cap) {
			pos = save;
			if (count > 0 && pos > 1 && out[pos - 1] == ',') pos--;
			out[pos] = '\0';
			break;
		}
		out[pos++] = '}';
		out[pos] = '\0';
		count++;
	}
	if (count == 0) { out[0] = '\0'; return; }
	if (pos + 1 < cap) { out[pos++] = ']'; out[pos] = '\0'; }
	else out[0] = '\0';
}

static void extract_msg_fallback(const struct jscan_val *snaps, const struct jscan_val *poll,
	const struct jscan_val *embeds, const struct jscan_val *comps, char *out, size_t n) {
	out[0] = '\0';
	if (snaps && snaps->type == 'a') {
		const char *p = snaps->ptr, *end = snaps->ptr + snaps->len;
		struct jscan_val s0;
		if (jscan_arr_next(&p, end, &s0) && s0.type == 'o') {
			const char *op = s0.ptr, *oend = s0.ptr + s0.len, *k = NULL;
			size_t kl = 0;
			struct jscan_val v;
			while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
				if (jscan_key_eq(k, kl, "message") && v.type == 'o') {
					const char *mp = v.ptr, *mend = v.ptr + v.len, *mk = NULL;
					size_t mkl = 0;
					struct jscan_val mv;
					while (jscan_obj_next(&mp, mend, &mk, &mkl, &mv)) {
						if (jscan_key_eq(mk, mkl, "content")) {
							char sc[512];
							jscan_str_unescape(&mv, sc, sizeof(sc));
							if (sc[0]) { snprintf(out, n, "[Forwarded] %s", sc); return; }
						}
					}
				}
			}
			snprintf(out, n, "[Forwarded message]");
			return;
		}
	}
	if (poll && poll->type == 'o') {
		const char *op = poll->ptr, *oend = poll->ptr + poll->len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "question") && v.type == 'o') {
				const char *qp = v.ptr, *qend = v.ptr + v.len, *qk = NULL;
				size_t qkl = 0;
				struct jscan_val qv;
				while (jscan_obj_next(&qp, qend, &qk, &qkl, &qv)) {
					if (jscan_key_eq(qk, qkl, "text")) {
						char qt[512];
						jscan_str_unescape(&qv, qt, sizeof(qt));
						snprintf(out, n, "[Poll] %s", qt);
						return;
					}
				}
			}
		}
		snprintf(out, n, "[Poll]");
		return;
	}
	if (embeds && embeds->type == 'a') {
		const char *p = embeds->ptr, *end = embeds->ptr + embeds->len;
		struct jscan_val e0;
		if (jscan_arr_next(&p, end, &e0) && e0.type == 'o') {
			char t[256] = "", desc[1024] = "";
			const char *op = e0.ptr, *oend = e0.ptr + e0.len, *k = NULL;
			size_t kl = 0;
			struct jscan_val v;
			while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
				if (jscan_key_eq(k, kl, "title")) jscan_str_unescape(&v, t, sizeof(t));
				else if (jscan_key_eq(k, kl, "description")) jscan_str_unescape(&v, desc, sizeof(desc));
			}
			if (t[0] && desc[0]) snprintf(out, n, "%s\n%s", t, desc);
			else if (t[0]) snprintf(out, n, "%s", t);
			else if (desc[0]) snprintf(out, n, "%s", desc);
			else snprintf(out, n, "[Embed]");
			return;
		}
	}
	if (comps && comps->type == 'a') {
		const char *p = comps->ptr, *end = comps->ptr + comps->len;
		struct jscan_val c0;
		if (jscan_arr_next(&p, end, &c0)) snprintf(out, n, "[Interactive message]");
	}
}

static bool ingest_message_slice(const struct jscan_val *jm, char *id_out, size_t id_n) {
	if (!jm || jm->type != 'o') return false;
	struct ztd_message m;
	memset(&m, 0, sizeof(m));
	struct jscan_val snaps = {0}, poll = {0}, embeds = {0}, comps = {0};
	const char *p = jm->ptr, *end = jm->ptr + jm->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, m.id, sizeof(m.id));
		else if (jscan_key_eq(k, kl, "channel_id")) jscan_str_unescape(&v, m.channel_id, sizeof(m.channel_id));
		else if (jscan_key_eq(k, kl, "content")) jscan_str_unescape(&v, m.content, sizeof(m.content));
		else if (jscan_key_eq(k, kl, "timestamp")) jscan_str_unescape(&v, m.timestamp, sizeof(m.timestamp));
		else if (jscan_key_eq(k, kl, "edited_timestamp")) jscan_str_unescape(&v, m.edited_at, sizeof(m.edited_at));
		else if (jscan_key_eq(k, kl, "flags")) m.flags = (int)jscan_i64(&v, 0);
		else if (jscan_key_eq(k, kl, "author") && v.type == 'o') {
			char un[96] = "", gn[96] = "";
			parse_user_slice(&v, m.author_id, sizeof(m.author_id), un, sizeof(un), gn, sizeof(gn),
				m.author_avatar, sizeof(m.author_avatar));
			display_name_pick(gn, un, m.author_name, sizeof(m.author_name));
		} else if (jscan_key_eq(k, kl, "referenced_message") && v.type == 'o') {
			const char *rp = v.ptr, *rend = v.ptr + v.len, *rk = NULL;
			size_t rkl = 0;
			struct jscan_val rv;
			while (jscan_obj_next(&rp, rend, &rk, &rkl, &rv)) {
				if (jscan_key_eq(rk, rkl, "id")) jscan_str_unescape(&rv, m.reply_to_id, sizeof(m.reply_to_id));
				else if (jscan_key_eq(rk, rkl, "content")) jscan_str_unescape(&rv, m.reply_preview, sizeof(m.reply_preview));
				else if (jscan_key_eq(rk, rkl, "author") && rv.type == 'o') {
					char un[96] = "", gn[96] = "";
					parse_user_slice(&rv, NULL, 0, un, sizeof(un), gn, sizeof(gn), NULL, 0);
					display_name_pick(gn, un, m.reply_author, sizeof(m.reply_author));
				}
			}
		} else if (jscan_key_eq(k, kl, "attachments") && v.type == 'a') {
			compact_attachments_slice(&v, m.attachments_json, sizeof(m.attachments_json));
		} else if (jscan_key_eq(k, kl, "sticker_items") && v.type == 'a') {
			jscan_raw_copy(&v, m.stickers_json, sizeof(m.stickers_json));
		} else if (jscan_key_eq(k, kl, "reactions") && v.type == 'a') {
			jscan_raw_copy(&v, m.reactions_json, sizeof(m.reactions_json));
		} else if (jscan_key_eq(k, kl, "message_snapshots") && v.type == 'a') snaps = v;
		else if (jscan_key_eq(k, kl, "poll") && v.type == 'o') poll = v;
		else if (jscan_key_eq(k, kl, "embeds") && v.type == 'a') embeds = v;
		else if (jscan_key_eq(k, kl, "components") && v.type == 'a') comps = v;
	}
	if (!m.id[0] || !m.channel_id[0]) return false;
	if (!m.content[0]) extract_msg_fallback(&snaps, &poll, &embeds, &comps, m.content, sizeof(m.content));
	m.snowflake = snowflake_to_u64(m.id);
	store_upsert_message(&m);
	if (id_out && id_n > 0) snprintf(id_out, id_n, "%s", m.id);
	return true;
}

bool rest_fetch_messages(const char *channel_id, const char *before_id, int limit) {
	if (!channel_id || !channel_id[0]) return false;
	if (limit <= 0 || limit > 100) limit = 50;
	set_ch_state(channel_id, CH_STATE_LOADING, "Loading messages...");
	char path[192], route[96], err[160];
	uint64_t bsf = (before_id && before_id[0]) ? snowflake_to_u64(before_id) : 0;
	if (bsf > 0) {
		snprintf(path, sizeof(path), "/channels/%s/messages?limit=%d&before=%llu", channel_id, limit, (unsigned long long)bsf);
	} else {
		snprintf(path, sizeof(path), "/channels/%s/messages?limit=%d", channel_id, limit);
	}
	snprintf(route, sizeof(route), "GET:/channels/%s/messages", channel_id);
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request_err("GET", path, route, NULL, true, &code, &rlen, err, sizeof(err));
	if (!resp) {
		if (code == 403) set_ch_state(channel_id, CH_STATE_FORBIDDEN, "Missing Access (HTTP 403)");
		else set_ch_state(channel_id, CH_STATE_ERROR, err[0] ? err : "Failed to load messages");
		store_wake_ui();
		return false;
	}
	const char *p = jscan_ws(resp, resp + rlen), *end = resp + rlen;
	if (p >= end || *p != '[') {
		free(resp);
		set_ch_state(channel_id, CH_STATE_ERROR, "Invalid message payload");
		store_wake_ui();
		return false;
	}
	int count = 0;
	struct jscan_val jm;
	store_begin_tx();
	while (jscan_arr_next(&p, end, &jm)) {
		if (ingest_message_slice(&jm, NULL, 0)) count++;
	}
	store_commit_tx();
	free(resp);
	malloc_trim(0);
	set_ch_state(channel_id, count > 0 ? CH_STATE_OK : CH_STATE_EMPTY, count > 0 ? "" : "No messages in this channel.");
	async_snap_notify_chat_dirty(channel_id);
	store_wake_ui();
	return true;
}

bool rest_send_message(const char *channel_id, const char *content, const char *reply_to_id) {
	if (!channel_id || !channel_id[0] || !content || !content[0]) return false;
	char path[128], route[96], body[4096];
	snprintf(path, sizeof(path), "/channels/%s/messages", channel_id);
	snprintf(route, sizeof(route), "POST:/channels/%s/messages", channel_id);
	size_t pos = 0;
	pos = rjson_append_raw(body, sizeof(body), pos, "{\"content\":");
	pos = rjson_append_str(body, sizeof(body), pos, content);
	if (reply_to_id && reply_to_id[0]) {
		pos = rjson_append_raw(body, sizeof(body), pos, ",\"message_reference\":{\"message_id\":");
		pos = rjson_append_str(body, sizeof(body), pos, reply_to_id);
		pos = rjson_append_raw(body, sizeof(body), pos, "}");
	}
	pos = rjson_append_raw(body, sizeof(body), pos, "}");
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("POST", path, route, body, true, &code, &rlen);
	if (!resp) return false;
	struct jscan_val jm = { resp, rlen, 'o' };
	char mid[32] = "";
	store_begin_tx();
	if (ingest_message_slice(&jm, mid, sizeof(mid))) {
		store_channel_touch_message(channel_id, mid, 0, false);
	}
	store_commit_tx();
	free(resp);
	async_snap_notify_chat_dirty(channel_id);
	store_wake_ui();
	return true;
}

bool rest_edit_message(const char *channel_id, const char *msg_id, const char *content) {
	if (!channel_id || !msg_id || !content) return false;
	char path[160], route[96], body[4096];
	snprintf(path, sizeof(path), "/channels/%s/messages/%s", channel_id, msg_id);
	snprintf(route, sizeof(route), "PATCH:/channels/%s/messages", channel_id);
	size_t pos = 0;
	pos = rjson_append_raw(body, sizeof(body), pos, "{\"content\":");
	pos = rjson_append_str(body, sizeof(body), pos, content);
	pos = rjson_append_raw(body, sizeof(body), pos, "}");
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("PATCH", path, route, body, true, &code, &rlen);
	if (!resp) return false;
	struct jscan_val jm = { resp, rlen, 'o' };
	ingest_message_slice(&jm, NULL, 0);
	free(resp);
	async_snap_notify_chat_dirty(channel_id);
	store_wake_ui();
	return true;
}

bool rest_delete_message(const char *channel_id, const char *msg_id) {
	if (!channel_id || !msg_id) return false;
	char path[160], route[96];
	snprintf(path, sizeof(path), "/channels/%s/messages/%s", channel_id, msg_id);
	snprintf(route, sizeof(route), "DELETE:/channels/%s/messages", channel_id);
	long code = 0;
	char *resp = api_request("DELETE", path, route, NULL, true, &code, NULL);
	if (!resp) return false;
	free(resp);
	store_delete_message(channel_id, msg_id);
	async_snap_notify_chat_dirty(channel_id);
	store_wake_ui();
	return true;
}

void rest_bootstrap_async(void) {
	struct rest_job j;
	memset(&j, 0, sizeof(j));
	j.kind = RJ_BOOTSTRAP;
	enqueue_job(&j);
}

static void enqueue_simple(int kind, const char *ch, const char *mid, const char *content) {
	struct rest_job j;
	memset(&j, 0, sizeof(j));
	j.kind = kind;
	if (ch) snprintf(j.ch, sizeof(j.ch), "%.31s", ch);
	if (mid) snprintf(j.mid, sizeof(j.mid), "%.31s", mid);
	if (content) snprintf(j.val, sizeof(j.val), "%s", content);
	enqueue_job(&j);
}

void rest_fetch_my_profile_async(void) { enqueue_simple(RJ_MY_PROFILE, NULL, NULL, NULL); }
void rest_fetch_guild_channels_async(const char *guild_id) { enqueue_simple(RJ_GUILD_CHANNELS, guild_id, NULL, NULL); }
void rest_fetch_forum_threads_async(const char *guild_id, const char *channel_id) { enqueue_simple(RJ_FORUM_THREADS, guild_id, channel_id, NULL); }
void rest_fetch_messages_async(const char *channel_id) { enqueue_simple(RJ_MESSAGES, channel_id, NULL, NULL); }
void rest_send_async(const char *channel_id, const char *content, const char *reply_to_id) { enqueue_simple(RJ_SEND, channel_id, reply_to_id, content); }
void rest_edit_async(const char *channel_id, const char *msg_id, const char *content) { enqueue_simple(RJ_EDIT, channel_id, msg_id, content); }
void rest_delete_async(const char *channel_id, const char *msg_id) { enqueue_simple(RJ_DELETE, channel_id, msg_id, NULL); }

void rest_url_encode(const char *src, char *out, size_t out_n) {
	static const char hex[] = "0123456789ABCDEF";
	size_t pos = 0;
	for (const unsigned char *p = (const unsigned char *)(src ? src : ""); *p && pos + 4 < out_n; p++) {
		if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
		    (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
			out[pos++] = (char)*p;
		} else {
			out[pos++] = '%';
			out[pos++] = hex[*p >> 4];
			out[pos++] = hex[*p & 0x0F];
		}
	}
	out[pos] = '\0';
}

bool rest_send_message_ex(const char *channel_id, const char *content, const char *reply_to_id,
	int flags, const struct ztd_pending_upload *atts, int n_atts, const char *const *sticker_ids, int n_stickers) {
	if (!channel_id || !channel_id[0]) return false;
	char path[128], route[96];
	snprintf(path, sizeof(path), "/channels/%s/messages", channel_id);
	snprintf(route, sizeof(route), "POST:/channels/%s/messages", channel_id);
	size_t bcap = 4096 + (size_t)(n_atts > 0 ? n_atts : 0) * 1536;
	char *body = malloc(bcap);
	if (!body) return false;
	size_t pos = 0;
	pos = rjson_append_raw(body, bcap, pos, "{");
	bool first = true;
	if (content && content[0]) {
		pos = rjson_append_raw(body, bcap, pos, "\"content\":");
		pos = rjson_append_str(body, bcap, pos, content);
		first = false;
	} else if (!atts && !sticker_ids) {
		pos = rjson_append_raw(body, bcap, pos, "\"content\":\"\"");
		first = false;
	}
	if (flags) {
		char fb[32];
		if (!first) pos = rjson_append_raw(body, bcap, pos, ",");
		snprintf(fb, sizeof(fb), "\"flags\":%d", flags);
		pos = rjson_append_raw(body, bcap, pos, fb);
		first = false;
	}
	if (reply_to_id && reply_to_id[0]) {
		if (!first) pos = rjson_append_raw(body, bcap, pos, ",");
		pos = rjson_append_raw(body, bcap, pos, "\"message_reference\":{\"message_id\":");
		pos = rjson_append_str(body, bcap, pos, reply_to_id);
		pos = rjson_append_raw(body, bcap, pos, "}");
		first = false;
	}
	if (sticker_ids && n_stickers > 0) {
		if (!first) pos = rjson_append_raw(body, bcap, pos, ",");
		pos = rjson_append_raw(body, bcap, pos, "\"sticker_ids\":[");
		bool sf = true;
		for (int i = 0; i < n_stickers; i++) {
			if (!sticker_ids[i] || !sticker_ids[i][0]) continue;
			if (!sf) pos = rjson_append_raw(body, bcap, pos, ",");
			pos = rjson_append_str(body, bcap, pos, sticker_ids[i]);
			sf = false;
		}
		pos = rjson_append_raw(body, bcap, pos, "]");
		first = false;
	}
	if (atts && n_atts > 0) {
		if (!first) pos = rjson_append_raw(body, bcap, pos, ",");
		pos = rjson_append_raw(body, bcap, pos, "\"attachments\":[");
		for (int i = 0; i < n_atts; i++) {
			if (i > 0) pos = rjson_append_raw(body, bcap, pos, ",");
			char idbuf[32];
			snprintf(idbuf, sizeof(idbuf), "{\"id\":\"%d\",\"filename\":", i);
			pos = rjson_append_raw(body, bcap, pos, idbuf);
			pos = rjson_append_str(body, bcap, pos, atts[i].filename);
			pos = rjson_append_raw(body, bcap, pos, ",\"uploaded_filename\":");
			pos = rjson_append_str(body, bcap, pos, atts[i].uploaded_filename);
			if (atts[i].is_voice) {
				double dur = atts[i].duration_secs > 0.1 ? atts[i].duration_secs : 0.1;
				char dbuf[48];
				snprintf(dbuf, sizeof(dbuf), ",\"duration_secs\":%.3f,\"waveform\":", dur);
				pos = rjson_append_raw(body, bcap, pos, dbuf);
				pos = rjson_append_str(body, bcap, pos, atts[i].waveform_b64);
			}
			pos = rjson_append_raw(body, bcap, pos, "}");
		}
		pos = rjson_append_raw(body, bcap, pos, "]");
	}
	pos = rjson_append_raw(body, bcap, pos, "}");
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("POST", path, route, body, true, &code, &rlen);
	free(body);
	if (!resp) return false;
	struct jscan_val jm = { resp, rlen, 'o' };
	char mid[32] = "";
	store_begin_tx();
	if (ingest_message_slice(&jm, mid, sizeof(mid))) {
		store_channel_touch_message(channel_id, mid, 0, false);
	}
	store_commit_tx();
	free(resp);
	async_snap_notify_chat_dirty(channel_id);
	store_wake_ui();
	return true;
}

bool rest_reaction_toggle(const char *channel_id, const char *msg_id, const struct ztd_reaction *r, bool burst, bool add) {
	if (!channel_id || !msg_id || !r) return false;
	char raw[128], enc[384], path[512], route[96];
	if (r->id[0]) snprintf(raw, sizeof(raw), "%s:%s", r->name, r->id);
	else snprintf(raw, sizeof(raw), "%s", r->name);
	rest_url_encode(raw, enc, sizeof(enc));
	snprintf(path, sizeof(path), "/channels/%s/messages/%s/reactions/%s/@me?location=Message&type=%d",
		channel_id, msg_id, enc, burst ? 1 : 0);
	snprintf(route, sizeof(route), "REACT:/channels/%s/messages", channel_id);
	long code = 0;
	char *resp = api_request(add ? "PUT" : "DELETE", path, route, NULL, true, &code, NULL);
	if (!resp) return false;
	free(resp);
	if (add) store_reaction_add(channel_id, msg_id, r->name, r->id, r->animated, burst, true);
	else store_reaction_remove(channel_id, msg_id, r->name, r->id, burst, true);
	async_snap_notify_chat_dirty(channel_id);
	store_wake_ui();
	return true;
}

int rest_reaction_users(const char *channel_id, const char *msg_id, const char *emoji_enc, bool burst, struct ztd_reaction_user *out, int max) {
	if (!channel_id || !msg_id || !emoji_enc || !out || max <= 0) return 0;
	char path[512], route[96];
	snprintf(path, sizeof(path), "/channels/%s/messages/%s/reactions/%s?limit=50&type=%d",
		channel_id, msg_id, emoji_enc, burst ? 1 : 0);
	snprintf(route, sizeof(route), "GET:/channels/%s/reactions", channel_id);
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", path, route, NULL, true, &code, &rlen);
	if (!resp) return 0;
	const char *p = jscan_ws(resp, resp + rlen), *end = resp + rlen;
	if (p >= end || *p != '[') { free(resp); return 0; }
	struct jscan_val u;
	int n = 0;
	while (n < max && jscan_arr_next(&p, end, &u)) {
		if (u.type != 'o') continue;
		memset(&out[n], 0, sizeof(out[n]));
		char un[96] = "", gn[96] = "";
		parse_user_slice(&u, out[n].id, sizeof(out[n].id), un, sizeof(un), gn, sizeof(gn),
			out[n].avatar, sizeof(out[n].avatar));
		display_name_pick(gn, un, out[n].name, sizeof(out[n].name));
		n++;
	}
	free(resp);
	return n;
}

bool rest_fetch_sticker_packs(void) {
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", "/sticker-packs", "GET:/sticker-packs", NULL, true, &code, &rlen);
	if (!resp) return false;
	const char *p = resp, *end = resp + rlen, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	store_begin_tx();
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "sticker_packs") && v.type == 'a') {
			const char *pp = v.ptr, *pend = v.ptr + v.len;
			struct jscan_val pack;
			while (jscan_arr_next(&pp, pend, &pack)) {
				if (pack.type != 'o') continue;
				const char *kp = pack.ptr, *kend = pack.ptr + pack.len, *pk = NULL;
				size_t pkl = 0;
				struct jscan_val pv;
				while (jscan_obj_next(&kp, kend, &pk, &pkl, &pv)) {
					if (jscan_key_eq(pk, pkl, "stickers") && pv.type == 'a') {
						const char *sp = pv.ptr, *send = pv.ptr + pv.len;
						struct jscan_val so;
						while (jscan_arr_next(&sp, send, &so)) {
							if (so.type != 'o') continue;
							struct ztd_sticker s;
							memset(&s, 0, sizeof(s));
							s.format_type = 1;
							const char *sop = so.ptr, *soend = so.ptr + so.len, *sk = NULL;
							size_t skl = 0;
							struct jscan_val sv;
							while (jscan_obj_next(&sop, soend, &sk, &skl, &sv)) {
								if (jscan_key_eq(sk, skl, "id")) jscan_str_unescape(&sv, s.id, sizeof(s.id));
								else if (jscan_key_eq(sk, skl, "name")) jscan_str_unescape(&sv, s.name, sizeof(s.name));
								else if (jscan_key_eq(sk, skl, "description")) jscan_str_unescape(&sv, s.description, sizeof(s.description));
								else if (jscan_key_eq(sk, skl, "format_type")) s.format_type = (int)jscan_i64(&sv, 1);
							}
							if (s.id[0]) store_upsert_sticker(&s);
						}
					}
				}
			}
		}
	}
	store_commit_tx();
	free(resp);
	return true;
}

static int parse_gif_array(const struct jscan_val *arr, struct ztd_gif_item *out, int max, int n) {
	if (!arr || arr->type != 'a') return n;
	const char *p = arr->ptr, *end = arr->ptr + arr->len;
	struct jscan_val o;
	while (n < max && jscan_arr_next(&p, end, &o)) {
		if (o.type != 'o') continue;
		struct ztd_gif_item *g = &out[n];
		memset(g, 0, sizeof(*g));
		char src[512] = "", gif_src[512] = "";
		const char *op = o.ptr, *oend = o.ptr + o.len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "title")) jscan_str_unescape(&v, g->title, sizeof(g->title));
			else if (jscan_key_eq(k, kl, "url")) jscan_str_unescape(&v, g->url, sizeof(g->url));
			else if (jscan_key_eq(k, kl, "src")) jscan_str_unescape(&v, src, sizeof(src));
			else if (jscan_key_eq(k, kl, "gif_src")) jscan_str_unescape(&v, gif_src, sizeof(gif_src));
			else if (jscan_key_eq(k, kl, "width")) g->width = (int)jscan_i64(&v, 0);
			else if (jscan_key_eq(k, kl, "height")) g->height = (int)jscan_i64(&v, 0);
		}
		if (!g->url[0]) snprintf(g->url, sizeof(g->url), "%s", gif_src[0] ? gif_src : src);
		snprintf(g->preview_url, sizeof(g->preview_url), "%s", src[0] ? src : gif_src);
		if (!g->preview_url[0]) snprintf(g->preview_url, sizeof(g->preview_url), "%s", g->url);
		if (g->url[0]) n++;
	}
	return n;
}

static int parse_gif_list(const char *resp, size_t rlen, struct ztd_gif_item *out, int max) {
	const char *p = jscan_ws(resp, resp + rlen), *end = resp + rlen;
	if (p >= end) return 0;
	if (*p == '[') {
		struct jscan_val arr = { p, (size_t)(end - p), 'a' };
		return parse_gif_array(&arr, out, max, 0);
	}
	if (*p != '{') return 0;
	int n = 0;
	struct jscan_val cats = {0};
	const char *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if ((jscan_key_eq(k, kl, "gifs") || jscan_key_eq(k, kl, "items") || jscan_key_eq(k, kl, "results")) && v.type == 'a') {
			if (n == 0) n = parse_gif_array(&v, out, max, n);
		} else if (jscan_key_eq(k, kl, "categories") && v.type == 'a') {
			cats = v;
		}
	}
	if (n < max && cats.ptr) {
		const char *cp = cats.ptr, *cend = cats.ptr + cats.len;
		struct jscan_val o;
		while (n < max && jscan_arr_next(&cp, cend, &o)) {
			if (o.type != 'o') continue;
			struct ztd_gif_item *g = &out[n];
			memset(g, 0, sizeof(*g));
			char src[512] = "";
			const char *op = o.ptr, *oend = o.ptr + o.len, *ok = NULL;
			size_t okl = 0;
			struct jscan_val ov;
			while (jscan_obj_next(&op, oend, &ok, &okl, &ov)) {
				if (jscan_key_eq(ok, okl, "name")) jscan_str_unescape(&ov, g->title, sizeof(g->title));
				else if (jscan_key_eq(ok, okl, "src")) jscan_str_unescape(&ov, src, sizeof(src));
			}
			snprintf(g->url, sizeof(g->url), "%s", src);
			snprintf(g->preview_url, sizeof(g->preview_url), "%s", src);
			if (g->url[0]) n++;
		}
	}
	return n;
}

int rest_fetch_gifs_trending(struct ztd_gif_item *out, int max) {
	if (!out || max <= 0) return 0;
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", "/gifs/trending?provider=tenor&media_format=gif&locale=en-US", "GET:/gifs/trending", NULL, true, &code, &rlen);
	if (!resp) return 0;
	int n = parse_gif_list(resp, rlen, out, max);
	free(resp);
	return n;
}

int rest_fetch_gifs_search(const char *query, struct ztd_gif_item *out, int max) {
	if (!query || !query[0] || !out || max <= 0) return 0;
	char enc[256], path[384];
	rest_url_encode(query, enc, sizeof(enc));
	snprintf(path, sizeof(path), "/gifs/search?q=%s&provider=tenor&media_format=gif&locale=en-US", enc);
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", path, "GET:/gifs/search", NULL, true, &code, &rlen);
	if (!resp) return 0;
	int n = parse_gif_list(resp, rlen, out, max);
	free(resp);
	return n;
}

struct put_ctx {
	FILE *f;
	int idx;
	void (*cb)(int idx, double pct);
};

static size_t put_read_cb(char *buf, size_t size, size_t nmemb, void *ud) {
	struct put_ctx *ctx = ud;
	return fread(buf, size, nmemb, ctx->f);
}

static int put_xfer_cb(void *ud, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow) {
	(void)dltotal; (void)dlnow;
	struct put_ctx *ctx = ud;
	if (ctx->cb && ultotal > 0) ctx->cb(ctx->idx, (double)ulnow / (double)ultotal);
	return 0;
}

bool rest_upload_attachments_and_send(const char *channel_id, const char *content, const char *reply_to_id,
	int flags, struct ztd_pending_upload *atts, int n_atts, void (*progress_cb)(int idx, double pct), char *err_out, size_t err_n) {
	if (err_out && err_n > 0) err_out[0] = '\0';
	if (!channel_id || !channel_id[0] || !atts || n_atts <= 0) return false;
	size_t bcap = 256 + (size_t)n_atts * 384;
	char *req = malloc(bcap);
	if (!req) return false;
	size_t pos = 0;
	pos = rjson_append_raw(req, bcap, pos, "{\"files\":[");
	for (int i = 0; i < n_atts; i++) {
		if (i > 0) pos = rjson_append_raw(req, bcap, pos, ",");
		char h[48];
		snprintf(h, sizeof(h), "{\"id\":%d,\"filename\":", i);
		pos = rjson_append_raw(req, bcap, pos, h);
		pos = rjson_append_str(req, bcap, pos, atts[i].filename);
		snprintf(h, sizeof(h), ",\"file_size\":%lld,\"is_clip\":false}", (long long)atts[i].size);
		pos = rjson_append_raw(req, bcap, pos, h);
	}
	pos = rjson_append_raw(req, bcap, pos, "]}");
	char path[128], route[96];
	snprintf(path, sizeof(path), "/channels/%s/attachments", channel_id);
	snprintf(route, sizeof(route), "POST:/channels/%s/attachments", channel_id);
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request_err("POST", path, route, req, true, &code, &rlen, err_out, err_n);
	free(req);
	if (!resp) return false;

	int got_slots = 0;
	const char *p = resp, *end = resp + rlen, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "attachments") && v.type == 'a') {
			const char *ap = v.ptr, *aend = v.ptr + v.len;
			struct jscan_val ao;
			while (got_slots < n_atts && jscan_arr_next(&ap, aend, &ao)) {
				if (ao.type != 'o') continue;
				const char *op = ao.ptr, *oend = ao.ptr + ao.len, *ak = NULL;
				size_t akl = 0;
				struct jscan_val av;
				while (jscan_obj_next(&op, oend, &ak, &akl, &av)) {
					if (jscan_key_eq(ak, akl, "upload_url")) jscan_str_unescape(&av, atts[got_slots].upload_url, sizeof(atts[got_slots].upload_url));
					else if (jscan_key_eq(ak, akl, "upload_filename")) jscan_str_unescape(&av, atts[got_slots].uploaded_filename, sizeof(atts[got_slots].uploaded_filename));
				}
				got_slots++;
			}
		}
	}
	free(resp);
	if (got_slots < n_atts) {
		if (err_out && err_n > 0) snprintf(err_out, err_n, "No upload slots returned");
		return false;
	}

	for (int i = 0; i < n_atts; i++) {
		FILE *f = fopen(atts[i].local_path, "rb");
		if (!f) {
			if (err_out && err_n > 0) snprintf(err_out, err_n, "Cannot open file");
			return false;
		}
		CURL *c = get_thread_curl();
		if (!c) { fclose(f); return false; }
		curl_easy_reset(c);
		struct put_ctx ctx = { f, i, progress_cb };
		struct mem_buf mb = { NULL, 0, 0 };
		struct curl_slist *hdr = NULL;
		char ct[160];
		snprintf(ct, sizeof(ct), "Content-Type: %s", atts[i].content_type[0] ? atts[i].content_type : "application/octet-stream");
		hdr = curl_slist_append(hdr, ct);
		if (g_curl_share) curl_easy_setopt(c, CURLOPT_SHARE, g_curl_share);
		curl_easy_setopt(c, CURLOPT_URL, atts[i].upload_url);
		curl_easy_setopt(c, CURLOPT_UPLOAD, 1L);
		curl_easy_setopt(c, CURLOPT_READFUNCTION, put_read_cb);
		curl_easy_setopt(c, CURLOPT_READDATA, &ctx);
		curl_easy_setopt(c, CURLOPT_INFILESIZE_LARGE, (curl_off_t)atts[i].size);
		curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
		curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_cb);
		curl_easy_setopt(c, CURLOPT_WRITEDATA, &mb);
		curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
		curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, put_xfer_cb);
		curl_easy_setopt(c, CURLOPT_XFERINFODATA, &ctx);
		curl_easy_setopt(c, CURLOPT_TIMEOUT, 180L);
		CURLcode rc = curl_easy_perform(c);
		long hcode = 0;
		curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &hcode);
		curl_slist_free_all(hdr);
		fclose(f);
		if (rc != CURLE_OK || hcode < 200 || hcode >= 300) {
			fprintf(stderr, "[ztdiscord:upload] PUT %s -> HTTP %ld (rc=%d) body=%.300s\n",
				atts[i].filename, hcode, (int)rc, mb.data ? mb.data : curl_easy_strerror(rc));
			if (err_out && err_n > 0) snprintf(err_out, err_n, "Upload PUT HTTP %ld", hcode);
			free(mb.data);
			return false;
		}
		free(mb.data);
		if (progress_cb) progress_cb(i, 1.0);
	}
	bool sent = rest_send_message_ex(channel_id, content, reply_to_id, flags, atts, n_atts, NULL, 0);
	if (!sent && err_out && err_n > 0 && !err_out[0]) snprintf(err_out, err_n, "Message send failed");
	return sent;
}

void rest_send_sticker_async(const char *channel_id, const char *sticker_id, const char *reply_to_id) {
	enqueue_simple(RJ_STICKER, channel_id, reply_to_id, sticker_id);
}

void rest_reaction_async(const char *channel_id, const char *msg_id, const char *emoji_name, const char *emoji_id, int animated, bool burst, bool add) {
	struct rest_job j;
	memset(&j, 0, sizeof(j));
	j.kind = RJ_REACTION;
	snprintf(j.ch, sizeof(j.ch), "%.31s", channel_id ? channel_id : "");
	snprintf(j.mid, sizeof(j.mid), "%.31s", msg_id ? msg_id : "");
	snprintf(j.val, sizeof(j.val), "%.63s", emoji_name ? emoji_name : "");
	snprintf(j.eid, sizeof(j.eid), "%.31s", emoji_id ? emoji_id : "");
	j.animated = animated;
	j.burst = burst;
	j.add = add;
	enqueue_job(&j);
}
