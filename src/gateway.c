#include "ztdiscord.h"

#include <malloc.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <curl/curl.h>
#include <zlib.h>

#define GW_ZBUF_INIT 65536
#define GW_OBUF_INIT 262144
#define GW_SHRINK_THRESHOLD 262144
#define GW_SEQ_SAVE_MS 30000
#define JSCAN_MAX_DEPTH 64

static _Atomic bool g_gw_stop = false;
static _Atomic bool g_gw_connected = false;
static _Atomic int64_t g_gw_seq = 0;
static bool g_gw_running = false;
static pthread_t g_gw_thread;
static uint64_t g_last_pres_wake = 0;
static uint64_t g_last_typing_wake = 0;
static uint64_t g_last_msg_wake = 0;
static uint64_t g_last_seq_save_ms = 0;

static pthread_mutex_t g_pres_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_pres_dirty = false;
static char g_pres_status[24];
static char g_pres_custom[160];

const char *jscan_ws(const char *p, const char *end) {
	while (p < end) {
		char c = *p;
		if (c == ' ' || c == '\t' || c == '\r' || c == '\n') p++;
		else break;
	}
	return p;
}

static const char *jscan_skip_str(const char *p, const char *end) {
	if (p >= end || *p != '"') return p;
	p++;
	while (p < end) {
		char c = *p++;
		if (c == '"') return p;
		if (c == '\\' && p < end) p++;
	}
	return end;
}

const char *jscan_skip(const char *p, const char *end) {
	p = jscan_ws(p, end);
	if (p >= end) return p;
	char c = *p;
	if (c == '"') return jscan_skip_str(p, end);
	if (c == '{' || c == '[') {
		char stack[JSCAN_MAX_DEPTH];
		int sp = 0;
		stack[sp++] = (c == '{') ? '}' : ']';
		p++;
		while (p < end && sp > 0) {
			char ch = *p;
			if (ch == '"') {
				p = jscan_skip_str(p, end);
			} else if (ch == '{' || ch == '[') {
				if (sp >= JSCAN_MAX_DEPTH) return end;
				stack[sp++] = (ch == '{') ? '}' : ']';
				p++;
			} else if (ch == '}' || ch == ']') {
				if (stack[sp - 1] == ch) sp--;
				p++;
			} else {
				p++;
			}
		}
		return p;
	}
	while (p < end) {
		char ch = *p;
		if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' ||
		    ch == ',' || ch == '}' || ch == ']' || ch == ':') break;
		p++;
	}
	return p;
}

static char jscan_val_type(char c) {
	if (c == '"') return 's';
	if (c == '{') return 'o';
	if (c == '[') return 'a';
	if (c == 't' || c == 'f') return 'b';
	if (c == 'n') return 'n';
	return 'd';
}

bool jscan_obj_next(const char **p, const char *end, const char **key_out, size_t *klen_out, struct jscan_val *val_out) {
	if (!p || !*p || *p >= end) return false;
	const char *cur = jscan_ws(*p, end);
	if (cur >= end) { *p = cur; return false; }
	if (*cur == '{') {
		cur = jscan_ws(cur + 1, end);
	} else if (*cur == ',') {
		cur = jscan_ws(cur + 1, end);
	}
	if (cur >= end || *cur == '}') {
		if (cur < end && *cur == '}') cur++;
		*p = cur;
		return false;
	}
	if (*cur != '"') {
		*p = end;
		return false;
	}
	const char *kstart = cur + 1;
	const char *k_after = jscan_skip_str(cur, end);
	if (k_after <= kstart) { *p = end; return false; }
	size_t klen = (size_t)((k_after - kstart) - (k_after[-1] == '"' ? 1 : 0));
	cur = jscan_ws(k_after, end);
	if (cur >= end || *cur != ':') { *p = end; return false; }
	cur = jscan_ws(cur + 1, end);
	if (cur >= end) { *p = end; return false; }
	char type = jscan_val_type(*cur);
	const char *vend = jscan_skip(cur, end);
	if (vend <= cur) { *p = end; return false; }
	if (key_out) *key_out = kstart;
	if (klen_out) *klen_out = klen;
	if (val_out) {
		val_out->ptr = cur;
		val_out->len = (size_t)(vend - cur);
		val_out->type = type;
	}
	*p = vend;
	return true;
}

bool jscan_arr_next(const char **p, const char *end, struct jscan_val *val_out) {
	if (!p || !*p || *p >= end) return false;
	const char *cur = jscan_ws(*p, end);
	if (cur >= end) { *p = cur; return false; }
	if (*cur == '[') {
		cur = jscan_ws(cur + 1, end);
	} else if (*cur == ',') {
		cur = jscan_ws(cur + 1, end);
	}
	if (cur >= end || *cur == ']') {
		if (cur < end && *cur == ']') cur++;
		*p = cur;
		return false;
	}
	char type = jscan_val_type(*cur);
	const char *vend = jscan_skip(cur, end);
	if (vend <= cur) { *p = end; return false; }
	if (val_out) {
		val_out->ptr = cur;
		val_out->len = (size_t)(vend - cur);
		val_out->type = type;
	}
	*p = vend;
	return true;
}

