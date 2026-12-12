// Software OpenGL 1.1 for the calls in gl.h's GL_FUNCS, as the fixed-function pipeline defines them:
// vertices are transformed, lit and fogged per vertex, clipped against the six planes in clip space, culled, and
// queued with the state they need; softgl_frame (and glFinish, glReadPixels, any texture change) then rasterizes the
// queue on every core, each thread taking 32-row bands of the frame, so primitives still land in submission order.
// Perspective-correct attributes, a float depth buffer, mipmaps with per-pixel level of detail, GL's blend factors,
// alpha test, linear fog, texture combine's RGB_SCALE, polygon mode GL_LINE, points and lines.
// Display lists keep a copy of their vertices, in chunks with bounding boxes so a call skips what the view can't see.
// GL 1.3's second texture unit (modulate), for the map's building lightmaps. GL 2.0's shader calls compile no GLSL:
// they recognise the app's map shader by its "// softgl: map shader" tag and draw it in C (map_* below), and refuse
// any other shader, so the app falls back to its GL 1.x path for it (the model view's per-pixel light).
// ponytail: no anisotropic filtering (GL_EXTENSIONS is empty), no stencil; points and lines are 1 pixel wide in
// screen space except glPointSize's squares.
#include "softgl.h"
#include "gl.h"
#include <math.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__x86_64__)
#define API static __attribute__((__ms_abi__))  // the ms_abi pointers gl.h declares
#else
#define API static
#endif

// Per-vertex attributes after projection, each divided by w: u, v, r, g, b, a, fog distance; then unit 1's u, v; then
// the eye position, for the map shader's per-pixel point lights. A triangle interpolates only the first NA_BASE,
// NA_UV1 or NA (Cmd t.na), as its state needs.
enum { A_U, A_V, A_R, A_G, A_B, A_A, A_FOG, A_U1, A_V1, A_PX, A_PY, A_PZ, NA };
enum { NA_BASE = A_U1, NA_UV1 = A_PX };
enum { MAX_LIGHTS = 64 };  // the app compiles at most 64 into its map shader
enum { BAND = 32 };

typedef struct Tex {
  int w[16], h[16], levels;
  uint32_t *px[16];  // bytes R, G, B, A
  int min, mag, wrap_s, wrap_t;
} Tex;

typedef struct RState {  // what a fragment needs: interned per change, referenced by queued primitives
  Tex *tex, *tex1;  // tex1: unit 1 (fixed function: modulate; the map shader: the lightmap)
  int depth_test, depth_func, depth_mask, alpha_test, alpha_func, blend, bsrc, bdst, env, fog;
  float alpha_ref, rgb_scale, fog_start, fog_end, fog_col[3];
  int cx0, cy0, cx1, cy1;  // pixel clip rectangle, top-down, end exclusive (window and scissor)
  // The map shader: its material mode, alpha cut, haze, and its lights that are not static (eye position + range,
  // colour) as they were when the state was interned (light_sets[lights .. lights + 7 nl)).
  int map, mode, hazed, lights, nl;
  float cut, haze[2], hazecol[3];
} RState;

typedef struct { float x, y, z, iw, a[NA]; } SV;  // screen vertex: pixels top-down, depth 0..1, 1/w, attributes/w
typedef struct { float c[4], u, v, col[4], bcol[4], fogd, u1, v1, e[3]; } CV;  // clip-space vertex, front and back colours, eye position

enum { C_TRI, C_LINE, C_POINT, C_CLEAR };
typedef struct Cmd {
  int type, state, y0, y1;  // rows it touches
  union {
    struct { float e[3][3], z[3], iw[3], at[NA][3]; int na; } t;  // edges (A x + B y + C, inside >= 0) and planes (f = c + fx x + fy y)
    struct { SV v[2]; float size; } l;                     // line end points, or a point and its size
    struct { int flags; uint32_t color; float depth; } c;
  };
} Cmd;

// ---- state ----
static int W, H;
static uint32_t *color_buf;
static float *depth_buf;
static float clear_col[4], mv[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, proj[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
static int matrix_mode = GL_MODELVIEW;
static int vp[4], sc[4], scissor_on;
static int depth_test, depth_func = GL_LESS, depth_mask = 1, alpha_test, alpha_func = 0x0207 /* ALWAYS */, blend, bsrc = GL_ONE, bdst = 0;
static float alpha_ref;
static int tex_on, cull_on, cull_face = GL_BACK, poly_line, lighting, light0, color_material, normalize_on, fog_on;
static int env_mode = GL_MODULATE;
static float rgb_scale = 1, fog_start = 0, fog_end = 1, fog_col[4], point_size = 1;
static float light_pos[4] = {0, 0, 1, 0}, light_dif[4] = {1, 1, 1, 1}, light_amb[4] = {0, 0, 0, 1}, model_amb[4] = {.2f, .2f, .2f, 1};
static int two_side;
static float cur_col[4] = {1, 1, 1, 1}, cur_uv[2];
static Tex **texs;
static int ntex, bound;
static Tex default_tex = {.min = 0x2702, .mag = GL_LINEAR, .wrap_s = GL_REPEAT, .wrap_t = GL_REPEAT};
static int unpack_align = 4, pack_align = 4, unpack_row;

typedef struct { int on, size, type, stride; const void *p; } Array;
static Array va, na, ta, ca, ta1;  // ta1: unit 1's texture coordinates
static int active_unit, client_unit, tex1_on, bound1;  // GL 1.3: the unit glBindTexture, GL_TEXTURE_2D (and pointers) act on

// The map shader's uniforms (see main.cc's map_program), as the app sets them; lp and lc are eye position + range,
// colour + 1 when static. map_on: the map program is in use. light_sets: the lights each state saw, kept until flush.
enum { U_MODE, U_CUT, U_FOG, U_HAZE, U_HAZECOL, U_SUN, U_SUNCOL, U_AMB, U_LP, U_LC, U_TEX, U_LMAP, U_COUNT };
static const char *const uniform_names[U_COUNT] = {"mode", "cut", "fog", "haze", "hazecol", "sun", "suncol", "amb", "lp", "lc", "tex", "lmap"};
static int map_on, map_lights, u_mode, u_fog, light_set = -1, light_set_n;
static float u_cut, u_haze[2], u_hazecol[3], u_sun[3], u_suncol[3], u_amb[3], u_lp[MAX_LIGHTS * 4], u_lc[MAX_LIGHTS * 4];
static float *light_sets;
static int n_light_sets, cap_light_sets;

static RState *states;
static int nstates, cap_states, state_dirty = 1;
static Cmd *cmds;
static int ncmds, cap_cmds;
typedef struct { Cmd *c; int n, cap; } Queue;
static _Thread_local Queue *outq;  // set while a pool thread assembles a display list's chunks; else the main queue

// ---- display lists ----
typedef struct { int start, count; float box[6]; } Chunk;
typedef struct {
  int nverts, has_col, has_nrm;
  float *pos, *uv, *nrm, *col;
  uint32_t *idx;
  int nidx, nchunks;
  Chunk *chunks;
} Geo;
enum { L_ENABLE, L_DISABLE, L_BIND, L_COLOR, L_DRAW };
typedef struct { int op; unsigned arg; float f[4]; Geo *geo; } LOp;
typedef struct { LOp *ops; int n, cap, used; } List;
static List *lists;
static int nlists, compiling;

static void *grow(void *p, int *cap, int need, size_t size) {
  if (need <= *cap) return p;
  int c = *cap ? *cap : 64;
  while (c < need) c *= 2;
  *cap = c;
  return realloc(p, (size_t)c * size);
}

// ---- threads: a pool that runs one job on every thread (the caller included) and waits for all ----
// Semaphores, not a condition variable: cosmocc 3.9.2's pthread_cond_wait on Windows can miss a broadcast (a worker
// that wakes spuriously and waits again sleeps through the next one), which hung the first version of this pool.
static int pool_n;
static sem_t pool_go, pool_done;
static void (*pool_job)(void);
static void *worker(void *unused) {
  for (;;) { sem_wait(&pool_go); pool_job(); sem_post(&pool_done); }
  return unused;
}
static void pool_run(void (*job)(void)) {  // a worker may take two turns of one run: jobs share work through counters
  if (!pool_n) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    const char *e = getenv("SKINNER_SOFTGL_THREADS");
    if (e) n = atoi(e);
    pool_n = n < 1 ? 1 : n > 64 ? 64 : (int)n;
    sem_init(&pool_go, 0, 0);
    sem_init(&pool_done, 0, 0);
    for (int i = 1; i < pool_n; i++) {
      pthread_t t;
      if (pthread_create(&t, 0, worker, 0)) { pool_n = i; break; }
      pthread_detach(t);
    }
  }
  pool_job = job;
  for (int i = 1; i < pool_n; i++) sem_post(&pool_go);
  job();
  for (int i = 1; i < pool_n; i++) sem_wait(&pool_done);
}
static void raster_band(int y0, int y1);
static int next_band, nbands;
static void run_bands(void) {
  for (int b; (b = __atomic_fetch_add(&next_band, 1, __ATOMIC_RELAXED)) < nbands;) raster_band(b * BAND, b * BAND + BAND < H ? b * BAND + BAND : H);
}
#include <stdio.h>
#include <time.h>
static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec * 1e-6; }
static double st_raster, st_frame0, st_list, st_elems, st_imm;  // SKINNER_SOFTGL_STATS
static long st_flushes, st_cmds, st_frames, st_tris;
static void stat_tick(void);
static void flush(void) {
  if (!ncmds) return;
  double t0 = now_ms();
  st_flushes++; st_cmds += ncmds;
  for (int i = 0; i < ncmds; i++) st_tris += cmds[i].type == C_TRI;
  nbands = (H + BAND - 1) / BAND;
  next_band = 0;
  pool_run(run_bands);
  st_raster += now_ms() - t0;
  ncmds = 0;
  nstates = 0;
  state_dirty = 1;
  n_light_sets = 0;
  light_set = -1;
}

