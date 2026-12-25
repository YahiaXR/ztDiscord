#include "ztdiscord.h"

#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <curl/curl.h>

struct ztd_app_state g_app;
static int g_wake_pipe[2] = { -1, -1 };
static char g_crash_path[544];

static void crash_handler(int sig, siginfo_t *info, void *uctx) {
	(void)uctx;
	int fd = open(g_crash_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd >= 0) {
		char hdr[128];
		int n = snprintf(hdr, sizeof(hdr), "sig=%d code=%d addr=%p page=%d\n",
			sig, info ? info->si_code : 0, info ? info->si_addr : NULL, zmc.page);
		if (n > 0) (void)!write(fd, hdr, (size_t)n);
		void *bt[32];
		int frames = backtrace(bt, 32);
		backtrace_symbols_fd(bt, frames, fd);
		close(fd);
	}
	signal(sig, SIG_DFL);
	raise(sig);
}

static void pipe_ready(int fd, void *data) {
	(void)data;
	char buf[128];
	while (read(fd, buf, sizeof(buf)) > 0) {}

	char tok[256];
	if (zmc.page == PAGE_LOGIN && auth_qr_poll_done(tok, sizeof(tok))) {
		auth_qr_stop();
		zmc_busy(false);
		gateway_start();
		rest_bootstrap_async();
		zmc_go(PAGE_MESSAGES, 1);
		return;
	}

	if (zmc.page == PAGE_LOGIN) {
		struct ztd_auth_snap snap = auth_qr_snapshot();
		zmc_busy(snap.state == AUTH_CONNECTING || snap.state == AUTH_EXCHANGING);
	} else {
		zmc_busy(!gateway_is_connected());
	}

	ui_pivot_invalidate_overlay();
	ui_chat_invalidate_overlay();
	zmc_redraw();
}

static double render(cairo_t *cr, int page) {
	if (page == PAGE_LOGIN) return ui_login_render(cr);
	if (page == PAGE_MEDIA || page == PAGE_FILE_PICKER) return ui_media_render(cr, page);
	if (page == PAGE_CHAT || page == PAGE_MEMBERS) return ui_chat_render(cr, page);
	return ui_pivot_render(cr, page);
}

static void activate(int action, int arg) {
	if (action == ACT_BOARD_CELL) { ui_boards_activate(action, arg); return; }
	if (zmc.page == PAGE_LOGIN) ui_login_activate(action, arg);
	else if (zmc.page == PAGE_MEDIA || zmc.page == PAGE_FILE_PICKER) ui_media_activate(action, arg);
	else if (zmc.page == PAGE_CHAT || zmc.page == PAGE_MEMBERS) ui_chat_activate(action, arg);
	else ui_pivot_activate(action, arg);
}

static bool hold(int action, int arg) {
	if (zmc.page == PAGE_CHAT) return ui_chat_hold(action, arg);
	return false;
}

static void on_text(const char *typed) {
	if (ui_boards_is_typing()) { ui_boards_text(typed); return; }
	if (zmc.page == PAGE_CHAT) ui_chat_text(typed);
}

static void overlay(int page) {
	if (page == PAGE_CHAT) ui_chat_overlay(page);
	else if (page == PAGE_MEDIA || page == PAGE_FILE_PICKER) ui_media_overlay(page);
	else ui_pivot_overlay(page);
	ui_boards_overlay();
}

static bool on_touch(int phase, int id, double x, double y, uint32_t time) {
	if (ui_boards_touch(phase, id, x, y, time)) return true;
	if (zmc.page == PAGE_CHAT) return ui_chat_touch(phase, id, x, y, time);
	if (zmc.page == PAGE_MEDIA) return ui_media_touch(phase, id, x, y, time);
	if (zmc.page == PAGE_MESSAGES || zmc.page == PAGE_SERVERS ||
	    zmc.page == PAGE_FRIENDS || zmc.page == PAGE_GUILD_CHANNELS) {
		return ui_pivot_touch(phase, id, x, y, time);
	}
	return false;
}

static void on_resized(void) {
	ui_pivot_resized();
	ui_chat_resized();
	ui_media_resized();
}

static void on_arrived(int page) {
	if (page == PAGE_MESSAGES || page == PAGE_SERVERS || page == PAGE_FRIENDS) {
		zmc_pivot_changed();
	}
	if (page == PAGE_CHAT) {
		ui_chat_on_arrived();
		if (g_app.force_scroll_end) {
			g_app.force_scroll_end = false;
			zmc_scroll_end();
		}
	}
}