static int hex_val(char c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static bool parse_hex4(const char *p, uint32_t *out) {
	uint32_t v = 0;
	for (int i = 0; i < 4; i++) {
		int d = hex_val(p[i]);
		if (d < 0) return false;
		v = (v << 4) | (uint32_t)d;
	}
	*out = v;
	return true;
}

static size_t encode_utf8(uint32_t cp, char out[4]) {
	if (cp <= 0x7Fu) {
		out[0] = (char)cp;
		return 1;
	}
	if (cp <= 0x7FFu) {
		out[0] = (char)(0xC0u | (cp >> 6));
		out[1] = (char)(0x80u | (cp & 0x3Fu));
		return 2;
	}
	if (cp <= 0xFFFFu) {
		out[0] = (char)(0xE0u | (cp >> 12));
		out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
		out[2] = (char)(0x80u | (cp & 0x3Fu));
		return 3;
	}
	if (cp <= 0x10FFFFu) {
		out[0] = (char)(0xF0u | (cp >> 18));
		out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
		out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
		out[3] = (char)(0x80u | (cp & 0x3Fu));
		return 4;
	}
	return 0;
}

size_t jscan_str_unescape(const struct jscan_val *v, char *out, size_t cap) {
	if (!out || cap == 0) return 0;
	out[0] = '\0';
	if (!v || v->type != 's' || !v->ptr || v->len < 2 || v->ptr[0] != '"') return 0;
	const char *p = v->ptr + 1;
	const char *end = v->ptr + v->len;
	if (end[-1] == '"') end--;
	size_t pos = 0;
	while (p < end && pos + 1 < cap) {
		unsigned char c = (unsigned char)*p++;
		if (c == '\\' && p < end) {
			unsigned char e = (unsigned char)*p++;
			if (e == '"' || e == '\\' || e == '/') out[pos++] = (char)e;
			else if (e == 'b') out[pos++] = '\b';
			else if (e == 'f') out[pos++] = '\f';
			else if (e == 'n') out[pos++] = '\n';
			else if (e == 'r') out[pos++] = '\r';
			else if (e == 't') out[pos++] = '\t';
			else if (e == 'u' && (size_t)(end - p) >= 4) {
				uint32_t cp = 0;
				if (!parse_hex4(p, &cp)) continue;
				p += 4;
				if (cp >= 0xD800u && cp <= 0xDBFFu && (size_t)(end - p) >= 6 && p[0] == '\\' && p[1] == 'u') {
					uint32_t low = 0;
					if (parse_hex4(p + 2, &low) && low >= 0xDC00u && low <= 0xDFFFu) {
						cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
						p += 6;
					}
				}
				char u8[4];
				size_t un = encode_utf8(cp, u8);
				if (un == 0) continue;
				if (pos + un >= cap) break;
				memcpy(out + pos, u8, un);
				pos += un;
			} else {
				out[pos++] = (char)e;
			}
		} else {
			out[pos++] = (char)c;
		}
	}
	out[pos] = '\0';
	return pos;
}

int64_t jscan_i64(const struct jscan_val *v, int64_t def) {
	if (!v || !v->ptr || v->len == 0) return def;
	if (v->type != 'd' && v->type != 's') return def;
	char buf[64];
	const char *p = v->ptr;
	size_t n = v->len;
	if (v->type == 's') {
		if (n < 2) return def;
		p++;
		n -= (p[n - 2] == '"') ? 2 : 1;
	}
	if (n == 0 || n >= sizeof(buf)) return def;
	memcpy(buf, p, n);
	buf[n] = '\0';
	char *ep = NULL;
	long long val = strtoll(buf, &ep, 10);
	if (ep == buf) return def;
	return (int64_t)val;
}

double jscan_f64(const struct jscan_val *v, double def) {
	if (!v || !v->ptr || v->len == 0 || v->type != 'd') return def;
	char buf[64];
	size_t n = v->len;
	if (n >= sizeof(buf)) n = sizeof(buf) - 1;
	memcpy(buf, v->ptr, n);
	buf[n] = '\0';
	char *ep = NULL;
	double val = strtod(buf, &ep);
	if (ep == buf) return def;
	return val;
}

bool jscan_bool(const struct jscan_val *v, bool def) {
	if (!v || !v->ptr || v->len == 0) return def;
	if (v->type == 'b') return v->ptr[0] == 't';
	if (v->type == 'd') return jscan_i64(v, 0) != 0;
	return def;
}

size_t jscan_raw_copy(const struct jscan_val *v, char *out, size_t cap) {
	if (!out || cap == 0) return 0;
	out[0] = '\0';
	if (!v || !v->ptr || v->len == 0 || v->len >= cap) return 0;
	memcpy(out, v->ptr, v->len);
	out[v->len] = '\0';
	return v->len;
}

static size_t json_append_str(char *dst, size_t cap, size_t pos, const char *s) {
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

static size_t json_append_raw(char *dst, size_t cap, size_t pos, const char *lit) {
	size_t n = strlen(lit);
	if (pos + n >= cap) return pos;
	memcpy(dst + pos, lit, n);
	pos += n;
	dst[pos] = '\0';
	return pos;
}

static void set_gw_connected(bool connected) {
	atomic_store_explicit(&g_gw_connected, connected, memory_order_release);
	__atomic_store_n(&g_app.gateway_connected, connected, __ATOMIC_RELEASE);
}

static void persist_seq_deferred(int64_t seq, bool force) {
	uint64_t now = platform_now_ms();
	if (!force && now - g_last_seq_save_ms < GW_SEQ_SAVE_MS) return;
	g_last_seq_save_ms = now;
	struct ztd_config cfg = config_snapshot();
	cfg.seq = seq;
	config_set(&cfg);
	async_config_save_deferred();
}

static bool ws_send_json(CURL *curl, const char *json) {
	size_t sent = 0;
	size_t len = strlen(json);
	return curl_ws_send(curl, json, len, &sent, 0, CURLWS_TEXT) == CURLE_OK && sent == len;
}

void gateway_send_presence(const char *status, const char *custom_text) {
	pthread_mutex_lock(&g_pres_lock);
	snprintf(g_pres_status, sizeof(g_pres_status), "%s", status && status[0] ? status : "online");
	snprintf(g_pres_custom, sizeof(g_pres_custom), "%s", custom_text ? custom_text : "");
	g_pres_dirty = true;
	pthread_mutex_unlock(&g_pres_lock);
}

static void flush_pending_presence(CURL *curl) {
	bool send = false;
	char st[24], cs[160];
	pthread_mutex_lock(&g_pres_lock);
	if (g_pres_dirty) {
		g_pres_dirty = false;
		snprintf(st, sizeof(st), "%s", g_pres_status);
		snprintf(cs, sizeof(cs), "%s", g_pres_custom);
		send = true;
	}
	pthread_mutex_unlock(&g_pres_lock);
	if (!send) return;
	char buf[1024];
	size_t p = 0;
	p = json_append_raw(buf, sizeof(buf), p, "{\"op\":3,\"d\":{\"since\":0,\"status\":");
	p = json_append_str(buf, sizeof(buf), p, st);
	p = json_append_raw(buf, sizeof(buf), p, strcmp(st, "idle") == 0 ? ",\"afk\":true,\"activities\":[" : ",\"afk\":false,\"activities\":[");
	if (cs[0]) {
		p = json_append_raw(buf, sizeof(buf), p, "{\"name\":\"Custom Status\",\"type\":4,\"state\":");
		p = json_append_str(buf, sizeof(buf), p, cs);
		p = json_append_raw(buf, sizeof(buf), p, "}");
	}
	p = json_append_raw(buf, sizeof(buf), p, "]}}");
	ws_send_json(curl, buf);
}

static void send_heartbeat(CURL *curl, int64_t seq) {
	char buf[64];
	if (seq > 0) snprintf(buf, sizeof(buf), "{\"op\":1,\"d\":%lld}", (long long)seq);
	else snprintf(buf, sizeof(buf), "{\"op\":1,\"d\":null}");
	ws_send_json(curl, buf);
}

static void send_identify(CURL *curl, const char *token) {
	char buf[1536];
	size_t p = 0;
	p = json_append_raw(buf, sizeof(buf), p, "{\"op\":2,\"d\":{\"token\":");
	p = json_append_str(buf, sizeof(buf), p, token);
	p = json_append_raw(buf, sizeof(buf), p,
		",\"capabilities\":30717,\"properties\":{\"os\":\"Linux\",\"browser\":\"Chrome\",\"device\":\"\","
		"\"system_locale\":\"en-US\",\"browser_user_agent\":");
	p = json_append_str(buf, sizeof(buf), p, ZTD_WEB_UA);
	p = json_append_raw(buf, sizeof(buf), p,
		",\"browser_version\":\"131.0.0.0\",\"release_channel\":\"stable\",\"client_build_number\":358000},"
		"\"compress\":false}}");
	ws_send_json(curl, buf);
}

static void send_resume(CURL *curl, const char *token, const char *session_id, int64_t seq) {
	char buf[768];
	size_t p = 0;
	p = json_append_raw(buf, sizeof(buf), p, "{\"op\":6,\"d\":{\"token\":");
	p = json_append_str(buf, sizeof(buf), p, token);
	p = json_append_raw(buf, sizeof(buf), p, ",\"session_id\":");
	p = json_append_str(buf, sizeof(buf), p, session_id);
	char sbuf[48];
	snprintf(sbuf, sizeof(sbuf), ",\"seq\":%lld}}", (long long)seq);
	p = json_append_raw(buf, sizeof(buf), p, sbuf);
	ws_send_json(curl, buf);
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
		pos = json_append_raw(out, cap, pos, "{\"id\":");
		pos = json_append_str(out, cap, pos, id);
		pos = json_append_raw(out, cap, pos, ",\"filename\":");
		pos = json_append_str(out, cap, pos, fn);
		if (ct[0]) {
			pos = json_append_raw(out, cap, pos, ",\"content_type\":");
			pos = json_append_str(out, cap, pos, ct);
		}
		pos = json_append_raw(out, cap, pos, ",\"url\":");
		pos = json_append_str(out, cap, pos, url);
		if (pu[0]) {
			pos = json_append_raw(out, cap, pos, ",\"proxy_url\":");
			pos = json_append_str(out, cap, pos, pu);
		}
		char nbuf[64];
		if (has_sz) { snprintf(nbuf, sizeof(nbuf), ",\"size\":%lld", (long long)sz); pos = json_append_raw(out, cap, pos, nbuf); }
		if (has_w) { snprintf(nbuf, sizeof(nbuf), ",\"width\":%d", w); pos = json_append_raw(out, cap, pos, nbuf); }
		if (has_h) { snprintf(nbuf, sizeof(nbuf), ",\"height\":%d", h); pos = json_append_raw(out, cap, pos, nbuf); }
		if (has_dur) { snprintf(nbuf, sizeof(nbuf), ",\"duration_secs\":%.3f", dur); pos = json_append_raw(out, cap, pos, nbuf); }
		if (wf[0]) {
			pos = json_append_raw(out, cap, pos, ",\"waveform\":");
			pos = json_append_str(out, cap, pos, wf);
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
	if (count == 0) {
		out[0] = '\0';
		return;
	}
	if (pos + 1 < cap) {
		out[pos++] = ']';
		out[pos] = '\0';
	} else {
		out[0] = '\0';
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

static void parse_clan_tag_slice(const struct jscan_val *pg, char *tag, size_t tag_n) {
	if (!pg || pg->type != 'o') return;
	const char *p = pg->ptr, *end = pg->ptr + pg->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "tag")) {
			char tmp[32];
			jscan_str_unescape(&v, tmp, sizeof(tmp));
			if (tmp[0]) snprintf(tag, tag_n, "%s", tmp);
		}
	}
}

static void parse_channel_slice(const struct jscan_val *co, struct ztd_channel *c) {
	const char *p = co->ptr, *end = co->ptr + co->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, c->id, sizeof(c->id));
		else if (jscan_key_eq(k, kl, "guild_id")) jscan_str_unescape(&v, c->guild_id, sizeof(c->guild_id));
		else if (jscan_key_eq(k, kl, "parent_id")) jscan_str_unescape(&v, c->parent_id, sizeof(c->parent_id));
		else if (jscan_key_eq(k, kl, "type")) c->type = (int)jscan_i64(&v, c->type);
		else if (jscan_key_eq(k, kl, "name")) jscan_str_unescape(&v, c->name, sizeof(c->name));
		else if (jscan_key_eq(k, kl, "topic")) jscan_str_unescape(&v, c->topic, sizeof(c->topic));
		else if (jscan_key_eq(k, kl, "position")) c->position = (int)jscan_i64(&v, c->position);
		else if (jscan_key_eq(k, kl, "last_message_id")) jscan_str_unescape(&v, c->last_message_id, sizeof(c->last_message_id));
		else if (jscan_key_eq(k, kl, "recipients") && v.type == 'a') {
			const char *rp = v.ptr, *rend = v.ptr + v.len;
			struct jscan_val r0;
			if (jscan_arr_next(&rp, rend, &r0) && r0.type == 'o') {
				char un[96] = "", gn[96] = "";
				parse_user_slice(&r0, c->recipient_id, sizeof(c->recipient_id),
					un, sizeof(un), gn, sizeof(gn), c->recipient_avatar, sizeof(c->recipient_avatar));
				display_name_pick(gn, un, c->recipient_name, sizeof(c->recipient_name));
			}
		}
	}
	if (!c->name[0] && c->recipient_name[0]) snprintf(c->name, sizeof(c->name), "%s", c->recipient_name);
	c->updated_at = (int64_t)snowflake_to_u64(c->last_message_id);
}

