#ifndef ZTDISCORD_H
#define ZTDISCORD_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <cairo.h>
#include "zrnmetrocore.h"

#define ZTD_BOTTOM_BAR_H 60.0
#define ZTD_COMPOSER_H 58.0
#define ZTD_CHAT_HDR_H 60.0
#define ZTD_MAX_MSG_TEXT 2048
#define ZTD_MAX_COMPOSER 1024

#define ZTD_WEB_UA "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36"

enum ztd_page {
	PAGE_LOGIN = 0,
	PAGE_MESSAGES = 1,
	PAGE_SERVERS = 2,
	PAGE_FRIENDS = 3,
	PAGE_GUILD_CHANNELS = 4,
	PAGE_CHAT = 5,
	PAGE_MENTIONS = 6,
	PAGE_SETTINGS = 7,
	PAGE_MEMBERS = 8,
};

enum ztd_action {
	ACT_NONE = 0,
	ACT_OPEN_DM,
	ACT_OPEN_GUILD,
	ACT_OPEN_CHANNEL,
	ACT_OPEN_FRIEND,
	ACT_OPEN_MENTION,
	ACT_OPEN_MENTIONS_PAGE,
	ACT_OPEN_SETTINGS_PAGE,
	ACT_OPEN_MEMBERS_PAGE,
	ACT_CHAT_BACK,
	ACT_QR_REFRESH,
	ACT_MSG_ROW,
	ACT_MENU_PICK,
	ACT_MENU_CANCEL,
	ACT_COMPOSER_FOCUS,
	ACT_COMPOSER_SEND,
	ACT_REPLY_CANCEL,
	ACT_TOGGLE_THEME,
	ACT_LOGOUT,
};

struct ztd_config {
	char token[256];
	char user_id[32];
	char username[96];
	char global_name[96];
	char avatar[96];
	char status[24];
	char accent[32];
	char theme[16];
	char session_id[128];
	char resume_url[256];
	int64_t seq;
};

struct ztd_guild {
	char id[32];
	char name[128];
	char icon[96];
	int position;
};

struct ztd_channel {
	char id[32];
	char guild_id[32];
	int type;
	char name[128];
	char topic[256];
	char last_message_id[32];
	char recipient_id[32];
	char recipient_name[96];
	char recipient_avatar[96];
	int position;
	int unread_count;
	int64_t updated_at;
};

struct ztd_user {
	char id[32];
	char username[96];
	char global_name[96];
	char avatar[96];
	char status[24];
	int is_friend;
};

struct ztd_message {
	char id[32];
	char channel_id[32];
	char author_id[32];
	char author_name[96];
	char author_avatar[96];
	char content[ZTD_MAX_MSG_TEXT];
	char timestamp[40];
	char edited_at[40];
	char reply_to_id[32];
	char reply_author[96];
	char reply_preview[160];
	uint64_t snowflake;
};

struct ztd_mention {
	char id[32];
	char channel_id[32];
	char author_name[96];
	char content[256];
	char timestamp[40];
	int read;
};

enum ztd_auth_state {
	AUTH_IDLE = 0,
	AUTH_CONNECTING,
	AUTH_QR_READY,
	AUTH_SCANNED,
	AUTH_EXCHANGING,
	AUTH_DONE,
	AUTH_CANCELLED,
	AUTH_ERROR,
};

struct ztd_auth_snap {
	enum ztd_auth_state state;
	char url[256];
	char fingerprint[128];
	bool fingerprint_verified;
	char status[128];
	char preview_id[32];
	char preview_name[96];
	char preview_avatar[96];
	int qr_width;
	uint8_t qr_data[177 * 177];
};

struct ztd_typing {
	char channel_id[32];
	char user_id[32];
	char username[96];
	uint64_t expires_ms;
};

struct ztd_app_state {
	char active_guild_id[32];
	char active_guild_name[128];
	char active_channel_id[32];
	char active_channel_title[128];
	bool active_channel_is_dm;
	bool gateway_connected;
	char gateway_status[96];
	bool force_scroll_end;
	bool log_perf;
};

extern struct ztd_app_state g_app;

int platform_ensure_dir(const char *path, unsigned mode);
void platform_config_path(char *out, size_t n);
void platform_cache_dir(char *out, size_t n);
void platform_db_path(char *out, size_t n);
void platform_avatar_dir(char *out, size_t n);
bool platform_ztos_live_tiles_enabled(void);
void platform_apply_theme_from_config(const struct ztd_config *cfg);
uint32_t platform_parse_accent(const char *val);
void platform_notify(const char *title, const char *body, int unread_count);
void platform_clear_live_tile(void);
uint64_t platform_now_ms(void);
void platform_copy_text(const char *text);
void platform_build_super_properties(char *out, size_t n);

