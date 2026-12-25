#include "ztdiscord.h"

#include <malloc.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <curl/curl.h>
#include <json-c/json.h>
#include <zlib.h>

static volatile bool g_gw_stop = false;
static volatile bool g_gw_connected = false;
static bool g_gw_running = false;
static pthread_t g_gw_thread;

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

static bool ws_send_json(CURL *curl, const char *json) {
	size_t sent = 0;
	size_t len = strlen(json);
	return curl_ws_send(curl, json, len, &sent, 0, CURLWS_TEXT) == CURLE_OK && sent == len;
}

static void send_heartbeat(CURL *curl, int64_t seq) {
	char buf[64];
	if (seq > 0) snprintf(buf, sizeof(buf), "{\"op\":1,\"d\":%lld}", (long long)seq);
	else snprintf(buf, sizeof(buf), "{\"op\":1,\"d\":null}");
	ws_send_json(curl, buf);
}

static void send_identify(CURL *curl, const char *token) {
	json_object *root = json_object_new_object();
	json_object_object_add(root, "op", json_object_new_int(2));
	json_object *d = json_object_new_object();
	json_object_object_add(d, "token", json_object_new_string(token));
	json_object_object_add(d, "capabilities", json_object_new_int(30717));
	json_object *props = json_object_new_object();
	json_object_object_add(props, "os", json_object_new_string("Linux"));
	json_object_object_add(props, "browser", json_object_new_string("Chrome"));
	json_object_object_add(props, "device", json_object_new_string(""));
	json_object_object_add(props, "system_locale", json_object_new_string("en-US"));
	json_object_object_add(props, "browser_user_agent", json_object_new_string(ZTD_WEB_UA));
	json_object_object_add(props, "browser_version", json_object_new_string("131.0.0.0"));
	json_object_object_add(props, "release_channel", json_object_new_string("stable"));
	json_object_object_add(props, "client_build_number", json_object_new_int(358000));
	json_object_object_add(d, "properties", props);
	json_object_object_add(d, "compress", json_object_new_boolean(0));
	json_object_object_add(root, "d", d);
	ws_send_json(curl, json_object_to_json_string(root));
	json_object_put(root);
}

static void send_resume(CURL *curl, const char *token, const char *session_id, int64_t seq) {
	json_object *root = json_object_new_object();
	json_object_object_add(root, "op", json_object_new_int(6));
	json_object *d = json_object_new_object();
	json_object_object_add(d, "token", json_object_new_string(token));
	json_object_object_add(d, "session_id", json_object_new_string(session_id));
	json_object_object_add(d, "seq", json_object_new_int64(seq));
	json_object_object_add(root, "d", d);
	ws_send_json(curl, json_object_to_json_string(root));
	json_object_put(root);
}

