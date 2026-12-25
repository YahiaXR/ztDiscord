#include "ztdiscord.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_BATCH_QUADS 4096
#define MAX_BATCH_CMDS 512
#define MAX_TEX_SLOTS 512
#define XF_STACK_MAX 16
#define ALPHA_STACK_MAX 16
#define SCISSOR_STACK_MAX 8
#define PERSP_EYE 950.0
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

enum {
	SH_SDF = 0,
	SH_SPRITE = 1,
	SH_GLYPH = 2,
	SH_COUNT = 3
};

struct batch_vert {
	float x, y, z;
	float u, v;
	float r, g, b, a;
	float px, py, pz, pw;
};

struct tex_slot {
	bool in_use;
	bool pinned;
	gpu_tex_t handle;
	GLuint gl_id;
	int w, h;
	int fmt;
	size_t bytes;
	uint64_t lru_tick;
	uint64_t used_frame;
};

struct draw_cmd {
	int shader;
	gpu_tex_t tex;
	bool is_bgra;
	bool blend;
	bool scissor;
	int sc[4];
	int start_quad;
	int count_quads;
};

struct saved_attrib {
	GLint enabled;
	GLint size;
	GLint type;
	GLint normalized;
	GLint stride;
	GLint buf;
	void *ptr;
};

struct gl_saved_state {
	GLint program;
	GLint array_buf;
	GLint elem_buf;
	GLint tex2d;
	GLint viewport[4];
	GLboolean blend;
	GLboolean scissor;
	GLint scissor_box[4];
	struct saved_attrib attribs[3];
};

static const char *const k_vs_src =
	"attribute vec3 a_pos;\n"
	"attribute vec2 a_uv;\n"
	"attribute vec4 a_col;\n"
	"attribute vec4 a_p;\n"
	"uniform vec2 u_vp;\n"
	"varying vec2 v_uv;\n"
	"varying vec4 v_col;\n"
	"varying vec4 v_p;\n"
	"void main() {\n"
	"  float eye = 950.0;\n"
	"  float dx = a_pos.x - u_vp.x * 0.5;\n"
	"  float dy = a_pos.y - u_vp.y * 0.5;\n"
	"  gl_Position = vec4(dx * 2.0 / u_vp.x * eye, -dy * 2.0 / u_vp.y * eye, 0.0, eye - a_pos.z);\n"
	"  v_uv = a_uv;\n"
	"  v_col = a_col;\n"
	"  v_p = a_p;\n"
	"}\n";

static const char *const k_fs_sdf =
	"precision mediump float;\n"
	"uniform float u_aa;\n"
	"varying vec2 v_uv;\n"
	"varying vec4 v_col;\n"
	"varying vec4 v_p;\n"
	"void main() {\n"
	"  if (v_p.z < -0.1) {\n"
	"    gl_FragColor = vec4(v_col.rgb * v_col.a, v_col.a);\n"
	"    return;\n"
	"  }\n"
	"  vec2 q = abs(v_uv) - (vec2(v_p.x, v_p.y) - v_p.z);\n"
	"  float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - v_p.z;\n"
	"  if (v_p.w > 0.001) {\n"
	"    d = abs(d + v_p.w * 0.5) - v_p.w * 0.5;\n"
	"  }\n"
	"  float a = clamp(0.5 - d / u_aa, 0.0, 1.0) * v_col.a;\n"
	"  gl_FragColor = vec4(v_col.rgb * a, a);\n"
	"}\n";

static const char *const k_fs_sprite =
	"precision mediump float;\n"
	"uniform sampler2D u_tex;\n"
	"uniform float u_aa;\n"
	"uniform float u_is_bgra;\n"
	"varying vec2 v_uv;\n"
	"varying vec4 v_col;\n"
	"varying vec4 v_p;\n"
	"void main() {\n"
	"  vec4 tex = texture2D(u_tex, v_uv);\n"
	"  float mask = 1.0;\n"
	"  if (v_p.z > 0.0001) {\n"
	"    vec2 p = v_p.xy - 0.5;\n"
	"    float r = v_p.z;\n"
	"    vec2 q = abs(p) - (0.5 - r);\n"
	"    float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;\n"
	"    mask = clamp(0.5 - d / max(u_aa * 0.02, 0.002), 0.0, 1.0);\n"
	"  }\n"
	"  if (v_p.w > 0.0001) {\n"
	"    float rc = v_p.w;\n"
	"    float cn = 1.0 - 0.56 * rc;\n"
	"    float dc = length(v_p.xy - vec2(cn, cn)) - rc;\n"
	"    mask *= clamp(0.5 + dc / max(u_aa * 0.02, 0.002), 0.0, 1.0);\n"
	"  }\n"
	"  if (u_is_bgra > 0.5) {\n"
	"    float a = mask * v_col.a;\n"
	"    gl_FragColor = vec4(tex.bgr * v_col.rgb * a, tex.a * a);\n"
	"  } else {\n"
	"    float a = tex.a * mask * v_col.a;\n"
	"    gl_FragColor = vec4(tex.rgb * v_col.rgb * a, a);\n"
	"  }\n"
	"}\n";

static const char *const k_fs_glyph =
	"precision mediump float;\n"
	"uniform sampler2D u_tex;\n"
	"varying vec2 v_uv;\n"
	"varying vec4 v_col;\n"
	"varying vec4 v_p;\n"
	"void main() {\n"
	"  if (v_p.x < 0.5) {\n"
	"    float a = texture2D(u_tex, v_uv).a * v_col.a;\n"
	"    gl_FragColor = vec4(v_col.rgb * a, a);\n"
	"  } else {\n"
	"    gl_FragColor = texture2D(u_tex, v_uv) * v_col.a;\n"
	"  }\n"
	"}\n";

static bool g_inited = false;
static bool g_in_frame = false;
static GLuint g_prog[SH_COUNT];
static GLint g_u_vp[SH_COUNT];
static GLint g_u_aa[SH_COUNT];
static GLint g_u_tex[SH_COUNT];
static GLint g_u_is_bgra[SH_COUNT];
static GLuint g_vbo = 0;
static GLuint g_ibo = 0;
static struct batch_vert g_verts[MAX_BATCH_QUADS * 4];
static int g_n_quads = 0;
static struct draw_cmd g_cmds[MAX_BATCH_CMDS];
static int g_n_cmds = 0;
static uint64_t g_frame_num = 2;

static float g_xf_stack[XF_STACK_MAX][16];
static int g_xf_top = 0;
static float g_alpha_stack[ALPHA_STACK_MAX];
static int g_alpha_top = 0;

static int g_sc_stack[SCISSOR_STACK_MAX][4];
static int g_sc_top = 0;
static bool g_pending_scissor = false;
static int g_pending_sc[4];

static int g_vp_w = 1, g_vp_h = 1, g_vp_scale = 1;
static struct gl_saved_state g_saved;

static struct tex_slot g_slots[MAX_TEX_SLOTS];
static uint32_t g_next_gen = 1;
static uint64_t g_tex_tick = 1;
static size_t g_tex_bytes = 0;

static int g_frame_uploads = 0;
static double g_frame_upload_ms = 0.0;

static uint8_t *g_pack_buf = NULL;
static size_t g_pack_cap = 0;

