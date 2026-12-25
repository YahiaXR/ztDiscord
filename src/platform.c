#include "ztdiscord.h"
#include "ztlivetile.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <dbus/dbus.h>
#include <openssl/evp.h>

static pthread_mutex_t g_cfg_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_cfg_io_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ztd_config g_cfg;

static pthread_mutex_t g_dir_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_dir_cache[8][512];
static int g_dir_cache_n = 0;

static _Atomic int g_ztos_live_tiles_cached = -1;

int platform_ensure_dir(const char *path, unsigned mode) {
	if (!path || !path[0]) return -1;
	size_t len = strlen(path);
	if (len >= 512) return -1;
	pthread_mutex_lock(&g_dir_lock);
	for (int i = 0; i < g_dir_cache_n; i++) {
		if (strcmp(g_dir_cache[i], path) == 0) {
			pthread_mutex_unlock(&g_dir_lock);
			return 0;
		}
	}
	pthread_mutex_unlock(&g_dir_lock);
	char tmp[512];
	memcpy(tmp, path, len + 1);
	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
			*p = '/';
		}
	}
	if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
	pthread_mutex_lock(&g_dir_lock);
	bool found = false;
	for (int i = 0; i < g_dir_cache_n; i++) {
		if (strcmp(g_dir_cache[i], path) == 0) { found = true; break; }
	}
	if (!found && g_dir_cache_n < 8) {
		memcpy(g_dir_cache[g_dir_cache_n], path, len + 1);
		g_dir_cache_n++;
	}
	pthread_mutex_unlock(&g_dir_lock);
	return 0;
}

void platform_config_path(char *out, size_t n) {
	const char *xdg = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");
	char dir[480];
	if (xdg && xdg[0]) snprintf(dir, sizeof(dir), "%s/ztdiscord", xdg);
	else snprintf(dir, sizeof(dir), "%s/.config/ztdiscord", home ? home : "/tmp");
	platform_ensure_dir(dir, 0700);
	snprintf(out, n, "%s/config", dir);
}

void platform_cache_dir(char *out, size_t n) {
	const char *xdg = getenv("XDG_CACHE_HOME");
	const char *home = getenv("HOME");
	if (xdg && xdg[0]) snprintf(out, n, "%s/ztdiscord", xdg);
	else snprintf(out, n, "%s/.cache/ztdiscord", home ? home : "/tmp");
	platform_ensure_dir(out, 0700);
}

void platform_db_path(char *out, size_t n) {
	char dir[480];
	platform_cache_dir(dir, sizeof(dir));
	snprintf(out, n, "%s/store.db", dir);
}

void platform_avatar_dir(char *out, size_t n) {
	char dir[440];
	platform_cache_dir(dir, sizeof(dir));
	snprintf(out, n, "%s/avatars", dir);
	platform_ensure_dir(out, 0700);
}

void platform_media_dir(char *out, size_t n) {
	char dir[440];
	platform_cache_dir(dir, sizeof(dir));
	snprintf(out, n, "%s/media", dir);
	platform_ensure_dir(out, 0700);
}

void platform_downloads_dir(char *out, size_t n) {
	const char *home = getenv("HOME");
	snprintf(out, n, "%s/Downloads", home && home[0] ? home : "/tmp");
	platform_ensure_dir(out, 0755);
}

bool platform_ztos_live_tiles_enabled(void) {
	int cached = atomic_load_explicit(&g_ztos_live_tiles_cached, memory_order_relaxed);
	if (cached >= 0) return cached != 0;
	bool enabled = false;
	const char *env = getenv("ZTOS_LIVE_TILES");
	if (env && env[0]) {
		enabled = strcmp(env, "0") != 0;
	} else {
		const char *rt = getenv("XDG_RUNTIME_DIR");
		const char *home = getenv("HOME");
		char path[512];
		if (rt && rt[0]) {
			snprintf(path, sizeof(path), "%s/ztmetro.ctl", rt);
			if (access(path, W_OK) == 0) enabled = true;
		}
		if (!enabled && home && home[0]) {
			snprintf(path, sizeof(path), "%s/.config/ztmetro/config", home);
			if (access(path, F_OK) == 0) enabled = true;
		}
	}
	atomic_store_explicit(&g_ztos_live_tiles_cached, enabled ? 1 : 0, memory_order_relaxed);
	return enabled;
}