static bool on_back(void) {
	if (ui_boards_back()) return true;
	if (zmc.page == PAGE_LOGIN) return false;
	if (zmc.page == PAGE_MEDIA || zmc.page == PAGE_FILE_PICKER) return ui_media_back(zmc.page);
	if (zmc.page == PAGE_CHAT) return ui_chat_back();
	if (zmc.page == PAGE_MEMBERS) {
		zmc_go(PAGE_CHAT, -1);
		return true;
	}
	if (zmc.page == PAGE_GUILD_CHANNELS) {
		zmc_go(PAGE_SERVERS, -1);
		return true;
	}
	if (zmc.page == PAGE_MENTIONS || zmc.page == PAGE_SETTINGS) {
		zmc_go(PAGE_MESSAGES, -1);
		return true;
	}
	if (zmc.page != PAGE_MESSAGES) {
		zmc_go(PAGE_MESSAGES, -1);
		return true;
	}
	return false;
}

static const struct zmc_app app = {
	.app_id = "ztdiscord",
	.title = "ztDiscord",
	.caps = "ZTDISCORD",
	.render = render,
	.activate = activate,
	.back = on_back,
	.arrived = on_arrived,
	.hold = hold,
	.text = on_text,
	.overlay = overlay,
	.touch = on_touch,
	.resized = on_resized,
	.overlay_above_header = true,
};

int main(int argc, char **argv) {
	curl_global_init(CURL_GLOBAL_DEFAULT);
	memset(&g_app, 0, sizeof(g_app));
	const char *pf = getenv("ZTMETRO_PERFLOG");
	g_app.log_perf = (pf && strcmp(pf, "0") != 0);

	struct ztd_config cfg;
	bool has_token = config_load(&cfg);
	platform_apply_theme_from_config(&cfg);

	int render_page = -1;
	const char *render_out = NULL;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
			printf("Usage: %s [--accent NAME|#RRGGBB] [--light|--dark] [--render PAGE OUT.png]\n", argv[0]);
			curl_global_cleanup();
			return 0;
		} else if (strcmp(argv[i], "--accent") == 0 && i + 1 < argc) {
			setenv("ZTDISCORD_ACCENT", argv[++i], 1);
			platform_apply_theme_from_config(&cfg);
		} else if (strcmp(argv[i], "--light") == 0) {
			setenv("ZTDISCORD_THEME", "light", 1);
			platform_apply_theme_from_config(&cfg);
		} else if (strcmp(argv[i], "--dark") == 0) {
			setenv("ZTDISCORD_THEME", "dark", 1);
			platform_apply_theme_from_config(&cfg);
		} else if (strcmp(argv[i], "--render") == 0 && i + 2 < argc) {
			render_page = atoi(argv[++i]);
			render_out = argv[++i];
		}
	}

	if (pipe2(g_wake_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
		g_wake_pipe[0] = g_wake_pipe[1] = -1;
	}
	char cdir[480];
	platform_cache_dir(cdir, sizeof(cdir));
	snprintf(g_crash_path, sizeof(g_crash_path), "%s/crash.log", cdir);
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = crash_handler;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGABRT, &sa, NULL);
	store_init(g_wake_pipe[1]);
	media_init();
	audio_msg_init();
	rest_init();

	if (render_page >= 0 && render_out) {
		int rc = zmc_render_png(&app, render_page, 800, render_out);
		media_shutdown();
		store_close();
		curl_global_cleanup();
		return rc;
	}

	if (g_wake_pipe[0] >= 0) zmc_watch_fd(g_wake_pipe[0], pipe_ready, NULL);

	int first_page = PAGE_LOGIN;
	if (has_token) {
		first_page = PAGE_MESSAGES;
		gateway_start();
		rest_bootstrap_async();
	} else {
		auth_qr_start();
	}

	if (g_app.log_perf) {
		fprintf(stderr, "[ztdiscord] start page=%d ztos=%d accent=#%06X theme=%s\n",
			first_page, platform_ztos_live_tiles_enabled() ? 1 : 0,
			zmc.accent & 0xFFFFFFu, zmc.theme == ZMC_THEME_LIGHT ? "light" : "dark");
	}

	int rc = zmc_run(&app, first_page);

	auth_qr_stop();
	gateway_stop();
	audio_msg_shutdown();
	media_shutdown();
	rest_shutdown();
	store_close();
	curl_global_cleanup();
	return rc;
}
