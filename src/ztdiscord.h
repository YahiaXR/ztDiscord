#ifndef ZTDISCORD_H
#define ZTDISCORD_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "zrnmetrocore.h"
#include "perf.h"
#include "gpu_batch.h"
#include "gpu_text.h"

#define ZTD_BOTTOM_BAR_H 60.0
#define ZTD_COMPOSER_H 61.0
#define ZTD_CHAT_HDR_H 60.0
#define ZTD_MAX_MSG_TEXT 2048
#define ZTD_MAX_COMPOSER 1024
#define ZTD_MAX_PENDING_UPLOADS 10
#define ZTD_MSG_FLAG_VOICE (1 << 13)
#define ZTD_STICKER_PX 160

#define ZTD_WEB_UA "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36"

enum ztd_gpu_page {
	GPU_PAGE_LOGIN = 0,
	GPU_PAGE_PIVOT = 1,
	GPU_PAGE_CHAT = 2,
	GPU_PAGE_GUILD_CHANNELS = 3,
	GPU_PAGE_SETTINGS = 4,
	GPU_PAGE_MENTIONS = 5,
	GPU_PAGE_MEMBERS = 6,
	GPU_PAGE_MEDIA = 7,
	GPU_PAGE_FILE_PICKER = 8,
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
	ACT_SETTINGS_EDIT_PROFILE,
	ACT_SETTINGS_SAVE_PROFILE,
	ACT_SETTINGS_CANCEL_EDIT,
	ACT_SETTINGS_FIELD_NAME,
	ACT_SETTINGS_FIELD_PRONOUNS,
	ACT_SETTINGS_FIELD_BIO,
	ACT_SETTINGS_STATUS_OPEN,
	ACT_SETTINGS_STATUS_SET,
	ACT_SETTINGS_CUSTOM_STATUS_OPEN,
	ACT_SETTINGS_CUSTOM_STATUS_SAVE,
	ACT_SETTINGS_CUSTOM_STATUS_CLEAR,
	ACT_SETTINGS_CUSTOM_STATUS_FIELD,
	ACT_REACT_PILL,
	ACT_REACT_BOARD_CELL,
	ACT_ATT_OPEN,
	ACT_VOICE_TOGGLE,
	ACT_FILE_ENTRY,
	ACT_FILE_DIR_JUMP,
	ACT_FILE_CONFIRM,
	ACT_FILE_CANCEL,
	ACT_BOARD_CELL,
	ACT_BOARD_TAB,
	ACT_MEDIA_SAVE,
	ACT_MEDIA_BACK,
	ACT_MEDIA_PLAYPAUSE,
};