static double now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static void mat4_identity(float m[16]) {
	memset(m, 0, sizeof(float) * 16);
	m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static void mat4_mul(float out[16], const float a[16], const float b[16]) {
	float r[16];
	for (int c = 0; c < 4; c++) {
		for (int row = 0; row < 4; row++) {
			r[c * 4 + row] =
				a[0 * 4 + row] * b[c * 4 + 0] +
				a[1 * 4 + row] * b[c * 4 + 1] +
				a[2 * 4 + row] * b[c * 4 + 2] +
				a[3 * 4 + row] * b[c * 4 + 3];
		}
	}
	memcpy(out, r, sizeof(r));
}

static void mat4_translate(float m[16], float tx, float ty, float tz) {
	mat4_identity(m);
	m[12] = tx;
	m[13] = ty;
	m[14] = tz;
}

static void mat4_rot_x(float m[16], float rad) {
	float c = cosf(rad), s = sinf(rad);
	mat4_identity(m);
	m[5] = c;
	m[6] = s;
	m[9] = -s;
	m[10] = c;
}

static void mat4_rot_y(float m[16], float rad) {
	float c = cosf(rad), s = sinf(rad);
	mat4_identity(m);
	m[0] = c;
	m[2] = -s;
	m[8] = s;
	m[10] = c;
}

static inline void xf_point(float x, float y, float z, float *ox, float *oy, float *oz) {
	const float *m = g_xf_stack[g_xf_top];
	*ox = m[0] * x + m[4] * y + m[8] * z + m[12];
	*oy = m[1] * x + m[5] * y + m[9] * z + m[13];
	float rz = m[2] * x + m[6] * y + m[10] * z + m[14];
	if (rz > 900.0f) rz = 900.0f;
	*oz = rz;
}

static inline float cur_alpha(float a) {
	float r = a * g_alpha_stack[g_alpha_top];
	if (r < 0.0f) return 0.0f;
	if (r > 1.0f) return 1.0f;
	return r;
}

static inline void rgb_to_f(uint32_t rgb, float *r, float *g, float *b) {
	*r = (float)((rgb >> 16) & 0xFFu) / 255.0f;
	*g = (float)((rgb >> 8) & 0xFFu) / 255.0f;
	*b = (float)(rgb & 0xFFu) / 255.0f;
}

static size_t fmt_bytes(int w, int h, int fmt) {
	if (w <= 0 || h <= 0) return 0;
	size_t bpp = (fmt == GPU_FMT_ALPHA8) ? 1u : (fmt == GPU_FMT_RGB565) ? 2u : 4u;
	return (size_t)w * (size_t)h * bpp;
}

static void fmt_gl_params(int fmt, GLenum *gl_fmt, GLenum *gl_type, int *bpp) {
	switch (fmt) {
	case GPU_FMT_ALPHA8:
		*gl_fmt = GL_ALPHA;
		*gl_type = GL_UNSIGNED_BYTE;
		*bpp = 1;
		break;
	case GPU_FMT_RGB565:
		*gl_fmt = GL_RGB;
		*gl_type = GL_UNSIGNED_SHORT_5_6_5;
		*bpp = 2;
		break;
	default:
		*gl_fmt = GL_RGBA;
		*gl_type = GL_UNSIGNED_BYTE;
		*bpp = 4;
		break;
	}
}

static struct tex_slot *slot_find(gpu_tex_t tex) {
	if (tex == 0) return NULL;
	uint32_t idx = (tex - 1u) & 0x3FFu;
	if (idx >= MAX_TEX_SLOTS) return NULL;
	struct tex_slot *s = &g_slots[idx];
	if (!s->in_use || s->handle != tex) return NULL;
	return s;
}

static bool cmds_reference_tex(gpu_tex_t tex) {
	if (!tex) return false;
	for (int i = 0; i < g_n_cmds; i++) {
		if (g_cmds[i].tex == tex) return true;
	}
	return false;
}

static void slot_destroy(struct tex_slot *s) {
	if (!s->in_use) return;
	if (g_in_frame && g_n_quads > 0 && cmds_reference_tex(s->handle)) {
		gpu_batch_flush();
	}
	if (s->gl_id) glDeleteTextures(1, &s->gl_id);
	if (g_tex_bytes >= s->bytes) g_tex_bytes -= s->bytes;
	else g_tex_bytes = 0;
	memset(s, 0, sizeof(*s));
	perf_set_gl_tex_bytes(g_tex_bytes);
}

static void evict_to_budget(size_t target_bytes, bool allow_prev_frame) {
	while (g_tex_bytes > target_bytes) {
		int best = -1;
		uint64_t best_tick = UINT64_MAX;
		for (int i = 0; i < MAX_TEX_SLOTS; i++) {
			struct tex_slot *s = &g_slots[i];
			if (!s->in_use || s->pinned || s->bytes == 0) continue;
			if (s->used_frame + 1 >= g_frame_num) continue;
			if (s->lru_tick < best_tick) {
				best_tick = s->lru_tick;
				best = i;
			}
		}
		if (best < 0 && allow_prev_frame) {
			for (int i = 0; i < MAX_TEX_SLOTS; i++) {
				struct tex_slot *s = &g_slots[i];
				if (!s->in_use || s->pinned || s->bytes == 0) continue;
				if (s->used_frame >= g_frame_num) continue;
				if (s->lru_tick < best_tick) {
					best_tick = s->lru_tick;
					best = i;
				}
			}
		}
		if (best < 0) break;
		slot_destroy(&g_slots[best]);
	}
}

static GLuint compile_shader(GLenum type, const char *src) {
	GLuint sh = glCreateShader(type);
	if (!sh) return 0;
	glShaderSource(sh, 1, &src, NULL);
	glCompileShader(sh);
	GLint ok = 0;
	glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[512];
		glGetShaderInfoLog(sh, sizeof(log), NULL, log);
		fprintf(stderr, "gpu_batch: shader compile failed: %s\n", log);
		glDeleteShader(sh);
		return 0;
	}
	return sh;
}

static GLuint build_program(const char *fs_src) {
	GLuint vs = compile_shader(GL_VERTEX_SHADER, k_vs_src);
	GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
	if (!vs || !fs) {
		if (vs) glDeleteShader(vs);
		if (fs) glDeleteShader(fs);
		return 0;
	}
	GLuint p = glCreateProgram();
	glAttachShader(p, vs);
	glAttachShader(p, fs);
	glBindAttribLocation(p, 0, "a_pos");
	glBindAttribLocation(p, 1, "a_uv");
	glBindAttribLocation(p, 2, "a_col");
	glBindAttribLocation(p, 3, "a_p");
	glLinkProgram(p);
	glDeleteShader(vs);
	glDeleteShader(fs);
	GLint ok = 0;
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) {
		char log[512];
		glGetProgramInfoLog(p, sizeof(log), NULL, log);
		fprintf(stderr, "gpu_batch: program link failed: %s\n", log);
		glDeleteProgram(p);
		return 0;
	}
	return p;
}