uint32_t platform_parse_accent(const char *val) {
	if (!val || !val[0]) return 0x5865F2;
	if (val[0] == '#') val++;
	if (strcasecmp(val, "blurple") == 0) return 0x5865F2;
	if (strcasecmp(val, "blue") == 0) return 0x0078D7;
	if (strcasecmp(val, "cyan") == 0) return 0x1BA1E2;
	if (strcasecmp(val, "teal") == 0) return 0x00ABA9;
	if (strcasecmp(val, "green") == 0) return 0x60A917;
	if (strcasecmp(val, "orange") == 0) return 0xFA6800;
	if (strcasecmp(val, "red") == 0) return 0xE51400;
	if (strcasecmp(val, "pink") == 0) return 0xF472D0;
	if (strcasecmp(val, "purple") == 0) return 0x6A00FF;
	char *end = NULL;
	unsigned long v = strtoul(val, &end, 16);
	if (end && end != val) return (uint32_t)(v & 0xFFFFFFu);
	return 0x5865F2;
}

void platform_apply_theme_from_config(const struct ztd_config *cfg) {
	if (platform_ztos_live_tiles_enabled()) {
		zmc_config_style();
		zmc_config_theme();
		return;
	}
	const char *env_accent = getenv("ZTDISCORD_ACCENT");
	const char *env_theme = getenv("ZTDISCORD_THEME");
	if (env_accent && env_accent[0]) zmc.accent = platform_parse_accent(env_accent);
	else if (cfg && cfg->accent[0]) zmc.accent = platform_parse_accent(cfg->accent);
	else zmc.accent = 0x5865F2;
	if (env_theme && strcasecmp(env_theme, "light") == 0) zmc.theme = ZMC_THEME_LIGHT;
	else if (env_theme && strcasecmp(env_theme, "dark") == 0) zmc.theme = ZMC_THEME_DARK;
	else if (cfg && strcasecmp(cfg->theme, "light") == 0) zmc.theme = ZMC_THEME_LIGHT;
	else zmc.theme = ZMC_THEME_DARK;
}

static void dbus_send_notification(const char *title, const char *body) {
	DBusError err;
	dbus_error_init(&err);
	DBusConnection *conn = dbus_bus_get(DBUS_BUS_SESSION, &err);
	if (!conn || dbus_error_is_set(&err)) {
		if (conn) dbus_connection_unref(conn);
		if (dbus_error_is_set(&err)) dbus_error_free(&err);
		return;
	}
	DBusMessage *msg = dbus_message_new_method_call(
		"org.freedesktop.Notifications",
		"/org/freedesktop/Notifications",
		"org.freedesktop.Notifications",
		"Notify");
	if (!msg) {
		dbus_connection_unref(conn);
		return;
	}
	const char *app_name = "ztDiscord";
	const char *icon = "ztdiscord";
	dbus_uint32_t replaces_id = 0;
	dbus_int32_t timeout = 4000;
	DBusMessageIter args, actions, hints;
	dbus_message_iter_init_append(msg, &args);
	dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &app_name);
	dbus_message_iter_append_basic(&args, DBUS_TYPE_UINT32, &replaces_id);
	dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &icon);
	dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &title);
	dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &body);
	dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "s", &actions);
	dbus_message_iter_close_container(&args, &actions);
	dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "{sv}", &hints);
	dbus_message_iter_close_container(&args, &hints);
	dbus_message_iter_append_basic(&args, DBUS_TYPE_INT32, &timeout);
	dbus_connection_send(conn, msg, NULL);
	dbus_connection_flush(conn);
	dbus_message_unref(msg);
	dbus_connection_unref(conn);
}

void platform_notify(const char *title, const char *body, int unread_count) {
	if (!title) title = "ztDiscord";
	if (!body) body = "";
	if (platform_ztos_live_tiles_enabled()) {
		char count_buf[16];
		snprintf(count_buf, sizeof(count_buf), "%d", unread_count > 0 ? unread_count : 0);
		struct zt_live_tile t = {
			.title = "Discord",
			.value = unread_count > 0 ? count_buf : "",
			.sub = title,
			.lines = { body, NULL, NULL },
			.anim = "flip",
			.count = unread_count,
			.progress = -1,
		};
		zt_live_tile_write("ztdiscord", &t);
	} else {
		dbus_send_notification(title, body);
	}
}

