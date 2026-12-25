#include "ztdiscord.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static void draw_app_glyph(cairo_t *cr, double x, double y, double s) {
	zmc_set_rgb(cr, zmc.accent);
	cairo_rectangle(cr, x, y, s, s * 0.78);
	cairo_fill(cr);
	cairo_move_to(cr, x + s * 0.18, y + s * 0.78);
	cairo_line_to(cr, x + s * 0.18, y + s);
	cairo_line_to(cr, x + s * 0.44, y + s * 0.78);
	cairo_close_path(cr);
	cairo_fill(cr);
	zmc_bg(cr);
	cairo_rectangle(cr, x + s * 0.24, y + s * 0.28, s * 0.18, s * 0.18);
	cairo_rectangle(cr, x + s * 0.58, y + s * 0.28, s * 0.18, s * 0.18);
	cairo_fill(cr);
}

static void utf8_initial(const char *s, char out[8]) {
	if (!s || !s[0]) {
		out[0] = '?';
		out[1] = '\0';
		return;
	}
	unsigned char c = (unsigned char)s[0];
	size_t n = 1;
	if ((c & 0xE0) == 0xC0) n = 2;
	else if ((c & 0xF0) == 0xE0) n = 3;
	else if ((c & 0xF8) == 0xF0) n = 4;
	size_t i = 0;
	for (; i < n && s[i]; i++) out[i] = s[i];
	out[i] = '\0';
	if (i == 1 && out[0] >= 'a' && out[0] <= 'z') out[0] -= 32;
}

static void draw_placeholder_square(cairo_t *cr, double x, double y, double size, const char *name) {
	zmc_set_rgb(cr, zmc.accent);
	cairo_rectangle(cr, x, y, size, size);
	cairo_fill(cr);
	char init[8];
	utf8_initial(name, init);
	cairo_set_source_rgb(cr, 1, 1, 1);
	zmc_text_centred(cr, init, FONT_SEMILIGHT, size * 0.45, x + size * 0.5, y + size * 0.22);
}

double ui_login_render(cairo_t *cr) {
	double y = zmc_header(cr, "sign in");
	draw_app_glyph(cr, zmc.width - ZMC_MARGIN - 24, 18, 22);

	struct ztd_auth_snap snap = auth_qr_snapshot();
	double usable = zmc.width - 2 * ZMC_MARGIN;
	double qr_box = fmin(usable - 24, fmin(280.0, zmc.height * 0.42));
	double bx = (zmc.width - qr_box) * 0.5;

	zmc_fg(cr);
	zmc_text_centred(cr, snap.status[0] ? snap.status : "Connecting to Discord...",
		FONT_SEMILIGHT, 16, zmc.width * 0.5, y + 6);
	y += 38;

	cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
	cairo_rectangle(cr, bx, y, qr_box, qr_box);
	cairo_fill(cr);

	if (snap.state == AUTH_QR_READY && snap.qr_width > 0 && snap.fingerprint_verified) {
		int quiet = 3;
		int total = snap.qr_width + quiet * 2;
		double cell = qr_box / (double)total;
		cairo_set_source_rgb(cr, 0.0, 0.0, 0.0);
		for (int ry = 0; ry < snap.qr_width; ry++) {
			for (int rx = 0; rx < snap.qr_width; rx++) {
				if (snap.qr_data[ry * snap.qr_width + rx]) {
					double px = floor(bx + (rx + quiet) * cell);
					double py = floor(y + (ry + quiet) * cell);
					double pw = ceil(bx + (rx + quiet + 1) * cell) - px;
					double ph = ceil(y + (ry + quiet + 1) * cell) - py;
					cairo_rectangle(cr, px, py, pw, ph);
				}
			}
		}
		cairo_fill(cr);
	} else if (snap.state == AUTH_SCANNED) {
		double asz = fmin(96.0, qr_box * 0.42);
		double ax = bx + (qr_box - asz) * 0.5;
		double ay = y + qr_box * 0.20;
		if (!media_draw_avatar(cr, "avatars", snap.preview_id, snap.preview_avatar, ax, ay, asz)) {
			draw_placeholder_square(cr, ax, ay, asz, snap.preview_name);
		}
		cairo_set_source_rgb(cr, 0.05, 0.05, 0.05);
		zmc_text_centred(cr, snap.preview_name[0] ? snap.preview_name : "Discord User",
			FONT_SEMIBOLD, 17, zmc.width * 0.5, ay + asz + 18);
		cairo_set_source_rgb(cr, 0.35, 0.35, 0.35);
		zmc_text_centred(cr, "Approve login on mobile", FONT_REGULAR, 13,
			zmc.width * 0.5, ay + asz + 44);
	} else {
		cairo_set_source_rgb(cr, 0.15, 0.15, 0.15);
		zmc_text_centred(cr, snap.state == AUTH_ERROR || snap.state == AUTH_CANCELLED ? "!" : "...",
			FONT_LIGHT, 48, zmc.width * 0.5, y + qr_box * 0.36);
	}

	y += qr_box + 18;

	if (snap.fingerprint_verified && snap.fingerprint[0]) {
		char fp_line[80];
		snprintf(fp_line, sizeof(fp_line), "Verified key  %.12s...", snap.fingerprint);
		zmc_set_rgb(cr, zmc.accent);
		zmc_text_centred(cr, fp_line, FONT_MONO, 11.5, zmc.width * 0.5, y);
		y += 22;
	}

	cairo_set_source_rgb(cr, 0.56, 0.56, 0.56);
	zmc_text_centred(cr, "QR login only  •  Remote Auth v2  •  RSA-OAEP-256",
		FONT_REGULAR, 11.5, zmc.width * 0.5, y);
	y += 26;

	double bw = 156;
	y = zmc_button(cr, (zmc.width - bw) * 0.5, y, bw, "refresh qr", ACT_QR_REFRESH, 0);
	return y + 24;
}

void ui_login_activate(int action, int arg) {
	(void)arg;
	if (action == ACT_QR_REFRESH) {
		zmc_haptic("tap");
		auth_qr_restart();
	}
}
