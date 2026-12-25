#include "ztdiscord.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static struct ztd_auth_snap g_snap;
static bool g_btn_pressed = false;
static int g_btn_id = -1;
static double g_btn_x = 0.0, g_btn_y = 0.0, g_btn_w = 156.0, g_btn_h = 40.0;

static void draw_app_glyph(double x, double y, double s, uint32_t acc, uint32_t bg) {
	gpu_batch_rect(x, y, s, s * 0.78, acc, 1.0f);
	gpu_batch_sdf_tri(x + s * 0.18, y + s * 0.78,
		x + s * 0.18, y + s,
		x + s * 0.44, y + s * 0.78, acc, 1.0f);
	gpu_batch_rect(x + s * 0.24, y + s * 0.28, s * 0.18, s * 0.18, bg, 1.0f);
	gpu_batch_rect(x + s * 0.58, y + s * 0.28, s * 0.18, s * 0.18, bg, 1.0f);
}

void ui_login_render(void) {
	uint32_t bg = zmc_bg_color();
	uint32_t fg = zmc_fg_color();
	uint32_t acc = zmc.accent & 0xFFFFFFu;
	uint32_t muted = (zmc.theme == ZMC_THEME_LIGHT) ? 0x666666u : 0x8F8F8Fu;
	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double h = zmc.height > 0 ? (double)zmc.height : 800.0;
	int scale = zmc.scale > 0 ? zmc.scale : 1;

	gpu_text_draw_str("ZTDISCORD", ZTD_FONT_SEMIBOLD, 11.0, ZMC_MARGIN, 18.0, w - 80.0, true, fg, 1.0f);
	gpu_text_draw_str("sign in", ZTD_FONT_LIGHT, 38.0, ZMC_MARGIN, 34.0, w - 80.0, true, fg, 1.0f);
	draw_app_glyph(w - ZMC_MARGIN - 24.0, 20.0, 22.0, acc, bg);

	auth_qr_snapshot_into(&g_snap);
	double y = (double)zmc_header_h() + 6.0;
	double usable = w - 2.0 * ZMC_MARGIN;
	double qr_box = fmin(usable - 24.0, fmin(280.0, h * 0.42));
	double bx = floor((w - qr_box) * 0.5);

	gpu_text_draw_str_centred(g_snap.status[0] ? g_snap.status : "Connecting to Discord...",
		ZTD_FONT_SEMILIGHT, 16.0, w * 0.5, y, fg, 1.0f);
	y += 38.0;

	gpu_batch_rect(bx, y, qr_box, qr_box, 0xFFFFFFu, 1.0f);

	if (g_snap.state == AUTH_QR_READY && g_snap.qr_width > 0 && g_snap.fingerprint_verified) {
		int quiet = 3;
		int qw = g_snap.qr_width;
		int total = qw + quiet * 2;
		double box_px = floor(qr_box * scale);
		double cell_px = box_px / (double)total;
		double inv = 1.0 / (double)scale;
		for (int ry = 0; ry < qw; ry++) {
			int rx = 0;
			while (rx < qw) {
				if (!g_snap.qr_data[ry * qw + rx]) { rx++; continue; }
				int run_end = rx + 1;
				while (run_end < qw && g_snap.qr_data[ry * qw + run_end]) run_end++;
				double p0x = floor((rx + quiet) * cell_px);
				double p1x = ceil((run_end + quiet) * cell_px);
				double p0y = floor((ry + quiet) * cell_px);
				double p1y = ceil((ry + quiet + 1) * cell_px);
				gpu_batch_rect(bx + p0x * inv, y + p0y * inv,
					(p1x - p0x) * inv, (p1y - p0y) * inv, 0x000000u, 1.0f);
				rx = run_end;
			}
		}
	} else if (g_snap.state == AUTH_SCANNED) {
		double asz = fmin(96.0, qr_box * 0.42);
		double ax = bx + (qr_box - asz) * 0.5;
		double ay = y + qr_box * 0.20;
		ui_gpu_avatar("avatars", g_snap.preview_id, g_snap.preview_avatar,
			g_snap.preview_name, ax, ay, asz, NULL, 0xFFFFFFu);
		gpu_text_draw_str_centred(g_snap.preview_name[0] ? g_snap.preview_name : "Discord User",
			ZTD_FONT_SEMIBOLD, 17.0, w * 0.5, ay + asz + 18.0, 0x0D0D0Du, 1.0f);
		gpu_text_draw_str_centred("Approve login on mobile",
			ZTD_FONT_REGULAR, 13.0, w * 0.5, ay + asz + 44.0, 0x595959u, 1.0f);
	} else {
		const char *sym = (g_snap.state == AUTH_ERROR || g_snap.state == AUTH_CANCELLED) ? "!" : "...";
		gpu_text_draw_str_centred(sym, ZTD_FONT_LIGHT, 48.0, w * 0.5, y + qr_box * 0.36, 0x262626u, 1.0f);
	}

	y += qr_box + 18.0;

	if (g_snap.fingerprint_verified && g_snap.fingerprint[0]) {
		char fp_line[80];
		snprintf(fp_line, sizeof(fp_line), "Verified key  %.12s...", g_snap.fingerprint);
		gpu_text_draw_str_centred(fp_line, ZTD_FONT_MONO, 11.5, w * 0.5, y, acc, 1.0f);
		y += 22.0;
	}

	gpu_text_draw_str_centred("QR login only  •  Remote Auth v2  •  RSA-OAEP-256",
		ZTD_FONT_REGULAR, 11.5, w * 0.5, y, muted, 1.0f);
	y += 28.0;

	g_btn_w = 156.0;
	g_btn_h = 40.0;
	g_btn_x = (w - g_btn_w) * 0.5;
	g_btn_y = y;

	if (g_btn_pressed) {
		gpu_batch_rect(g_btn_x, g_btn_y, g_btn_w, g_btn_h, fg, 1.0f);
		gpu_text_draw_str_centred("refresh qr", ZTD_FONT_SEMIBOLD, 14.5,
			g_btn_x + g_btn_w * 0.5, g_btn_y + 10.0, bg, 1.0f);
	} else {
		gpu_batch_sdf_rect(g_btn_x, g_btn_y, g_btn_w, g_btn_h, 0.0, 2.0, fg, 1.0f);
		gpu_text_draw_str_centred("refresh qr", ZTD_FONT_SEMIBOLD, 14.5,
			g_btn_x + g_btn_w * 0.5, g_btn_y + 10.0, fg, 1.0f);
	}
}

bool ui_login_touch(int phase, int id, double x, double y, uint32_t time) {
	(void)time;
	bool inside = (x >= g_btn_x - 8.0 && x <= g_btn_x + g_btn_w + 8.0 &&
	               y >= g_btn_y - 8.0 && y <= g_btn_y + g_btn_h + 8.0);
	if (phase == 0) {
		if (inside) {
			g_btn_pressed = true;
			g_btn_id = id;
			zmc_present();
			return true;
		}
		return false;
	}
	if (id != g_btn_id) return false;
	if (phase == 1) {
		if (g_btn_pressed != inside) {
			g_btn_pressed = inside;
			zmc_present();
		}
		return true;
	}
	bool fire = (phase == 2 && g_btn_pressed && inside);
	g_btn_pressed = false;
	g_btn_id = -1;
	if (fire) {
		zmc_haptic("tap");
		auth_qr_restart();
	}
	zmc_present();
	return true;
}

void ui_login_leave(void) {
	g_btn_pressed = false;
	g_btn_id = -1;
	memset(&g_snap, 0, sizeof(g_snap));
}

bool ui_login_wants_frame(void) {
	return false;
}

void ui_login_step_frame(void) {}