void platform_clear_live_tile(void) {
	if (platform_ztos_live_tiles_enabled()) zt_live_tile_clear("ztdiscord");
}

uint64_t platform_now_us(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

uint64_t platform_now_ms(void) {
	return platform_now_us() / 1000ULL;
}

int64_t platform_wall_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

void platform_copy_text(const char *text) {
	if (!text || !text[0]) return;
	int p[2];
	if (pipe2(p, O_CLOEXEC) != 0) return;
	pid_t pid = fork();
	if (pid < 0) {
		close(p[0]);
		close(p[1]);
		return;
	}
	if (pid == 0) {
		close(p[1]);
		pid_t grand = fork();
		if (grand == 0) {
			dup2(p[0], STDIN_FILENO);
			close(p[0]);
			execlp("wl-copy", "wl-copy", (char *)NULL);
			_exit(127);
		}
		close(p[0]);
		_exit(0);
	}
	close(p[0]);
	size_t len = strlen(text);
	size_t off = 0;
	while (off < len) {
		ssize_t w = write(p[1], text + off, len - off);
		if (w <= 0) break;
		off += (size_t)w;
	}
	close(p[1]);
	while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
}

bool platform_b64_encode(const uint8_t *in, size_t len, char *out, size_t out_n) {
	size_t need = 4 * ((len + 2) / 3) + 1;
	if (!out || out_n < need) return false;
	int n = EVP_EncodeBlock((unsigned char *)out, in, (int)len);
	if (n < 0) return false;
	out[n] = '\0';
	return true;
}

bool platform_b64url_encode_nopad(const uint8_t *in, size_t len, char *out, size_t out_n) {
	if (!platform_b64_encode(in, len, out, out_n)) return false;
	size_t n = strlen(out);
	while (n > 0 && out[n - 1] == '=') out[--n] = '\0';
	for (size_t i = 0; i < n; i++) {
		if (out[i] == '+') out[i] = '-';
		else if (out[i] == '/') out[i] = '_';
	}
	return true;
}

int platform_b64_decode(const char *in, uint8_t *out, size_t out_cap) {
	if (!in || !out) return -1;
	size_t len = strlen(in);
	size_t padded_len = (len + 3) & ~(size_t)3;
	char stack_tmp[2056];
	char *tmp = (padded_len + 1 <= sizeof(stack_tmp)) ? stack_tmp : malloc(padded_len + 1);
	if (!tmp) return -1;
	for (size_t i = 0; i < len; i++) {
		char c = in[i];
		if (c == '-') c = '+';
		else if (c == '_') c = '/';
		tmp[i] = c;
	}
	for (size_t i = len; i < padded_len; i++) tmp[i] = '=';
	tmp[padded_len] = '\0';
	size_t pad = 0;
	if (padded_len >= 1 && tmp[padded_len - 1] == '=') pad++;
	if (padded_len >= 2 && tmp[padded_len - 2] == '=') pad++;
	size_t max_out = (padded_len / 4) * 3;
	if (out_cap < max_out) {
		if (tmp != stack_tmp) free(tmp);
		return -1;
	}
	int n = EVP_DecodeBlock(out, (const unsigned char *)tmp, (int)padded_len);
	if (tmp != stack_tmp) free(tmp);
	if (n < 0) return -1;
	n -= (int)pad;
	return n >= 0 ? n : -1;
}

bool platform_sha256(const uint8_t *in, size_t len, uint8_t out[32]) {
	unsigned int olen = 0;
	return EVP_Digest(in, len, out, &olen, EVP_sha256(), NULL) == 1 && olen == 32;
}

void platform_build_super_properties(char *out, size_t n) {
	const char *json =
		"{\"os\":\"Linux\",\"browser\":\"Chrome\",\"device\":\"\","
		"\"system_locale\":\"en-US\",\"browser_user_agent\":\"" ZTD_WEB_UA "\","
		"\"browser_version\":\"131.0.0.0\",\"os_version\":\"\","
		"\"referrer\":\"\",\"referring_domain\":\"\","
		"\"referrer_current\":\"\",\"referring_domain_current\":\"\","
		"\"release_channel\":\"stable\",\"client_build_number\":358000,"
		"\"client_event_source\":null}";
	platform_b64_encode((const uint8_t *)json, strlen(json), out, n);
}

static void unescape_cfg_val(const char *src, char *out, size_t n) {
	size_t j = 0;
	for (size_t i = 0; src[i] && j + 1 < n; i++) {
		if (src[i] == '\\' && src[i + 1] == 'n') { out[j++] = '\n'; i++; }
		else if (src[i] == '\\' && src[i + 1] == '\\') { out[j++] = '\\'; i++; }
		else out[j++] = src[i];
	}
	out[j] = '\0';
}

static void write_escaped_cfg(FILE *f, const char *key, const char *val) {
	fprintf(f, "%s=", key);
	for (const char *p = val; *p; p++) {
		if (*p == '\n') fputs("\\n", f);
		else if (*p == '\\') fputs("\\\\", f);
		else if (*p != '\r') fputc(*p, f);
	}
	fputc('\n', f);
}

bool config_load(struct ztd_config *cfg) {
	char path[544];
	platform_config_path(path, sizeof(path));
	struct ztd_config tmp;
	memset(&tmp, 0, sizeof(tmp));
	snprintf(tmp.status, sizeof(tmp.status), "online");
	FILE *f = fopen(path, "r");
	if (!f) {
		pthread_mutex_lock(&g_cfg_lock);
		g_cfg = tmp;
		pthread_mutex_unlock(&g_cfg_lock);
		if (cfg) *cfg = tmp;
		return false;
	}
	char line[1024];
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (strncmp(line, "token=", 6) == 0) snprintf(tmp.token, sizeof(tmp.token), "%.255s", line + 6);
		else if (strncmp(line, "user_id=", 8) == 0) snprintf(tmp.user_id, sizeof(tmp.user_id), "%.31s", line + 8);
		else if (strncmp(line, "username=", 9) == 0) snprintf(tmp.username, sizeof(tmp.username), "%.95s", line + 9);
		else if (strncmp(line, "global_name=", 12) == 0) snprintf(tmp.global_name, sizeof(tmp.global_name), "%.95s", line + 12);
		else if (strncmp(line, "avatar=", 7) == 0) snprintf(tmp.avatar, sizeof(tmp.avatar), "%.95s", line + 7);
		else if (strncmp(line, "status=", 7) == 0) snprintf(tmp.status, sizeof(tmp.status), "%.23s", line + 7);
		else if (strncmp(line, "custom_status=", 14) == 0) unescape_cfg_val(line + 14, tmp.custom_status, sizeof(tmp.custom_status));
		else if (strncmp(line, "bio=", 4) == 0) unescape_cfg_val(line + 4, tmp.bio, sizeof(tmp.bio));
		else if (strncmp(line, "pronouns=", 9) == 0) unescape_cfg_val(line + 9, tmp.pronouns, sizeof(tmp.pronouns));
		else if (strncmp(line, "clan_tag=", 9) == 0) snprintf(tmp.clan_tag, sizeof(tmp.clan_tag), "%.15s", line + 9);
		else if (strncmp(line, "accent=", 7) == 0) snprintf(tmp.accent, sizeof(tmp.accent), "%.31s", line + 7);
		else if (strncmp(line, "theme=", 6) == 0) snprintf(tmp.theme, sizeof(tmp.theme), "%.15s", line + 6);
		else if (strncmp(line, "session_id=", 11) == 0) snprintf(tmp.session_id, sizeof(tmp.session_id), "%.127s", line + 11);
		else if (strncmp(line, "resume_url=", 11) == 0) snprintf(tmp.resume_url, sizeof(tmp.resume_url), "%.255s", line + 11);
		else if (strncmp(line, "seq=", 4) == 0) tmp.seq = strtoll(line + 4, NULL, 10);
		else if (strncmp(line, "premium_type=", 13) == 0) tmp.premium_type = atoi(line + 13);
	}
	fclose(f);
	pthread_mutex_lock(&g_cfg_lock);
	g_cfg = tmp;
	pthread_mutex_unlock(&g_cfg_lock);
	if (cfg) *cfg = tmp;
	return tmp.token[0] != '\0';
}