bool platform_b64_encode(const uint8_t *in, size_t len, char *out, size_t out_n);
bool platform_b64url_encode_nopad(const uint8_t *in, size_t len, char *out, size_t out_n);
int platform_b64_decode(const char *in, uint8_t *out, size_t out_cap);
bool platform_sha256(const uint8_t *in, size_t len, uint8_t out[32]);

bool config_load(struct ztd_config *cfg);
bool config_save(const struct ztd_config *cfg);
void config_clear_token(struct ztd_config *cfg);
struct ztd_config config_snapshot(void);
void config_set(const struct ztd_config *cfg);

int store_init(int wake_fd);
void store_close(void);
void store_wake_ui(void);
uint64_t store_revision(void);
void store_bump_revision(void);
void store_set_kv(const char *k, const char *v);
bool store_get_kv(const char *k, char *out, size_t n);

void store_upsert_guild(const struct ztd_guild *g);
void store_upsert_channel(const struct ztd_channel *c);
void store_upsert_user(const struct ztd_user *u);
void store_upsert_message(const struct ztd_message *m);
void store_update_message_content(const char *channel_id, const char *msg_id, const char *content, const char *edited_at);
void store_delete_message(const char *channel_id, const char *msg_id);
void store_upsert_mention(const struct ztd_mention *mt);
void store_channel_touch_message(const char *channel_id, const char *msg_id, int64_t ts, bool inc_unread);
void store_channel_clear_unread(const char *channel_id);
void store_mentions_mark_read(void);
int store_mentions_unread_count(void);

int store_get_dms(struct ztd_channel *out, int max);
int store_get_guilds(struct ztd_guild *out, int max);
int store_get_guild_channels(const char *guild_id, struct ztd_channel *out, int max);
int store_get_friends(struct ztd_user *out, int max);
int store_get_messages(const char *channel_id, struct ztd_message *out, int max);
int store_get_mentions(struct ztd_mention *out, int max);
bool store_get_user(const char *id, struct ztd_user *out);
void store_set_typing(const char *channel_id, const char *user_id, const char *username);
bool store_get_typing(const char *channel_id, char *out, size_t n);
void store_clear_all(void);

uint64_t snowflake_to_u64(const char *id);
void format_msg_hhmm(const char *iso, const char *snowflake_id, char *out, size_t n);
void display_name_pick(const char *global_name, const char *username, char *out, size_t n);

void media_init(void);
void media_shutdown(void);
cairo_surface_t *media_avatar_get(const char *kind, const char *id, const char *hash);
bool media_draw_avatar(cairo_t *cr, const char *kind, const char *id, const char *hash, double x, double y, double size);
uint64_t media_revision(void);

void auth_qr_start(void);
void auth_qr_stop(void);
void auth_qr_restart(void);
struct ztd_auth_snap auth_qr_snapshot(void);
bool auth_qr_poll_done(char *token_out, size_t n);

void rest_init(void);
void rest_shutdown(void);
bool rest_remote_auth_login(const char *ticket, char *enc_token_out, size_t out_n);
bool rest_fetch_me(void);
bool rest_fetch_dms(void);
bool rest_fetch_guilds(void);
bool rest_fetch_guild_channels(const char *guild_id);
bool rest_fetch_relationships(void);
bool rest_fetch_messages(const char *channel_id, const char *before_id, int limit);
bool rest_send_message(const char *channel_id, const char *content, const char *reply_to_id);
bool rest_edit_message(const char *channel_id, const char *msg_id, const char *content);
bool rest_delete_message(const char *channel_id, const char *msg_id);
void rest_bootstrap_async(void);
void rest_fetch_guild_channels_async(const char *guild_id);
void rest_fetch_messages_async(const char *channel_id);
void rest_send_async(const char *channel_id, const char *content, const char *reply_to_id);
void rest_edit_async(const char *channel_id, const char *msg_id, const char *content);
void rest_delete_async(const char *channel_id, const char *msg_id);

void gateway_start(void);
void gateway_stop(void);
bool gateway_is_connected(void);

double ui_login_render(cairo_t *cr);
void ui_login_activate(int action, int arg);

double ui_pivot_render(cairo_t *cr, int page);
void ui_pivot_activate(int action, int arg);
void ui_pivot_overlay(int page);
bool ui_pivot_touch(int phase, int id, double x, double y, uint32_t time);
void ui_pivot_resized(void);
void ui_pivot_invalidate_overlay(void);

void ui_chat_open(const char *channel_id, const char *title, bool is_dm);
double ui_chat_render(cairo_t *cr, int page);
void ui_chat_activate(int action, int arg);
bool ui_chat_hold(int action, int arg);
void ui_chat_text(const char *typed);
void ui_chat_overlay(int page);
bool ui_chat_touch(int phase, int id, double x, double y, uint32_t time);
void ui_chat_resized(void);
bool ui_chat_back(void);
void ui_chat_invalidate_overlay(void);

#endif