// ---- matrices ----
static void mat_mul(float *out, const float *a, const float *b) {  // column-major: out = a * b
  float r[16];
  for (int c = 0; c < 4; c++)
    for (int k = 0; k < 4; k++) r[c * 4 + k] = a[k] * b[c * 4] + a[4 + k] * b[c * 4 + 1] + a[8 + k] * b[c * 4 + 2] + a[12 + k] * b[c * 4 + 3];
  memcpy(out, r, sizeof r);
}
static float *cur_mat(void) { return matrix_mode == GL_PROJECTION ? proj : mv; }
static float nmat[9];  // inverse transpose of the modelview's 3x3, for normals
static int nmat_dirty = 1;
static void update_nmat(void) {
  if (!nmat_dirty) return;
  nmat_dirty = 0;
  const float *m = mv;
  float a = m[0], b = m[4], c = m[8], d = m[1], e = m[5], f = m[9], g = m[2], h = m[6], i = m[10];
  float A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g;
  float det = a * A + b * B + c * C;
  float s = det ? 1 / det : 0;
  // inverse transpose = cofactor matrix / det; n_eye = nmat * n (row-major here)
  nmat[0] = A * s; nmat[1] = B * s; nmat[2] = C * s;
  nmat[3] = -(b * i - c * h) * s; nmat[4] = (a * i - c * g) * s; nmat[5] = -(a * h - b * g) * s;
  nmat[6] = (b * f - c * e) * s; nmat[7] = -(a * f - c * d) * s; nmat[8] = (a * e - b * d) * s;
}

// ---- state interning ----
static void dirty(void) { state_dirty = 1; }
static int cur_state(void) {
  if (!state_dirty && nstates) return nstates - 1;
  states = grow(states, &cap_states, nstates + 1, sizeof *states);
  RState *s = &states[nstates];
  memset(s, 0, sizeof *s);
  Tex *t = bound > 0 && bound < ntex ? texs[bound] : &default_tex, *t1 = bound1 > 0 && bound1 < ntex ? texs[bound1] : 0;
  s->tex = (tex_on || map_on) && t && t->levels ? t : 0;  // a shader samples what is bound, enabled or not
  s->tex1 = (tex1_on || (map_on && u_mode == 2)) && t1 && t1->levels ? t1 : 0;
  if (map_on) {
    s->map = 1; s->mode = u_mode; s->cut = u_cut; s->hazed = u_fog;
    memcpy(s->haze, u_haze, sizeof s->haze);
    memcpy(s->hazecol, u_hazecol, sizeof s->hazecol);
    if (light_set < 0) {  // the lights that are not static, for the per-pixel sum (terrain and buildings)
      int need = n_light_sets + map_lights * 7;
      light_sets = grow(light_sets, &cap_light_sets, need ? need : 1, sizeof *light_sets);
      light_set = n_light_sets;
      light_set_n = 0;
      for (int i = 0; i < map_lights; i++) {
        if (u_lc[i * 4 + 3] >= .5f) continue;
        float *l = light_sets + n_light_sets;
        memcpy(l, u_lp + i * 4, 4 * sizeof *l);
        memcpy(l + 4, u_lc + i * 4, 3 * sizeof *l);
        n_light_sets += 7;
        light_set_n++;
      }
    }
    s->lights = light_set; s->nl = light_set_n;
  }
  s->depth_test = depth_test; s->depth_func = depth_func; s->depth_mask = depth_mask;
  s->alpha_test = alpha_test; s->alpha_func = alpha_func; s->alpha_ref = alpha_ref;
  s->blend = blend; s->bsrc = bsrc; s->bdst = bdst;
  s->env = env_mode; s->rgb_scale = env_mode == GL_COMBINE ? rgb_scale : 1;
  s->fog = fog_on; s->fog_start = fog_start; s->fog_end = fog_end;
  memcpy(s->fog_col, fog_col, sizeof s->fog_col);
  s->cx0 = 0; s->cy0 = 0; s->cx1 = W; s->cy1 = H;
  if (scissor_on) {
    int x0 = sc[0], x1 = sc[0] + sc[2], y0 = H - (sc[1] + sc[3]), y1 = H - sc[1];
    if (x0 > s->cx0) s->cx0 = x0;
    if (x1 < s->cx1) s->cx1 = x1;
    if (y0 > s->cy0) s->cy0 = y0;
    if (y1 < s->cy1) s->cy1 = y1;
  }
  state_dirty = 0;
  return nstates++;
}
static Cmd *new_cmd(void) {
  if (outq) {
    outq->c = grow(outq->c, &outq->cap, outq->n + 1, sizeof *outq->c);
    return &outq->c[outq->n++];
  }
  cmds = grow(cmds, &cap_cmds, ncmds + 1, sizeof *cmds);
  return &cmds[ncmds++];
}

// ---- vertex processing ----
static float clamp01(float x) { return x < 0 ? 0 : x > 1 ? 1 : x; }
static void fetch(const Array *a, int i, float *out, int want) {  // array element i as floats (want components)
  int stride = a->stride ? a->stride : a->size * (a->type == GL_UNSIGNED_BYTE ? 1 : 4);
  const uint8_t *p = (const uint8_t *)a->p + (size_t)stride * i;
  for (int k = 0; k < want; k++) {
    if (k >= a->size) out[k] = k == 3 ? 1 : 0;
    else if (a->type == GL_UNSIGNED_BYTE) out[k] = p[k] / 255.f;
    else out[k] = ((const float *)p)[k];
  }
}
static float light_dir[3] = {0, 0, 1};  // eye space, normalized (directional light)
static void light(const float *n, const float *c, float *out) {
  const float *amb = color_material ? c : (const float[]){.2f, .2f, .2f, 1}, *dif = color_material ? c : (const float[]){.8f, .8f, .8f, 1};
  float d = n[0] * light_dir[0] + n[1] * light_dir[1] + n[2] * light_dir[2];
  if (d < 0) d = 0;
  for (int k = 0; k < 3; k++) {
    float v = model_amb[k] * amb[k];
    if (light0) v += light_amb[k] * amb[k] + d * light_dif[k] * dif[k];
    out[k] = clamp01(v);
  }
  out[3] = clamp01(dif[3]);
}
// The map shader's vertex stage for its mode 3 (shapes, MeshLambert per vertex): ambient + sun + every point light
// (linear to its range), each side's own, unclamped. ne: the eye-space normal, normalized.
static void map_vertex_light(const float *e, const float *ne, float *front, float *back) {
  float d = ne[0] * u_sun[0] + ne[1] * u_sun[1] + ne[2] * u_sun[2];
  for (int k = 0; k < 3; k++) { front[k] = u_amb[k] + u_suncol[k] * (d > 0 ? d : 0); back[k] = u_amb[k] + u_suncol[k] * (d < 0 ? -d : 0); }
  for (int i = 0; i < map_lights; i++) {
    const float *lp = u_lp + i * 4, *lc = u_lc + i * 4;
    float l[3] = {lp[0] - e[0], lp[1] - e[1], lp[2] - e[2]}, r2 = l[0] * l[0] + l[1] * l[1] + l[2] * l[2];
    if (r2 >= lp[3] * lp[3]) continue;  // out of range: adds 0
    float r = sqrtf(r2), f = 1 - r / lp[3], k = (ne[0] * l[0] + ne[1] * l[1] + ne[2] * l[2]) / (r > 1e-4f ? r : 1e-4f);
    for (int j = 0; j < 3; j++) { front[j] += lc[j] * f * (k > 0 ? k : 0); back[j] += lc[j] * f * (k < 0 ? -k : 0); }
  }
}
// One vertex: object position p (4), normal (or null), colour, texcoords -> clip space with lit colours and fog distance.
static void vertex(CV *o, const float *p, const float *n, const float *c, const float *uv, const float *uv1) {
  float e[4];
  for (int k = 0; k < 4; k++) e[k] = mv[k] * p[0] + mv[4 + k] * p[1] + mv[8 + k] * p[2] + mv[12 + k] * p[3];
  for (int k = 0; k < 4; k++) o->c[k] = proj[k] * e[0] + proj[4 + k] * e[1] + proj[8 + k] * e[2] + proj[12 + k] * e[3];
  o->u = uv[0]; o->v = uv[1];
  o->u1 = uv1[0]; o->v1 = uv1[1];
  memcpy(o->e, e, sizeof o->e);
  o->fogd = fabsf(e[2]);
  if (map_on) {  // the map shader: its haze is by distance; mode 3 lights here, the other modes per pixel
    o->fogd = sqrtf(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]);
    memcpy(o->col, c, sizeof o->col);
    memcpy(o->bcol, c, sizeof o->col);
    if (u_mode == 3) {
      float ne[3] = {0, 0, 1}, front[3], back[3];
      if (n) {
        update_nmat();
        for (int k = 0; k < 3; k++) ne[k] = nmat[k * 3] * n[0] + nmat[k * 3 + 1] * n[1] + nmat[k * 3 + 2] * n[2];
        float l = sqrtf(ne[0] * ne[0] + ne[1] * ne[1] + ne[2] * ne[2]);
        if (l > 0) for (int k = 0; k < 3; k++) ne[k] /= l;
      }
      map_vertex_light(e, ne, front, back);
      for (int k = 0; k < 3; k++) { o->col[k] = c[k] * front[k]; o->bcol[k] = c[k] * back[k]; }
    }
    return;
  }
  if (lighting) {
    float ne[3] = {0, 0, 1};
    if (n) {
      update_nmat();
      for (int k = 0; k < 3; k++) ne[k] = nmat[k * 3] * n[0] + nmat[k * 3 + 1] * n[1] + nmat[k * 3 + 2] * n[2];
      if (normalize_on) {
        float l = sqrtf(ne[0] * ne[0] + ne[1] * ne[1] + ne[2] * ne[2]);
        if (l > 0) for (int k = 0; k < 3; k++) ne[k] /= l;
      }
    }
    light(ne, c, o->col);
    if (two_side) {
      float nb[3] = {-ne[0], -ne[1], -ne[2]};
      light(nb, c, o->bcol);
    } else memcpy(o->bcol, o->col, sizeof o->col);
  } else {
    memcpy(o->col, c, sizeof o->col);
    memcpy(o->bcol, c, sizeof o->col);
  }
}

