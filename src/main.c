#include "ztdiscord.h"
#include "perf.h"
#include "zrnmetrorender.h"

#include <execinfo.h>
#include <fcntl.h>
#include <malloc.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <curl/curl.h>

struct ztd_app_state g_app;
static int g_wake_pipe[2] = { -1, -1 };
static char g_crash_path[544];

static enum ztd_gpu_page g_nav_page = GPU_PAGE_LOGIN;
static enum ztd_gpu_page g_nav_from = GPU_PAGE_LOGIN;
static int g_nav_dir = 1;
static bool g_nav_anim = false;
static uint64_t g_nav_start_us = 0;
static const double g_nav_total_ms = 340.0;

static bool g_master_loop = false;
static uint64_t g_idle_since_us = 0;
static bool g_idle_trimmed = false;
static bool g_gl_inited = false;

struct pending_touch {
	bool valid;
	int id;
	double x, y;
	uint32_t time;
};
static struct pending_touch g_pending_touch;
static bool g_touch_owned = false;
static int g_touch_owner_id = -1;

static uint64_t g_last_list_rev = 0;
static uint64_t g_last_msg_rev = 0;
static uint64_t g_last_media_rev = 0;
static uint64_t g_last_pres_rev = 0;
static uint64_t g_last_snap_rev = 0;
static bool g_last_gw_conn = false;

static enum ztd_gpu_page g_bench_page = GPU_PAGE_PIVOT;
static bool g_bench_done_chat = false;
static bool g_bench_done_piv = false;
static bool g_bench_done_emo = false;

static bool is_secondary_page(enum ztd_gpu_page p) {
	return p == GPU_PAGE_GUILD_CHANNELS || p == GPU_PAGE_SETTINGS ||
	       p == GPU_PAGE_MENTIONS || p == GPU_PAGE_MEMBERS;
}

static bool is_media_page(enum ztd_gpu_page p) {
	return p == GPU_PAGE_MEDIA || p == GPU_PAGE_FILE_PICKER;
}

enum ztd_gpu_page ztd_nav_page(void) {
	return g_nav_page;
}

bool ztd_nav_in_transition(void) {
	return g_nav_anim;
}

void ztd_set_keyboard(bool show, int osk_bottom_pt) {
	zmc.page_solid = true;
	zmc.page_rgb = zmc_bg_color();
	if (show) zmc_osk_box(osk_bottom_pt);
	zmc_keyboard(show);
}

void ztd_nav_go(enum ztd_gpu_page page, int dir) {
	if (page == g_nav_page && !g_nav_anim) return;

	enum ztd_gpu_page old_page = g_nav_page;
	if (old_page == GPU_PAGE_LOGIN) {
		ui_login_leave();
	} else if (old_page == GPU_PAGE_PIVOT) {
		ui_pivot_on_leave();
	} else if (old_page == GPU_PAGE_CHAT && page != GPU_PAGE_MEMBERS) {
		ui_chat_on_leave();
	} else if (is_secondary_page(old_page)) {
		ui_secondary_on_leave(old_page);
	} else if (is_media_page(old_page)) {
		ui_media_on_leave(old_page);
	}

	if (page == GPU_PAGE_PIVOT) {
		ui_pivot_on_enter();
	} else if (page == GPU_PAGE_CHAT) {
		ui_chat_on_enter();
	} else if (is_secondary_page(page)) {
		ui_secondary_on_enter(page);
	}

	g_nav_from = old_page;
	g_nav_page = page;
	g_nav_dir = (dir >= 0) ? 1 : -1;
	g_nav_anim = true;
	g_nav_start_us = platform_now_us();

	g_touch_owned = false;
	g_touch_owner_id = -1;
	g_pending_touch.valid = false;
	g_idle_trimmed = false;
	g_idle_since_us = 0;

	ztd_frame_sync();
	zmc_present();
}

static void crash_handler(int sig, siginfo_t *info, void *uctx) {
	(void)uctx;
	int fd = open(g_crash_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd >= 0) {
		char hdr[128];
		int n = snprintf(hdr, sizeof(hdr), "sig=%d code=%d addr=%p page=%d\n",
			sig, info ? info->si_code : 0, info ? info->si_addr : NULL, (int)g_nav_page);
		if (n > 0) (void)!write(fd, hdr, (size_t)n);
		void *bt[32];
		int frames = backtrace(bt, 32);
		backtrace_symbols_fd(bt, frames, fd);
		close(fd);
	}
	signal(sig, SIG_DFL);
	raise(sig);
}