static void parse_emoji_slice(const struct jscan_val *eo, struct ztd_emoji *e) {
	const char *p = eo->ptr, *end = eo->ptr + eo->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, e->id, sizeof(e->id));
		else if (jscan_key_eq(k, kl, "name")) jscan_str_unescape(&v, e->name, sizeof(e->name));
		else if (jscan_key_eq(k, kl, "animated")) e->animated = jscan_bool(&v, false) ? 1 : 0;
	}
}

static void parse_sticker_slice(const struct jscan_val *so, struct ztd_sticker *s) {
	s->format_type = 1;
	const char *p = so->ptr, *end = so->ptr + so->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, s->id, sizeof(s->id));
		else if (jscan_key_eq(k, kl, "name")) jscan_str_unescape(&v, s->name, sizeof(s->name));
		else if (jscan_key_eq(k, kl, "description")) jscan_str_unescape(&v, s->description, sizeof(s->description));
		else if (jscan_key_eq(k, kl, "format_type")) s->format_type = (int)jscan_i64(&v, 1);
	}
}

static void ingest_guild_slice(const struct jscan_val *go, int pos) {
	if (!go || go->type != 'o') return;
	struct ztd_guild g;
	memset(&g, 0, sizeof(g));
	g.position = pos;
	char pname[128] = "", picon[96] = "";
	struct jscan_val chs = {0}, ems = {0}, stks = {0};

	const char *p = go->ptr, *end = go->ptr + go->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, g.id, sizeof(g.id));
		else if (jscan_key_eq(k, kl, "name")) jscan_str_unescape(&v, g.name, sizeof(g.name));
		else if (jscan_key_eq(k, kl, "icon")) jscan_str_unescape(&v, g.icon, sizeof(g.icon));
		else if (jscan_key_eq(k, kl, "properties") && v.type == 'o') {
			const char *pp = v.ptr, *pend = v.ptr + v.len, *pk = NULL;
			size_t pkl = 0;
			struct jscan_val pv;
			while (jscan_obj_next(&pp, pend, &pk, &pkl, &pv)) {
				if (jscan_key_eq(pk, pkl, "name")) jscan_str_unescape(&pv, pname, sizeof(pname));
				else if (jscan_key_eq(pk, pkl, "icon")) jscan_str_unescape(&pv, picon, sizeof(picon));
			}
		} else if (jscan_key_eq(k, kl, "channels") && v.type == 'a') chs = v;
		else if (jscan_key_eq(k, kl, "emojis") && v.type == 'a') ems = v;
		else if (jscan_key_eq(k, kl, "stickers") && v.type == 'a') stks = v;
	}
	if (!g.name[0] && pname[0]) snprintf(g.name, sizeof(g.name), "%s", pname);
	if (!g.icon[0] && picon[0]) snprintf(g.icon, sizeof(g.icon), "%s", picon);
	if (!g.id[0]) return;
	store_upsert_guild(&g);

	if (chs.ptr) {
		const char *cp = chs.ptr, *cend = chs.ptr + chs.len;
		struct jscan_val co;
		while (jscan_arr_next(&cp, cend, &co)) {
			if (co.type != 'o') continue;
			struct ztd_channel c;
			memset(&c, 0, sizeof(c));
			snprintf(c.guild_id, sizeof(c.guild_id), "%s", g.id);
			parse_channel_slice(&co, &c);
			if (c.id[0]) store_upsert_channel(&c);
		}
	}
	if (ems.ptr) {
		const char *ep = ems.ptr, *eend = ems.ptr + ems.len;
		struct jscan_val eo;
		while (jscan_arr_next(&ep, eend, &eo)) {
			if (eo.type != 'o') continue;
			struct ztd_emoji e;
			memset(&e, 0, sizeof(e));
			snprintf(e.guild_id, sizeof(e.guild_id), "%s", g.id);
			parse_emoji_slice(&eo, &e);
			if (e.id[0]) store_upsert_emoji(&e);
		}
	}
	if (stks.ptr) {
		const char *sp = stks.ptr, *send = stks.ptr + stks.len;
		struct jscan_val so;
		while (jscan_arr_next(&sp, send, &so)) {
			if (so.type != 'o') continue;
			struct ztd_sticker s;
			memset(&s, 0, sizeof(s));
			snprintf(s.guild_id, sizeof(s.guild_id), "%s", g.id);
			parse_sticker_slice(&so, &s);
			if (s.id[0]) store_upsert_sticker(&s);
		}
	}
}