// ---- clipping, projection, setup ----
static float plane_dist(const CV *v, int p) {  // >= 0 inside: x >= -w, x <= w, y..., z...
  int axis = p >> 1;
  return p & 1 ? v->c[3] - v->c[axis] : v->c[3] + v->c[axis];
}
static void lerp_cv(CV *o, const CV *a, const CV *b, float t) {
  const float *pa = (const float *)a, *pb = (const float *)b;
  float *po = (float *)o;
  for (size_t k = 0; k < sizeof(CV) / sizeof(float); k++) po[k] = pa[k] + (pb[k] - pa[k]) * t;
}
static int outcode(const CV *v) {
  int c = 0;
  for (int p = 0; p < 6; p++) if (plane_dist(v, p) < 0) c |= 1 << p;
  return c;
}
static void project(SV *s, const CV *v, int back) {
  float iw = 1 / v->c[3];
  float nx = v->c[0] * iw, ny = v->c[1] * iw, nz = v->c[2] * iw;
  s->x = vp[0] + (nx + 1) * .5f * vp[2];
  s->y = H - (vp[1] + (ny + 1) * .5f * vp[3]);
  s->z = (nz + 1) * .5f;
  s->iw = iw;
  const float *c = back ? v->bcol : v->col;
  s->a[A_U] = v->u * iw; s->a[A_V] = v->v * iw;
  for (int k = 0; k < 4; k++) s->a[A_R + k] = c[k] * iw;
  s->a[A_FOG] = v->fogd * iw;
  s->a[A_U1] = v->u1 * iw; s->a[A_V1] = v->v1 * iw;
  for (int k = 0; k < 3; k++) s->a[A_PX + k] = v->e[k] * iw;
}
static void plane(float *out, const SV *v, float f0, float f1, float f2, float inv_area) {  // f = out[0] + out[1] x + out[2] y
  float dx1 = v[1].x - v[0].x, dy1 = v[1].y - v[0].y, dx2 = v[2].x - v[0].x, dy2 = v[2].y - v[0].y;
  float fx = ((f1 - f0) * dy2 - (f2 - f0) * dy1) * inv_area, fy = ((f2 - f0) * dx1 - (f1 - f0) * dx2) * inv_area;
  out[0] = f0 - fx * v[0].x - fy * v[0].y; out[1] = fx; out[2] = fy;
}
static void emit_tri(const SV *v, int st, int na) {
  float area = (v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[2].x - v[0].x) * (v[1].y - v[0].y);
  if (!(area != 0) || !isfinite(area)) return;
  float ymin = fminf(v[0].y, fminf(v[1].y, v[2].y)), ymax = fmaxf(v[0].y, fmaxf(v[1].y, v[2].y));
  const RState *s = &states[st];
  int y0 = (int)floorf(ymin), y1 = (int)ceilf(ymax) + 1;
  if (y0 < s->cy0) y0 = s->cy0;
  if (y1 > s->cy1) y1 = s->cy1;
  if (y0 >= y1 || s->cx0 >= s->cx1) return;
  Cmd *c = new_cmd();
  c->type = C_TRI; c->state = st; c->y0 = y0; c->y1 = y1;
  float sg = area > 0 ? 1 : -1;
  for (int i = 0; i < 3; i++) {
    const SV *a = &v[(i + 1) % 3], *b = &v[(i + 2) % 3];
    c->t.e[i][0] = (a->y - b->y) * sg; c->t.e[i][1] = (b->x - a->x) * sg; c->t.e[i][2] = (a->x * b->y - b->x * a->y) * sg;
  }
  float inv = 1 / area;
  plane(c->t.z, v, v[0].z, v[1].z, v[2].z, inv);
  plane(c->t.iw, v, v[0].iw, v[1].iw, v[2].iw, inv);
  c->t.na = na;
  for (int k = 0; k < na; k++) plane(c->t.at[k], v, v[0].a[k], v[1].a[k], v[2].a[k], inv);
}
static void emit_line(const SV *a, const SV *b, int st) {
  const RState *s = &states[st];
  int y0 = (int)floorf(fminf(a->y, b->y)) - 1, y1 = (int)ceilf(fmaxf(a->y, b->y)) + 1;
  if (y0 < s->cy0) y0 = s->cy0;
  if (y1 > s->cy1) y1 = s->cy1;
  if (y0 >= y1) return;
  Cmd *c = new_cmd();
  c->type = C_LINE; c->state = st; c->y0 = y0; c->y1 = y1;
  c->l.v[0] = *a; c->l.v[1] = *b;
}
static void line_cv(const CV *a, const CV *b) {
  CV p = *a, q = *b;
  float t0 = 0, t1 = 1;
  for (int pl = 0; pl < 6; pl++) {
    float da = plane_dist(a, pl), db = plane_dist(b, pl);
    if (da < 0 && db < 0) return;
    if (da < 0) { float t = da / (da - db); if (t > t0) t0 = t; }
    else if (db < 0) { float t = da / (da - db); if (t < t1) t1 = t; }
  }
  if (t0 > t1) return;
  if (t0 > 0) lerp_cv(&p, a, b, t0);
  if (t1 < 1) lerp_cv(&q, a, b, t1);
  SV s[2];
  project(&s[0], &p, 0); project(&s[1], &q, 0);
  emit_line(&s[0], &s[1], cur_state());
}
static void point_cv(const CV *a) {
  if (outcode(a)) return;
  SV s;
  project(&s, a, 0);
  int st = cur_state();
  const RState *rs = &states[st];
  float r = point_size * .5f + 1;
  int y0 = (int)floorf(s.y - r), y1 = (int)ceilf(s.y + r);
  if (y0 < rs->cy0) y0 = rs->cy0;
  if (y1 > rs->cy1) y1 = rs->cy1;
  if (y0 >= y1) return;
  Cmd *c = new_cmd();
  c->type = C_POINT; c->state = st; c->y0 = y0; c->y1 = y1;
  c->l.v[0] = s; c->l.size = point_size;
}
// A polygon (3 or 4 vertices, in order): clipped, culled by its window-space winding, then a fan of triangles.
static void polygon(const CV *const *in, int n) {
  int all = 0x3f, any = 0;
  for (int i = 0; i < n; i++) { int o = outcode(in[i]); all &= o; any |= o; }
  if (all) return;
  CV buf[2][12];
  int cnt = n, cur = 0;
  for (int i = 0; i < n; i++) buf[0][i] = *in[i];
  for (int pl = 0; pl < 6 && any; pl++) {
    if (!(any & (1 << pl))) continue;
    int m = 0;
    for (int i = 0; i < cnt; i++) {
      const CV *a = &buf[cur][i], *b = &buf[cur][(i + 1) % cnt];
      float da = plane_dist(a, pl), db = plane_dist(b, pl);
      if (da >= 0) buf[!cur][m++] = *a;
      if ((da >= 0) != (db >= 0) && m < 12) lerp_cv(&buf[!cur][m++], a, b, da / (da - db));
    }
    cur = !cur;
    cnt = m;
    if (cnt < 3) return;
  }
  SV sv[12];
  for (int i = 0; i < cnt; i++) project(&sv[i], &buf[cur][i], 0);
  float area = 0;  // rows run down the screen, so counter-clockwise on screen (GL's front) sums negative
  for (int i = 0; i < cnt; i++) { const SV *a = &sv[i], *b = &sv[(i + 1) % cnt]; area += a->x * b->y - b->x * a->y; }
  int back = area > 0;
  if (cull_on && (cull_face == GL_FRONT_AND_BACK || (cull_face == GL_BACK) == back)) return;
  if (back && (map_on || (lighting && two_side)))  // the map shader picks its side's light, as gl_FrontFacing does
    for (int i = 0; i < cnt; i++) project(&sv[i], &buf[cur][i], 1);
  int st = cur_state();
  if (poly_line) {
    for (int i = 0; i < cnt; i++) emit_line(&sv[i], &sv[(i + 1) % cnt], st);
    return;
  }
  const RState *s = &states[st];
  int na = s->tex1 ? NA_UV1 : NA_BASE;
  if (s->map && s->nl && (s->mode == 1 || s->mode == 2)) {  // eye positions only where a point light reaches
    float lo[3] = {INFINITY, INFINITY, INFINITY}, hi[3] = {-INFINITY, -INFINITY, -INFINITY};
    for (int i = 0; i < cnt; i++)
      for (int k = 0; k < 3; k++) { float e = buf[cur][i].e[k]; if (e < lo[k]) lo[k] = e; if (e > hi[k]) hi[k] = e; }
    for (int i = 0; i < s->nl && na < NA; i++) {
      const float *l = light_sets + s->lights + i * 7;
      float d2 = 0;
      for (int k = 0; k < 3; k++) { float d = l[k] < lo[k] ? lo[k] - l[k] : l[k] > hi[k] ? l[k] - hi[k] : 0; d2 += d * d; }
      if (d2 < l[3] * l[3]) na = NA;
    }
  }
  for (int i = 1; i + 1 < cnt; i++) {
    SV t[3] = {sv[0], sv[i], sv[i + 1]};
    emit_tri(t, st, na);
  }
}
static void tri3(const CV *a, const CV *b, const CV *c) { const CV *p[3] = {a, b, c}; polygon(p, 3); }