void gpu_batch_init(void) {
	if (g_inited) return;
	if (!eglGetCurrentContext()) return;

	g_prog[SH_SDF] = build_program(k_fs_sdf);
	g_prog[SH_SPRITE] = build_program(k_fs_sprite);
	g_prog[SH_GLYPH] = build_program(k_fs_glyph);
	for (int i = 0; i < SH_COUNT; i++) {
		if (!g_prog[i]) {
			gpu_batch_shutdown();
			return;
		}
		g_u_vp[i] = glGetUniformLocation(g_prog[i], "u_vp");
		g_u_aa[i] = glGetUniformLocation(g_prog[i], "u_aa");
		g_u_tex[i] = glGetUniformLocation(g_prog[i], "u_tex");
		g_u_is_bgra[i] = glGetUniformLocation(g_prog[i], "u_is_bgra");
		if (g_u_tex[i] >= 0) {
			glUseProgram(g_prog[i]);
			glUniform1i(g_u_tex[i], 0);
		}
	}

	glGenBuffers(1, &g_vbo);
	glGenBuffers(1, &g_ibo);

	uint16_t *idx = malloc(MAX_BATCH_QUADS * 6u * sizeof(uint16_t));
	if (!idx) {
		gpu_batch_shutdown();
		return;
	}
	for (int i = 0; i < MAX_BATCH_QUADS; i++) {
		uint16_t base = (uint16_t)(i * 4);
		idx[i * 6 + 0] = base + 0;
		idx[i * 6 + 1] = base + 1;
		idx[i * 6 + 2] = base + 2;
		idx[i * 6 + 3] = base + 0;
		idx[i * 6 + 4] = base + 2;
		idx[i * 6 + 5] = base + 3;
	}
	GLint prev_ebo = 0;
	glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &prev_ebo);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_ibo);
	glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(MAX_BATCH_QUADS * 6u * sizeof(uint16_t)), idx, GL_STATIC_DRAW);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, (GLuint)prev_ebo);
	free(idx);

	mat4_identity(g_xf_stack[0]);
	g_xf_top = 0;
	g_alpha_stack[0] = 1.0f;
	g_alpha_top = 0;
	g_sc_top = 0;
	g_inited = true;
}

void gpu_batch_shutdown(void) {
	for (int i = 0; i < MAX_TEX_SLOTS; i++) {
		if (g_slots[i].in_use) {
			if (g_slots[i].gl_id) glDeleteTextures(1, &g_slots[i].gl_id);
			memset(&g_slots[i], 0, sizeof(g_slots[i]));
		}
	}
	g_tex_bytes = 0;
	perf_set_gl_tex_bytes(0);
	if (g_vbo) {
		glDeleteBuffers(1, &g_vbo);
		g_vbo = 0;
	}
	if (g_ibo) {
		glDeleteBuffers(1, &g_ibo);
		g_ibo = 0;
	}
	for (int i = 0; i < SH_COUNT; i++) {
		if (g_prog[i]) {
			glDeleteProgram(g_prog[i]);
			g_prog[i] = 0;
		}
	}
	free(g_pack_buf);
	g_pack_buf = NULL;
	g_pack_cap = 0;
	g_inited = false;
	g_in_frame = false;
}

bool gpu_batch_ready(void) {
	return g_inited;
}

static void save_gl_state(struct gl_saved_state *st) {
	glGetIntegerv(GL_CURRENT_PROGRAM, &st->program);
	glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &st->array_buf);
	glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &st->elem_buf);
	glActiveTexture(GL_TEXTURE0);
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &st->tex2d);
	glGetIntegerv(GL_VIEWPORT, st->viewport);
	st->blend = glIsEnabled(GL_BLEND);
	st->scissor = glIsEnabled(GL_SCISSOR_TEST);
	glGetIntegerv(GL_SCISSOR_BOX, st->scissor_box);
	for (int i = 0; i < 3; i++) {
		struct saved_attrib *a = &st->attribs[i];
		glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &a->enabled);
		glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_SIZE, &a->size);
		glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_TYPE, &a->type);
		glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &a->normalized);
		glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &a->stride);
		glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &a->buf);
		glGetVertexAttribPointerv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_POINTER, &a->ptr);
	}
}

static void restore_gl_state(const struct gl_saved_state *st) {
	glDisableVertexAttribArray(3);
	for (int i = 0; i < 3; i++) {
		const struct saved_attrib *a = &st->attribs[i];
		glBindBuffer(GL_ARRAY_BUFFER, (GLuint)a->buf);
		if (a->size > 0 && a->type != 0) {
			glVertexAttribPointer((GLuint)i, a->size, (GLenum)a->type,
				(GLboolean)(a->normalized ? GL_TRUE : GL_FALSE), a->stride, a->ptr);
		}
		if (a->enabled) glEnableVertexAttribArray((GLuint)i);
		else glDisableVertexAttribArray((GLuint)i);
	}
	glBindBuffer(GL_ARRAY_BUFFER, (GLuint)st->array_buf);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, (GLuint)st->elem_buf);
	glBindTexture(GL_TEXTURE_2D, (GLuint)st->tex2d);
	glUseProgram((GLuint)st->program);
	glViewport(st->viewport[0], st->viewport[1], st->viewport[2], st->viewport[3]);
	if (st->blend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
	if (st->scissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
	glScissor(st->scissor_box[0], st->scissor_box[1], st->scissor_box[2], st->scissor_box[3]);
}

void gpu_batch_begin_frame(int w_pt, int h_pt, int scale, bool clear_bg, uint32_t bg_rgb) {
	if (!g_inited) gpu_batch_init();
	if (!g_inited) return;

	save_gl_state(&g_saved);

	g_frame_num++;
	g_vp_w = w_pt > 0 ? w_pt : 1;
	g_vp_h = h_pt > 0 ? h_pt : 1;
	g_vp_scale = scale > 0 ? scale : 1;
	g_frame_uploads = 0;
	g_frame_upload_ms = 0.0;
	g_n_quads = 0;
	g_n_cmds = 0;

	mat4_identity(g_xf_stack[0]);
	g_xf_top = 0;
	g_alpha_stack[0] = 1.0f;
	g_alpha_top = 0;
	g_sc_top = 0;
	g_pending_scissor = false;
	g_in_frame = true;

	glViewport(0, 0, g_vp_w * g_vp_scale, g_vp_h * g_vp_scale);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_BLEND);
	glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

	if (clear_bg) {
		float r, g, b;
		rgb_to_f(bg_rgb, &r, &g, &b);
		glClearColor(r, g, b, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
	}

	glActiveTexture(GL_TEXTURE0);
	glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_ibo);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glEnableVertexAttribArray(2);
	glEnableVertexAttribArray(3);
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(struct batch_vert), (const void *)offsetof(struct batch_vert, x));
	glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(struct batch_vert), (const void *)offsetof(struct batch_vert, u));
	glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(struct batch_vert), (const void *)offsetof(struct batch_vert, r));
	glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, sizeof(struct batch_vert), (const void *)offsetof(struct batch_vert, px));
}