static void ingest_ready_slice(const struct jscan_val *d) {
	if (!d || d->type != 'o') return;
	store_begin_tx();
	struct ztd_config cfg = config_snapshot();
	bool saw_user = false;
	const char *p = d->ptr, *end = d->ptr + d->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "session_id")) {
			jscan_str_unescape(&v, cfg.session_id, sizeof(cfg.session_id));
		} else if (jscan_key_eq(k, kl, "resume_gateway_url")) {
			jscan_str_unescape(&v, cfg.resume_url, sizeof(cfg.resume_url));
		} else if (jscan_key_eq(k, kl, "user") && v.type == 'o') {
			saw_user = true;
			const char *up = v.ptr, *uend = v.ptr + v.len, *uk = NULL;
			size_t ukl = 0;
			struct jscan_val uv;
			while (jscan_obj_next(&up, uend, &uk, &ukl, &uv)) {
				if (jscan_key_eq(uk, ukl, "id")) jscan_str_unescape(&uv, cfg.user_id, sizeof(cfg.user_id));
				else if (jscan_key_eq(uk, ukl, "username")) jscan_str_unescape(&uv, cfg.username, sizeof(cfg.username));
				else if (jscan_key_eq(uk, ukl, "global_name")) jscan_str_unescape(&uv, cfg.global_name, sizeof(cfg.global_name));
				else if (jscan_key_eq(uk, ukl, "avatar")) jscan_str_unescape(&uv, cfg.avatar, sizeof(cfg.avatar));
				else if (jscan_key_eq(uk, ukl, "premium_type")) cfg.premium_type = (int)jscan_i64(&uv, cfg.premium_type);
				else if ((jscan_key_eq(uk, ukl, "primary_guild") || jscan_key_eq(uk, ukl, "clan")) && uv.type == 'o') {
					parse_clan_tag_slice(&uv, cfg.clan_tag, sizeof(cfg.clan_tag));
				}
			}
		} else if (jscan_key_eq(k, kl, "user_settings") && v.type == 'o') {
			const char *sp = v.ptr, *send = v.ptr + v.len, *sk = NULL;
			size_t skl = 0;
			struct jscan_val sv;
			while (jscan_obj_next(&sp, send, &sk, &skl, &sv)) {
				if (jscan_key_eq(sk, skl, "status")) {
					char st[24];
					jscan_str_unescape(&sv, st, sizeof(st));
					if (st[0]) snprintf(cfg.status, sizeof(cfg.status), "%s", st);
				} else if (jscan_key_eq(sk, skl, "custom_status") && sv.type == 'o') {
					const char *cp = sv.ptr, *cend = sv.ptr + sv.len, *ck = NULL;
					size_t ckl = 0;
					struct jscan_val cv;
					while (jscan_obj_next(&cp, cend, &ck, &ckl, &cv)) {
						if (jscan_key_eq(ck, ckl, "text")) jscan_str_unescape(&cv, cfg.custom_status, sizeof(cfg.custom_status));
					}
				}
			}
		} else if (jscan_key_eq(k, kl, "guilds") && v.type == 'a') {
			const char *gp = v.ptr, *gend = v.ptr + v.len;
			struct jscan_val go;
			int pos = 0;
			while (jscan_arr_next(&gp, gend, &go)) {
				ingest_guild_slice(&go, pos++);
			}
		} else if (jscan_key_eq(k, kl, "private_channels") && v.type == 'a') {
			const char *cp = v.ptr, *cend = v.ptr + v.len;
			struct jscan_val co;
			while (jscan_arr_next(&cp, cend, &co)) {
				if (co.type != 'o') continue;
				struct ztd_channel c;
				memset(&c, 0, sizeof(c));
				c.type = 1;
				parse_channel_slice(&co, &c);
				if (c.id[0]) store_upsert_channel(&c);
			}
		} else if (jscan_key_eq(k, kl, "relationships") && v.type == 'a') {
			const char *rp = v.ptr, *rend = v.ptr + v.len;
			struct jscan_val ro;
			while (jscan_arr_next(&rp, rend, &ro)) {
				if (ro.type != 'o') continue;
				int rtype = 0;
				struct jscan_val ju = {0};
				const char *op = ro.ptr, *oend = ro.ptr + ro.len, *rk = NULL;
				size_t rkl = 0;
				struct jscan_val rv;
				while (jscan_obj_next(&op, oend, &rk, &rkl, &rv)) {
					if (jscan_key_eq(rk, rkl, "type")) rtype = (int)jscan_i64(&rv, 0);
					else if (jscan_key_eq(rk, rkl, "user") && rv.type == 'o') ju = rv;
				}
				if (rtype != 1 || !ju.ptr) continue;
				struct ztd_user u;
				memset(&u, 0, sizeof(u));
				parse_user_slice(&ju, u.id, sizeof(u.id), u.username, sizeof(u.username),
					u.global_name, sizeof(u.global_name), u.avatar, sizeof(u.avatar));
				u.is_friend = 1;
				if (u.id[0]) store_upsert_user(&u);
			}
		} else if (jscan_key_eq(k, kl, "presences") && v.type == 'a') {
			const char *pp = v.ptr, *pend = v.ptr + v.len;
			struct jscan_val po;
			while (jscan_arr_next(&pp, pend, &po)) {
				if (po.type != 'o') continue;
				struct ztd_user u;
				memset(&u, 0, sizeof(u));
				const char *op = po.ptr, *oend = po.ptr + po.len, *pk = NULL;
				size_t pkl = 0;
				struct jscan_val pv;
				while (jscan_obj_next(&op, oend, &pk, &pkl, &pv)) {
					if (jscan_key_eq(pk, pkl, "status")) jscan_str_unescape(&pv, u.status, sizeof(u.status));
					else if (jscan_key_eq(pk, pkl, "user") && pv.type == 'o') {
						parse_user_slice(&pv, u.id, sizeof(u.id), NULL, 0, NULL, 0, NULL, 0);
					}
				}
				if (u.id[0]) store_upsert_user(&u);
			}
		}
	}
	if (saw_user && cfg.user_id[0]) {
		struct ztd_user u;
		memset(&u, 0, sizeof(u));
		snprintf(u.id, sizeof(u.id), "%s", cfg.user_id);
		snprintf(u.username, sizeof(u.username), "%s", cfg.username);
		snprintf(u.global_name, sizeof(u.global_name), "%s", cfg.global_name);
		snprintf(u.avatar, sizeof(u.avatar), "%s", cfg.avatar);
		snprintf(u.status, sizeof(u.status), "%s", cfg.status[0] ? cfg.status : "online");
		store_upsert_user(&u);
	}
	config_set(&cfg);
	async_config_save_deferred();
	store_commit_tx();

	set_gw_connected(true);
	snprintf(g_app.gateway_status, sizeof(g_app.gateway_status), "connected");
	store_wake_ui();
}

