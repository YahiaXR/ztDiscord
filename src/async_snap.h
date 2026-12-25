#ifndef ZTD_ASYNC_SNAP_H
#define ZTD_ASYNC_SNAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include "gpu_text.h"

#define ZTD_CHAT_WIN_INIT 60
#define ZTD_CHAT_WIN_STEP 60
#define ZTD_CHAT_WIN_MAX 300
#define ZTD_MSG_MAX_ATTS 4
#define ZTD_MSG_MAX_STKS 2
#define ZTD_MSG_MAX_REACTS 12

struct ztd_attachment;
struct ztd_sticker;
struct ztd_reaction;
struct ztd_channel;
struct ztd_guild;
struct ztd_user;

struct ztd_msg_view {
	char id[32];
	char channel_id[32];
	char author_id[32];
	char author_name[96];
	char author_avatar[96];
	char content[2048];
	char timestamp[40];
	char edited_at[40];
	char hhmm[16];
	char reply_to_id[32];
	char reply_author[96];
	char reply_preview[160];
	uint64_t snowflake;
	int flags;
	uint64_t content_hash;
	int n_atts;
	struct ztd_attachment atts[ZTD_MSG_MAX_ATTS];
	int n_stks;
	struct ztd_sticker stks[ZTD_MSG_MAX_STKS];
	int n_reacts;
	struct ztd_reaction reacts[ZTD_MSG_MAX_REACTS];
	struct ztd_shaped_run *meta_run;
	struct ztd_shaped_run *reply_run;
	struct ztd_shaped_run *body_run;
	double bubble_w;
	double bubble_h;
	double content_h;
	double react_w[ZTD_MSG_MAX_REACTS];
	bool has_custom_emoji;
	double layout_h;
	int layout_w_key;
};

struct ztd_chat_snap {
	_Atomic int refcnt;
	char channel_id[32];
	uint64_t rev;
	uint64_t snap_seq;
	int count;
	bool has_older;
	uint64_t oldest_snowflake;
	int layout_w_pt;
	int layout_scale;
	struct ztd_msg_view *msgs;
};

struct ztd_lists_snap {
	_Atomic int refcnt;
	uint64_t rev;
	uint64_t pres_rev;
	char guild_id[32];
	int n_dms;
	int n_guilds;
	int n_friends;
	int n_gchans;
	int mentions_unread;
	struct ztd_channel *dms;
	char (*dm_status)[16];
	struct ztd_guild *guilds;
	struct ztd_user *friends;
	struct ztd_channel *gchans;
};

void async_snap_init(void);
void async_snap_shutdown(void);

void async_snap_set_active_channel(const char *channel_id, int viewport_w_pt, int scale);
void async_snap_set_active_guild(const char *guild_id);
void async_snap_request_older_messages(const char *channel_id, uint64_t before_snowflake);

void async_snap_notify_lists_dirty(void);
void async_snap_notify_chat_dirty(const char *channel_id);
void async_snap_notify_presence_dirty(void);
void async_snap_notify_typing(const char *channel_id, const char *user_id, const char *username, uint64_t expires_ms);

struct ztd_lists_snap *async_snap_acquire_lists(void);
void async_snap_release_lists(struct ztd_lists_snap *s);
struct ztd_chat_snap *async_snap_acquire_chat(void);
void async_snap_release_chat(struct ztd_chat_snap *s);
uint64_t async_snap_revision(void);
bool async_snap_get_typing(const char *channel_id, char *out, size_t n);

void async_db_recent_emoji_bump(const char *key, const char *display, const char *emoji_id, int animated);
void async_db_channel_clear_unread(const char *channel_id);
void async_db_mentions_mark_read(void);
void async_config_save_deferred(void);

#endif