void gpu_batch_flush(void) {
	if (!g_in_frame || g_n_quads <= 0 || g_n_cmds <= 0) {
		g_n_quads = 0;
		g_n_cmds = 0;
		return;
	}

	glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)g_n_quads * 4u * sizeof(struct batch_vert)), g_verts, GL_STREAM_DRAW);

	int bound_prog = -1;
	GLuint bound_tex = 0;
	bool cur_blend = false;
	bool blend_known = false;
	bool cur_sc = false;
	bool sc_known = false;
	int cur_sc_box[4] = { 0, 0, 0, 0 };
	float aa = 1.0f / (float)g_vp_scale;
	int draws = 0;

	for (int i = 0; i < g_n_cmds; i++) {
		const struct draw_cmd *cmd = &g_cmds[i];
		if (cmd->count_quads <= 0 || cmd->shader < 0 || cmd->shader >= SH_COUNT) continue;
		GLuint gl_id = 0;
		if (cmd->shader != SH_SDF) {
			struct tex_slot *s = slot_find(cmd->tex);
			if (!s || !s->gl_id) continue;
			gl_id = s->gl_id;
		}
		if (bound_prog != cmd->shader) {
			glUseProgram(g_prog[cmd->shader]);
			glUniform2f(g_u_vp[cmd->shader], (float)g_vp_w, (float)g_vp_h);
			if (g_u_aa[cmd->shader] >= 0) glUniform1f(g_u_aa[cmd->shader], aa);
			bound_prog = cmd->shader;
		}
		if (cmd->shader == SH_SPRITE && g_u_is_bgra[cmd->shader] >= 0) {
			glUniform1f(g_u_is_bgra[cmd->shader], cmd->is_bgra ? 1.0f : 0.0f);
		}
		if (cmd->shader != SH_SDF && bound_tex != gl_id) {
			glBindTexture(GL_TEXTURE_2D, gl_id);
			bound_tex = gl_id;
		}
		if (!blend_known || cur_blend != cmd->blend) {
			if (cmd->blend) {
				glEnable(GL_BLEND);
				glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
			} else {
				glDisable(GL_BLEND);
			}
			cur_blend = cmd->blend;
			blend_known = true;
		}
		bool sc_diff = !sc_known || (cur_sc != cmd->scissor) ||
			(cmd->scissor && memcmp(cur_sc_box, cmd->sc, sizeof(cur_sc_box)) != 0);
		if (sc_diff) {
			if (cmd->scissor) {
				glEnable(GL_SCISSOR_TEST);
				glScissor(cmd->sc[0], cmd->sc[1], cmd->sc[2], cmd->sc[3]);
				memcpy(cur_sc_box, cmd->sc, sizeof(cur_sc_box));
			} else {
				glDisable(GL_SCISSOR_TEST);
			}
			cur_sc = cmd->scissor;
			sc_known = true;
		}
		glDrawElements(GL_TRIANGLES, cmd->count_quads * 6, GL_UNSIGNED_SHORT,
			(const void *)(uintptr_t)((size_t)cmd->start_quad * 6u * sizeof(uint16_t)));
		draws++;
	}

	perf_add_draw_calls(draws);
	g_n_quads = 0;
	g_n_cmds = 0;
}

void gpu_batch_end_frame(void) {
	if (!g_in_frame) return;
	gpu_batch_flush();
	g_in_frame = false;
	restore_gl_state(&g_saved);
}

void gpu_batch_set_no_vsync(bool enable) {
	EGLDisplay dpy = eglGetCurrentDisplay();
	if (dpy != EGL_NO_DISPLAY) {
		eglSwapInterval(dpy, enable ? 0 : 1);
	}
}

void gpu_batch_push_transform(const float m[16]) {
	if (g_xf_top + 1 >= XF_STACK_MAX) return;
	mat4_mul(g_xf_stack[g_xf_top + 1], g_xf_stack[g_xf_top], m);
	g_xf_top++;
}

void gpu_batch_pop_transform(void) {
	if (g_xf_top > 0) g_xf_top--;
}

void gpu_batch_push_translate(double dx, double dy, double dz) {
	float m[16];
	mat4_translate(m, (float)dx, (float)dy, (float)dz);
	gpu_batch_push_transform(m);
}

void gpu_batch_push_tilt(double x0, double y0, double w, double h, double press, double fx, double fy) {
	if (press < 0.0) press = 0.0;
	if (press > 1.0) press = 1.0;
	double cx = x0 + w * 0.5;
	double cy = y0 + h * 0.5;
	double nx = (fx - 0.5) * 2.0;
	double ny = (fy - 0.5) * 2.0;
	double tilt_rad = ZMC_TILT_DEG * M_PI / 180.0;
	double rmax = hypot(w * 0.5, h * 0.5);
	if (rmax > 1.0) {
		double max_sin = ZMC_TILT_LIFT / rmax;
		if (max_sin < 1.0) {
			double lim = asin(max_sin);
			if (tilt_rad > lim) tilt_rad = lim;
		}
	}
	float ry = (float)(nx * tilt_rad * press);
	float rx = (float)(-ny * tilt_rad * press);
	float dz = (float)(-press * ZMC_PRESS_SINK * PERSP_EYE);

	float t_out[16], r_y[16], r_x[16], t_in[16], tmp1[16], tmp2[16], m[16];
	mat4_translate(t_out, (float)cx, (float)cy, dz);
	mat4_rot_y(r_y, ry);
	mat4_rot_x(r_x, rx);
	mat4_translate(t_in, (float)-cx, (float)-cy, 0.0f);
	mat4_mul(tmp1, t_out, r_y);
	mat4_mul(tmp2, tmp1, r_x);
	mat4_mul(m, tmp2, t_in);
	gpu_batch_push_transform(m);
}

void gpu_batch_push_swivel(double y0, double h, double deg) {
	float cy = (float)(y0 + h * 0.5);
	float rad = (float)(deg * M_PI / 180.0);
	float t_out[16], r_x[16], t_in[16], tmp[16], m[16];
	mat4_translate(t_out, 0.0f, cy, 0.0f);
	mat4_rot_x(r_x, rad);
	mat4_translate(t_in, 0.0f, -cy, 0.0f);
	mat4_mul(tmp, t_out, r_x);
	mat4_mul(m, tmp, t_in);
	gpu_batch_push_transform(m);
}

void gpu_batch_push_turnstile(double pivot_x, double deg, double depth_z, double travel_x) {
	float rad = (float)(deg * M_PI / 180.0);
	float t_out[16], r_y[16], t_in[16], tmp[16], m[16];
	mat4_translate(t_out, (float)(pivot_x + travel_x), 0.0f, (float)depth_z);
	mat4_rot_y(r_y, rad);
	mat4_translate(t_in, (float)-pivot_x, 0.0f, 0.0f);
	mat4_mul(tmp, t_out, r_y);
	mat4_mul(m, tmp, t_in);
	gpu_batch_push_transform(m);
}

void gpu_batch_push_squish(double clip_top, double clip_bot, double squish) {
	if (squish < -1.0) squish = -1.0;
	if (squish > 1.0) squish = 1.0;
	double sy = 1.0 - fabs(squish) * 0.085;
	double anchor = (squish > 0.0) ? clip_top : clip_bot;
	float m[16];
	mat4_identity(m);
	m[5] = (float)sy;
	m[13] = (float)(anchor * (1.0 - sy));
	gpu_batch_push_transform(m);
}

void gpu_batch_push_alpha(float alpha) {
	if (g_alpha_top + 1 >= ALPHA_STACK_MAX) return;
	if (alpha < 0.0f) alpha = 0.0f;
	if (alpha > 1.0f) alpha = 1.0f;
	g_alpha_stack[g_alpha_top + 1] = g_alpha_stack[g_alpha_top] * alpha;
	g_alpha_top++;
}

void gpu_batch_pop_alpha(void) {
	if (g_alpha_top > 0) g_alpha_top--;
}

static void apply_top_scissor(void) {
	if (g_sc_top <= 0) {
		g_pending_scissor = false;
		return;
	}
	const int *b = g_sc_stack[g_sc_top - 1];
	int vp_h = g_vp_h * g_vp_scale;
	int sw = b[2] - b[0];
	int sh = b[3] - b[1];
	if (sw < 0) sw = 0;
	if (sh < 0) sh = 0;
	g_pending_sc[0] = b[0];
	g_pending_sc[1] = vp_h - (b[1] + sh);
	g_pending_sc[2] = sw;
	g_pending_sc[3] = sh;
	g_pending_scissor = true;
}