static bool dispatch_touch(int phase, int id, double x, double y, uint32_t time) {
	if (ui_boards_touch(phase, id, x, y, time)) return true;
	if (g_nav_page == GPU_PAGE_LOGIN) return ui_login_touch(phase, id, x, y, time);
	if (g_nav_page == GPU_PAGE_PIVOT) return ui_pivot_touch(phase, id, x, y, time);
	if (g_nav_page == GPU_PAGE_CHAT) return ui_chat_touch(phase, id, x, y, time);
	if (is_secondary_page(g_nav_page)) return ui_secondary_touch(g_nav_page, phase, id, x, y, time);
	if (is_media_page(g_nav_page)) return ui_media_touch(g_nav_page, phase, id, x, y, time);
	return false;
}

static void flush_pending_touch(void) {
	if (!g_pending_touch.valid) return;
	struct pending_touch pt = g_pending_touch;
	g_pending_touch.valid = false;
	(void)dispatch_touch(1, pt.id, pt.x, pt.y, pt.time);
}

static void draw_page(enum ztd_gpu_page p) {
	if (p == GPU_PAGE_LOGIN) ui_login_render();
	else if (p == GPU_PAGE_PIVOT) ui_pivot_render();
	else if (p == GPU_PAGE_CHAT) ui_chat_render();
	else if (is_secondary_page(p)) ui_secondary_render(p);
	else if (is_media_page(p)) ui_media_render(p);
}

static void master_frame_step(void) {
	flush_pending_touch();
	if (ui_boards_wants_frame()) ui_boards_step_frame();
	if (g_nav_page == GPU_PAGE_LOGIN && ui_login_wants_frame()) ui_login_step_frame();
	else if (g_nav_page == GPU_PAGE_PIVOT && ui_pivot_wants_frame()) ui_pivot_step_frame();
	else if (g_nav_page == GPU_PAGE_CHAT && ui_chat_wants_frame()) ui_chat_step_frame();
	else if (is_secondary_page(g_nav_page) && ui_secondary_wants_frame(g_nav_page)) ui_secondary_step_frame(g_nav_page);
	else if (is_media_page(g_nav_page) && ui_media_wants_frame(g_nav_page)) ui_media_step_frame(g_nav_page);
	if (perf_auto_active()) perf_auto_tick();
	ztd_frame_sync();
	if (g_master_loop || zmc.dirty) zmc_present();
}

void ztd_frame_sync(void) {
	bool want = g_nav_anim || ui_login_wants_frame() || ui_pivot_wants_frame() ||
	            ui_chat_wants_frame() || ui_boards_wants_frame() ||
	            ui_secondary_wants_frame(g_nav_page) || ui_media_wants_frame(g_nav_page) ||
	            perf_auto_active();
	if (want) {
		g_idle_trimmed = false;
		g_idle_since_us = 0;
		if (!g_master_loop) {
			g_master_loop = true;
			zmc_on_frame(master_frame_step);
		}
	} else if (g_master_loop) {
		g_master_loop = false;
		zmc_on_frame(NULL);
		g_idle_since_us = platform_now_us();
	}
}

static void idle_trim_tick(void) {
	if (perf_auto_active()) {
		perf_auto_tick();
		ztd_frame_sync();
		return;
	}
	if (g_master_loop || g_idle_trimmed) return;
	if (g_idle_since_us == 0) {
		g_idle_since_us = platform_now_us();
		return;
	}
	if (platform_now_us() - g_idle_since_us >= 5000000ULL) {
		g_idle_trimmed = true;
		media_trim_idle();
		gpu_text_trim_idle();
		gpu_batch_trim_idle(GPU_IDLE_TEX_BUDGET_BYTES);
		malloc_trim(0);
	}
}

static void pipe_ready(int fd, void *data) {
	(void)data;
	char buf[128];
	while (read(fd, buf, sizeof(buf)) > 0) {}

	char tok[256];
	if (g_nav_page == GPU_PAGE_LOGIN && auth_qr_poll_done(tok, sizeof(tok))) {
		ui_login_leave();
		auth_qr_stop();
		gateway_start();
		rest_bootstrap_async();
		ztd_nav_go(GPU_PAGE_PIVOT, 1);
		return;
	}

	if (g_nav_page == GPU_PAGE_LOGIN) {
		zmc_present();
		return;
	}

	bool gw = gateway_is_connected();
	if (gw != g_last_gw_conn) {
		g_last_gw_conn = gw;
	}

	uint64_t lr = store_list_revision();
	uint64_t mr = store_msg_revision();
	uint64_t medr = media_revision();
	uint64_t pr = store_presence_revision();
	uint64_t sr = async_snap_revision();

	bool list_chg = (lr != g_last_list_rev);
	bool msg_chg = (mr != g_last_msg_rev);
	bool med_chg = (medr != g_last_media_rev);
	bool pres_chg = (pr != g_last_pres_rev);
	bool snap_chg = (sr != g_last_snap_rev);
	g_last_list_rev = lr;
	g_last_msg_rev = mr;
	g_last_media_rev = medr;
	g_last_pres_rev = pr;
	g_last_snap_rev = sr;

	if (list_chg) async_snap_notify_lists_dirty();
	if (pres_chg) async_snap_notify_presence_dirty();
	if (msg_chg && g_app.active_channel_id[0]) async_snap_notify_chat_dirty(g_app.active_channel_id);

	static uint64_t last_bg_wake = 0;
	uint64_t now = platform_now_ms();
	bool urgent = list_chg || msg_chg || snap_chg;
	if (!urgent && now - last_bg_wake < 100) return;
	last_bg_wake = now;

	if (list_chg || msg_chg || med_chg || pres_chg || snap_chg) {
		zmc_present();
	}
	ztd_frame_sync();
}

