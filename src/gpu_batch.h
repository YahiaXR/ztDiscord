#ifndef ZTD_GPU_BATCH_H
#define ZTD_GPU_BATCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GPU_FMT_RGB565 0
#define GPU_FMT_RGBA8  1
#define GPU_FMT_BGRA8  2
#define GPU_FMT_ALPHA8 3

#define GPU_TEX_BUDGET_BYTES (16u * 1024u * 1024u)
#define GPU_IDLE_TEX_BUDGET_BYTES (8u * 1024u * 1024u)
#define GPU_MAX_UPLOADS_PER_FRAME 6
#define GPU_MAX_UPLOAD_MS_PER_FRAME 1.5

typedef uint32_t gpu_tex_t;

void gpu_batch_init(void);
void gpu_batch_shutdown(void);
bool gpu_batch_ready(void);

void gpu_batch_begin_frame(int w_pt, int h_pt, int scale, bool clear_bg, uint32_t bg_rgb);
void gpu_batch_end_frame(void);
void gpu_batch_flush(void);
void gpu_batch_set_no_vsync(bool enable);

void gpu_batch_push_transform(const float m[16]);
void gpu_batch_pop_transform(void);
void gpu_batch_push_translate(double dx, double dy, double dz);
void gpu_batch_push_tilt(double x0, double y0, double w, double h, double press, double fx, double fy);
void gpu_batch_push_swivel(double y0, double h, double deg);
void gpu_batch_push_turnstile(double pivot_x, double deg, double depth_z, double travel_x);
void gpu_batch_push_squish(double clip_top, double clip_bot, double squish);
void gpu_batch_push_alpha(float alpha);
void gpu_batch_pop_alpha(void);

void gpu_batch_scissor_push(double x, double y, double w, double h);
void gpu_batch_scissor_pop(void);
void gpu_batch_scissor(double x, double y, double w, double h);
void gpu_batch_scissor_reset(void);

bool gpu_batch_can_upload(void);
int gpu_batch_uploads_remaining(void);
gpu_tex_t gpu_tex_create(int w, int h, int fmt);
bool gpu_tex_upload_rgb565(gpu_tex_t tex, int w, int h, const uint16_t *pixels, int stride_bytes, bool force);
bool gpu_tex_upload_rgba8(gpu_tex_t tex, int w, int h, const uint8_t *pixels, int stride_bytes, bool force);
bool gpu_tex_upload_pixels(gpu_tex_t tex, int w, int h, int fmt, const void *pixels, int stride_bytes, bool force);
bool gpu_tex_upload_subrect_pixels(gpu_tex_t tex, int dx, int dy, int w, int h, int fmt, const void *pixels, int stride_bytes, bool force);
bool gpu_tex_upload_subrect_noflush(gpu_tex_t tex, int dx, int dy, int w, int h, int fmt, const void *pixels, int stride_bytes, bool force);
bool gpu_tex_valid(gpu_tex_t tex);
void gpu_tex_pin(gpu_tex_t tex, bool pinned);
int gpu_tex_width(gpu_tex_t tex);
int gpu_tex_height(gpu_tex_t tex);
void gpu_tex_touch(gpu_tex_t tex);
void gpu_tex_free(gpu_tex_t tex);

void gpu_batch_trim_idle(size_t target_bytes);
size_t gpu_batch_tex_bytes(void);

void gpu_batch_rect(double x, double y, double w, double h, uint32_t rgb, float alpha);
void gpu_batch_sdf_rect(double x, double y, double w, double h, double radius, double stroke_w, uint32_t rgb, float alpha);
void gpu_batch_sdf_circle(double cx, double cy, double r, double stroke_w, uint32_t rgb, float alpha);
void gpu_batch_sdf_line(double x0, double y0, double x1, double y1, double thickness, uint32_t rgb, float alpha);
void gpu_batch_sdf_tri(double x0, double y0, double x1, double y1, double x2, double y2, uint32_t rgb, float alpha);
void gpu_batch_status_badge(const char *status, double av_x, double av_y, double av_sz, uint32_t bg_rgb);

void gpu_batch_quad(gpu_tex_t tex, double u0, double v0, double u1, double v1,
	double x, double y, double w, double h, float alpha);
void gpu_batch_quad_tinted(gpu_tex_t tex, double u0, double v0, double u1, double v1,
	double x, double y, double w, double h, uint32_t rgb, float alpha);
void gpu_batch_quad_rounded(gpu_tex_t tex, double u0, double v0, double u1, double v1,
	double x, double y, double w, double h, double radius_pt, float alpha);
void gpu_batch_avatar_quad(gpu_tex_t tex, double u0, double v0, double u1, double v1,
	double x, double y, double sz, bool has_cutout, float alpha);

void gpu_batch_glyph_quad(gpu_tex_t tex, bool is_color, double u0, double v0, double u1, double v1,
	double x, double y, double w, double h, uint32_t rgb, float alpha);

double ui_tilt_ease(double start_ms, double now_ms, double from, double to);

#endif