static void rect_to_px_box(double x, double y, double w, double h, int box[4]) {
	int vp_w = g_vp_w * g_vp_scale;
	int vp_h = g_vp_h * g_vp_scale;
	int x0 = (int)floor(x * g_vp_scale);
	int y0 = (int)floor(y * g_vp_scale);
	int x1 = (int)ceil((x + w) * g_vp_scale);
	int y1 = (int)ceil((y + h) * g_vp_scale);
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > vp_w) x1 = vp_w;
	if (y1 > vp_h) y1 = vp_h;
	if (x1 < x0) x1 = x0;
	if (y1 < y0) y1 = y0;
	box[0] = x0;
	box[1] = y0;
	box[2] = x1;
	box[3] = y1;
}

void gpu_batch_scissor_push(double x, double y, double w, double h) {
	if (g_sc_top >= SCISSOR_STACK_MAX) return;
	int box[4];
	rect_to_px_box(x, y, w, h, box);
	if (g_sc_top > 0) {
		const int *p = g_sc_stack[g_sc_top - 1];
		if (box[0] < p[0]) box[0] = p[0];
		if (box[1] < p[1]) box[1] = p[1];
		if (box[2] > p[2]) box[2] = p[2];
		if (box[3] > p[3]) box[3] = p[3];
		if (box[2] < box[0]) box[2] = box[0];
		if (box[3] < box[1]) box[3] = box[1];
	}
	memcpy(g_sc_stack[g_sc_top], box, sizeof(box));
	g_sc_top++;
	apply_top_scissor();
}

void gpu_batch_scissor_pop(void) {
	if (g_sc_top > 0) g_sc_top--;
	apply_top_scissor();
}

void gpu_batch_scissor(double x, double y, double w, double h) {
	int box[4];
	rect_to_px_box(x, y, w, h, box);
	g_sc_top = 1;
	memcpy(g_sc_stack[0], box, sizeof(box));
	apply_top_scissor();
}

void gpu_batch_scissor_reset(void) {
	g_sc_top = 0;
	g_pending_scissor = false;
}

bool gpu_batch_can_upload(void) {
	return g_frame_uploads < GPU_MAX_UPLOADS_PER_FRAME &&
	       g_frame_upload_ms < GPU_MAX_UPLOAD_MS_PER_FRAME;
}

int gpu_batch_uploads_remaining(void) {
	if (g_frame_upload_ms >= GPU_MAX_UPLOAD_MS_PER_FRAME) return 0;
	int rem = GPU_MAX_UPLOADS_PER_FRAME - g_frame_uploads;
	return rem > 0 ? rem : 0;
}

gpu_tex_t gpu_tex_create(int w, int h, int fmt) {
	if (!g_inited) return 0;
	if (w <= 0 || h <= 0) return 0;
	if (fmt < GPU_FMT_RGB565 || fmt > GPU_FMT_ALPHA8) return 0;

	size_t bytes = fmt_bytes(w, h, fmt);
	if (bytes <= GPU_TEX_BUDGET_BYTES) {
		evict_to_budget(GPU_TEX_BUDGET_BYTES - bytes, false);
		if (g_tex_bytes + bytes > GPU_TEX_BUDGET_BYTES) {
			evict_to_budget(GPU_TEX_BUDGET_BYTES - bytes, true);
		}
	}

	int idx = -1;
	for (int i = 0; i < MAX_TEX_SLOTS; i++) {
		if (!g_slots[i].in_use) {
			idx = i;
			break;
		}
	}
	if (idx < 0) {
		int best = -1;
		uint64_t best_tick = UINT64_MAX;
		for (int i = 0; i < MAX_TEX_SLOTS; i++) {
			if (!g_slots[i].pinned && g_slots[i].lru_tick < best_tick) {
				best_tick = g_slots[i].lru_tick;
				best = i;
			}
		}
		if (best < 0) return 0;
		slot_destroy(&g_slots[best]);
		idx = best;
	}

	GLuint gl_id = 0;
	glGenTextures(1, &gl_id);
	if (!gl_id) return 0;

	GLint prev_tex = 0;
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
	glBindTexture(GL_TEXTURE_2D, gl_id);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	GLenum gl_fmt, gl_type;
	int bpp;
	fmt_gl_params(fmt, &gl_fmt, &gl_type, &bpp);
	glTexImage2D(GL_TEXTURE_2D, 0, (GLint)gl_fmt, w, h, 0, gl_fmt, gl_type, NULL);
	glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);

	uint32_t gen = g_next_gen++;
	if (gen == 0) gen = g_next_gen++;
	gpu_tex_t handle = ((gen & 0x3FFFFFu) << 10) | ((uint32_t)idx + 1u);

	struct tex_slot *s = &g_slots[idx];
	s->in_use = true;
	s->pinned = false;
	s->handle = handle;
	s->gl_id = gl_id;
	s->w = w;
	s->h = h;
	s->fmt = fmt;
	s->bytes = bytes;
	s->lru_tick = ++g_tex_tick;
	s->used_frame = g_frame_num;

	g_tex_bytes += bytes;
	perf_set_gl_tex_bytes(g_tex_bytes);
	return handle;
}

static const void *pack_rows(const void *pixels, int w, int h, int bpp, int stride_bytes) {
	int row_bytes = w * bpp;
	if (stride_bytes <= 0 || stride_bytes == row_bytes) return pixels;
	size_t need = (size_t)row_bytes * (size_t)h;
	if (need > g_pack_cap) {
		uint8_t *nb = realloc(g_pack_buf, need);
		if (!nb) return NULL;
		g_pack_buf = nb;
		g_pack_cap = need;
	}
	const uint8_t *src = (const uint8_t *)pixels;
	uint8_t *dst = g_pack_buf;
	for (int y = 0; y < h; y++) {
		memcpy(dst + (size_t)y * (size_t)row_bytes, src + (size_t)y * (size_t)stride_bytes, (size_t)row_bytes);
	}
	return g_pack_buf;
}