// ---- rasterizing ----
static inline float flog2(float x) {
  union { float f; uint32_t i; } u = {x};
  float e = (float)(int)((u.i >> 23) & 255) - 128;
  u.i = (u.i & 0x7fffff) | 0x3f800000;
  return e + (-.34484843f * u.f + 2.02466578f) * u.f - .67487759f;
}
static inline int wrap(int i, int n, int mode) {
  if (mode == GL_REPEAT) return n & (n - 1) ? ((i %= n) < 0 ? i + n : i) : i & (n - 1);
  return i < 0 ? 0 : i >= n ? n - 1 : i;
}
static inline uint32_t texel(const Tex *t, int l, int x, int y) {
  return t->px[l][(size_t)wrap(y, t->h[l], t->wrap_t) * t->w[l] + wrap(x, t->w[l], t->wrap_s)];
}
static inline uint32_t lerp32(uint32_t a, uint32_t b, uint32_t w) {  // per byte, w 0..256 (two bytes per multiply)
  uint32_t rb = (((a & 0xff00ff) * (256 - w) + (b & 0xff00ff) * w) >> 8) & 0xff00ff;
  uint32_t ag = (((a >> 8) & 0xff00ff) * (256 - w) + ((b >> 8) & 0xff00ff) * w) & 0xff00ff00;
  return rb | ag;
}
// floorf is a libm call on baseline x86-64 (no SSE4.1 roundss); |x| stays well inside int range here.
static inline int ifloor(float x) { int i = (int)x; return i - (x < (float)i); }
static inline float wrapf(float u, int mode) {
  if (mode == GL_REPEAT) return fabsf(u) < 1e6f ? u - (float)ifloor(u) : 0;
  return u < -1 ? -1 : u > 2 ? 2 : u;
}
static uint32_t sample_level(const Tex *t, int l, int linear, float u, float v) {
  if (l >= t->levels) l = t->levels - 1;
  float fx = wrapf(u, t->wrap_s) * t->w[l], fy = wrapf(v, t->wrap_t) * t->h[l];
  if (!linear) return texel(t, l, ifloor(fx), ifloor(fy));
  fx -= .5f; fy -= .5f;
  int ix = ifloor(fx), iy = ifloor(fy);
  uint32_t ax = (uint32_t)((fx - ix) * 256), ay = (uint32_t)((fy - iy) * 256);
  return lerp32(lerp32(texel(t, l, ix, iy), texel(t, l, ix + 1, iy), ax), lerp32(texel(t, l, ix, iy + 1), texel(t, l, ix + 1, iy + 1), ax), ay);
}
static uint32_t sample(const Tex *t, float u, float v, float lambda) {  // bytes R, G, B, A
  if (lambda <= 0 || t->min == t->mag) return sample_level(t, 0, t->mag == GL_LINEAR, u, v);
  switch (t->min) {
    case GL_NEAREST: case GL_LINEAR: return sample_level(t, 0, t->min == GL_LINEAR, u, v);
    case 0x2700: case 0x2701: return sample_level(t, (int)(lambda + .5f), t->min == 0x2701, u, v);  // *_MIPMAP_NEAREST
    default: {  // NEAREST_MIPMAP_LINEAR (0x2702), LINEAR_MIPMAP_LINEAR (0x2703)
      // "Brilinear", as GPU drivers do by default: both levels only in the middle half between them, one level
      // elsewhere, the blend weight rescaled so the transition stays continuous. Halves the texel reads.
      int l = (int)lambda, lin = t->min == 0x2703;
      float f = (lambda - l - .25f) * 2;
      if (l + 1 >= t->levels || f <= 0) return sample_level(t, l, lin, u, v);
      if (f >= 1) return sample_level(t, l + 1, lin, u, v);
      return lerp32(sample_level(t, l, lin, u, v), sample_level(t, l + 1, lin, u, v), (uint32_t)(f * 256));
    }
  }
}
static inline int depth_pass(int f, float z, float d) {
  switch (f) {
    case GL_LESS: return z < d;
    case GL_LEQUAL: return z <= d;
    case GL_GREATER: return z > d;
    case GL_GEQUAL: return z >= d;
    case 0x0202: return z == d;  // EQUAL
    case 0x0205: return z != d;  // NOTEQUAL
    case 0x0200: return 0;       // NEVER
    default: return 1;
  }
}
static inline float factor(int f, int k, const float *s, const float *d) {
  switch (f) {
    case 0: return 0;
    case GL_ONE: return 1;
    case 0x0300: return s[k];
    case 0x0301: return 1 - s[k];
    case GL_SRC_ALPHA: return s[3];
    case GL_ONE_MINUS_SRC_ALPHA: return 1 - s[3];
    case 0x0304: return d[3];
    case 0x0305: return 1 - d[3];
    case 0x0306: return d[k];
    case 0x0307: return 1 - d[k];
    default: return 1;
  }
}
// One fragment: attributes already divided back by w. lambda: texture level of detail (log2 texels per pixel).
static inline void unpack_rgba(uint32_t p, float *t) {
  t[0] = (p & 255) * (1 / 255.f); t[1] = (p >> 8 & 255) * (1 / 255.f); t[2] = (p >> 16 & 255) * (1 / 255.f); t[3] = (p >> 24) * (1 / 255.f);
}
// The map shader's fragment stage (main.cc map_program): 0 texel x colour; 1 the terrain, texel x min(colour (the bake)
// + lights, 1); 2 a lightmapped building, texel x colour x min(lightmap + lights, 1); 3 texel x the vertex light; the
// alpha cut; then the haze by distance, mixed by t (2 - t). Point lights here are the ones that are not static, and
// only on triangles that one reaches (na == NA: eye positions interpolated). 0: discarded.
static inline int map_fragment(const RState *s, const float *a, float lambda, int na, float *c) {
  float t[4] = {1, 1, 1, 1};
  if (s->tex) unpack_rgba(sample(s->tex, a[A_U], a[A_V], lambda), t);
  if (s->mode == 1) memcpy(c, t, 4 * sizeof *c);
  else for (int k = 0; k < 4; k++) c[k] = t[k] * a[A_R + k];
  if (c[3] < s->cut) return 0;
  if (s->mode == 1 || s->mode == 2) {
    float add[3] = {0, 0, 0}, base[3];
    if (na == NA)
      for (int i = 0; i < s->nl; i++) {
        const float *l = light_sets + s->lights + i * 7;
        float d[3] = {a[A_PX] - l[0], a[A_PY] - l[1], a[A_PZ] - l[2]}, d2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
        if (d2 >= l[3] * l[3]) continue;
        float f = 1 - sqrtf(d2) / l[3];
        for (int k = 0; k < 3; k++) add[k] += l[4 + k] * f;
      }
    if (s->mode == 1) for (int k = 0; k < 3; k++) base[k] = a[A_R + k];
    else if (s->tex1) { float m[4]; unpack_rgba(sample(s->tex1, a[A_U1], a[A_V1], 0), m); memcpy(base, m, sizeof base); }
    else base[0] = base[1] = base[2] = 0;  // an unbound sampler reads black
    for (int k = 0; k < 3; k++) { float m = base[k] + add[k]; c[k] *= m < 1 ? m : 1; }
  }
  if (s->hazed) {  // mixed before the output clamp (fragment's), as the shader's is
    float h = clamp01((a[A_FOG] - s->haze[0]) / (1.02f * (s->haze[1] - s->haze[0]))), f = h * (2 - h);
    for (int k = 0; k < 3; k++) c[k] = c[k] * (1 - f) + s->hazecol[k] * f;
  }
  return 1;
}
static inline void fragment(const RState *s, size_t at, float z, const float *a, float lambda, int na) {
  if (z < 0 || z > 1) return;  // far plane (near is clipped; rounding can leave a hair outside)
  if (s->depth_test && !depth_pass(s->depth_func, z, depth_buf[at])) return;
  float c[4] = {a[A_R], a[A_G], a[A_B], a[A_A]};
  if (s->map) {
    if (!map_fragment(s, a, lambda, na, c)) return;
  } else if (s->tex) {
    uint32_t p = sample(s->tex, a[A_U], a[A_V], lambda);
    float t[4] = {(p & 255) * (1 / 255.f), (p >> 8 & 255) * (1 / 255.f), (p >> 16 & 255) * (1 / 255.f), (p >> 24) * (1 / 255.f)};
    if (s->env == 0x1E01) memcpy(c, t, sizeof c);  // REPLACE
    else if (s->env == 0x2101) { for (int k = 0; k < 3; k++) c[k] = c[k] * (1 - t[3]) + t[k] * t[3]; }  // DECAL
    else {
      for (int k = 0; k < 3; k++) c[k] = clamp01(c[k] * t[k] * s->rgb_scale);
      c[3] *= t[3];
    }
  }
  if (!s->map && s->tex1) {  // unit 1, modulate
    float t[4];
    unpack_rgba(sample(s->tex1, a[A_U1], a[A_V1], 0), t);
    for (int k = 0; k < 4; k++) c[k] *= t[k];
  }
  for (int k = 0; k < 4; k++) c[k] = clamp01(c[k]);
  if (s->fog && !s->map) {  // a shader replaces fixed-function fog
    float f = s->fog_end != s->fog_start ? clamp01((s->fog_end - a[A_FOG]) / (s->fog_end - s->fog_start)) : 1;
    for (int k = 0; k < 3; k++) c[k] = c[k] * f + s->fog_col[k] * (1 - f);
  }
  if (s->alpha_test) {
    float r = s->alpha_ref, al = c[3];
    int pass;
    switch (s->alpha_func) {
      case GL_GREATER: pass = al > r; break;
      case GL_GEQUAL: pass = al >= r; break;
      case GL_LESS: pass = al < r; break;
      case GL_LEQUAL: pass = al <= r; break;
      case 0x0202: pass = al == r; break;
      case 0x0205: pass = al != r; break;
      case 0x0200: pass = 0; break;
      default: pass = 1;
    }
    if (!pass) return;
  }
  uint32_t *px = &color_buf[at];
  if (s->blend) {
    uint32_t p = *px;
    float d[4] = {(p >> 16 & 255) / 255.f, (p >> 8 & 255) / 255.f, (p & 255) / 255.f, (p >> 24) / 255.f}, o[4];
    for (int k = 0; k < 4; k++) o[k] = clamp01(c[k] * factor(s->bsrc, k, c, d) + d[k] * factor(s->bdst, k, c, d));
    memcpy(c, o, sizeof c);
  }
  *px = (uint32_t)(c[3] * 255 + .5f) << 24 | (uint32_t)(c[0] * 255 + .5f) << 16 | (uint32_t)(c[1] * 255 + .5f) << 8 | (uint32_t)(c[2] * 255 + .5f);
  if (s->depth_test && s->depth_mask) depth_buf[at] = z;
}
static void raster_tri(const Cmd *c, int y0, int y1) {
  const RState *s = &states[c->state];
  const Tex *t = s->tex;
  float tw = t ? (float)t->w[0] : 0, th = t ? (float)t->h[0] : 0;
  int lod = t && t->min != t->mag, na = c->t.na;
  for (int y = y0; y < y1; y++) {
    float yc = y + .5f;
    int xa = s->cx0, xb = s->cx1 - 1;
    for (int i = 0; i < 3; i++) {
      float A = c->t.e[i][0], B = c->t.e[i][1], K = B * yc + c->t.e[i][2];
      int incl = A > 0 || (A == 0 && B > 0);
      if (A == 0) { if (incl ? K < 0 : K <= 0) { xa = 1; xb = 0; break; } continue; }
      float bound = fmaxf(-1e8f, fminf(1e8f, -K / A - .5f));
      if (A > 0) { int m = incl ? -ifloor(-bound) : ifloor(bound) + 1; if (m > xa) xa = m; }
      else { int m = incl ? ifloor(bound) : -ifloor(-bound) - 1; if (m < xb) xb = m; }
    }
    if (xa > xb) continue;
    // Exact (perspective-correct) attributes every SUB pixels, stepped linearly between: one divide per SUB pixels,
    // and the texture's level of detail taken at each sub-span's start.
    enum { SUB = 8 };
    float xc = xa + .5f;
    float z = c->t.z[0] + c->t.z[1] * xc + c->t.z[2] * yc, iw = c->t.iw[0] + c->t.iw[1] * xc + c->t.iw[2] * yc, at[NA], a0[NA];
    for (int k = 0; k < na; k++) at[k] = c->t.at[k][0] + c->t.at[k][1] * xc + c->t.at[k][2] * yc;
    float w0 = 1 / iw;
    for (int k = 0; k < na; k++) a0[k] = at[k] * w0;
    size_t row = (size_t)y * W;
    for (int x = xa; x <= xb;) {
      int n = xb - x + 1 < SUB ? xb - x + 1 : SUB;
      float lambda = 0, a1[NA], da[NA];
      if (lod) {
        float dudx = (c->t.at[A_U][1] - a0[A_U] * c->t.iw[1]) * w0 * tw, dvdx = (c->t.at[A_V][1] - a0[A_V] * c->t.iw[1]) * w0 * th;
        float dudy = (c->t.at[A_U][2] - a0[A_U] * c->t.iw[2]) * w0 * tw, dvdy = (c->t.at[A_V][2] - a0[A_V] * c->t.iw[2]) * w0 * th;
        float rx = dudx * dudx + dvdx * dvdx, ry = dudy * dudy + dvdy * dvdy, r2 = rx > ry ? rx : ry;
        lambda = r2 > 0 ? .5f * flog2(r2) : -100;
      }
      iw += c->t.iw[1] * n;
      for (int k = 0; k < na; k++) at[k] += c->t.at[k][1] * n;
      float w1 = 1 / iw, inv = 1.f / n;
      for (int k = 0; k < na; k++) { a1[k] = at[k] * w1; da[k] = (a1[k] - a0[k]) * inv; }
      for (int i = 0; i < n; i++, x++) {
        fragment(s, row + x, z, a0, lambda, na);
        z += c->t.z[1];
        for (int k = 0; k < na; k++) a0[k] += da[k];
      }
      memcpy(a0, a1, na * sizeof *a0);
      w0 = w1;
    }
  }
}
static void raster_line(const Cmd *c, int y0, int y1) {
  const RState *s = &states[c->state];
  const SV *p = &c->l.v[0], *q = &c->l.v[1];
  float dx = q->x - p->x, dy = q->y - p->y;
  int n = (int)ceilf(fmaxf(fabsf(dx), fabsf(dy)));
  if (n < 1) n = 1;
  for (int i = 0; i <= n; i++) {
    float f = (float)i / n;
    int x = (int)floorf(p->x + dx * f), y = (int)floorf(p->y + dy * f);
    if (y < y0 || y >= y1 || x < s->cx0 || x >= s->cx1) continue;
    float iw = p->iw + (q->iw - p->iw) * f, w = 1 / iw, a[NA];
    for (int k = 0; k < NA; k++) a[k] = (p->a[k] + (q->a[k] - p->a[k]) * f) * w;
    fragment(s, (size_t)y * W + x, p->z + (q->z - p->z) * f, a, 0, NA_UV1);
  }
}
static void raster_point(const Cmd *c, int y0, int y1) {
  const RState *s = &states[c->state];
  const SV *p = &c->l.v[0];
  float w = 1 / p->iw, a[NA], half = c->l.size * .5f;
  for (int k = 0; k < NA; k++) a[k] = p->a[k] * w;
  int xa = (int)floorf(p->x - half + .5f), ya = (int)floorf(p->y - half + .5f), n = c->l.size < 1 ? 1 : (int)(c->l.size + .5f);
  for (int y = ya; y < ya + n; y++) {
    if (y < y0 || y >= y1 || y < s->cy0 || y >= s->cy1) continue;
    for (int x = xa; x < xa + n; x++)
      if (x >= s->cx0 && x < s->cx1) fragment(s, (size_t)y * W + x, p->z, a, 0, NA_UV1);
  }
}
static void raster_clear(const Cmd *c, int y0, int y1) {
  const RState *s = &states[c->state];
  if (y0 < s->cy0) y0 = s->cy0;
  if (y1 > s->cy1) y1 = s->cy1;
  for (int y = y0; y < y1; y++) {
    size_t row = (size_t)y * W;
    for (int x = s->cx0; x < s->cx1; x++) {
      if (c->c.flags & GL_COLOR_BUFFER_BIT) color_buf[row + x] = c->c.color;
      if (c->c.flags & GL_DEPTH_BUFFER_BIT) depth_buf[row + x] = c->c.depth;
    }
  }
}
static void raster_band(int y0, int y1) {
  for (int i = 0; i < ncmds; i++) {
    const Cmd *c = &cmds[i];
    if (c->y1 <= y0 || c->y0 >= y1) continue;
    int a = c->y0 > y0 ? c->y0 : y0, b = c->y1 < y1 ? c->y1 : y1;
    switch (c->type) {
      case C_TRI: raster_tri(c, a, b); break;
      case C_LINE: raster_line(c, a, b); break;
      case C_POINT: raster_point(c, a, b); break;
      case C_CLEAR: raster_clear(c, a, b); break;
    }
  }
}