struct ztd_config {
	char token[256];
	char user_id[32];
	char username[96];
	char global_name[96];
	char avatar[96];
	char status[24];
	char custom_status[160];
	char bio[512];
	char pronouns[64];
	char clan_tag[16];
	char accent[32];
	char theme[16];
	char session_id[128];
	char resume_url[256];
	int64_t seq;
	int premium_type;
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
	char parent_id[32];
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

struct ztd_reaction {
	char key[128];
	char name[64];
	char id[32];
	int animated;
	int count;
	int count_normal;
	int count_burst;
	int me;
	int me_burst;
};

struct ztd_attachment {
	char id[32];
	char filename[160];
	char content_type[96];
	char url[512];
	char proxy_url[512];
	int64_t size;
	int width;
	int height;
	double duration_secs;
	char waveform_b64[512];
};

struct ztd_sticker {
	char id[32];
	char guild_id[32];
	char name[96];
	char description[160];
	int format_type;
};

struct ztd_emoji {
	char id[32];
	char guild_id[32];
	char name[64];
	int animated;
};

struct ztd_recent_emoji {
	char key[128];
	char display[64];
	char emoji_id[32];
	int animated;
	int64_t last_used;
};

struct ztd_gif_item {
	char title[128];
	char url[512];
	char preview_url[512];
	int width;
	int height;
};

struct ztd_reaction_user {
	char id[32];
	char name[96];
	char avatar[96];
};

struct ztd_pending_upload {
	char local_path[512];
	char filename[160];
	char content_type[96];
	int64_t size;
	double progress;
	bool uploading;
	bool failed;
	bool is_voice;
	double duration_secs;
	char waveform_b64[512];
	char upload_url[1024];
	char uploaded_filename[256];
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
	int flags;
	char attachments_json[8192];
	char stickers_json[1024];
	char reactions_json[4096];
};

struct ztd_mention {
	char id[32];
	char channel_id[32];
	char author_name[96];
	char content[256];
	char timestamp[40];
	int read;
};

struct ztd_anim {
	gpu_tex_t tex;
	int w;
	int h;
	int frame_w;
	int frame_h;
	int cols;
	int rows;
	int n_frames;
	int frame_ms[64];
	int total_ms;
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

enum ztd_chan_state {
	CH_STATE_UNKNOWN = 0,
	CH_STATE_LOADING,
	CH_STATE_OK,
	CH_STATE_EMPTY,
	CH_STATE_FORBIDDEN,
	CH_STATE_ERROR,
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

struct jscan_val {
	const char *ptr;
	size_t len;
	char type;
};

const char *jscan_ws(const char *p, const char *end);
const char *jscan_skip(const char *p, const char *end);
bool jscan_obj_next(const char **p, const char *end, const char **key_out, size_t *klen_out, struct jscan_val *val_out);
bool jscan_arr_next(const char **p, const char *end, struct jscan_val *val_out);
size_t jscan_str_unescape(const struct jscan_val *v, char *out, size_t cap);
int64_t jscan_i64(const struct jscan_val *v, int64_t def);
double jscan_f64(const struct jscan_val *v, double def);
bool jscan_bool(const struct jscan_val *v, bool def);
size_t jscan_raw_copy(const struct jscan_val *v, char *out, size_t cap);
static inline bool jscan_key_eq(const char *k, size_t klen, const char *lit) {
	size_t n = 0;
	while (lit[n]) n++;
	if (klen != n) return false;
	for (size_t i = 0; i < n; i++) if (k[i] != lit[i]) return false;
	return true;
}

int platform_ensure_dir(const char *path, unsigned mode);
void platform_config_path(char *out, size_t n);
void platform_cache_dir(char *out, size_t n);
void platform_db_path(char *out, size_t n);
void platform_avatar_dir(char *out, size_t n);
void platform_media_dir(char *out, size_t n);
void platform_downloads_dir(char *out, size_t n);
bool platform_ztos_live_tiles_enabled(void);
void platform_apply_theme_from_config(const struct ztd_config *cfg);
uint32_t platform_parse_accent(const char *val);
void platform_notify(const char *title, const char *body, int unread_count);
void platform_clear_live_tile(void);
uint64_t platform_now_ms(void);
uint64_t platform_now_us(void);
int64_t platform_wall_ms(void);
void platform_copy_text(const char *text);
void platform_build_super_properties(char *out, size_t n);

bool platform_b64_encode(const uint8_t *in, size_t len, char *out, size_t out_n);
bool platform_b64url_encode_nopad(const uint8_t *in, size_t len, char *out, size_t out_n);
int platform_b64_decode(const char *in, uint8_t *out, size_t out_cap);
bool platform_sha256(const uint8_t *in, size_t len, uint8_t out[32]);

bool config_load(struct ztd_config *cfg);
bool config_save(const struct ztd_config *cfg);
void config_flush_now(void);
void config_clear_token(struct ztd_config *cfg);
struct ztd_config config_snapshot(void);
void config_set(const struct ztd_config *cfg);

int store_init(int wake_fd);
void store_close(void);
void store_wake_ui(void);
void store_begin_tx(void);
void store_commit_tx(void);
uint64_t store_revision(void);
uint64_t store_list_revision(void);
uint64_t store_msg_revision(void);
uint64_t store_chan_msg_revision(const char *channel_id);
uint64_t store_presence_revision(void);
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

void store_upsert_emoji(const struct ztd_emoji *e);
void store_clear_guild_emojis(const char *guild_id);
int store_get_guild_emojis(const char *guild_id, struct ztd_emoji *out, int max);
int store_get_all_emojis(struct ztd_emoji *out, int max);
void store_upsert_sticker(const struct ztd_sticker *s);
void store_clear_guild_stickers(const char *guild_id);
int store_get_stickers(const char *guild_id, struct ztd_sticker *out, int max);
void store_recent_emoji_bump(const char *key, const char *display, const char *emoji_id, int animated);
int store_get_recent_emojis(struct ztd_recent_emoji *out, int max);

void store_reaction_add(const char *channel_id, const char *msg_id, const char *emoji_name, const char *emoji_id, int animated, bool burst, bool is_me);
void store_reaction_remove(const char *channel_id, const char *msg_id, const char *emoji_name, const char *emoji_id, bool burst, bool is_me);
void store_reaction_remove_all(const char *channel_id, const char *msg_id);
void store_reaction_remove_emoji(const char *channel_id, const char *msg_id, const char *emoji_name, const char *emoji_id);
int64_t store_upload_limit_bytes(void);

int store_get_dms(struct ztd_channel *out, int max);
int store_get_guilds(struct ztd_guild *out, int max);
int store_get_guild_channels(const char *guild_id, struct ztd_channel *out, int max);
int store_get_friends(struct ztd_user *out, int max);
int store_get_messages(const char *channel_id, struct ztd_message *out, int max);
int store_get_messages_window(const char *channel_id, uint64_t before_sf, struct ztd_message *out, int max);
int store_get_mentions(struct ztd_mention *out, int max);
bool store_get_user(const char *id, struct ztd_user *out);
void store_set_typing(const char *channel_id, const char *user_id, const char *username);
bool store_get_typing(const char *channel_id, char *out, size_t n);
void store_clear_all(void);

int msg_parse_attachments(const char *json, struct ztd_attachment *out, int max);
int msg_parse_stickers(const char *json, struct ztd_sticker *out, int max);
int msg_parse_reactions(const char *json, struct ztd_reaction *out, int max);

uint64_t snowflake_to_u64(const char *id);
void format_msg_hhmm(const char *iso, const char *snowflake_id, char *out, size_t n);
void format_snowflake_date(const char *snowflake_id, char *out, size_t n);
void format_bytes(int64_t bytes, char *out, size_t n);
void display_name_pick(const char *global_name, const char *username, char *out, size_t n);

void media_init(void);
void media_shutdown(void);
void media_shutdown_gpu(void);
int media_viewport_max_px(void);
gpu_tex_t media_avatar_tex(const char *kind, const char *id, const char *hash, float uv_out[4]);
void ui_gpu_avatar(const char *kind, const char *id, const char *hash, const char *name,
	double x, double y, double sz, const char *status_or_null, uint32_t bg_rgb);
gpu_tex_t media_image_tex(const char *url, int max_px, int *w_out, int *h_out);
gpu_tex_t media_local_thumb_tex(const char *path, int max_px, int *w_out, int *h_out);
bool media_anim_tex(const char *url, int target_px, int max_frames, struct ztd_anim *out);
bool media_anim_sticker_tex(const struct ztd_sticker *stk, int target_px, struct ztd_anim *out);
bool media_anim_uv(const struct ztd_anim *a, uint64_t now_ms, float uv_out[4]);
bool media_download_to_cache(const char *url, char *path_out, size_t path_n);
bool media_save_to_downloads(const char *url_or_path, const char *filename, char *out_path, size_t out_n);
void media_save_to_downloads_async(const char *url_or_path, const char *filename, void (*cb)(bool ok, const char *out_path));
void media_evict_offscreen_anims(uint64_t active_frame_gen);
void media_trim_idle(void);
uint64_t media_revision(void);

void auth_qr_start(void);
void auth_qr_stop(void);
void auth_qr_restart(void);
struct ztd_auth_snap auth_qr_snapshot(void);
void auth_qr_snapshot_into(struct ztd_auth_snap *out);
bool auth_qr_poll_done(char *token_out, size_t n);

void rest_init(void);
void rest_shutdown(void);
void rest_url_encode(const char *src, char *out, size_t out_n);
bool rest_remote_auth_login(const char *ticket, char *enc_token_out, size_t out_n);
bool rest_fetch_me(void);
bool rest_fetch_my_profile(void);
bool rest_patch_me(const char *global_name, const char *bio, const char *pronouns, char *err_out, size_t err_n);
bool rest_patch_custom_status(const char *status, const char *custom_text);
bool rest_fetch_dms(void);
bool rest_fetch_guilds(void);
bool rest_fetch_guild_channels(const char *guild_id);
bool rest_fetch_forum_threads(const char *guild_id, const char *channel_id);
bool rest_fetch_relationships(void);
bool rest_fetch_messages(const char *channel_id, const char *before_id, int limit);
int rest_get_channel_state(const char *channel_id, char *msg_out, size_t msg_n);
bool rest_send_message(const char *channel_id, const char *content, const char *reply_to_id);
bool rest_send_message_ex(const char *channel_id, const char *content, const char *reply_to_id,
	int flags, const struct ztd_pending_upload *atts, int n_atts, const char *const *sticker_ids, int n_stickers);
bool rest_edit_message(const char *channel_id, const char *msg_id, const char *content);
bool rest_delete_message(const char *channel_id, const char *msg_id);
bool rest_reaction_toggle(const char *channel_id, const char *msg_id, const struct ztd_reaction *r, bool burst, bool add);
int rest_reaction_users(const char *channel_id, const char *msg_id, const char *emoji_enc, bool burst, struct ztd_reaction_user *out, int max);
bool rest_fetch_sticker_packs(void);
int rest_fetch_gifs_trending(struct ztd_gif_item *out, int max);
int rest_fetch_gifs_search(const char *query, struct ztd_gif_item *out, int max);
bool rest_upload_attachments_and_send(const char *channel_id, const char *content, const char *reply_to_id,
	int flags, struct ztd_pending_upload *atts, int n_atts, void (*progress_cb)(int idx, double pct), char *err_out, size_t err_n);

void rest_bootstrap_async(void);
void rest_fetch_my_profile_async(void);
void rest_fetch_guild_channels_async(const char *guild_id);
void rest_fetch_forum_threads_async(const char *guild_id, const char *channel_id);
void rest_fetch_messages_async(const char *channel_id);
void rest_send_async(const char *channel_id, const char *content, const char *reply_to_id);
void rest_send_sticker_async(const char *channel_id, const char *sticker_id, const char *reply_to_id);
void rest_edit_async(const char *channel_id, const char *msg_id, const char *content);
void rest_delete_async(const char *channel_id, const char *msg_id);
void rest_reaction_async(const char *channel_id, const char *msg_id, const char *emoji_name, const char *emoji_id, int animated, bool burst, bool add);

void gateway_start(void);
void gateway_stop(void);
bool gateway_is_connected(void);
void gateway_send_presence(const char *status, const char *custom_text);

void ztd_frame_sync(void);
void ztd_nav_go(enum ztd_gpu_page page, int dir);
enum ztd_gpu_page ztd_nav_page(void);
bool ztd_nav_in_transition(void);
void ztd_pivot_set_tab(int tab);
int ztd_pivot_get_tab(void);
void ztd_set_keyboard(bool show, int osk_bottom_pt);

void ui_login_render(void);
bool ui_login_touch(int phase, int id, double x, double y, uint32_t time);
void ui_login_leave(void);
bool ui_login_wants_frame(void);
void ui_login_step_frame(void);

void ui_pivot_render(void);
bool ui_pivot_touch(int phase, int id, double x, double y, uint32_t time);
void ui_pivot_resized(void);
void ui_pivot_on_enter(void);
void ui_pivot_on_leave(void);
bool ui_pivot_back(void);
bool ui_pivot_wants_frame(void);
void ui_pivot_step_frame(void);

void ui_chat_open(const char *channel_id, const char *title, bool is_dm);
void ui_chat_render(void);
bool ui_chat_touch(int phase, int id, double x, double y, uint32_t time);
void ui_chat_text(const char *typed);
bool ui_chat_is_typing(void);
void ui_chat_resized(void);
bool ui_chat_back(void);
void ui_chat_insert_text(const char *s);
void ui_chat_add_attachment(const char *local_path);
void ui_chat_submit_voice(const char *ogg_path, double duration_secs, const char *waveform_b64);
void ui_chat_upload_progress(int idx, double pct);
void ui_chat_set_toast(const char *msg);
void ui_chat_on_enter(void);
void ui_chat_on_leave(void);
bool ui_chat_wants_frame(void);
void ui_chat_step_frame(void);

void ui_boards_open_emoji_composer(void);
void ui_boards_open_emoji_react(const char *channel_id, const char *msg_id);
void ui_boards_open_stickers(const char *channel_id, const char *reply_to_id);
void ui_boards_open_gifs(const char *channel_id, const char *reply_to_id);
void ui_boards_open_reaction_users(const char *channel_id, const char *msg_id, const struct ztd_reaction *r, bool burst);
void ui_boards_overlay(void);
bool ui_boards_touch(int phase, int id, double x, double y, uint32_t time);
void ui_boards_text(const char *typed);
bool ui_boards_is_typing(void);
bool ui_boards_back(void);
bool ui_boards_covers_screen(void);
bool ui_boards_wants_frame(void);
void ui_boards_step_frame(void);

void ui_secondary_render(enum ztd_gpu_page page);
bool ui_secondary_touch(enum ztd_gpu_page page, int phase, int id, double x, double y, uint32_t time);
void ui_secondary_text(enum ztd_gpu_page page, const char *typed);
bool ui_secondary_is_typing(enum ztd_gpu_page page);
bool ui_secondary_back(enum ztd_gpu_page page);
void ui_secondary_on_enter(enum ztd_gpu_page page);
void ui_secondary_on_leave(enum ztd_gpu_page page);
bool ui_secondary_wants_frame(enum ztd_gpu_page page);
void ui_secondary_step_frame(enum ztd_gpu_page page);

void ui_media_open_image(const char *url, const char *filename);
void ui_media_open_video(const char *url, const char *filename, double duration_secs);
void ui_file_picker_open(void);
void ui_media_render(enum ztd_gpu_page page);
bool ui_media_touch(enum ztd_gpu_page page, int phase, int id, double x, double y, uint32_t time);
void ui_media_resized(void);
bool ui_media_back(enum ztd_gpu_page page);
void ui_media_on_leave(enum ztd_gpu_page page);
bool ui_media_wants_frame(enum ztd_gpu_page page);
void ui_media_step_frame(enum ztd_gpu_page page);

void audio_msg_init(void);
void audio_msg_shutdown(void);
bool audio_msg_toggle_play(const char *url, const char *msg_id);
void audio_msg_stop_play(void);
bool audio_msg_is_playing(const char *msg_id, double *pos_out, double *dur_out);
bool audio_msg_rec_start(void);
bool audio_msg_rec_is_active(double *elapsed_out);
bool audio_msg_rec_stop_and_encode(char *ogg_path_out, size_t path_n, double *dur_out, char *waveform_b64_out, size_t wf_n);
void audio_msg_rec_stop_async(void (*cb)(bool ok, const char *ogg_path, double dur, const char *wf_b64));
void audio_msg_rec_cancel(void);
int audio_msg_decode_waveform(const char *b64, uint8_t out[256]);

#include "async_snap.h"

#endif