bool gpu_tex_upload_pixels(gpu_tex_t tex, int w, int h, int fmt, const void *pixels, int stride_bytes, bool force) {
	if (!g_inited || !pixels || w <= 0 || h <= 0) return false;
	if (fmt < GPU_FMT_RGB565 || fmt > GPU_FMT_ALPHA8) return false;
	if (!force && !gpu_batch_can_upload()) return false;

	struct tex_slot *s = slot_find(tex);
	if (!s || !s->gl_id) return false;

	if (g_in_frame && g_n_quads > 0 && cmds_reference_tex(tex)) {
		gpu_batch_flush();
	}

	size_t new_bytes = fmt_bytes(w, h, fmt);
	bool same_alloc = (s->w == w && s->h == h && s->fmt == fmt);
	if (!same_alloc) {
		if (g_tex_bytes >= s->bytes) g_tex_bytes -= s->bytes;
		else g_tex_bytes = 0;
		s->bytes = 0;
		if (new_bytes <= GPU_TEX_BUDGET_BYTES) {
			evict_to_budget(GPU_TEX_BUDGET_BYTES - new_bytes, false);
			if (g_tex_bytes + new_bytes > GPU_TEX_BUDGET_BYTES) {
				evict_to_budget(GPU_TEX_BUDGET_BYTES - new_bytes, true);
			}
		}
		s = slot_find(tex);
		if (!s || !s->gl_id) return false;
	}

	GLenum gl_fmt, gl_type;
	int bpp;
	fmt_gl_params(fmt, &gl_fmt, &gl_type, &bpp);
	const void *src = pack_rows(pixels, w, h, bpp, stride_bytes);
	if (!src) return false;

	double t0 = now_ms();
	GLint prev_tex = 0, prev_align = 4;
	if (!g_in_frame) {
		glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
		glGetIntegerv(GL_UNPACK_ALIGNMENT, &prev_align);
	}
	glPixelStorei(GL_UNPACK_ALIGNMENT, bpp == 1 ? 1 : (bpp == 2 ? 2 : 4));
	glBindTexture(GL_TEXTURE_2D, s->gl_id);
	if (same_alloc) {
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, gl_fmt, gl_type, src);
	} else {
		glTexImage2D(GL_TEXTURE_2D, 0, (GLint)gl_fmt, w, h, 0, gl_fmt, gl_type, src);
	}
	if (!g_in_frame) {
		glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
		glPixelStorei(GL_UNPACK_ALIGNMENT, prev_align);
	}
	double dt = now_ms() - t0;

	if (!same_alloc) {
		s->w = w;
		s->h = h;
		s->fmt = fmt;
		s->bytes = new_bytes;
		g_tex_bytes += new_bytes;
		perf_set_gl_tex_bytes(g_tex_bytes);
	}
	s->lru_tick = ++g_tex_tick;
	s->used_frame = g_frame_num;

	g_frame_uploads++;
	g_frame_upload_ms += dt;
	perf_add_upload(dt);
	return true;
}

bool gpu_tex_upload_rgb565(gpu_tex_t tex, int w, int h, const uint16_t *pixels, int stride_bytes, bool force) {
	return gpu_tex_upload_pixels(tex, w, h, GPU_FMT_RGB565, pixels, stride_bytes, force);
}

bool gpu_tex_upload_rgba8(gpu_tex_t tex, int w, int h, const uint8_t *pixels, int stride_bytes, bool force) {
	return gpu_tex_upload_pixels(tex, w, h, GPU_FMT_RGBA8, pixels, stride_bytes, force);
}

static bool upload_subrect_impl(gpu_tex_t tex, int dx, int dy, int w, int h, int fmt,
	const void *pixels, int stride_bytes, bool force, bool allow_flush) {
	if (!g_inited || !pixels || w <= 0 || h <= 0) return false;
	if (!force && !gpu_batch_can_upload()) return false;

	struct tex_slot *s = slot_find(tex);
	if (!s || !s->gl_id || s->fmt != fmt) return false;
	if (dx < 0 || dy < 0 || dx + w > s->w || dy + h > s->h) return false;

	if (allow_flush && g_in_frame && g_n_quads > 0 && cmds_reference_tex(tex)) {
		gpu_batch_flush();
	}

	GLenum gl_fmt, gl_type;
	int bpp;
	fmt_gl_params(fmt, &gl_fmt, &gl_type, &bpp);
	const void *src = pack_rows(pixels, w, h, bpp, stride_bytes);
	if (!src) return false;

	double t0 = now_ms();
	GLint prev_tex = 0, prev_align = 4;
	if (!g_in_frame) {
		glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
		glGetIntegerv(GL_UNPACK_ALIGNMENT, &prev_align);
	}
	glPixelStorei(GL_UNPACK_ALIGNMENT, bpp == 1 ? 1 : (bpp == 2 ? 2 : 4));
	glBindTexture(GL_TEXTURE_2D, s->gl_id);
	glTexSubImage2D(GL_TEXTURE_2D, 0, dx, dy, w, h, gl_fmt, gl_type, src);
	if (!g_in_frame) {
		glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
		glPixelStorei(GL_UNPACK_ALIGNMENT, prev_align);
	}
	double dt = now_ms() - t0;

	s->lru_tick = ++g_tex_tick;
	s->used_frame = g_frame_num;

	g_frame_uploads++;
	g_frame_upload_ms += dt;
	perf_add_upload(dt);
	return true;
}

bool gpu_tex_upload_subrect_pixels(gpu_tex_t tex, int dx, int dy, int w, int h, int fmt, const void *pixels, int stride_bytes, bool force) {
	return upload_subrect_impl(tex, dx, dy, w, h, fmt, pixels, stride_bytes, force, true);
}

bool gpu_tex_upload_subrect_noflush(gpu_tex_t tex, int dx, int dy, int w, int h, int fmt, const void *pixels, int stride_bytes, bool force) {
	return upload_subrect_impl(tex, dx, dy, w, h, fmt, pixels, stride_bytes, force, false);
}

bool gpu_tex_valid(gpu_tex_t tex) {
	return slot_find(tex) != NULL;
}

void gpu_tex_pin(gpu_tex_t tex, bool pinned) {
	struct tex_slot *s = slot_find(tex);
	if (s) s->pinned = pinned;
}

int gpu_tex_width(gpu_tex_t tex) {
	struct tex_slot *s = slot_find(tex);
	return s ? s->w : 0;
}

int gpu_tex_height(gpu_tex_t tex) {
	struct tex_slot *s = slot_find(tex);
	return s ? s->h : 0;
}

void gpu_tex_touch(gpu_tex_t tex) {
	struct tex_slot *s = slot_find(tex);
	if (!s) return;
	s->lru_tick = ++g_tex_tick;
	s->used_frame = g_frame_num;
}

void gpu_tex_free(gpu_tex_t tex) {
	struct tex_slot *s = slot_find(tex);
	if (s) slot_destroy(s);
}

void gpu_batch_trim_idle(size_t target_bytes) {
	evict_to_budget(target_bytes, true);
}

size_t gpu_batch_tex_bytes(void) {
	return g_tex_bytes;
}

static struct batch_vert *alloc_quad(int shader, gpu_tex_t tex, bool is_bgra, bool blend) {
	if (!g_in_frame) return NULL;
	if (g_n_quads >= MAX_BATCH_QUADS || g_n_cmds >= MAX_BATCH_CMDS) {
		gpu_batch_flush();
	}
	bool merge = false;
	if (g_n_cmds > 0) {
		struct draw_cmd *last = &g_cmds[g_n_cmds - 1];
		if (last->shader == shader &&
		    last->tex == tex &&
		    last->is_bgra == is_bgra &&
		    last->blend == blend &&
		    last->scissor == g_pending_scissor &&
		    (!g_pending_scissor || memcmp(last->sc, g_pending_sc, sizeof(g_pending_sc)) == 0)) {
			merge = true;
		}
	}
	if (!merge) {
		struct draw_cmd *cmd = &g_cmds[g_n_cmds++];
		cmd->shader = shader;
		cmd->tex = tex;
		cmd->is_bgra = is_bgra;
		cmd->blend = blend;
		cmd->scissor = g_pending_scissor;
		if (g_pending_scissor) memcpy(cmd->sc, g_pending_sc, sizeof(g_pending_sc));
		else memset(cmd->sc, 0, sizeof(cmd->sc));
		cmd->start_quad = g_n_quads;
		cmd->count_quads = 0;
	}
	g_cmds[g_n_cmds - 1].count_quads++;
	struct batch_vert *v = &g_verts[g_n_quads * 4];
	g_n_quads++;
	return v;
}