static bool config_write_disk_locked(const struct ztd_config *cfg) {
	char path[544], tmp_path[608];
	platform_config_path(path, sizeof(path));
	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d.%lu", path, (int)getpid(), (unsigned long)pthread_self());
	int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) return false;
	FILE *f = fdopen(fd, "w");
	if (!f) {
		close(fd);
		unlink(tmp_path);
		return false;
	}
	if (cfg->token[0]) fprintf(f, "token=%s\n", cfg->token);
	if (cfg->user_id[0]) fprintf(f, "user_id=%s\n", cfg->user_id);
	if (cfg->username[0]) fprintf(f, "username=%s\n", cfg->username);
	if (cfg->global_name[0]) fprintf(f, "global_name=%s\n", cfg->global_name);
	if (cfg->avatar[0]) fprintf(f, "avatar=%s\n", cfg->avatar);
	if (cfg->status[0]) fprintf(f, "status=%s\n", cfg->status);
	if (cfg->custom_status[0]) write_escaped_cfg(f, "custom_status", cfg->custom_status);
	if (cfg->bio[0]) write_escaped_cfg(f, "bio", cfg->bio);
	if (cfg->pronouns[0]) write_escaped_cfg(f, "pronouns", cfg->pronouns);
	if (cfg->clan_tag[0]) fprintf(f, "clan_tag=%s\n", cfg->clan_tag);
	if (cfg->accent[0]) fprintf(f, "accent=%s\n", cfg->accent);
	if (cfg->theme[0]) fprintf(f, "theme=%s\n", cfg->theme);
	if (cfg->session_id[0]) fprintf(f, "session_id=%s\n", cfg->session_id);
	if (cfg->resume_url[0]) fprintf(f, "resume_url=%s\n", cfg->resume_url);
	if (cfg->seq > 0) fprintf(f, "seq=%lld\n", (long long)cfg->seq);
	if (cfg->premium_type > 0) fprintf(f, "premium_type=%d\n", cfg->premium_type);
	fflush(f);
	fsync(fileno(f));
	fclose(f);
	chmod(tmp_path, 0600);
	if (rename(tmp_path, path) != 0) {
		unlink(tmp_path);
		return false;
	}
	return true;
}