static double render(cairo_t *cr, int page) {
	(void)cr;
	(void)page;
	zmc.page_solid = true;
	zmc.page_rgb = zmc_bg_color();
	return zmc.height;
}

static void on_text(const char *typed) {
	if (ui_boards_is_typing()) { ui_boards_text(typed); return; }
	if (is_secondary_page(g_nav_page) && ui_secondary_is_typing(g_nav_page)) {
		ui_secondary_text(g_nav_page, typed);
		return;
	}
	if (g_nav_page == GPU_PAGE_CHAT && ui_chat_is_typing()) ui_chat_text(typed);
}

static void bench_render_current(void) {
	int scale = zmc.scale > 0 ? zmc.scale : 1;
	gpu_batch_begin_frame(zmc.width, zmc.height, scale, true, zmc_bg_color());
	if (!ui_boards_covers_screen()) draw_page(g_bench_page);
	ui_boards_overlay();
	gpu_batch_end_frame();
}

static void overlay(int page) {
	(void)page;
	int scale = zmc.scale > 0 ? zmc.scale : 1;
	if (!g_gl_inited) {
		g_gl_inited = true;
		gpu_batch_init();
		gpu_text_init(scale);
		malloc_trim(0);
		if (perf_bench_no_vsync()) gpu_batch_set_no_vsync(true);
	}
	gpu_text_set_scale(scale);
	zmc.page_solid = true;
	zmc.page_rgb = zmc_bg_color();

	flush_pending_touch();
	perf_frame_begin();
	gpu_batch_begin_frame(zmc.width, zmc.height, scale, true, zmc_bg_color());

	if (g_nav_anim) {
		double elapsed_ms = (double)(platform_now_us() - g_nav_start_us) / 1000.0;
		if (elapsed_ms < 130.0) {
			double t = elapsed_ms / 130.0;
			double e = t * t;
			double deg = (g_nav_dir > 0 ? 68.0 : -68.0) * e;
			double depth = -90.0 * e;
			double trav = (g_nav_dir > 0 ? -28.0 : 28.0) * e;
			gpu_batch_push_turnstile(0.0, deg, depth, trav);
			gpu_batch_push_alpha((float)(1.0 - e));
			draw_page(g_nav_from);
			gpu_batch_pop_alpha();
			gpu_batch_pop_transform();
		} else if (elapsed_ms < g_nav_total_ms) {
			double t = (elapsed_ms - 130.0) / 210.0;
			double ang = 0.0, dp = 0.0, tr = 0.0, al = 1.0;
			zmr_entrance(t, 950.0, &ang, &dp, &tr, &al);
			double sgn = (g_nav_dir > 0 ? -1.0 : 1.0);
			gpu_batch_push_turnstile(0.0, sgn * ang, dp, -sgn * tr * 0.45);
			gpu_batch_push_alpha((float)al);
			draw_page(g_nav_page);
			gpu_batch_pop_alpha();
			gpu_batch_pop_transform();
		} else {
			g_nav_anim = false;
			draw_page(g_nav_page);
		}
	} else if (!ui_boards_covers_screen()) {
		draw_page(g_nav_page);
	}

	ui_boards_overlay();
	gpu_batch_end_frame();

	bool active_motion = g_nav_anim || ui_chat_wants_frame() || ui_pivot_wants_frame() ||
	                     ui_boards_wants_frame() || ui_secondary_wants_frame(g_nav_page) ||
	                     ui_media_wants_frame(g_nav_page);
	perf_frame_end(active_motion);

	if (perf_bench_no_vsync() && perf_auto_active()) {
		const char *sn = perf_scenario_name();
		if (sn[0] && ((!g_bench_done_chat && strcmp(sn, "chat_scroll") == 0) ||
		              (!g_bench_done_piv && strcmp(sn, "pivot_swipe") == 0) ||
		              (!g_bench_done_emo && strcmp(sn, "emoji_picker") == 0))) {
			if (strcmp(sn, "chat_scroll") == 0) g_bench_done_chat = true;
			else if (strcmp(sn, "pivot_swipe") == 0) g_bench_done_piv = true;
			else g_bench_done_emo = true;
			g_bench_page = g_nav_page;
			fprintf(stderr, "[ZTD_PERF] headroom_label %s\n", sn);
			perf_bench_gpu_headroom(bench_render_current);
		}
	}
	ztd_frame_sync();
}