static void ingest_ready(json_object *d) {
	struct ztd_config cfg = config_snapshot();
	snprintf(cfg.session_id, sizeof(cfg.session_id), "%s", jstr(d, "session_id"));
	snprintf(cfg.resume_url, sizeof(cfg.resume_url), "%s", jstr(d, "resume_gateway_url"));
	json_object *user = NULL;
	if (json_object_object_get_ex(d, "user", &user)) {
		snprintf(cfg.user_id, sizeof(cfg.user_id), "%s", jstr(user, "id"));
		snprintf(cfg.username, sizeof(cfg.username), "%s", jstr(user, "username"));
		snprintf(cfg.global_name, sizeof(cfg.global_name), "%s", jstr(user, "global_name"));
		snprintf(cfg.avatar, sizeof(cfg.avatar), "%s", jstr(user, "avatar"));
		cfg.premium_type = jint(user, "premium_type", cfg.premium_type);
		struct ztd_user u;
		memset(&u, 0, sizeof(u));
		snprintf(u.id, sizeof(u.id), "%s", cfg.user_id);
		snprintf(u.username, sizeof(u.username), "%s", cfg.username);
		snprintf(u.global_name, sizeof(u.global_name), "%s", cfg.global_name);
		snprintf(u.avatar, sizeof(u.avatar), "%s", cfg.avatar);
		snprintf(u.status, sizeof(u.status), "online");
		store_upsert_user(&u);
	}
	config_set(&cfg);

	json_object *guilds = NULL;
	if (json_object_object_get_ex(d, "guilds", &guilds) && json_object_is_type(guilds, json_type_array)) {
		int len = (int)json_object_array_length(guilds);
		for (int i = 0; i < len; i++) {
			json_object *go = json_object_array_get_idx(guilds, i);
			struct ztd_guild g;
			memset(&g, 0, sizeof(g));
			snprintf(g.id, sizeof(g.id), "%s", jstr(go, "id"));
			snprintf(g.name, sizeof(g.name), "%s", jstr(go, "name"));
			snprintf(g.icon, sizeof(g.icon), "%s", jstr(go, "icon"));
			g.position = i;
			if (!g.name[0]) {
				json_object *props = NULL;
				if (json_object_object_get_ex(go, "properties", &props)) {
					snprintf(g.name, sizeof(g.name), "%s", jstr(props, "name"));
					snprintf(g.icon, sizeof(g.icon), "%s", jstr(props, "icon"));
				}
			}
			if (g.id[0]) store_upsert_guild(&g);
			json_object *chs = NULL;
			if (json_object_object_get_ex(go, "channels", &chs) && json_object_is_type(chs, json_type_array)) {
				int clen = (int)json_object_array_length(chs);
				for (int j = 0; j < clen; j++) {
					json_object *co = json_object_array_get_idx(chs, j);
					struct ztd_channel c;
					memset(&c, 0, sizeof(c));
					snprintf(c.id, sizeof(c.id), "%s", jstr(co, "id"));
					snprintf(c.guild_id, sizeof(c.guild_id), "%s", g.id);
					c.type = jint(co, "type", 0);
					snprintf(c.name, sizeof(c.name), "%s", jstr(co, "name"));
					snprintf(c.topic, sizeof(c.topic), "%s", jstr(co, "topic"));
					c.position = jint(co, "position", 0);
					snprintf(c.last_message_id, sizeof(c.last_message_id), "%s", jstr(co, "last_message_id"));
					c.updated_at = (int64_t)snowflake_to_u64(c.last_message_id);
					store_upsert_channel(&c);
				}
			}
			json_object *ems = NULL;
			if (json_object_object_get_ex(go, "emojis", &ems) && json_object_is_type(ems, json_type_array)) {
				int elen = (int)json_object_array_length(ems);
				for (int j = 0; j < elen; j++) {
					json_object *eo = json_object_array_get_idx(ems, j);
					struct ztd_emoji e;
					memset(&e, 0, sizeof(e));
					snprintf(e.id, sizeof(e.id), "%s", jstr(eo, "id"));
					snprintf(e.guild_id, sizeof(e.guild_id), "%s", g.id);
					snprintf(e.name, sizeof(e.name), "%s", jstr(eo, "name"));
					json_object *an = NULL;
					if (json_object_object_get_ex(eo, "animated", &an)) e.animated = json_object_get_boolean(an) ? 1 : 0;
					if (e.id[0]) store_upsert_emoji(&e);
				}
			}
			json_object *stks = NULL;
			if (json_object_object_get_ex(go, "stickers", &stks) && json_object_is_type(stks, json_type_array)) {
				int slen = (int)json_object_array_length(stks);
				for (int j = 0; j < slen; j++) {
					json_object *so = json_object_array_get_idx(stks, j);
					struct ztd_sticker s;
					memset(&s, 0, sizeof(s));
					snprintf(s.id, sizeof(s.id), "%s", jstr(so, "id"));
					snprintf(s.guild_id, sizeof(s.guild_id), "%s", g.id);
					snprintf(s.name, sizeof(s.name), "%s", jstr(so, "name"));
					snprintf(s.description, sizeof(s.description), "%s", jstr(so, "description"));
					s.format_type = jint(so, "format_type", 1);
					if (s.id[0]) store_upsert_sticker(&s);
				}
			}
		}
	}

	json_object *pchs = NULL;
	if (json_object_object_get_ex(d, "private_channels", &pchs) && json_object_is_type(pchs, json_type_array)) {
		int len = (int)json_object_array_length(pchs);
		for (int i = 0; i < len; i++) {
			json_object *co = json_object_array_get_idx(pchs, i);
			struct ztd_channel c;
			memset(&c, 0, sizeof(c));
			snprintf(c.id, sizeof(c.id), "%s", jstr(co, "id"));
			c.type = jint(co, "type", 1);
			snprintf(c.name, sizeof(c.name), "%s", jstr(co, "name"));
			snprintf(c.last_message_id, sizeof(c.last_message_id), "%s", jstr(co, "last_message_id"));
			c.updated_at = (int64_t)snowflake_to_u64(c.last_message_id);
			json_object *recips = NULL;
			if (json_object_object_get_ex(co, "recipients", &recips) && json_object_is_type(recips, json_type_array) &&
			    json_object_array_length(recips) > 0) {
				json_object *r0 = json_object_array_get_idx(recips, 0);
				snprintf(c.recipient_id, sizeof(c.recipient_id), "%s", jstr(r0, "id"));
				display_name_pick(jstr(r0, "global_name"), jstr(r0, "username"), c.recipient_name, sizeof(c.recipient_name));
				snprintf(c.recipient_avatar, sizeof(c.recipient_avatar), "%s", jstr(r0, "avatar"));
				if (!c.name[0]) snprintf(c.name, sizeof(c.name), "%s", c.recipient_name);
			}
			store_upsert_channel(&c);
		}
	}

	json_object *rels = NULL;
	if (json_object_object_get_ex(d, "relationships", &rels) && json_object_is_type(rels, json_type_array)) {
		int len = (int)json_object_array_length(rels);
		for (int i = 0; i < len; i++) {
			json_object *ro = json_object_array_get_idx(rels, i);
			if (jint(ro, "type", 0) != 1) continue;
			json_object *ju = NULL;
			if (json_object_object_get_ex(ro, "user", &ju)) {
				struct ztd_user u;
				memset(&u, 0, sizeof(u));
				snprintf(u.id, sizeof(u.id), "%s", jstr(ju, "id"));
				snprintf(u.username, sizeof(u.username), "%s", jstr(ju, "username"));
				snprintf(u.global_name, sizeof(u.global_name), "%s", jstr(ju, "global_name"));
				snprintf(u.avatar, sizeof(u.avatar), "%s", jstr(ju, "avatar"));
				u.is_friend = 1;
				store_upsert_user(&u);
			}
		}
	}

	json_object *pres = NULL;
	if (json_object_object_get_ex(d, "presences", &pres) && json_object_is_type(pres, json_type_array)) {
		int len = (int)json_object_array_length(pres);
		for (int i = 0; i < len; i++) {
			json_object *po = json_object_array_get_idx(pres, i);
			json_object *ju = NULL;
			if (json_object_object_get_ex(po, "user", &ju)) {
				struct ztd_user u;
				memset(&u, 0, sizeof(u));
				snprintf(u.id, sizeof(u.id), "%s", jstr(ju, "id"));
				snprintf(u.status, sizeof(u.status), "%s", jstr(po, "status"));
				store_upsert_user(&u);
			}
		}
	}

	g_gw_connected = true;
	g_app.gateway_connected = true;
	snprintf(g_app.gateway_status, sizeof(g_app.gateway_status), "connected");
	store_wake_ui();
}