static void extract_fallback_content(const struct jscan_val *snaps, const struct jscan_val *poll,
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
						if (qt[0]) { snprintf(out, n, "[Poll] %s", qt); return; }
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
			if (out[0]) return;
		}
	}
	if (comps && comps->type == 'a') {
		const char *p = comps->ptr, *end = comps->ptr + comps->len;
		struct jscan_val c0;
		if (jscan_arr_next(&p, end, &c0)) snprintf(out, n, "[Interactive message]");
	}
}

static void handle_dispatch(const char *t, const struct jscan_val *d) {
	if (!t || !t[0] || !d || !d->ptr) return;
	if (strcmp(t, "READY") == 0) {
		ingest_ready_slice(d);
		malloc_trim(0);
		return;
	}
	if (strcmp(t, "RESUMED") == 0) {
		set_gw_connected(true);
		snprintf(g_app.gateway_status, sizeof(g_app.gateway_status), "connected");
		store_wake_ui();
		return;
	}
	if (strcmp(t, "GUILD_CREATE") == 0) {
		store_begin_tx();
		ingest_guild_slice(d, 0);
		store_commit_tx();
		return;
	}
	if (strcmp(t, "MESSAGE_CREATE") == 0 && d->type == 'o') {
		struct ztd_message m;
		memset(&m, 0, sizeof(m));
		struct jscan_val snaps = {0}, poll = {0}, embeds = {0}, comps = {0}, mentions = {0};
		const char *p = d->ptr, *end = d->ptr + d->len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&p, end, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, m.id, sizeof(m.id));
			else if (jscan_key_eq(k, kl, "channel_id")) jscan_str_unescape(&v, m.channel_id, sizeof(m.channel_id));
			else if (jscan_key_eq(k, kl, "content")) jscan_str_unescape(&v, m.content, sizeof(m.content));
			else if (jscan_key_eq(k, kl, "timestamp")) jscan_str_unescape(&v, m.timestamp, sizeof(m.timestamp));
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
			else if (jscan_key_eq(k, kl, "mentions") && v.type == 'a') mentions = v;
		}
		if (!m.content[0]) extract_fallback_content(&snaps, &poll, &embeds, &comps, m.content, sizeof(m.content));
		m.snowflake = snowflake_to_u64(m.id);
		store_begin_tx();
		store_upsert_message(&m);
		struct ztd_config cfg = config_snapshot();
		bool is_me = (cfg.user_id[0] && strcmp(cfg.user_id, m.author_id) == 0);
		bool active = (strcmp(g_app.active_channel_id, m.channel_id) == 0);
		store_channel_touch_message(m.channel_id, m.id, (int64_t)m.snowflake, !is_me && !active);
		bool mentioned = false;
		if (!is_me && mentions.ptr && cfg.user_id[0]) {
			const char *mp = mentions.ptr, *mend = mentions.ptr + mentions.len;
			struct jscan_val mu;
			while (jscan_arr_next(&mp, mend, &mu)) {
				if (mu.type != 'o') continue;
				char mid[32] = "";
				parse_user_slice(&mu, mid, sizeof(mid), NULL, 0, NULL, 0, NULL, 0);
				if (strcmp(mid, cfg.user_id) == 0) { mentioned = true; break; }
			}
			if (mentioned) {
				struct ztd_mention mt;
				memset(&mt, 0, sizeof(mt));
				snprintf(mt.id, sizeof(mt.id), "%s", m.id);
				snprintf(mt.channel_id, sizeof(mt.channel_id), "%s", m.channel_id);
				snprintf(mt.author_name, sizeof(mt.author_name), "%s", m.author_name);
				snprintf(mt.content, sizeof(mt.content), "%s", m.content);
				snprintf(mt.timestamp, sizeof(mt.timestamp), "%s", m.timestamp);
				mt.read = active ? 1 : 0;
				store_upsert_mention(&mt);
			}
		}
		store_commit_tx();
		if (mentioned && !active) platform_notify(m.author_name, m.content, store_mentions_unread_count());
		if (active) {
			g_app.force_scroll_end = true;
			store_wake_ui();
		} else {
			uint64_t now = platform_now_ms();
			if (now - g_last_msg_wake >= 50) {
				g_last_msg_wake = now;
				store_wake_ui();
			}
		}
		return;
	}
	if (strcmp(t, "MESSAGE_UPDATE") == 0 && d->type == 'o') {
		char cid[32] = "", mid[32] = "", content[ZTD_MAX_MSG_TEXT] = "", edited[40] = "";
		const char *p = d->ptr, *end = d->ptr + d->len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&p, end, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "channel_id")) jscan_str_unescape(&v, cid, sizeof(cid));
			else if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, mid, sizeof(mid));
			else if (jscan_key_eq(k, kl, "content")) jscan_str_unescape(&v, content, sizeof(content));
			else if (jscan_key_eq(k, kl, "edited_timestamp")) jscan_str_unescape(&v, edited, sizeof(edited));
		}
		if (mid[0] && content[0]) {
			store_update_message_content(cid, mid, content, edited);
			store_wake_ui();
		}
		return;
	}
	if (strcmp(t, "MESSAGE_DELETE") == 0 && d->type == 'o') {
		char cid[32] = "", mid[32] = "";
		const char *p = d->ptr, *end = d->ptr + d->len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&p, end, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "channel_id")) jscan_str_unescape(&v, cid, sizeof(cid));
			else if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, mid, sizeof(mid));
		}
		store_delete_message(cid, mid);
		store_wake_ui();
		return;
	}
	if (strcmp(t, "TYPING_START") == 0 && d->type == 'o') {
		char cid[32] = "", uid[32] = "";
		const char *p = d->ptr, *end = d->ptr + d->len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&p, end, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "channel_id")) jscan_str_unescape(&v, cid, sizeof(cid));
			else if (jscan_key_eq(k, kl, "user_id")) jscan_str_unescape(&v, uid, sizeof(uid));
		}
		struct ztd_config cfg = config_snapshot();
		if (uid[0] && strcmp(uid, cfg.user_id) != 0) {
			struct ztd_user u;
			char name[96] = "Someone";
			if (store_get_user(uid, &u)) display_name_pick(u.global_name, u.username, name, sizeof(name));
			async_snap_notify_typing(cid, uid, name, platform_now_ms() + 8000);
			if (strcmp(g_app.active_channel_id, cid) == 0) {
				uint64_t now = platform_now_ms();
				if (now - g_last_typing_wake >= 120) {
					g_last_typing_wake = now;
					store_wake_ui();
				}
			}
		}
		return;
	}
	if ((strcmp(t, "MESSAGE_REACTION_ADD") == 0 || strcmp(t, "MESSAGE_REACTION_REMOVE") == 0) && d->type == 'o') {
		char cid[32] = "", mid[32] = "", uid[32] = "", en[64] = "", eid[32] = "";
		int anim = 0;
		bool burst = false;
		const char *p = d->ptr, *end = d->ptr + d->len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&p, end, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "channel_id")) jscan_str_unescape(&v, cid, sizeof(cid));
			else if (jscan_key_eq(k, kl, "message_id")) jscan_str_unescape(&v, mid, sizeof(mid));
			else if (jscan_key_eq(k, kl, "user_id")) jscan_str_unescape(&v, uid, sizeof(uid));
			else if (jscan_key_eq(k, kl, "burst")) burst = jscan_bool(&v, false);
			else if (jscan_key_eq(k, kl, "emoji") && v.type == 'o') {
				struct ztd_emoji e;
				memset(&e, 0, sizeof(e));
				parse_emoji_slice(&v, &e);
				snprintf(en, sizeof(en), "%s", e.name);
				snprintf(eid, sizeof(eid), "%s", e.id);
				anim = e.animated;
			}
		}
		struct ztd_config cfg = config_snapshot();
		bool is_me = (cfg.user_id[0] && strcmp(cfg.user_id, uid) == 0);
		if (strcmp(t, "MESSAGE_REACTION_ADD") == 0) store_reaction_add(cid, mid, en, eid, anim, burst, is_me);
		else store_reaction_remove(cid, mid, en, eid, burst, is_me);
		store_wake_ui();
		return;
	}
	if (strcmp(t, "MESSAGE_REACTION_REMOVE_ALL") == 0 && d->type == 'o') {
		char cid[32] = "", mid[32] = "";
		const char *p = d->ptr, *end = d->ptr + d->len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&p, end, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "channel_id")) jscan_str_unescape(&v, cid, sizeof(cid));
			else if (jscan_key_eq(k, kl, "message_id")) jscan_str_unescape(&v, mid, sizeof(mid));
		}
		store_reaction_remove_all(cid, mid);
		store_wake_ui();
		return;
	}
	if (strcmp(t, "MESSAGE_REACTION_REMOVE_EMOJI") == 0 && d->type == 'o') {
		char cid[32] = "", mid[32] = "", en[64] = "", eid[32] = "";
		bool has_em = false;
		const char *p = d->ptr, *end = d->ptr + d->len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&p, end, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "channel_id")) jscan_str_unescape(&v, cid, sizeof(cid));
			else if (jscan_key_eq(k, kl, "message_id")) jscan_str_unescape(&v, mid, sizeof(mid));
			else if (jscan_key_eq(k, kl, "emoji") && v.type == 'o') {
				struct ztd_emoji e;
				memset(&e, 0, sizeof(e));
				parse_emoji_slice(&v, &e);
				snprintf(en, sizeof(en), "%s", e.name);
				snprintf(eid, sizeof(eid), "%s", e.id);
				has_em = true;
			}
		}
		if (has_em) {
			store_reaction_remove_emoji(cid, mid, en, eid);
			store_wake_ui();
		}
		return;
	}
	if (strcmp(t, "GUILD_EMOJIS_UPDATE") == 0 && d->type == 'o') {
		char gid[32] = "";
		struct jscan_val ems = {0};
		const char *p = d->ptr, *end = d->ptr + d->len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&p, end, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "guild_id")) jscan_str_unescape(&v, gid, sizeof(gid));
			else if (jscan_key_eq(k, kl, "emojis") && v.type == 'a') ems = v;
		}
		if (gid[0] && ems.ptr) {
			store_begin_tx();
			store_clear_guild_emojis(gid);
			const char *ep = ems.ptr, *eend = ems.ptr + ems.len;
			struct jscan_val eo;
			while (jscan_arr_next(&ep, eend, &eo)) {
				if (eo.type != 'o') continue;
				struct ztd_emoji e;
				memset(&e, 0, sizeof(e));
				snprintf(e.guild_id, sizeof(e.guild_id), "%s", gid);
				parse_emoji_slice(&eo, &e);
				if (e.id[0]) store_upsert_emoji(&e);
			}
			store_commit_tx();
		}
		return;
	}
	if (strcmp(t, "GUILD_STICKERS_UPDATE") == 0 && d->type == 'o') {
		char gid[32] = "";
		struct jscan_val stks = {0};
		const char *p = d->ptr, *end = d->ptr + d->len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&p, end, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "guild_id")) jscan_str_unescape(&v, gid, sizeof(gid));
			else if (jscan_key_eq(k, kl, "stickers") && v.type == 'a') stks = v;
		}
		if (gid[0] && stks.ptr) {
			store_begin_tx();
			store_clear_guild_stickers(gid);
			const char *sp = stks.ptr, *send = stks.ptr + stks.len;
			struct jscan_val so;
			while (jscan_arr_next(&sp, send, &so)) {
				if (so.type != 'o') continue;
				struct ztd_sticker s;
				memset(&s, 0, sizeof(s));
				snprintf(s.guild_id, sizeof(s.guild_id), "%s", gid);
				parse_sticker_slice(&so, &s);
				if (s.id[0]) store_upsert_sticker(&s);
			}
			store_commit_tx();
		}
		return;
	}
	if ((strcmp(t, "CHANNEL_CREATE") == 0 || strcmp(t, "CHANNEL_UPDATE") == 0 || strcmp(t, "THREAD_CREATE") == 0) && d->type == 'o') {
		struct ztd_channel c;
		memset(&c, 0, sizeof(c));
		parse_channel_slice(d, &c);
		if (c.id[0]) {
			store_upsert_channel(&c);
			store_wake_ui();
		}
		return;
	}
	if (strcmp(t, "PRESENCE_UPDATE") == 0 && d->type == 'o') {
		struct ztd_user u;
		memset(&u, 0, sizeof(u));
		const char *p = d->ptr, *end = d->ptr + d->len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&p, end, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "status")) jscan_str_unescape(&v, u.status, sizeof(u.status));
			else if (jscan_key_eq(k, kl, "user") && v.type == 'o') {
				parse_user_slice(&v, u.id, sizeof(u.id), NULL, 0, NULL, 0, NULL, 0);
			}
		}
		if (u.id[0]) {
			store_upsert_user(&u);
			uint64_t now = platform_now_ms();
			if (now - g_last_pres_wake >= 500) {
				g_last_pres_wake = now;
				store_wake_ui();
			}
		}
	}
}

