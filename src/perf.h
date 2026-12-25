#ifndef ZTD_PERF_H
#define ZTD_PERF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void perf_init(void);
bool perf_enabled(void);
bool perf_bench_no_vsync(void);
bool perf_auto_enabled(void);
bool perf_auto_active(void);

void perf_frame_begin(void);
void perf_frame_end(bool active_motion);
void perf_add_cairo(double ms);
void perf_add_upload(double ms);
void perf_add_draw_calls(int n);
void perf_set_gl_tex_bytes(size_t bytes);
void perf_mark_steady_scroll(bool steady);
void perf_sample_rss_kb(size_t *rss_kb, size_t *anon_kb, size_t *pss_kb);

void perf_scenario_begin(const char *name);
void perf_scenario_end(void);
const char *perf_scenario_name(void);
void perf_auto_tick(void);
void perf_bench_gpu_headroom(void (*render_once)(void));

#endif