static void handle_dispatch(const char *t, json_object *d) {
	if (!t || !d) return;
	if (strcmp(t, "READY") == 0) {
		ingest_ready(d);
		malloc_trim(0);
		return;
	}
	if (strcmp(t, "RESUMED") == 0) {
		g_gw_connected = true;
		g_app.gateway_connected = true;
		snprintf(g_app.gateway_status, sizeof(g_app.gateway_status), "connected");
		store_wake_ui();
		return;
	}
	if (strcmp(t, "MESSAGE_CREATE") == 0) {
		struct ztd_message m;
		memset(&m, 0, sizeof(m));
		snprintf(m.id, sizeof(m.id), "%s", jstr(d, "id"));
		snprintf(m.channel_id, sizeof(m.channel_id), "%s", jstr(d, "channel_id"));
		snprintf(m.content, sizeof(m.content), "%s", jstr(d, "content"));
		snprintf(m.timestamp, sizeof(m.timestamp), "%s", jstr(d, "timestamp"));
		m.snowflake = snowflake_to_u64(m.id);
		json_object *au = NULL;
		if (json_object_object_get_ex(d, "author", &au)) {
			snprintf(m.author_id, sizeof(m.author_id), "%s", jstr(au, "id"));
			display_name_pick(jstr(au, "global_name"), jstr(au, "username"), m.author_name, sizeof(m.author_name));
			snprintf(m.author_avatar, sizeof(m.author_avatar), "%s", jstr(au, "avatar"));
		}
		json_object *ref = NULL;
		if (json_object_object_get_ex(d, "referenced_message", &ref) && !json_object_is_type(ref, json_type_null)) {
			snprintf(m.reply_to_id, sizeof(m.reply_to_id), "%s", jstr(ref, "id"));
			snprintf(m.reply_preview, sizeof(m.reply_preview), "%s", jstr(ref, "content"));
			json_object *ra = NULL;
			if (json_object_object_get_ex(ref, "author", &ra)) {
				display_name_pick(jstr(ra, "global_name"), jstr(ra, "username"), m.reply_author, sizeof(m.reply_author));
			}
		}
		m.flags = jint(d, "flags", 0);
		json_object *tmp = NULL;
		if (json_object_object_get_ex(d, "attachments", &tmp) && json_object_is_type(tmp, json_type_array) && json_object_array_length(tmp) > 0) {
			snprintf(m.attachments_json, sizeof(m.attachments_json), "%s", json_object_to_json_string_ext(tmp, JSON_C_TO_STRING_PLAIN));
		}
		if (json_object_object_get_ex(d, "sticker_items", &tmp) && json_object_is_type(tmp, json_type_array) && json_object_array_length(tmp) > 0) {
			snprintf(m.stickers_json, sizeof(m.stickers_json), "%s", json_object_to_json_string_ext(tmp, JSON_C_TO_STRING_PLAIN));
		}
		if (json_object_object_get_ex(d, "reactions", &tmp) && json_object_is_type(tmp, json_type_array) && json_object_array_length(tmp) > 0) {
			snprintf(m.reactions_json, sizeof(m.reactions_json), "%s", json_object_to_json_string_ext(tmp, JSON_C_TO_STRING_PLAIN));
		}
		store_upsert_message(&m);
		struct ztd_config cfg = config_snapshot();
		bool is_me = (cfg.user_id[0] && strcmp(cfg.user_id, m.author_id) == 0);
		bool active = (strcmp(g_app.active_channel_id, m.channel_id) == 0);
		store_channel_touch_message(m.channel_id, m.id, (int64_t)m.snowflake, !is_me && !active);
		if (!is_me) {
			bool mentioned = false;
			json_object *mentions = NULL;
			if (json_object_object_get_ex(d, "mentions", &mentions) && json_object_is_type(mentions, json_type_array)) {
				int len = (int)json_object_array_length(mentions);
				for (int i = 0; i < len; i++) {
					json_object *mu = json_object_array_get_idx(mentions, i);
					if (cfg.user_id[0] && strcmp(jstr(mu, "id"), cfg.user_id) == 0) {
						mentioned = true;
						break;
					}
				}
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
				if (!active) platform_notify(m.author_name, m.content, store_mentions_unread_count());
			}
		}
		if (active) g_app.force_scroll_end = true;
		store_wake_ui();
		return;
	}
	if (strcmp(t, "MESSAGE_UPDATE") == 0) {
		const char *cid = jstr(d, "channel_id");
		const char *mid = jstr(d, "id");
		const char *content = jstr(d, "content");
		const char *edited = jstr(d, "edited_timestamp");
		if (mid[0] && content[0]) {
			store_update_message_content(cid, mid, content, edited);
			store_wake_ui();
		}
		return;
	}
	if (strcmp(t, "MESSAGE_DELETE") == 0) {
		store_delete_message(jstr(d, "channel_id"), jstr(d, "id"));
		store_wake_ui();
		return;
	}
	if (strcmp(t, "TYPING_START") == 0) {
		const char *cid = jstr(d, "channel_id");
		const char *uid = jstr(d, "user_id");
		struct ztd_config cfg = config_snapshot();
		if (uid[0] && strcmp(uid, cfg.user_id) != 0) {
			struct ztd_user u;
			char name[96] = "Someone";
			if (store_get_user(uid, &u)) display_name_pick(u.global_name, u.username, name, sizeof(name));
			store_set_typing(cid, uid, name);
			store_wake_ui();
		}
		return;
	}
	if (strcmp(t, "MESSAGE_REACTION_ADD") == 0 || strcmp(t, "MESSAGE_REACTION_REMOVE") == 0) {
		const char *cid = jstr(d, "channel_id");
		const char *mid = jstr(d, "message_id");
		const char *uid = jstr(d, "user_id");
		json_object *em = NULL;
		const char *en = "", *eid = "";
		int anim = 0;
		if (json_object_object_get_ex(d, "emoji", &em)) {
			en = jstr(em, "name");
			eid = jstr(em, "id");
			json_object *an = NULL;
			if (json_object_object_get_ex(em, "animated", &an)) anim = json_object_get_boolean(an) ? 1 : 0;
		}
		json_object *bv = NULL;
		bool burst = json_object_object_get_ex(d, "burst", &bv) && json_object_get_boolean(bv);
		struct ztd_config cfg = config_snapshot();
		bool is_me = (cfg.user_id[0] && strcmp(cfg.user_id, uid) == 0);
		if (strcmp(t, "MESSAGE_REACTION_ADD") == 0) store_reaction_add(cid, mid, en, eid, anim, burst, is_me);
		else store_reaction_remove(cid, mid, en, eid, burst, is_me);
		store_wake_ui();
		return;
	}
	if (strcmp(t, "MESSAGE_REACTION_REMOVE_ALL") == 0) {
		store_reaction_remove_all(jstr(d, "channel_id"), jstr(d, "message_id"));
		store_wake_ui();
		return;
	}
	if (strcmp(t, "MESSAGE_REACTION_REMOVE_EMOJI") == 0) {
		json_object *em = NULL;
		if (json_object_object_get_ex(d, "emoji", &em)) {
			store_reaction_remove_emoji(jstr(d, "channel_id"), jstr(d, "message_id"), jstr(em, "name"), jstr(em, "id"));
			store_wake_ui();
		}
		return;
	}
	if (strcmp(t, "GUILD_EMOJIS_UPDATE") == 0) {
		const char *gid = jstr(d, "guild_id");
		json_object *ems = NULL;
		if (gid[0] && json_object_object_get_ex(d, "emojis", &ems) && json_object_is_type(ems, json_type_array)) {
			store_clear_guild_emojis(gid);
			int len = (int)json_object_array_length(ems);
			for (int i = 0; i < len; i++) {
				json_object *eo = json_object_array_get_idx(ems, i);
				struct ztd_emoji e;
				memset(&e, 0, sizeof(e));
				snprintf(e.id, sizeof(e.id), "%s", jstr(eo, "id"));
				snprintf(e.guild_id, sizeof(e.guild_id), "%s", gid);
				snprintf(e.name, sizeof(e.name), "%s", jstr(eo, "name"));
				json_object *an = NULL;
				if (json_object_object_get_ex(eo, "animated", &an)) e.animated = json_object_get_boolean(an) ? 1 : 0;
				if (e.id[0]) store_upsert_emoji(&e);
			}
		}
		return;
	}
	if (strcmp(t, "GUILD_STICKERS_UPDATE") == 0) {
		const char *gid = jstr(d, "guild_id");
		json_object *stks = NULL;
		if (gid[0] && json_object_object_get_ex(d, "stickers", &stks) && json_object_is_type(stks, json_type_array)) {
			store_clear_guild_stickers(gid);
			int len = (int)json_object_array_length(stks);
			for (int i = 0; i < len; i++) {
				json_object *so = json_object_array_get_idx(stks, i);
				struct ztd_sticker s;
				memset(&s, 0, sizeof(s));
				snprintf(s.id, sizeof(s.id), "%s", jstr(so, "id"));
				snprintf(s.guild_id, sizeof(s.guild_id), "%s", gid);
				snprintf(s.name, sizeof(s.name), "%s", jstr(so, "name"));
				snprintf(s.description, sizeof(s.description), "%s", jstr(so, "description"));
				s.format_type = jint(so, "format_type", 1);
				if (s.id[0]) store_upsert_sticker(&s);
			}
		}
		return;
	}
	if (strcmp(t, "PRESENCE_UPDATE") == 0) {
		json_object *ju = NULL;
		if (json_object_object_get_ex(d, "user", &ju)) {
			struct ztd_user u;
			memset(&u, 0, sizeof(u));
			snprintf(u.id, sizeof(u.id), "%s", jstr(ju, "id"));
			snprintf(u.status, sizeof(u.status), "%s", jstr(d, "status"));
			store_upsert_user(&u);
			store_wake_ui();
		}
	}
}