// ---- primitive assembly ----
static CV *batch;
static int nbatch, cap_batch, prim_mode = -1;
static void assemble(int mode, const CV *v, int n) {
  switch (mode) {
    case GL_TRIANGLES: for (int i = 0; i + 2 < n; i += 3) tri3(&v[i], &v[i + 1], &v[i + 2]); break;
    case GL_TRIANGLE_FAN: for (int i = 1; i + 1 < n; i++) tri3(&v[0], &v[i], &v[i + 1]); break;
    case 5: for (int i = 0; i + 2 < n; i++) i & 1 ? tri3(&v[i + 1], &v[i], &v[i + 2]) : tri3(&v[i], &v[i + 1], &v[i + 2]); break;  // STRIP
    case GL_QUADS:
      for (int i = 0; i + 3 < n; i += 4) { const CV *p[4] = {&v[i], &v[i + 1], &v[i + 2], &v[i + 3]}; polygon(p, 4); }
      break;
    case 9: { if (n < 3) break; const CV **p = malloc(n * sizeof *p); for (int i = 0; i < n; i++) p[i] = &v[i]; polygon(p, n > 12 ? 12 : n); free(p); break; }  // POLYGON
    case GL_LINES: for (int i = 0; i + 1 < n; i += 2) line_cv(&v[i], &v[i + 1]); break;
    case 3: for (int i = 0; i + 1 < n; i++) line_cv(&v[i], &v[i + 1]); break;  // LINE_STRIP
    case GL_LINE_LOOP: for (int i = 0; i < n && n > 1; i++) line_cv(&v[i], &v[(i + 1) % n]); break;
    case GL_POINTS: for (int i = 0; i < n; i++) point_cv(&v[i]); break;
  }
}
// Vertices of indexed draws, transformed once per draw (stamp says which draw last filled a slot); one cache a thread.
static _Thread_local CV *vcache;
static _Thread_local unsigned *vstamp;
static _Thread_local int cap_vcache;
static _Thread_local unsigned draw_id;
static void ensure_vcache(int n) {
  if (n <= cap_vcache) return;
  int old = cap_vcache;
  vcache = grow(vcache, &cap_vcache, n, sizeof *vcache);
  int c = old;
  vstamp = grow(vstamp, &c, cap_vcache, sizeof *vstamp);
  memset(vstamp + old, 0, (size_t)(cap_vcache - old) * sizeof *vstamp);
}
static void next_draw(void) {
  if (++draw_id == 0) { memset(vstamp, 0, (size_t)cap_vcache * sizeof *vstamp); draw_id = 1; }
}
static const CV *array_vertex(int i) {
  if (vstamp[i] == draw_id) return &vcache[i];
  float p[4], n[3], c[4], uv[2] = {cur_uv[0], cur_uv[1]}, uv1[2] = {0, 0};
  fetch(&va, i, p, 4);
  if (va.size < 4) p[3] = 1;
  if (na.on) fetch(&na, i, n, 3);
  if (ca.on) fetch(&ca, i, c, 4); else memcpy(c, cur_col, sizeof c);
  if (ta.on) fetch(&ta, i, uv, 2);
  if (ta1.on) fetch(&ta1, i, uv1, 2);
  vertex(&vcache[i], p, na.on ? n : 0, c, uv, uv1);
  vstamp[i] = draw_id;
  return &vcache[i];
}
static void draw_indexed(int mode, int count, const uint32_t *idx, const CV *(*get)(int)) {
  // triangles and lines straight from the cache; other modes gather first
  if (mode == GL_TRIANGLES) {
    for (int i = 0; i + 2 < count; i += 3) tri3(get(idx[i]), get(idx[i + 1]), get(idx[i + 2]));
    return;
  }
  batch = grow(batch, &cap_batch, count, sizeof *batch);
  for (int i = 0; i < count; i++) batch[i] = *get(idx[i]);
  assemble(mode, batch, count);
}