static bool handle_json(CURL *curl, const char *json, size_t len, int64_t *seq, uint64_t *hb_ms, bool *hb_acked, bool *want_resume) {
	int op = -1;
	char t[64] = "";
	struct jscan_val d = {0};
	bool has_s = false;
	int64_t s_val = 0;

	const char *p = json, *end = json + len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "op")) op = (int)jscan_i64(&v, -1);
		else if (jscan_key_eq(k, kl, "s") && v.type == 'd') { s_val = jscan_i64(&v, 0); has_s = true; }
		else if (jscan_key_eq(k, kl, "t")) jscan_str_unescape(&v, t, sizeof(t));
		else if (jscan_key_eq(k, kl, "d")) d = v;
	}
	if (has_s) {
		*seq = s_val;
		atomic_store_explicit(&g_gw_seq, *seq, memory_order_release);
		persist_seq_deferred(*seq, false);
	}

	if (op == 10 && d.type == 'o') {
		int ms = 41250;
		const char *dp = d.ptr, *dend = d.ptr + d.len, *dk = NULL;
		size_t dkl = 0;
		struct jscan_val dv;
		while (jscan_obj_next(&dp, dend, &dk, &dkl, &dv)) {
			if (jscan_key_eq(dk, dkl, "heartbeat_interval")) ms = (int)jscan_i64(&dv, 41250);
		}
		if (ms > 1000) *hb_ms = (uint64_t)ms;
		*hb_acked = true;
		struct ztd_config cfg = config_snapshot();
		int64_t cseq = atomic_load_explicit(&g_gw_seq, memory_order_acquire);
		if (cseq <= 0) cseq = cfg.seq;
		if (*want_resume && cfg.session_id[0] && cseq > 0) send_resume(curl, cfg.token, cfg.session_id, cseq);
		else send_identify(curl, cfg.token);
		return true;
	}
	if (op == 11) { *hb_acked = true; return true; }
	if (op == 1) { send_heartbeat(curl, *seq); return true; }
	if (op == 7) { *want_resume = true; return false; }
	if (op == 9) {
		bool resumable = jscan_bool(&d, false);
		if (!resumable) {
			struct ztd_config cfg = config_snapshot();
			cfg.session_id[0] = '\0';
			cfg.resume_url[0] = '\0';
			cfg.seq = 0;
			atomic_store_explicit(&g_gw_seq, 0, memory_order_release);
			config_set(&cfg);
			async_config_save_deferred();
			*want_resume = false;
			sleep(2);
		} else {
			*want_resume = true;
		}
		return false;
	}
	if (op == 0 && t[0]) handle_dispatch(t, &d);
	return true;
}