bool config_save(const struct ztd_config *cfg) {
	if (!cfg) return false;
	pthread_mutex_lock(&g_cfg_io_lock);
	pthread_mutex_lock(&g_cfg_lock);
	g_cfg = *cfg;
	struct ztd_config snap = g_cfg;
	pthread_mutex_unlock(&g_cfg_lock);
	bool ok = config_write_disk_locked(&snap);
	pthread_mutex_unlock(&g_cfg_io_lock);
	return ok;
}

void config_flush_now(void) {
	pthread_mutex_lock(&g_cfg_io_lock);
	pthread_mutex_lock(&g_cfg_lock);
	struct ztd_config snap = g_cfg;
	pthread_mutex_unlock(&g_cfg_lock);
	(void)config_write_disk_locked(&snap);
	pthread_mutex_unlock(&g_cfg_io_lock);
}

void config_clear_token(struct ztd_config *cfg) {
	memset(cfg->token, 0, sizeof(cfg->token));
	memset(cfg->user_id, 0, sizeof(cfg->user_id));
	memset(cfg->username, 0, sizeof(cfg->username));
	memset(cfg->global_name, 0, sizeof(cfg->global_name));
	memset(cfg->avatar, 0, sizeof(cfg->avatar));
	memset(cfg->custom_status, 0, sizeof(cfg->custom_status));
	memset(cfg->bio, 0, sizeof(cfg->bio));
	memset(cfg->pronouns, 0, sizeof(cfg->pronouns));
	memset(cfg->clan_tag, 0, sizeof(cfg->clan_tag));
	memset(cfg->session_id, 0, sizeof(cfg->session_id));
	memset(cfg->resume_url, 0, sizeof(cfg->resume_url));
	cfg->seq = 0;
	cfg->premium_type = 0;
	config_save(cfg);
}

struct ztd_config config_snapshot(void) {
	pthread_mutex_lock(&g_cfg_lock);
	struct ztd_config copy = g_cfg;
	pthread_mutex_unlock(&g_cfg_lock);
	return copy;
}

void config_set(const struct ztd_config *cfg) {
	if (!cfg) return;
	pthread_mutex_lock(&g_cfg_lock);
	g_cfg = *cfg;
	pthread_mutex_unlock(&g_cfg_lock);
	async_config_save_deferred();
}