// ---- display list geometry ----
static Geo *cur_geo;
static const CV *geo_vertex(int i) {
  if (vstamp[i] == draw_id) return &vcache[i];
  const Geo *g = cur_geo;
  float p[4] = {g->pos[i * 3], g->pos[i * 3 + 1], g->pos[i * 3 + 2], 1}, c[4], uv[2] = {g->uv ? g->uv[i * 2] : cur_uv[0], g->uv ? g->uv[i * 2 + 1] : cur_uv[1]};
  if (g->has_col) memcpy(c, g->col + i * 4, sizeof c); else memcpy(c, cur_col, sizeof c);
  vertex(&vcache[i], p, g->has_nrm ? g->nrm + i * 3 : 0, c, uv, (const float[2]){0, 0});  // ponytail: lists keep unit 0 only
  vstamp[i] = draw_id;
  return &vcache[i];
}
static int box_visible(const float *b, const float *m) {  // m: projection x modelview; not all 8 corners outside one plane
  int all = 0x3f;
  for (int k = 0; k < 8 && all; k++) {
    float p[3] = {b[k & 1 ? 3 : 0], b[k & 2 ? 4 : 1], b[k & 4 ? 5 : 2]};
    CV v;
    for (int j = 0; j < 4; j++) v.c[j] = m[j] * p[0] + m[4 + j] * p[1] + m[8 + j] * p[2] + m[12 + j];
    all &= outcode(&v);
  }
  return !all;
}
// A display list's visible chunks, split into one contiguous run per pool slot; each slot fills its own queue and the
// queues join the main one in slot order, so primitives keep the order a single thread gives them.
static int *vis, cap_vis, nvis, next_slot;
static Queue slots[64];
static void geo_job(void) {
  for (int s; (s = __atomic_fetch_add(&next_slot, 1, __ATOMIC_RELAXED)) < pool_n;) {
    const Geo *g = cur_geo;
    ensure_vcache(g->nverts);
    next_draw();
    outq = &slots[s];
    for (int i = nvis * s / pool_n; i < nvis * (s + 1) / pool_n; i++) {
      const Chunk *k = &g->chunks[vis[i]];
      draw_indexed(GL_TRIANGLES, k->count, g->idx + k->start, geo_vertex);
    }
    outq = 0;
  }
}
static void draw_geo(Geo *g) {
  cur_geo = g;
  nvis = 0;
  float m[16];
  mat_mul(m, proj, mv);
  for (int c = 0; c < g->nchunks; c++) {
    if (!box_visible(g->chunks[c].box, m)) continue;
    vis = grow(vis, &cap_vis, nvis + 1, sizeof *vis);
    vis[nvis++] = c;
  }
  if (!nvis) return;
  cur_state();  // interned now: the pool threads only read it
  update_nmat();
  if (pool_n > 1 && nvis >= 8) {
    for (int s = 0; s < pool_n; s++) slots[s].n = 0;
    next_slot = 0;
    pool_run(geo_job);
    for (int s = 0; s < pool_n; s++) {
      cmds = grow(cmds, &cap_cmds, ncmds + slots[s].n, sizeof *cmds);
      memcpy(cmds + ncmds, slots[s].c, (size_t)slots[s].n * sizeof *cmds);
      ncmds += slots[s].n;
    }
    return;
  }
  ensure_vcache(g->nverts);
  next_draw();
  for (int i = 0; i < nvis; i++) {
    const Chunk *k = &g->chunks[vis[i]];
    draw_indexed(GL_TRIANGLES, k->count, g->idx + k->start, geo_vertex);
  }
}
static Geo *make_geo(int count, const uint32_t *idx) {  // copies what the arrays hold now (GL_COMPILE dereferences them)
  Geo *g = calloc(1, sizeof *g);
  uint32_t max = 0;
  for (int i = 0; i < count; i++) if (idx[i] > max) max = idx[i];
  int *remap = malloc((size_t)(max + 1) * sizeof *remap);
  memset(remap, 0xff, (size_t)(max + 1) * sizeof *remap);
  g->idx = malloc((size_t)count * sizeof *g->idx);
  g->nidx = count;
  g->has_col = ca.on; g->has_nrm = na.on;
  int n = 0, cap = 0;
  for (int i = 0; i < count; i++) {
    uint32_t s = idx[i];
    if (remap[s] < 0) {
      remap[s] = n;
      if (n + 1 > cap) {
        cap = cap ? cap * 2 : 1024;
        g->pos = realloc(g->pos, cap * 3 * sizeof(float));
        if (ta.on) g->uv = realloc(g->uv, cap * 2 * sizeof(float));
        if (g->has_nrm) g->nrm = realloc(g->nrm, cap * 3 * sizeof(float));
        if (g->has_col) g->col = realloc(g->col, cap * 4 * sizeof(float));
      }
      fetch(&va, s, g->pos + n * 3, 3);
      if (ta.on) fetch(&ta, s, g->uv + n * 2, 2);
      if (g->has_nrm) fetch(&na, s, g->nrm + n * 3, 3);
      if (g->has_col) fetch(&ca, s, g->col + n * 4, 4);
      n++;
    }
    g->idx[i] = remap[s];
  }
  free(remap);
  g->nverts = n;
  enum { PER = 3 * 256 };  // indices per chunk: 256 triangles
  g->nchunks = (count + PER - 1) / PER;
  g->chunks = calloc(g->nchunks ? g->nchunks : 1, sizeof *g->chunks);
  for (int c = 0; c < g->nchunks; c++) {
    Chunk *k = &g->chunks[c];
    k->start = c * PER;
    k->count = count - k->start < PER ? count - k->start : PER;
    for (int j = 0; j < 3; j++) { k->box[j] = INFINITY; k->box[3 + j] = -INFINITY; }
    for (int i = 0; i < k->count; i++) {
      const float *p = g->pos + g->idx[k->start + i] * 3;
      for (int j = 0; j < 3; j++) { if (p[j] < k->box[j]) k->box[j] = p[j]; if (p[j] > k->box[3 + j]) k->box[3 + j] = p[j]; }
    }
  }
  return g;
}
static void free_geo(Geo *g) {
  if (!g) return;
  free(g->pos); free(g->uv); free(g->nrm); free(g->col); free(g->idx); free(g->chunks); free(g);
}
static void list_op(int op, unsigned arg, const float *f, Geo *geo) {
  List *l = &lists[compiling];
  l->ops = grow(l->ops, &l->cap, l->n + 1, sizeof *l->ops);
  LOp *o = &l->ops[l->n++];
  o->op = op; o->arg = arg; o->geo = geo;
  if (f) memcpy(o->f, f, sizeof o->f);
}