static bool handle_json(CURL *curl, const char *json, int64_t *seq, uint64_t *hb_ms, bool *hb_acked, bool *want_resume) {
	json_object *jr = json_tokener_parse(json);
	if (!jr) return true;
	int op = jint(jr, "op", -1);
	json_object *js = NULL;
	if (json_object_object_get_ex(jr, "s", &js) && !json_object_is_type(js, json_type_null)) {
		*seq = json_object_get_int64(js);
		struct ztd_config cfg = config_snapshot();
		cfg.seq = *seq;
		config_set(&cfg);
	}
	json_object *d = NULL;
	json_object_object_get_ex(jr, "d", &d);

	if (op == 10 && d) {
		int ms = jint(d, "heartbeat_interval", 41250);
		if (ms > 1000) *hb_ms = (uint64_t)ms;
		*hb_acked = true;
		struct ztd_config cfg = config_snapshot();
		if (*want_resume && cfg.session_id[0] && cfg.seq > 0) {
			send_resume(curl, cfg.token, cfg.session_id, cfg.seq);
		} else {
			send_identify(curl, cfg.token);
		}
		json_object_put(jr);
		return true;
	}
	if (op == 11) {
		*hb_acked = true;
		json_object_put(jr);
		return true;
	}
	if (op == 1) {
		send_heartbeat(curl, *seq);
		json_object_put(jr);
		return true;
	}
	if (op == 7) {
		*want_resume = true;
		json_object_put(jr);
		return false;
	}
	if (op == 9) {
		bool resumable = d ? (json_object_get_boolean(d) != 0) : false;
		if (!resumable) {
			struct ztd_config cfg = config_snapshot();
			cfg.session_id[0] = '\0';
			cfg.resume_url[0] = '\0';
			cfg.seq = 0;
			config_set(&cfg);
			*want_resume = false;
			sleep(2);
		} else {
			*want_resume = true;
		}
		json_object_put(jr);
		return false;
	}
	if (op == 0) {
		handle_dispatch(jstr(jr, "t"), d);
	}
	json_object_put(jr);
	return true;
}