static void *gateway_thread(void *arg) {
	(void)arg;
	bool want_resume = false;
	while (!atomic_load_explicit(&g_gw_stop, memory_order_acquire)) {
		struct ztd_config cfg = config_snapshot();
		if (!cfg.token[0]) break;

		char url[384];
		if (want_resume && cfg.resume_url[0]) {
			snprintf(url, sizeof(url), "%s/?v=10&encoding=json&compress=zlib-stream", cfg.resume_url);
		} else {
			snprintf(url, sizeof(url), "wss://gateway.discord.gg/?v=10&encoding=json&compress=zlib-stream");
		}
		snprintf(g_app.gateway_status, sizeof(g_app.gateway_status), "connecting...");

		CURL *curl = curl_easy_init();
		if (!curl) break;
		curl_easy_setopt(curl, CURLOPT_URL, url);
		curl_easy_setopt(curl, CURLOPT_USERAGENT, ZTD_WEB_UA);
		curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 2L);
		curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);

		if (curl_easy_perform(curl) != CURLE_OK) {
			curl_easy_cleanup(curl);
			set_gw_connected(false);
			snprintf(g_app.gateway_status, sizeof(g_app.gateway_status), "reconnecting...");
			store_wake_ui();
			sleep(4);
			continue;
		}

		z_stream zs;
		memset(&zs, 0, sizeof(zs));
		inflateInit(&zs);

		size_t zcap = GW_ZBUF_INIT, zlen = 0;
		uint8_t *zbuf = malloc(zcap);
		size_t ocap = GW_OBUF_INIT;
		char *obuf = malloc(ocap);

		curl_socket_t sock = CURL_SOCKET_BAD;
		curl_easy_getinfo(curl, CURLINFO_ACTIVESOCKET, &sock);

		int64_t seq = atomic_load_explicit(&g_gw_seq, memory_order_acquire);
		if (seq <= 0) {
			seq = cfg.seq;
			atomic_store_explicit(&g_gw_seq, seq, memory_order_release);
		}
		uint64_t hb_ms = 41250;
		uint64_t next_hb = platform_now_ms() + hb_ms;
		bool hb_acked = true;

		while (!atomic_load_explicit(&g_gw_stop, memory_order_acquire)) {
			uint64_t now = platform_now_ms();
			if (atomic_load_explicit(&g_gw_connected, memory_order_acquire)) flush_pending_presence(curl);
			if (now >= next_hb) {
				if (!hb_acked) { want_resume = true; break; }
				hb_acked = false;
				send_heartbeat(curl, seq);
				next_hb = now + hb_ms;
			}
			uint8_t chunk[8192];
			size_t rlen = 0;
			const struct curl_ws_frame *meta = NULL;
			CURLcode rc = curl_ws_recv(curl, chunk, sizeof(chunk), &rlen, &meta);
			if (rc == CURLE_AGAIN) {
				if (sock != CURL_SOCKET_BAD) {
					struct pollfd pfd = { .fd = sock, .events = POLLIN };
					poll(&pfd, 1, 200);
				} else {
					usleep(100000);
				}
				continue;
			}
			if (rc != CURLE_OK) { want_resume = true; break; }
			if (meta && (meta->flags & CURLWS_CLOSE)) { want_resume = true; break; }
			if (meta && (meta->flags & CURLWS_PING)) {
				size_t sent = 0;
				curl_ws_send(curl, chunk, rlen, &sent, 0, CURLWS_PONG);
				continue;
			}
			if (rlen > 0 && zbuf && obuf) {
				if (zlen + rlen > zcap) {
					size_t ncap = (zlen + rlen) * 2;
					if (ncap > 8 * 1024 * 1024) { want_resume = true; break; }
					uint8_t *nb = realloc(zbuf, ncap);
					if (!nb) { want_resume = true; break; }
					zbuf = nb;
					zcap = ncap;
				}
				memcpy(zbuf + zlen, chunk, rlen);
				zlen += rlen;
				if (zlen >= 4 &&
				    zbuf[zlen - 4] == 0x00 && zbuf[zlen - 3] == 0x00 &&
				    zbuf[zlen - 2] == 0xFF && zbuf[zlen - 1] == 0xFF) {
					zs.next_in = zbuf;
					zs.avail_in = (uInt)zlen;
					size_t out_used = 0;
					int zret = Z_OK;
					bool overflow = false;
					while (zs.avail_in > 0 || zret == Z_OK) {
						if (out_used + 32768 >= ocap) {
							size_t ncap = ocap * 2;
							if (ncap > 16 * 1024 * 1024) { overflow = true; break; }
							char *nb = realloc(obuf, ncap);
							if (!nb) { overflow = true; break; }
							obuf = nb;
							ocap = ncap;
						}
						zs.next_out = (Bytef *)(obuf + out_used);
						zs.avail_out = (uInt)(ocap - out_used - 1);
						uInt before = zs.avail_out;
						zret = inflate(&zs, Z_SYNC_FLUSH);
						out_used += (before - zs.avail_out);
						if (zret != Z_OK && zret != Z_STREAM_END) { overflow = true; break; }
						if (zs.avail_out > 0 || zret != Z_OK) break;
					}
					size_t frame_zlen = zlen;
					zlen = 0;
					if (overflow) { want_resume = true; break; }
					if (out_used > 0) {
						obuf[out_used] = '\0';
						bool keep = handle_json(curl, obuf, out_used, &seq, &hb_ms, &hb_acked, &want_resume);
						if (out_used > GW_SHRINK_THRESHOLD || frame_zlen > GW_SHRINK_THRESHOLD) {
							if (zcap > GW_ZBUF_INIT) {
								uint8_t *sz = realloc(zbuf, GW_ZBUF_INIT);
								if (sz) { zbuf = sz; zcap = GW_ZBUF_INIT; }
							}
							if (ocap > GW_OBUF_INIT) {
								char *so = realloc(obuf, GW_OBUF_INIT);
								if (so) { obuf = so; ocap = GW_OBUF_INIT; }
							}
							malloc_trim(0);
						}
						if (!keep) break;
						next_hb = platform_now_ms() + hb_ms;
					}
				}
			}
		}

		persist_seq_deferred(atomic_load_explicit(&g_gw_seq, memory_order_acquire), true);
		free(zbuf);
		free(obuf);
		inflateEnd(&zs);
		curl_easy_cleanup(curl);
		set_gw_connected(false);
		if (!atomic_load_explicit(&g_gw_stop, memory_order_acquire)) {
			snprintf(g_app.gateway_status, sizeof(g_app.gateway_status), "reconnecting...");
			store_wake_ui();
			sleep(3);
		}
	}
	g_gw_running = false;
	return NULL;
}

void gateway_start(void) {
	if (g_gw_running) return;
	atomic_store_explicit(&g_gw_stop, false, memory_order_release);
	if (pthread_create(&g_gw_thread, NULL, gateway_thread, NULL) == 0) {
		g_gw_running = true;
	}
}

void gateway_stop(void) {
	atomic_store_explicit(&g_gw_stop, true, memory_order_release);
	if (g_gw_running) pthread_join(g_gw_thread, NULL);
	persist_seq_deferred(atomic_load_explicit(&g_gw_seq, memory_order_acquire), true);
}

bool gateway_is_connected(void) {
	return atomic_load_explicit(&g_gw_connected, memory_order_acquire);
}