// ---- the API ----
static void set_cap(GLenum cap, int on) {
  switch (cap) {
    case GL_DEPTH_TEST: depth_test = on; break;
    case GL_BLEND: blend = on; break;
    case GL_ALPHA_TEST: alpha_test = on; break;
    case GL_TEXTURE_2D: if (active_unit) tex1_on = on; else tex_on = on; break;
    case GL_CULL_FACE: cull_on = on; return;
    case GL_SCISSOR_TEST: scissor_on = on; break;
    case GL_LIGHTING: lighting = on; return;
    case GL_LIGHT0: light0 = on; return;
    case GL_COLOR_MATERIAL: color_material = on; return;
    case GL_NORMALIZE: normalize_on = on; return;
    case GL_FOG: fog_on = on; break;
    default: return;
  }
  dirty();
}
API void sgl_Enable(GLenum cap) { if (compiling) { list_op(L_ENABLE, cap, 0, 0); return; } set_cap(cap, 1); }
API void sgl_Disable(GLenum cap) { if (compiling) { list_op(L_DISABLE, cap, 0, 0); return; } set_cap(cap, 0); }
API void sgl_Clear(GLbitfield mask) {
  int st = cur_state();
  Cmd *c = new_cmd();
  c->type = C_CLEAR; c->state = st; c->y0 = states[st].cy0; c->y1 = states[st].cy1;
  c->c.flags = mask;
  c->c.color = (uint32_t)(clamp01(clear_col[3]) * 255 + .5f) << 24 | (uint32_t)(clamp01(clear_col[0]) * 255 + .5f) << 16 |
               (uint32_t)(clamp01(clear_col[1]) * 255 + .5f) << 8 | (uint32_t)(clamp01(clear_col[2]) * 255 + .5f);
  c->c.depth = 1;
}
API void sgl_ClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { clear_col[0] = r; clear_col[1] = g; clear_col[2] = b; clear_col[3] = a; }
API void sgl_Viewport(GLint x, GLint y, GLsizei w, GLsizei h) { vp[0] = x; vp[1] = y; vp[2] = w; vp[3] = h; }
API void sgl_Scissor(GLint x, GLint y, GLsizei w, GLsizei h) { sc[0] = x; sc[1] = y; sc[2] = w; sc[3] = h; dirty(); }
API void sgl_MatrixMode(GLenum m) { matrix_mode = m; }
API void sgl_LoadIdentity(void) {
  float *m = cur_mat();
  memset(m, 0, 16 * sizeof *m);
  m[0] = m[5] = m[10] = m[15] = 1;
  if (m == mv) nmat_dirty = 1;
}
API void sgl_LoadMatrixf(const GLfloat *f) { float *m = cur_mat(); memcpy(m, f, 16 * sizeof *m); if (m == mv) nmat_dirty = 1; }
API void sgl_Ortho(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f) {
  float o[16] = {(float)(2 / (r - l)), 0, 0, 0, 0, (float)(2 / (t - b)), 0, 0, 0, 0, (float)(-2 / (f - n)), 0,
                 (float)(-(r + l) / (r - l)), (float)(-(t + b) / (t - b)), (float)(-(f + n) / (f - n)), 1};
  float *m = cur_mat();
  mat_mul(m, m, o);
  if (m == mv) nmat_dirty = 1;
}
API void sgl_BlendFunc(GLenum s, GLenum d) { bsrc = s; bdst = d; dirty(); }
API void sgl_AlphaFunc(GLenum f, GLfloat r) { alpha_func = f; alpha_ref = clamp01(r); dirty(); }
API void sgl_DepthMask(GLboolean m) { depth_mask = m; dirty(); }
API void sgl_DepthFunc(GLenum f) { depth_func = f; dirty(); }
API void sgl_PolygonMode(GLenum face, GLenum mode) { (void)face; poly_line = mode == GL_LINE; }
API void sgl_CullFace(GLenum f) { cull_face = f; }
API void sgl_GenTextures(GLsizei n, GLuint *out) {
  for (int i = 0; i < n; i++) {
    int id = 0;
    for (int k = 1; k < ntex; k++) if (!texs[k]) { id = k; break; }
    if (!id) {
      static int cap;
      id = ntex ? ntex : 1;
      texs = grow(texs, &cap, id + 1, sizeof *texs);
      if (!ntex) texs[0] = 0;
      ntex = id + 1;
    }
    texs[id] = calloc(1, sizeof(Tex));
    texs[id]->min = 0x2702; texs[id]->mag = GL_LINEAR; texs[id]->wrap_s = texs[id]->wrap_t = GL_REPEAT;
    out[i] = id;
  }
}
static void free_tex(Tex *t) { for (int l = 0; l < 16; l++) free(t->px[l]); free(t); }
API void sgl_DeleteTextures(GLsizei n, const GLuint *ids) {
  flush();
  for (int i = 0; i < n; i++)
    if (ids[i] > 0 && (int)ids[i] < ntex && texs[ids[i]]) {
      free_tex(texs[ids[i]]);
      texs[ids[i]] = 0;
      if ((int)ids[i] == bound) bound = 0;
      if ((int)ids[i] == bound1) bound1 = 0;
    }
  dirty();
}
static void bind(GLuint id) { if (active_unit) bound1 = id; else bound = id; dirty(); }
API void sgl_BindTexture(GLenum target, GLuint id) {
  (void)target;
  if (compiling) { list_op(L_BIND, id, 0, 0); return; }
  bind(id);
}
static Tex *bound_tex(void) {
  int id = active_unit ? bound1 : bound;
  return id > 0 && id < ntex && texs[id] ? texs[id] : &default_tex;
}
API void sgl_ActiveTexture(GLenum unit) { active_unit = unit == GL_TEXTURE1; }
API void sgl_ClientActiveTexture(GLenum unit) { client_unit = unit == GL_TEXTURE1; }
static void unpack(uint32_t *dst, int dst_w, int x, int y, int w, int h, GLenum format, const void *src) {
  int comps = format == GL_RGB ? 3 : 4, row_px = unpack_row ? unpack_row : w;
  size_t pitch = (size_t)row_px * comps;
  pitch = (pitch + unpack_align - 1) / unpack_align * unpack_align;
  for (int j = 0; j < h; j++) {
    const uint8_t *s = (const uint8_t *)src + pitch * j;
    uint32_t *d = dst + (size_t)(y + j) * dst_w + x;
    for (int i = 0; i < w; i++, s += comps)
      d[i] = s[0] | s[1] << 8 | s[2] << 16 | (uint32_t)(comps == 4 ? s[3] : 255) << 24;
  }
}
API void sgl_TexImage2D(GLenum target, GLint level, GLint internal, GLsizei w, GLsizei h, GLint border, GLenum format, GLenum type, const void *px) {
  (void)target; (void)internal; (void)border; (void)type;
  if (level < 0 || level >= 16 || w <= 0 || h <= 0) return;
  flush();
  Tex *t = bound_tex();
  free(t->px[level]);
  t->px[level] = calloc((size_t)w * h, 4);
  t->w[level] = w; t->h[level] = h;
  if (px) unpack(t->px[level], w, 0, 0, w, h, format, px);
  if (level == 0) {  // a new base drops levels that no longer follow from it
    for (int l = 1; l < 16; l++) { free(t->px[l]); t->px[l] = 0; t->w[l] = t->h[l] = 0; }
    t->levels = 1;
  } else if (level == t->levels && t->levels) t->levels = level + 1;
  dirty();
}
API void sgl_TexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, const void *px) {
  (void)target; (void)type;
  Tex *t = bound_tex();
  if (level < 0 || level >= t->levels || x < 0 || y < 0 || x + w > t->w[level] || y + h > t->h[level]) return;
  flush();
  unpack(t->px[level], t->w[level], x, y, w, h, format, px);
}
API void sgl_GetTexImage(GLenum target, GLint level, GLenum format, GLenum type, void *out) {
  (void)target; (void)type;
  flush();
  Tex *t = bound_tex();
  if (level < 0 || level >= t->levels) return;
  uint8_t *o = out;
  size_t n = (size_t)t->w[level] * t->h[level];
  for (size_t i = 0; i < n; i++) {
    uint32_t p = t->px[level][i];
    *o++ = p & 255; *o++ = p >> 8 & 255; *o++ = p >> 16 & 255;
    if (format != GL_RGB) *o++ = p >> 24;
  }
}
API void sgl_Fogi(GLenum p, GLint v) { (void)p; (void)v; }  // GL_FOG_MODE: linear is the only mode the app sets
API void sgl_Fogf(GLenum p, GLfloat v) {
  if (p == GL_FOG_START) fog_start = v;
  else if (p == GL_FOG_END) fog_end = v;
  dirty();
}
API void sgl_Fogfv(GLenum p, const GLfloat *v) { if (p == GL_FOG_COLOR) memcpy(fog_col, v, sizeof fog_col); else sgl_Fogf(p, v[0]); dirty(); }
API void sgl_PointSize(GLfloat s) { point_size = s; }
API void sgl_TexParameteri(GLenum target, GLenum p, GLint v) {
  (void)target;
  Tex *t = bound_tex();
  flush();
  if (p == GL_TEXTURE_MIN_FILTER) t->min = v;
  else if (p == GL_TEXTURE_MAG_FILTER) t->mag = v;
  else if (p == GL_TEXTURE_WRAP_S) t->wrap_s = v == GL_REPEAT ? GL_REPEAT : GL_CLAMP_TO_EDGE;
  else if (p == GL_TEXTURE_WRAP_T) t->wrap_t = v == GL_REPEAT ? GL_REPEAT : GL_CLAMP_TO_EDGE;
}
API void sgl_TexEnvi(GLenum target, GLenum p, GLint v) {
  (void)target;
  if (active_unit) return;  // unit 1 modulates, the only mode the app gives it
  if (p == GL_TEXTURE_ENV_MODE) env_mode = v;
  else if (p == GL_RGB_SCALE) rgb_scale = (float)v;
  dirty();  // COMBINE_RGB / COMBINE_ALPHA: modulate, the only combine the app asks for
}
API void sgl_PixelStorei(GLenum p, GLint v) {
  if (p == GL_UNPACK_ALIGNMENT) unpack_align = v;
  else if (p == GL_PACK_ALIGNMENT) pack_align = v;
  else if (p == GL_UNPACK_ROW_LENGTH) unpack_row = v;
}
API void sgl_Begin(GLenum mode) { prim_mode = mode; nbatch = 0; }
API void sgl_End(void) { double t0 = now_ms(); assemble(prim_mode, batch, nbatch); st_imm += now_ms() - t0; nbatch = 0; prim_mode = -1; }
static void imm_vertex(float x, float y, float z) {
  batch = grow(batch, &cap_batch, nbatch + 1, sizeof *batch);
  float p[4] = {x, y, z, 1};
  vertex(&batch[nbatch++], p, 0, cur_col, cur_uv, (const float[2]){0, 0});
}
API void sgl_Vertex2f(GLfloat x, GLfloat y) { imm_vertex(x, y, 0); }
API void sgl_Vertex3f(GLfloat x, GLfloat y, GLfloat z) { imm_vertex(x, y, z); }
API void sgl_TexCoord2f(GLfloat u, GLfloat v) { cur_uv[0] = u; cur_uv[1] = v; }
API void sgl_Color4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
  float c[4] = {r, g, b, a};
  if (compiling) { list_op(L_COLOR, 0, c, 0); return; }
  memcpy(cur_col, c, sizeof c);
}
API void sgl_Color4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a) { sgl_Color4f(r / 255.f, g / 255.f, b / 255.f, a / 255.f); }
static Array *array_of(GLenum a) {
  switch (a) {
    case GL_VERTEX_ARRAY: return &va;
    case GL_NORMAL_ARRAY: return &na;
    case GL_TEXTURE_COORD_ARRAY: return client_unit ? &ta1 : &ta;
    case GL_COLOR_ARRAY: return &ca;
  }
  return 0;
}
API void sgl_EnableClientState(GLenum a) { Array *p = array_of(a); if (p) p->on = 1; }
API void sgl_DisableClientState(GLenum a) { Array *p = array_of(a); if (p) p->on = 0; }
API void sgl_VertexPointer(GLint size, GLenum type, GLsizei stride, const void *p) { va.size = size; va.type = type; va.stride = stride; va.p = p; }
API void sgl_NormalPointer(GLenum type, GLsizei stride, const void *p) { na.size = 3; na.type = type; na.stride = stride; na.p = p; }
API void sgl_TexCoordPointer(GLint size, GLenum type, GLsizei stride, const void *p) {
  Array *a = client_unit ? &ta1 : &ta;
  a->size = size; a->type = type; a->stride = stride; a->p = p;
}
API void sgl_ColorPointer(GLint size, GLenum type, GLsizei stride, const void *p) { ca.size = size; ca.type = type; ca.stride = stride; ca.p = p; }
API GLuint sgl_GenLists(GLsizei n) {
  static int cap;
  int first = nlists ? nlists : 1;
  lists = grow(lists, &cap, first + n, sizeof *lists);
  if (!nlists) memset(&lists[0], 0, sizeof *lists);
  for (int i = 0; i < n; i++) { memset(&lists[first + i], 0, sizeof *lists); lists[first + i].used = 1; }
  nlists = first + n;
  return first;
}
static void clear_list(List *l) {
  for (int i = 0; i < l->n; i++) free_geo(l->ops[i].geo);
  free(l->ops);
  l->ops = 0; l->n = l->cap = 0;
}
API void sgl_NewList(GLuint id, GLenum mode) {
  (void)mode;
  if (id == 0 || (int)id >= nlists) return;
  clear_list(&lists[id]);
  compiling = id;
}
API void sgl_EndList(void) { compiling = 0; }
API void sgl_CallList(GLuint id) {
  if (id == 0 || (int)id >= nlists) return;
  const List *l = &lists[id];
  for (int i = 0; i < l->n; i++) {
    const LOp *o = &l->ops[i];
    switch (o->op) {
      case L_ENABLE: set_cap(o->arg, 1); break;
      case L_DISABLE: set_cap(o->arg, 0); break;
      case L_BIND: bind(o->arg); break;
      case L_COLOR: memcpy(cur_col, o->f, sizeof cur_col); break;
      case L_DRAW: { double t0 = now_ms(); draw_geo(o->geo); st_list += now_ms() - t0; break; }
    }
  }
}
API void sgl_DeleteLists(GLuint id, GLsizei n) {
  for (int i = 0; i < n; i++) if ((int)(id + i) < nlists && id + i) { clear_list(&lists[id + i]); lists[id + i].used = 0; }
}
API void sgl_DrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices) {
  uint32_t *tmp = 0;
  const uint32_t *idx = indices;
  if (type != GL_UNSIGNED_INT) {  // UNSIGNED_SHORT (0x1403) / UNSIGNED_BYTE
    tmp = malloc((size_t)count * sizeof *tmp);
    for (int i = 0; i < count; i++) tmp[i] = type == 0x1403 ? ((const uint16_t *)indices)[i] : ((const uint8_t *)indices)[i];
    idx = tmp;
  }
  if (compiling) {
    if (mode == GL_TRIANGLES && va.on) list_op(L_DRAW, 0, 0, make_geo(count, idx));
    free(tmp);
    return;
  }
  if (!va.on) { free(tmp); return; }
  uint32_t max = 0;
  for (int i = 0; i < count; i++) if (idx[i] > max) max = idx[i];
  ensure_vcache((int)max + 1);
  next_draw();
  double t0 = now_ms();
  draw_indexed(mode, count, idx, array_vertex);
  st_elems += now_ms() - t0;
  free(tmp);
}
API void sgl_Lightfv(GLenum light, GLenum p, const GLfloat *v) {
  if (light != GL_LIGHT0) return;
  if (p == GL_POSITION) {  // eye space, through the modelview current now
    for (int k = 0; k < 4; k++) light_pos[k] = mv[k] * v[0] + mv[4 + k] * v[1] + mv[8 + k] * v[2] + mv[12 + k] * v[3];
    float l = sqrtf(light_pos[0] * light_pos[0] + light_pos[1] * light_pos[1] + light_pos[2] * light_pos[2]);
    for (int k = 0; k < 3; k++) light_dir[k] = l > 0 ? light_pos[k] / l : 0;  // ponytail: positional lights act as directional
  } else if (p == GL_DIFFUSE) memcpy(light_dif, v, sizeof light_dif);
  else if (p == GL_AMBIENT) memcpy(light_amb, v, sizeof light_amb);
}
API void sgl_LightModelfv(GLenum p, const GLfloat *v) {
  if (p == GL_LIGHT_MODEL_AMBIENT) memcpy(model_amb, v, sizeof model_amb);
  else if (p == GL_LIGHT_MODEL_TWO_SIDE) two_side = v[0] != 0;
}
API void sgl_ColorMaterial(GLenum face, GLenum mode) { (void)face; (void)mode; }  // AMBIENT_AND_DIFFUSE, the app's only mode
API void sgl_ShadeModel(GLenum m) { (void)m; }
API void sgl_ReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, void *out) {
  (void)type;
  flush();
  int comps = format == GL_RGB ? 3 : 4;
  size_t pitch = ((size_t)w * comps + pack_align - 1) / pack_align * pack_align;
  for (int j = 0; j < h; j++) {
    uint8_t *o = (uint8_t *)out + pitch * j;
    int row = H - 1 - (y + j);
    for (int i = 0; i < w; i++) {
      int col = x + i;
      uint32_t p = row >= 0 && row < H && col >= 0 && col < W ? color_buf[(size_t)row * W + col] : 0;
      *o++ = p >> 16 & 255; *o++ = p >> 8 & 255; *o++ = p & 255;
      if (comps == 4) *o++ = p >> 24;
    }
  }
}
API void sgl_Finish(void) { flush(); stat_tick(); }
API GLenum sgl_GetError(void) { return 0; }
API const GLubyte *sgl_GetString(GLenum name) {
  switch (name) {
    case GL_VENDOR: return (const GLubyte *)"DTS Skinner";
    case GL_RENDERER: return (const GLubyte *)"software";
    case GL_VERSION: return (const GLubyte *)"1.1 software";
  }
  return (const GLubyte *)"";  // GL_EXTENSIONS
}