static void *gateway_thread(void *arg) {
	(void)arg;
	bool want_resume = false;
	while (!g_gw_stop) {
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
			g_gw_connected = false;
			g_app.gateway_connected = false;
			snprintf(g_app.gateway_status, sizeof(g_app.gateway_status), "reconnecting...");
			store_wake_ui();
			sleep(4);
			continue;
		}

		z_stream zs;
		memset(&zs, 0, sizeof(zs));
		inflateInit(&zs);

		size_t zcap = 65536, zlen = 0;
		uint8_t *zbuf = malloc(zcap);
		size_t ocap = 262144;
		char *obuf = malloc(ocap);

		curl_socket_t sock = CURL_SOCKET_BAD;
		curl_easy_getinfo(curl, CURLINFO_ACTIVESOCKET, &sock);

		int64_t seq = cfg.seq;
		uint64_t hb_ms = 41250;
		uint64_t next_hb = platform_now_ms() + hb_ms;
		bool hb_acked = true;

		while (!g_gw_stop) {
			uint64_t now = platform_now_ms();
			if (now >= next_hb) {
				if (!hb_acked) {
					want_resume = true;
					break;
				}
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
			if (rc != CURLE_OK) {
				want_resume = true;
				break;
			}
			if (meta && (meta->flags & CURLWS_CLOSE)) {
				want_resume = true;
				break;
			}
			if (meta && (meta->flags & CURLWS_PING)) {
				size_t sent = 0;
				curl_ws_send(curl, chunk, rlen, &sent, 0, CURLWS_PONG);
				continue;
			}
			if (rlen > 0 && zbuf && obuf) {
				if (zlen + rlen > zcap) {
					size_t ncap = (zlen + rlen) * 2;
					if (ncap > 8 * 1024 * 1024) { zlen = 0; continue; }
					uint8_t *nb = realloc(zbuf, ncap);
					if (!nb) break;
					zbuf = nb;
					zcap = ncap;
				}
				memcpy(zbuf + zlen, chunk, rlen);
				zlen += rlen;
				// Discord zlib-stream frames flush with the 4-byte suffix 0x00 0x00 0xFF 0xFF.
				if (zlen >= 4 &&
				    zbuf[zlen - 4] == 0x00 && zbuf[zlen - 3] == 0x00 &&
				    zbuf[zlen - 2] == 0xFF && zbuf[zlen - 1] == 0xFF) {
					zs.next_in = zbuf;
					zs.avail_in = (uInt)zlen;
					size_t out_used = 0;
					int zret = Z_OK;
					while (zs.avail_in > 0 || zret == Z_OK) {
						if (out_used + 32768 >= ocap) {
							size_t ncap = ocap * 2;
							if (ncap > 16 * 1024 * 1024) break;
							char *nb = realloc(obuf, ncap);
							if (!nb) break;
							obuf = nb;
							ocap = ncap;
						}
						zs.next_out = (Bytef *)(obuf + out_used);
						zs.avail_out = (uInt)(ocap - out_used - 1);
						uInt before = zs.avail_out;
						zret = inflate(&zs, Z_SYNC_FLUSH);
						out_used += (before - zs.avail_out);
						if (zs.avail_out > 0 || zret != Z_OK) break;
					}
					zlen = 0;
					if (out_used > 0) {
						obuf[out_used] = '\0';
						if (!handle_json(curl, obuf, &seq, &hb_ms, &hb_acked, &want_resume)) {
							break;
						}
						next_hb = platform_now_ms() + hb_ms;
					}
				}
			}
		}

		free(zbuf);
		free(obuf);
		inflateEnd(&zs);
		curl_easy_cleanup(curl);
		g_gw_connected = false;
		g_app.gateway_connected = false;
		if (!g_gw_stop) {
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
	g_gw_stop = false;
	if (pthread_create(&g_gw_thread, NULL, gateway_thread, NULL) == 0) {
		g_gw_running = true;
	}
}

void gateway_stop(void) {
	g_gw_stop = true;
	if (g_gw_running) pthread_join(g_gw_thread, NULL);
}

bool gateway_is_connected(void) {
	return g_gw_connected;
}