static inline void set_vert(struct batch_vert *v, float x, float y, float z,
	float u, float vv, float r, float g, float b, float a,
	float px, float py, float pz, float pw) {
	xf_point(x, y, z, &v->x, &v->y, &v->z);
	v->u = u;
	v->v = vv;
	v->r = r;
	v->g = g;
	v->b = b;
	v->a = a;
	v->px = px;
	v->py = py;
	v->pz = pz;
	v->pw = pw;
}

void gpu_batch_rect(double x, double y, double w, double h, uint32_t rgb, float alpha) {
	if (w <= 0.0 || h <= 0.0) return;
	float ea = cur_alpha(alpha);
	if (ea <= 0.001f) return;
	bool blend = (ea < 0.999f);
	struct batch_vert *v = alloc_quad(SH_SDF, 0, false, blend);
	if (!v) return;
	float r, g, b;
	rgb_to_f(rgb, &r, &g, &b);
	float x0 = (float)x, y0 = (float)y, x1 = (float)(x + w), y1 = (float)(y + h);
	set_vert(&v[0], x0, y0, 0.0f, 0.0f, 0.0f, r, g, b, ea, 0.0f, 0.0f, -1.0f, 0.0f);
	set_vert(&v[1], x1, y0, 0.0f, 0.0f, 0.0f, r, g, b, ea, 0.0f, 0.0f, -1.0f, 0.0f);
	set_vert(&v[2], x1, y1, 0.0f, 0.0f, 0.0f, r, g, b, ea, 0.0f, 0.0f, -1.0f, 0.0f);
	set_vert(&v[3], x0, y1, 0.0f, 0.0f, 0.0f, r, g, b, ea, 0.0f, 0.0f, -1.0f, 0.0f);
}

void gpu_batch_sdf_rect(double x, double y, double w, double h, double radius, double stroke_w, uint32_t rgb, float alpha) {
	if (w <= 0.0 || h <= 0.0) return;
	if (radius <= 0.001 && stroke_w <= 0.001) {
		gpu_batch_rect(x, y, w, h, rgb, alpha);
		return;
	}
	float ea = cur_alpha(alpha);
	if (ea <= 0.001f) return;
	double hw = w * 0.5;
	double hh = h * 0.5;
	double max_r = hw < hh ? hw : hh;
	if (radius < 0.0) radius = 0.0;
	if (radius > max_r) radius = max_r;
	if (stroke_w < 0.0) stroke_w = 0.0;
	double pad = 1.0 / (double)g_vp_scale + 0.5;
	double cx = x + hw;
	double cy = y + hh;
	float u = (float)(hw + pad);
	float vv = (float)(hh + pad);
	float fhw = (float)hw;
	float fhh = (float)hh;
	float fr = (float)radius;
	float fsw = (float)stroke_w;

	struct batch_vert *v = alloc_quad(SH_SDF, 0, false, true);
	if (!v) return;
	float r, g, b;
	rgb_to_f(rgb, &r, &g, &b);
	set_vert(&v[0], (float)(cx - u), (float)(cy - vv), 0.0f, -u, -vv, r, g, b, ea, fhw, fhh, fr, fsw);
	set_vert(&v[1], (float)(cx + u), (float)(cy - vv), 0.0f,  u, -vv, r, g, b, ea, fhw, fhh, fr, fsw);
	set_vert(&v[2], (float)(cx + u), (float)(cy + vv), 0.0f,  u,  vv, r, g, b, ea, fhw, fhh, fr, fsw);
	set_vert(&v[3], (float)(cx - u), (float)(cy + vv), 0.0f, -u,  vv, r, g, b, ea, fhw, fhh, fr, fsw);
}

void gpu_batch_sdf_circle(double cx, double cy, double r, double stroke_w, uint32_t rgb, float alpha) {
	if (r <= 0.0) return;
	gpu_batch_sdf_rect(cx - r, cy - r, r * 2.0, r * 2.0, r, stroke_w, rgb, alpha);
}

void gpu_batch_sdf_line(double x0, double y0, double x1, double y1, double thickness, uint32_t rgb, float alpha) {
	if (thickness <= 0.0) return;
	double dx = x1 - x0;
	double dy = y1 - y0;
	double len = hypot(dx, dy);
	if (len < 1e-4) {
		gpu_batch_sdf_circle(x0, y0, thickness * 0.5, 0.0, rgb, alpha);
		return;
	}
	float ea = cur_alpha(alpha);
	if (ea <= 0.001f) return;

	double ux = dx / len;
	double uy = dy / len;
	double nx = -uy;
	double ny = ux;
	double hh = thickness * 0.5;
	double hw = len * 0.5 + hh;
	double pad = 1.0 / (double)g_vp_scale + 0.5;
	double ex = hw + pad;
	double ey = hh + pad;
	double cx = (x0 + x1) * 0.5;
	double cy = (y0 + y1) * 0.5;

	float fhw = (float)hw;
	float fhh = (float)hh;
	float fex = (float)ex;
	float fey = (float)ey;

	struct batch_vert *v = alloc_quad(SH_SDF, 0, false, true);
	if (!v) return;
	float r, g, b;
	rgb_to_f(rgb, &r, &g, &b);
	set_vert(&v[0], (float)(cx - ux * ex - nx * ey), (float)(cy - uy * ex - ny * ey), 0.0f, -fex, -fey, r, g, b, ea, fhw, fhh, fhh, 0.0f);
	set_vert(&v[1], (float)(cx + ux * ex - nx * ey), (float)(cy + uy * ex - ny * ey), 0.0f,  fex, -fey, r, g, b, ea, fhw, fhh, fhh, 0.0f);
	set_vert(&v[2], (float)(cx + ux * ex + nx * ey), (float)(cy + uy * ex + ny * ey), 0.0f,  fex,  fey, r, g, b, ea, fhw, fhh, fhh, 0.0f);
	set_vert(&v[3], (float)(cx - ux * ex + nx * ey), (float)(cy - uy * ex + ny * ey), 0.0f, -fex,  fey, r, g, b, ea, fhw, fhh, fhh, 0.0f);
}

void gpu_batch_sdf_tri(double x0, double y0, double x1, double y1, double x2, double y2, uint32_t rgb, float alpha) {
	float ea = cur_alpha(alpha);
	if (ea <= 0.001f) return;
	struct batch_vert *v = alloc_quad(SH_SDF, 0, false, ea < 0.999f);
	if (!v) return;
	float r, g, b;
	rgb_to_f(rgb, &r, &g, &b);
	set_vert(&v[0], (float)x0, (float)y0, 0.0f, 0.0f, 0.0f, r, g, b, ea, 0.0f, 0.0f, -0.25f, 0.0f);
	set_vert(&v[1], (float)x1, (float)y1, 0.0f, 0.0f, 0.0f, r, g, b, ea, 0.0f, 0.0f, -0.25f, 0.0f);
	set_vert(&v[2], (float)x2, (float)y2, 0.0f, 0.0f, 0.0f, r, g, b, ea, 0.0f, 0.0f, -0.25f, 0.0f);
	set_vert(&v[3], (float)x2, (float)y2, 0.0f, 0.0f, 0.0f, r, g, b, ea, 0.0f, 0.0f, -0.25f, 0.0f);
}