// GL 2.0: no GLSL compiler. A shader compiles when its source carries the map shader's tag (its LIGHTS read from the
// source); a program links when both of its shaders do, and then draws as map_vertex_light and map_fragment.
enum { MAX_SHADERS = 64 };
static struct { int used, map, lights; } shaders[MAX_SHADERS], programs[MAX_SHADERS];  // index = id
static int new_id(void *table, size_t size) {
  for (int i = 1; i < MAX_SHADERS; i++) {
    int *used = (int *)((char *)table + i * size);
    if (!*used) { memset(used, 0, size); *used = 1; return i; }
  }
  return 0;
}
API GLuint sgl_CreateShader(GLenum type) { (void)type; return new_id(shaders, sizeof *shaders); }
API void sgl_ShaderSource(GLuint id, GLsizei n, const GLchar *const *src, const GLint *len) {
  if (id >= MAX_SHADERS || !shaders[id].used) return;
  shaders[id].map = 0;
  for (int i = 0; i < n; i++) {
    if (len && len[i] >= 0) continue;  // ponytail: the app passes NUL-terminated sources
    if (strstr(src[i], "// softgl: map shader")) shaders[id].map = 1;
    const char *d = strstr(src[i], "#define LIGHTS ");
    if (d) shaders[id].lights = atoi(d + 15);
  }
}
API void sgl_CompileShader(GLuint id) { (void)id; }
API void sgl_GetShaderiv(GLuint id, GLenum p, GLint *out) { *out = p == GL_COMPILE_STATUS && id < MAX_SHADERS && shaders[id].map; }
API void sgl_GetShaderInfoLog(GLuint id, GLsizei len, GLsizei *n, GLchar *out) {
  (void)id;
  int k = snprintf(out, len, "softgl draws only the map shader; per-vertex light instead");
  if (n) *n = k < len ? k : len - 1;
}
API GLuint sgl_CreateProgram(void) { int id = new_id(programs, sizeof *programs); if (id) programs[id].map = 1; return id; }
API void sgl_AttachShader(GLuint p, GLuint s) {
  if (p >= MAX_SHADERS || s >= MAX_SHADERS) return;
  programs[p].map = programs[p].map && shaders[s].map;
  if (shaders[s].lights > programs[p].lights) programs[p].lights = shaders[s].lights;
}
API void sgl_LinkProgram(GLuint p) { (void)p; }
API void sgl_GetProgramiv(GLuint p, GLenum what, GLint *out) { *out = what == GL_LINK_STATUS && p < MAX_SHADERS && programs[p].map; }
API void sgl_UseProgram(GLuint p) {
  map_on = p && p < MAX_SHADERS && programs[p].used && programs[p].map;
  map_lights = map_on ? (programs[p].lights < MAX_LIGHTS ? programs[p].lights : MAX_LIGHTS) : 0;
  light_set = -1;
  dirty();
}
API GLint sgl_GetUniformLocation(GLuint p, const GLchar *name) {
  (void)p;
  for (int i = 0; i < U_COUNT; i++) if (!strcmp(name, uniform_names[i])) return i;
  return -1;
}
API void sgl_Uniform1i(GLint at, GLint v) {
  if (at == U_MODE) u_mode = v;
  else if (at == U_FOG) u_fog = v;  // U_TEX, U_LMAP: units 0 and 1, as the app sets them
  dirty();
}
API void sgl_Uniform1f(GLint at, GLfloat v) { if (at == U_CUT) u_cut = v; dirty(); }
API void sgl_Uniform2f(GLint at, GLfloat x, GLfloat y) { if (at == U_HAZE) { u_haze[0] = x; u_haze[1] = y; } dirty(); }
API void sgl_Uniform3f(GLint at, GLfloat x, GLfloat y, GLfloat z) {
  float *u = at == U_HAZECOL ? u_hazecol : at == U_SUN ? u_sun : at == U_SUNCOL ? u_suncol : at == U_AMB ? u_amb : 0;
  if (u) { u[0] = x; u[1] = y; u[2] = z; }
  dirty();
}
API void sgl_Uniform4fv(GLint at, GLsizei n, const GLfloat *v) {
  float *u = at == U_LP ? u_lp : at == U_LC ? u_lc : 0;
  if (!u) return;
  memcpy(u, v, (size_t)(n < MAX_LIGHTS ? n : MAX_LIGHTS) * 4 * sizeof *v);
  light_set = -1;
  dirty();
}
API void sgl_DeleteShader(GLuint id) { if (id < MAX_SHADERS) shaders[id].used = 0; }
API void sgl_DeleteProgram(GLuint id) { if (id < MAX_SHADERS) programs[id].used = 0; }

void *softgl_proc(const char *name) {
  static const struct { const char *name; void *fn; } table[] = {
#define X(ret, name, args) {"gl" #name, (void *)sgl_##name},
      GL_FUNCS(X) GL13_FUNCS(X) GL2_FUNCS(X)
#undef X
  };
  for (size_t i = 0; i < sizeof table / sizeof *table; i++)
    if (!strcmp(table[i].name, name)) return table[i].fn;
  return 0;
}
void softgl_resize(int w, int h) {
  if (w < 1) w = 1;
  if (h < 1) h = 1;
  if (w == W && h == H) return;
  flush();
  free(color_buf); free(depth_buf);
  color_buf = calloc((size_t)w * h, 4);
  depth_buf = malloc((size_t)w * h * sizeof *depth_buf);
  for (size_t i = 0; i < (size_t)w * h; i++) depth_buf[i] = 1;
  W = w; H = h;
  dirty();
}
static void stat_tick(void) {  // SKINNER_SOFTGL_STATS: where the time goes, every 20 frames, on stderr
  static int on = -1;
  if (on < 0) on = getenv("SKINNER_SOFTGL_STATS") != 0;
  if (!on) return;
  double t = now_ms();
  if (st_frame0 && ++st_frames == 20) {
    fprintf(stderr, "softgl: frame %.2f ms, raster %.2f ms, flushes %.1f, cmds %ld, tris %ld a frame (%dx%d); vertex work: lists %.2f, DrawElements %.2f, Begin/End %.2f ms\n",
            (t - st_frame0) / 20, st_raster / 20, st_flushes / 20.0, st_cmds / 20, st_tris / 20, W, H, st_list / 20, st_elems / 20, st_imm / 20);
    st_list = st_elems = st_imm = 0;
    st_frames = 0; st_raster = 0; st_flushes = st_cmds = st_tris = 0; st_frame0 = t;
  }
  if (!st_frame0) st_frame0 = t;
}
const uint32_t *softgl_frame(void) { flush(); stat_tick(); return color_buf; }