static bool on_touch(int phase, int id, double x, double y, uint32_t time) {
	g_idle_trimmed = false;
	g_idle_since_us = 0;
	if (phase == 0) {
		flush_pending_touch();
		bool owned = dispatch_touch(0, id, x, y, time);
		if (owned) {
			g_touch_owned = true;
			g_touch_owner_id = id;
		}
		ztd_frame_sync();
		return owned;
	}
	if (phase == 1) {
		if (!g_touch_owned || id != g_touch_owner_id) {
			return dispatch_touch(1, id, x, y, time);
		}
		if (g_pending_touch.valid && g_pending_touch.id != id) flush_pending_touch();
		g_pending_touch.id = id;
		g_pending_touch.x = x;
		g_pending_touch.y = y;
		g_pending_touch.time = time;
		g_pending_touch.valid = true;
		ztd_frame_sync();
		if (!g_master_loop) zmc_present();
		return true;
	}
	flush_pending_touch();
	bool res = dispatch_touch(phase, id, x, y, time);
	if (id == g_touch_owner_id) {
		g_touch_owned = false;
		g_touch_owner_id = -1;
	}
	ztd_frame_sync();
	return res;
}

static void on_resized(void) {
	ui_pivot_resized();
	ui_chat_resized();
	ui_media_resized();
	ztd_frame_sync();
}

static bool on_back(void) {
	if (ui_boards_back()) return true;
	if (g_nav_page == GPU_PAGE_LOGIN) return false;
	if (is_media_page(g_nav_page)) return ui_media_back(g_nav_page);
	if (g_nav_page == GPU_PAGE_CHAT) return ui_chat_back();
	if (is_secondary_page(g_nav_page)) return ui_secondary_back(g_nav_page);
	if (g_nav_page == GPU_PAGE_PIVOT) {
		if (ui_pivot_back()) return true;
		return false;
	}
	ztd_nav_go(GPU_PAGE_PIVOT, -1);
	return true;
}

static const struct zmc_app app = {
	.app_id = "ztdiscord",
	.title = "ztDiscord",
	.caps = "ZTDISCORD",
	.render = render,
	.back = on_back,
	.text = on_text,
	.overlay = overlay,
	.touch = on_touch,
	.resized = on_resized,
	.fixed = true,
	.overlay_above_header = true,
};

int main(int argc, char **argv) {
	mallopt(M_ARENA_MAX, 2);
	mallopt(M_MMAP_THRESHOLD, 65536);
	mallopt(M_TRIM_THRESHOLD, 131072);

	curl_global_init(CURL_GLOBAL_DEFAULT);
	memset(&g_app, 0, sizeof(g_app));
	perf_init();
	const char *pf = getenv("ZTMETRO_PERFLOG");
	g_app.log_perf = (pf && strcmp(pf, "0") != 0);

	struct ztd_config cfg;
	bool has_token = config_load(&cfg);
	platform_apply_theme_from_config(&cfg);

	bool render_req = false;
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
			i += 2;
			render_req = true;
		}
	}

	if (render_req) {
		curl_global_cleanup();
		return 1;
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
	async_snap_init();
	media_init();
	audio_msg_init();
	rest_init();

	if (g_wake_pipe[0] >= 0) zmc_watch_fd(g_wake_pipe[0], pipe_ready, NULL);

	if (has_token) {
		g_nav_page = GPU_PAGE_PIVOT;
		g_nav_from = GPU_PAGE_PIVOT;
		gateway_start();
		rest_bootstrap_async();
	} else {
		g_nav_page = GPU_PAGE_LOGIN;
		g_nav_from = GPU_PAGE_LOGIN;
		auth_qr_start();
	}

	if (perf_auto_active()) zmc_every(16, perf_auto_tick);
	else zmc_every(500, idle_trim_tick);

	if (g_app.log_perf) {
		fprintf(stderr, "[ztdiscord] start page=%d ztos=%d accent=#%06X theme=%s\n",
			(int)g_nav_page, platform_ztos_live_tiles_enabled() ? 1 : 0,
			zmc.accent & 0xFFFFFFu, zmc.theme == ZMC_THEME_LIGHT ? "light" : "dark");
	}

	zmc.page_solid = true;
	zmc.page_rgb = zmc_bg_color();
	int rc = zmc_run(&app, 0);

	auth_qr_stop();
	gateway_stop();
	audio_msg_shutdown();
	rest_shutdown();
	async_snap_shutdown();
	media_shutdown();
	media_shutdown_gpu();
	gpu_text_shutdown();
	gpu_batch_shutdown();
	store_close();
	curl_global_cleanup();
	return rc;
}