void gpu_batch_status_badge(const char *status, double av_x, double av_y, double av_sz, uint32_t bg_rgb) {
	if (!status || av_sz <= 0.0) return;
	double r = av_sz * 0.165;
	if (r < 4.5) r = 4.5;
	double ring = av_sz * 0.065;
	if (ring < 2.0) ring = 2.0;
	double cx = av_x + av_sz - r * 0.78;
	double cy = av_y + av_sz - r * 0.78;

	gpu_batch_sdf_circle(cx, cy, r + ring, 0.0, bg_rgb, 1.0f);
	if (strcmp(status, "online") == 0) {
		gpu_batch_sdf_circle(cx, cy, r, 0.0, 0x23A55Au, 1.0f);
	} else if (strcmp(status, "idle") == 0) {
		gpu_batch_sdf_circle(cx, cy, r, 0.0, 0xF0B232u, 1.0f);
		gpu_batch_sdf_circle(cx - r * 0.36, cy - r * 0.36, r * 0.70, 0.0, bg_rgb, 1.0f);
	} else if (strcmp(status, "dnd") == 0) {
		double bw = r * 1.24;
		double bh = r * 0.42;
		if (bh < 1.8) bh = 1.8;
		gpu_batch_sdf_circle(cx, cy, r, 0.0, 0xF23F43u, 1.0f);
		gpu_batch_sdf_rect(cx - bw * 0.5, cy - bh * 0.5, bw, bh, bh * 0.5, 0.0, bg_rgb, 1.0f);
	} else {
		gpu_batch_sdf_circle(cx, cy, r, 0.0, 0x80848Eu, 1.0f);
		gpu_batch_sdf_circle(cx, cy, r * 0.52, 0.0, bg_rgb, 1.0f);
	}
}

static void emit_sprite_quad(gpu_tex_t tex, double u0, double v0, double u1, double v1,
	double x, double y, double w, double h, uint32_t rgb, float alpha,
	float mask_r_norm, float cutout_r_norm) {
	if (w <= 0.0 || h <= 0.0) return;
	struct tex_slot *s = slot_find(tex);
	if (!s || !s->gl_id) return;
	float ea = cur_alpha(alpha);
	if (ea <= 0.001f) return;

	s->lru_tick = ++g_tex_tick;
	s->used_frame = g_frame_num;

	bool has_mask = (mask_r_norm > 0.0001f || cutout_r_norm > 0.0001f);
	bool is_bgra = (s->fmt == GPU_FMT_BGRA8);
	bool blend = (ea < 0.999f || has_mask || s->fmt != GPU_FMT_RGB565);

	struct batch_vert *v = alloc_quad(SH_SPRITE, tex, is_bgra, blend);
	if (!v) return;
	float r, g, b;
	rgb_to_f(rgb, &r, &g, &b);
	float x0 = (float)x, y0 = (float)y, x1 = (float)(x + w), y1 = (float)(y + h);
	float fu0 = (float)u0, fv0 = (float)v0, fu1 = (float)u1, fv1 = (float)v1;
	set_vert(&v[0], x0, y0, 0.0f, fu0, fv0, r, g, b, ea, 0.0f, 0.0f, mask_r_norm, cutout_r_norm);
	set_vert(&v[1], x1, y0, 0.0f, fu1, fv0, r, g, b, ea, 1.0f, 0.0f, mask_r_norm, cutout_r_norm);
	set_vert(&v[2], x1, y1, 0.0f, fu1, fv1, r, g, b, ea, 1.0f, 1.0f, mask_r_norm, cutout_r_norm);
	set_vert(&v[3], x0, y1, 0.0f, fu0, fv1, r, g, b, ea, 0.0f, 1.0f, mask_r_norm, cutout_r_norm);
}

void gpu_batch_quad(gpu_tex_t tex, double u0, double v0, double u1, double v1,
	double x, double y, double w, double h, float alpha) {
	emit_sprite_quad(tex, u0, v0, u1, v1, x, y, w, h, 0xFFFFFFu, alpha, 0.0f, 0.0f);
}

void gpu_batch_quad_tinted(gpu_tex_t tex, double u0, double v0, double u1, double v1,
	double x, double y, double w, double h, uint32_t rgb, float alpha) {
	emit_sprite_quad(tex, u0, v0, u1, v1, x, y, w, h, rgb, alpha, 0.0f, 0.0f);
}

void gpu_batch_quad_rounded(gpu_tex_t tex, double u0, double v0, double u1, double v1,
	double x, double y, double w, double h, double radius_pt, float alpha) {
	double min_dim = w < h ? w : h;
	float r_norm = 0.0f;
	if (min_dim > 0.0 && radius_pt > 0.0) {
		r_norm = (float)(radius_pt / min_dim);
		if (r_norm > 0.5f) r_norm = 0.5f;
	}
	emit_sprite_quad(tex, u0, v0, u1, v1, x, y, w, h, 0xFFFFFFu, alpha, r_norm, 0.0f);
}

void gpu_batch_avatar_quad(gpu_tex_t tex, double u0, double v0, double u1, double v1,
	double x, double y, double sz, bool has_cutout, float alpha) {
	if (sz <= 0.0) return;
	float cutout_r_norm = 0.0f;
	if (has_cutout) {
		double r_n = 4.5 / sz;
		if (r_n < 0.165) r_n = 0.165;
		double ring_n = 2.0 / sz;
		if (ring_n < 0.065) ring_n = 0.065;
		cutout_r_norm = (float)(r_n + ring_n);
	}
	emit_sprite_quad(tex, u0, v0, u1, v1, x, y, sz, sz, 0xFFFFFFu, alpha, 0.5f, cutout_r_norm);
}

void gpu_batch_glyph_quad(gpu_tex_t tex, bool is_color, double u0, double v0, double u1, double v1,
	double x, double y, double w, double h, uint32_t rgb, float alpha) {
	if (w <= 0.0 || h <= 0.0) return;
	struct tex_slot *s = slot_find(tex);
	if (!s || !s->gl_id) return;
	float ea = cur_alpha(alpha);
	if (ea <= 0.001f) return;

	s->lru_tick = ++g_tex_tick;
	s->used_frame = g_frame_num;

	struct batch_vert *v = alloc_quad(SH_GLYPH, tex, false, true);
	if (!v) return;
	float r = 1.0f, g = 1.0f, b = 1.0f;
	if (!is_color) rgb_to_f(rgb, &r, &g, &b);
	float flag = is_color ? 1.0f : 0.0f;
	float x0 = (float)x, y0 = (float)y, x1 = (float)(x + w), y1 = (float)(y + h);
	float fu0 = (float)u0, fv0 = (float)v0, fu1 = (float)u1, fv1 = (float)v1;
	set_vert(&v[0], x0, y0, 0.0f, fu0, fv0, r, g, b, ea, flag, 0.0f, 0.0f, 0.0f);
	set_vert(&v[1], x1, y0, 0.0f, fu1, fv0, r, g, b, ea, flag, 0.0f, 0.0f, 0.0f);
	set_vert(&v[2], x1, y1, 0.0f, fu1, fv1, r, g, b, ea, flag, 0.0f, 0.0f, 0.0f);
	set_vert(&v[3], x0, y1, 0.0f, fu0, fv1, r, g, b, ea, flag, 0.0f, 0.0f, 0.0f);
}

double ui_tilt_ease(double start_ms, double now_ms, double from, double to) {
	double dur = (to > from) ? (double)ZMC_TILT_IN_MS : (double)ZMC_TILT_OUT_MS;
	if (dur <= 0.0) return to;
	double t = (now_ms - start_ms) / dur;
	if (t <= 0.0) return from;
	if (t >= 1.0) return to;
	double inv = 1.0 - t;
	double e = 1.0 - inv * inv * inv;
	return from + (to - from) * e;
}
