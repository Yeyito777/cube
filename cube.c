/* cube — a Minecraft block/item model viewer and editor driven over a Unix socket.
 *
 * Everything on disk is in Minecraft's own formats: block/item model JSON,
 * PNG textures with .png.mcmeta animation, blockstates, items definitions,
 * laid out as a resource pack (ROOT/assets/<ns>/...). Reads resolve the
 * project first, then the vanilla assets; writes always go to the project.
 *
 * Software rasterizer; SDL2 only presents the framebuffer and feeds input.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "util.h"
#include "brief.h"
#include "font.h"

#ifndef CUBE_NO_SDL
#include <SDL.h>
#endif

#ifdef __APPLE__
#define MTIME_NS(st) ((long long)(st).st_mtimespec.tv_sec * 1000000000LL + (st).st_mtimespec.tv_nsec)
#else
#define MTIME_NS(st) ((long long)(st).st_mtim.tv_sec * 1000000000LL + (st).st_mtim.tv_nsec)
#endif

#define MAXCLI 32

/* ------------------------------------------------------------------ math */

typedef struct { float x, y, z; } V3;
static V3 v3(float x, float y, float z) { V3 r = {x, y, z}; return r; }
static V3 vsub(V3 a, V3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static V3 vadd(V3 a, V3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static V3 vscale(V3 a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
static V3 vcross(V3 a, V3 b) { return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
static float vlen(V3 a) { return sqrtf(a.x * a.x + a.y * a.y + a.z * a.z); }
static float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static float rad(float d) { return d * (float)M_PI / 180.0f; }
static float deg(float r) { return r * 180.0f / (float)M_PI; }
static V3 rotx(V3 v, float a) { float c = cosf(a), s = sinf(a); return v3(v.x, v.y * c - v.z * s, v.y * s + v.z * c); }
static V3 roty(V3 v, float a) { float c = cosf(a), s = sinf(a); return v3(v.x * c + v.z * s, v.y, -v.x * s + v.z * c); }
static V3 rotz(V3 v, float a) { float c = cosf(a), s = sinf(a); return v3(v.x * c - v.y * s, v.x * s + v.y * c, v.z); }

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* ---------------------------------------------------------------- camera */

typedef struct { V3 pos; float yaw, pitch, roll, fov; } Camera;

static void cam_basis(const Camera *c, V3 *right, V3 *up, V3 *back) {
    /* R = Ry(yaw) * Rx(pitch) * Rz(roll); the camera looks along -back */
    float cy = cosf(rad(c->yaw)), sy = sinf(rad(c->yaw));
    float cp = cosf(rad(c->pitch)), sp = sinf(rad(c->pitch));
    float cr = cosf(rad(c->roll)), sr = sinf(rad(c->roll));
    V3 xr = v3(cy, 0, -sy), yr = v3(sy * sp, cp, cy * sp);
    *right = vadd(vscale(xr, cr), vscale(yr, sr));
    *up = vadd(vscale(xr, -sr), vscale(yr, cr));
    *back = v3(sy * cp, -sp, cy * cp);
}

static void cam_lookat(Camera *c, V3 t) {
    V3 d = vsub(t, c->pos);
    if (vlen(d) < 1e-6f) return;
    c->yaw = deg(atan2f(-d.x, -d.z));
    c->pitch = deg(atan2f(d.y, sqrtf(d.x * d.x + d.z * d.z)));
    c->roll = 0;
}

static float wrap180(float a) {
    a = fmodf(a + 180.0f, 360.0f);
    if (a < 0) a += 360.0f;
    return a - 180.0f;
}

static Camera default_camera(void) {
    Camera c = {v3(1.55f, 1.2f, 1.85f), 0, 0, 0, 60.0f};
    cam_lookat(&c, v3(0, 0, 0));
    return c;
}

/* ----------------------------------------------------------------- state */

static struct {
    Camera cam;
    char project[PATH_MAX];  /* resource-pack root we write to */
    char vanilla[PATH_MAX];  /* root containing assets/minecraft */
    int grid, shading;
    uint32_t bg, tint;
    int w, h;
    int dirty, quit;
    int playing;
    double tick_base, tick_t0, speed;
    V3 target;      /* orbit centre */
    float floor_y;  /* grid plane */
    float extent;   /* scene size in blocks (for framing / grid) */
} S;

/* light simulation (off: flat, like the default single-block view) */
static struct { int on, sky, ao; float gamma; } L = {0, 15, 1, 0.5f};

static void cam_orbit(float yaw_deg, float elev_deg, float dist) {
    /* ELEV > 0 puts the camera above the target, looking down */
    float y = rad(yaw_deg), p = rad(elev_deg);
    S.cam.pos = vadd(S.target, v3(sinf(y) * cosf(p) * dist, sinf(p) * dist, cosf(y) * cosf(p) * dist));
    cam_lookat(&S.cam, S.target);
}

/* whole scene in view: bounding-sphere fit for the current fov */
static void cam_frame(float yaw_deg, float elev_deg) {
    float rad_ = S.extent * 0.87f;
    float d = rad_ / sinf(rad(S.cam.fov) * 0.5f) * 1.05f;
    if (S.extent <= 1.01f) d = 2.7f;
    cam_orbit(yaw_deg, elev_deg, d);
}


static double cur_tick(void) {
    return S.playing ? S.tick_base + (now_s() - S.tick_t0) * 20.0 * S.speed : S.tick_base;
}

/* ------------------------------------------------------- resource lookup */

typedef struct { char **v; int n, cap; } List;
static void list_add(List *l, const char *s) {
    if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 256; l->v = realloc(l->v, sizeof(char *) * l->cap); }
    l->v[l->n++] = strdup(s);
}
static void list_free(List *l) { for (int i = 0; i < l->n; i++) free(l->v[i]); free(l->v); memset(l, 0, sizeof *l); }
typedef struct { char ns[128]; char path[480]; } RId;

/* "stone" -> minecraft:block/stone; "foo:item/x" stays; strips a .png/.json suffix */
static int rid_parse(const char *s, RId *r, const char *defdir) {
    const char *colon = strchr(s, ':');
    if (colon) {
        size_t n = (size_t)(colon - s);
        if (!n || n >= sizeof r->ns) return -1;
        memcpy(r->ns, s, n); r->ns[n] = 0;
        s = colon + 1;
    } else strcpy(r->ns, "minecraft");
    if (!*s || strlen(s) + 8 >= sizeof r->path || strstr(s, "..") || s[0] == '/') return -1;
    if (!strchr(s, '/') && defdir) snprintf(r->path, sizeof r->path, "%s/%s", defdir, s);
    else snprintf(r->path, sizeof r->path, "%s", s);
    size_t l = strlen(r->path);
    if (l > 4 && (!strcmp(r->path + l - 4, ".png") || !strcmp(r->path + l - 5, ".json")))
        r->path[l - (r->path[l - 4] == '.' ? 4 : 5)] = 0;
    for (const char *p = r->ns; *p; p++) if (!strchr("abcdefghijklmnopqrstuvwxyz0123456789_-.", *p)) return -1;
    return 0;
}

static void rid_str(const RId *r, char *out, size_t n) { snprintf(out, n, "%s:%s", r->ns, r->path); }

static void res_path(char *out, size_t n, const char *root, const char *kind, const RId *r, const char *ext) {
    snprintf(out, n, "%s/assets/%s/%s/%s%s", root, r->ns, kind, r->path, ext);
}

static long long file_mtime(const char *p) {
    struct stat st;
    if (stat(p, &st)) return -1;
    return MTIME_NS(st) ^ ((long long)st.st_size << 40);
}

/* Watched files: any change (incl. creation of a project override) triggers a rebuild. */
typedef struct { char path[PATH_MAX]; long long mt; } Stamp;
typedef struct { Stamp *v; int n, cap; } Stamps;

static void stamp_add(Stamps *s, const char *path) {
    for (int i = 0; i < s->n; i++) if (!strcmp(s->v[i].path, path)) return;
    if (s->n == s->cap) { s->cap = s->cap ? s->cap * 2 : 16; s->v = realloc(s->v, sizeof(Stamp) * s->cap); }
    snprintf(s->v[s->n].path, PATH_MAX, "%s", path);
    s->v[s->n++].mt = file_mtime(path);
}
static int stamps_changed(const Stamps *s) {
    for (int i = 0; i < s->n; i++) if (file_mtime(s->v[i].path) != s->v[i].mt) return 1;
    return 0;
}

/* Resolve a resource: project first, then vanilla. Returns 1 project, 2 vanilla, 0 none. */
static int res_find(const char *kind, const RId *r, const char *ext, char *out, size_t n, Stamps *watch) {
    char p[PATH_MAX];
    res_path(p, sizeof p, S.project, kind, r, ext);
    if (watch) stamp_add(watch, p);
    if (access(p, R_OK) == 0) { snprintf(out, n, "%s", p); return 1; }
    res_path(p, sizeof p, S.vanilla, kind, r, ext);
    if (watch) stamp_add(watch, p);
    if (access(p, R_OK) == 0) { snprintf(out, n, "%s", p); return 2; }
    return 0;
}

/* --------------------------------------------------------------- textures */

typedef struct Tex {
    char id[600];
    Stamps watch;
    int src;          /* 0 missing, 1 project, 2 vanilla */
    char png[PATH_MAX], meta[PATH_MAX];
    int w, h, fw, fh, nfr;
    uint32_t *px;     /* full sheet, 0xAARRGGBB */
    int nseq, *sidx, *stime, total, interp;
    int opaque;       /* every pixel alpha 255 */
    char err[300];
} Tex;

static Tex **texs;
static int ntex;
static Tex missing_tex;

static void tex_make_missing(Tex *t) {
    static uint32_t px[256];
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++) px[y * 16 + x] = ((x < 8) ^ (y < 8)) ? 0xfff800f8u : 0xff000000u;
    t->px = px; t->w = t->h = t->fw = t->fh = 16; t->nfr = 1;
}

static void tex_clear(Tex *t) {
    if (t->px && t->px != missing_tex.px) free(t->px);
    free(t->sidx); free(t->stime);
    t->px = NULL; t->sidx = t->stime = NULL; t->nseq = 0;
    t->watch.n = 0;
}

static void tex_load(Tex *t) {
    tex_clear(t);
    t->err[0] = 0;
    t->meta[0] = 0;
    RId r;
    rid_parse(t->id, &r, "block");
    t->src = res_find("textures", &r, ".png", t->png, sizeof t->png, &t->watch);
    if (t->src) {
        /* the .mcmeta comes from the same pack as the image */
        char mp[PATH_MAX];
        snprintf(mp, sizeof mp, "%s.mcmeta", t->png);
        stamp_add(&t->watch, mp);
        if (access(mp, R_OK) == 0) snprintf(t->meta, sizeof t->meta, "%s", mp);
    }
    if (!t->src || png_read(t->png, &t->w, &t->h, &t->px, t->err, sizeof t->err)) {
        if (!t->src) snprintf(t->err, sizeof t->err, "texture %s not found", t->id);
        t->src = 0;
        uint32_t *keep = t->px;
        (void)keep;
        Tex m = {0};
        tex_make_missing(&m);
        t->px = m.px; t->w = t->h = t->fw = t->fh = 16; t->nfr = 1;
        t->nseq = 1; t->sidx = calloc(1, sizeof(int)); t->stime = malloc(sizeof(int)); t->stime[0] = 1; t->total = 1;
        t->opaque = 1;
        return;
    }
    t->opaque = 1;
    for (size_t i = 0, n = (size_t)t->w * t->h; i < n; i++) if ((t->px[i] >> 24) != 255) { t->opaque = 0; break; }
    J *anim = NULL, *mm = NULL;
    if (t->meta[0]) {
        char e[200];
        mm = json_load(t->meta, e, sizeof e);
        if (!mm) snprintf(t->err, sizeof t->err, "%s: %s", t->meta, e);
        anim = jget(mm, "animation");
    }
    t->fw = t->w; t->fh = t->h;
    if (anim) {
        int mn = t->w < t->h ? t->w : t->h;
        t->fw = (int)jnum(jget(anim, "width"), mn);
        t->fh = (int)jnum(jget(anim, "height"), mn);
        if (t->fw < 1 || t->fh < 1 || t->fw > t->w || t->fh > t->h) { t->fw = t->w; t->fh = t->h; }
    }
    t->nfr = (t->w / t->fw) * (t->h / t->fh);
    if (t->nfr < 1) t->nfr = 1;
    int ft = (int)jnum(jget(anim, "frametime"), 1);
    if (ft < 1) ft = 1;
    t->interp = jbool(jget(anim, "interpolate"), 0);
    J *frames = jget(anim, "frames");
    int n = frames && frames->t == J_ARR ? frames->n : t->nfr;
    if (!anim) n = 1;
    if (n < 1) n = 1;
    t->sidx = calloc((size_t)n, sizeof(int));
    t->stime = calloc((size_t)n, sizeof(int));
    t->nseq = n;
    t->total = 0;
    for (int i = 0; i < n; i++) {
        int idx = i, tm = ft;
        if (frames && frames->t == J_ARR) {
            J *f = frames->items[i];
            if (f->t == J_OBJ) { idx = (int)jnum(jget(f, "index"), 0); tm = (int)jnum(jget(f, "time"), ft); }
            else idx = (int)jnum(f, 0);
        }
        if (idx < 0 || idx >= t->nfr) {
            if (!t->err[0]) snprintf(t->err, sizeof t->err, "%s: frame index %d out of range (0..%d)", t->id, idx, t->nfr - 1);
            idx = 0;
        }
        if (tm < 1) tm = 1;
        t->sidx[i] = idx; t->stime[i] = tm; t->total += tm;
    }
    json_free(mm);
}

static Tex *tex_get(const char *id) {
    RId r;
    char key[600];
    if (rid_parse(id, &r, "block")) return &missing_tex;
    rid_str(&r, key, sizeof key);
    for (int i = 0; i < ntex; i++) if (!strcmp(texs[i]->id, key)) return texs[i];
    Tex *t = calloc(1, sizeof *t);
    snprintf(t->id, sizeof t->id, "%s", key);
    tex_load(t);
    texs = realloc(texs, sizeof(Tex *) * (ntex + 1));
    texs[ntex++] = t;
    return t;
}

static int tex_animated(const Tex *t) { return t->nseq > 1; }
static int tex_opaque(Tex *t) { return t->opaque; }

/* frame offsets + blend weight at a tick */
typedef struct { const uint32_t *a, *b; float wb; int stride; } TexFrame;

static const uint32_t *frame_ptr(const Tex *t, int idx) {
    int per = t->w / t->fw;
    if (per < 1) per = 1;
    int fx = (idx % per) * t->fw, fy = (idx / per) * t->fh;
    return t->px + (size_t)fy * t->w + fx;
}

static TexFrame tex_frame(const Tex *t, double tick) {
    TexFrame f;
    f.stride = t->w;
    if (t->nseq <= 1 || t->total <= 0) {
        f.a = f.b = frame_ptr(t, t->nseq == 1 ? t->sidx[0] : 0);
        f.wb = 0;
        return f;
    }
    double m = fmod(tick, (double)t->total);
    if (m < 0) m += t->total;
    int i = 0;
    while (i < t->nseq - 1 && m >= t->stime[i]) { m -= t->stime[i]; i++; }
    f.a = frame_ptr(t, t->sidx[i]);
    f.b = frame_ptr(t, t->sidx[(i + 1) % t->nseq]);
    f.wb = t->interp ? (float)(m / t->stime[i]) : 0;
    return f;
}

/* Write a full sheet into the project (copy-on-write for vanilla textures). */
static int tex_save(Tex *t, const uint32_t *px, int w, int h, char *err, size_t errn) {
    RId r;
    rid_parse(t->id, &r, "block");
    char dst[PATH_MAX];
    res_path(dst, sizeof dst, S.project, "textures", &r, ".png");
    if (t->src == 2 && t->meta[0]) { /* keep the vanilla animation with the override */
        char mdst[PATH_MAX];
        snprintf(mdst, sizeof mdst, "%s.mcmeta", dst);
        if (access(mdst, F_OK) != 0) {
            size_t n;
            char *d = read_file(t->meta, &n);
            if (d) { write_file(mdst, d, n); free(d); }
        }
    }
    if (png_write(dst, px, w, h, 1)) { snprintf(err, errn, "cannot write %s: %s", dst, strerror(errno)); return -1; }
    tex_load(t);
    S.dirty = 1;
    return 0;
}

static int tex_write_meta(Tex *t, const char *json, char *err, size_t errn) {
    RId r;
    rid_parse(t->id, &r, "block");
    char dst[PATH_MAX];
    res_path(dst, sizeof dst, S.project, "textures", &r, ".png");
    if (t->src != 1) { /* animation edits need the image in the project too */
        if (t->src == 0) { snprintf(err, errn, "texture %s does not exist", t->id); return -1; }
        if (png_write(dst, t->px, t->w, t->h, 1)) { snprintf(err, errn, "cannot write %s", dst); return -1; }
    }
    char mdst[PATH_MAX];
    snprintf(mdst, sizeof mdst, "%s.mcmeta", dst);
    if (!json) { unlink(mdst); }
    else if (write_file(mdst, json, strlen(json))) { snprintf(err, errn, "cannot write %s", mdst); return -1; }
    tex_load(t);
    S.dirty = 1;
    return 0;
}

/* ------------------------------------------------------------ geometry */

typedef struct {
    V3 p[4];        /* TL TR BR BL, as seen from the front */
    float uv[4][2]; /* 0..1 within a frame */
    Tex *tex;
    float shade;
    int tint;
    int shaded;     /* 0: shade disabled for this face */
    float shade_dir;/* <0: from normal; else fixed shade */
    /* texel density bookkeeping (MC units): face extent and uv span along the texture's u/v */
    float ext[2], span[2];
    int lint;       /* 0: not a texel-density face (item extrusion walls, zero-size faces) */
    int cull;       /* world direction of the cullface, -1 none */
    int place;      /* placement index (scene) */
    int emit;       /* light_emission 0..15 */
    int elem, dir;  /* element index / face direction in its model */
    int model;      /* index into built_models */
    float light[4]; /* per-vertex brightness from the light simulation (1 when off) */
} Quad;

static Quad *quads;
static int nquad, capquad;
static Stamps scene_watch;
static Str scene_note;
static char scene_desc[700];

typedef enum { D_DOWN, D_UP, D_NORTH, D_SOUTH, D_WEST, D_EAST } Dir;
static const char *DIRN[6] = {"down", "up", "north", "south", "west", "east"};

static const V3 DIRV[6] = {{0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}, {-1, 0, 0}, {1, 0, 0}};

/* what the current build call is producing (set by build_* before add_quad) */
static struct {
    V3 off;          /* placement offset, MC units */
    int place, model, elem, dir, cull, emit, lint;
    float ext[2], span[2];
} B;
static List *built_models_p(void);

static float dir_shade(int d) { return d == D_UP ? 1.0f : d == D_DOWN ? 0.5f : (d == D_NORTH || d == D_SOUTH) ? 0.8f : 0.6f; }

/* Face corners (TL TR BR BL seen from outside) for a box from f to t, MC units. */
static void face_corners(Dir d, const float f[3], const float t[3], V3 c[4]) {
    float x1 = f[0], y1 = f[1], z1 = f[2], x2 = t[0], y2 = t[1], z2 = t[2];
    switch (d) {
    case D_NORTH: c[0] = v3(x2, y2, z1); c[1] = v3(x1, y2, z1); c[2] = v3(x1, y1, z1); c[3] = v3(x2, y1, z1); break;
    case D_SOUTH: c[0] = v3(x1, y2, z2); c[1] = v3(x2, y2, z2); c[2] = v3(x2, y1, z2); c[3] = v3(x1, y1, z2); break;
    case D_WEST:  c[0] = v3(x1, y2, z1); c[1] = v3(x1, y2, z2); c[2] = v3(x1, y1, z2); c[3] = v3(x1, y1, z1); break;
    case D_EAST:  c[0] = v3(x2, y2, z2); c[1] = v3(x2, y2, z1); c[2] = v3(x2, y1, z1); c[3] = v3(x2, y1, z2); break;
    case D_UP:    c[0] = v3(x1, y2, z1); c[1] = v3(x2, y2, z1); c[2] = v3(x2, y2, z2); c[3] = v3(x1, y2, z2); break;
    case D_DOWN:  c[0] = v3(x1, y1, z2); c[1] = v3(x2, y1, z2); c[2] = v3(x2, y1, z1); c[3] = v3(x1, y1, z1); break;
    }
}

static void default_uv(Dir d, const float f[3], const float t[3], float uv[4]) {
    switch (d) {
    case D_DOWN:  uv[0] = f[0]; uv[1] = 16 - t[2]; uv[2] = t[0]; uv[3] = 16 - f[2]; break;
    case D_UP:    uv[0] = f[0]; uv[1] = f[2]; uv[2] = t[0]; uv[3] = t[2]; break;
    case D_NORTH: uv[0] = 16 - t[0]; uv[1] = 16 - t[1]; uv[2] = 16 - f[0]; uv[3] = 16 - f[1]; break;
    case D_SOUTH: uv[0] = f[0]; uv[1] = 16 - t[1]; uv[2] = t[0]; uv[3] = 16 - f[1]; break;
    case D_WEST:  uv[0] = f[2]; uv[1] = 16 - t[1]; uv[2] = t[2]; uv[3] = 16 - f[1]; break;
    case D_EAST:  uv[0] = 16 - t[2]; uv[1] = 16 - t[1]; uv[2] = 16 - f[2]; uv[3] = 16 - f[1]; break;
    }
}

typedef struct {
    /* element rotation */
    int erot; V3 eorigin; int eaxis; float eangle; int erescale; int exyz; float ex, ey, ez;
    /* variant rotation (degrees, multiples of 90) */
    float vx, vy;
} Xform;

static V3 apply_xform(const Xform *x, V3 p) {
    if (x->erot) {
        V3 q = vsub(p, x->eorigin);
        if (x->exyz) {
            q = rotz(q, rad(x->ez)); q = roty(q, rad(x->ey)); q = rotx(q, rad(x->ex));
        } else {
            float a = rad(x->eangle);
            q = x->eaxis == 0 ? rotx(q, a) : x->eaxis == 1 ? roty(q, a) : rotz(q, a);
            if (x->erescale && fabsf(cosf(a)) > 1e-3f) {
                float s = 1.0f / cosf(a);
                if (x->eaxis != 0) q.x *= s;
                if (x->eaxis != 1) q.y *= s;
                if (x->eaxis != 2) q.z *= s;
            }
        }
        p = vadd(q, x->eorigin);
    }
    if (x->vx != 0 || x->vy != 0) {
        V3 q = vsub(p, v3(8, 8, 8));
        q = rotx(q, rad(-x->vx));
        q = roty(q, rad(-x->vy));
        p = vadd(q, v3(8, 8, 8));
    }
    return p;
}

static void add_quad(const V3 c[4], const float uv[4], int uvrot, Tex *tex, int tint, int shaded, float fixed_shade,
                     const Xform *xf) {
    if (nquad == capquad) { capquad = capquad ? capquad * 2 : 256; quads = realloc(quads, sizeof(Quad) * capquad); }
    Quad *q = &quads[nquad++];
    float cu[4][2] = {{uv[0], uv[1]}, {uv[2], uv[1]}, {uv[2], uv[3]}, {uv[0], uv[3]}};
    int k = ((uvrot / 90) % 4 + 4) % 4;
    for (int i = 0; i < 4; i++) {
        V3 p = vadd(apply_xform(xf, c[i]), B.off);
        q->p[i] = v3(p.x / 16.0f - 0.5f, p.y / 16.0f - 0.5f, p.z / 16.0f - 0.5f);
        int src = ((i - k) % 4 + 4) % 4; /* texture rotated clockwise */
        q->uv[i][0] = cu[src][0] / 16.0f;
        q->uv[i][1] = cu[src][1] / 16.0f;
    }
    q->tex = tex;
    q->tint = tint;
    q->shaded = shaded;
    q->shade_dir = fixed_shade;
    q->ext[0] = B.ext[0]; q->ext[1] = B.ext[1];
    /* a 90/270 uv rotation swaps which face axis the texture's u runs along */
    q->span[0] = (k & 1) ? B.span[1] : B.span[0];
    q->span[1] = (k & 1) ? B.span[0] : B.span[1];
    q->lint = B.lint; q->cull = B.cull; q->place = B.place; q->emit = B.emit;
    q->elem = B.elem; q->dir = B.dir; q->model = B.model;
    for (int i = 0; i < 4; i++) q->light[i] = 1;
    V3 n = vcross(vsub(q->p[3], q->p[0]), vsub(q->p[1], q->p[0]));
    float an = vlen(n);
    if (fixed_shade >= 0) q->shade = fixed_shade;
    else if (an < 1e-9f) q->shade = 1;
    else {
        n = vscale(n, 1 / an);
        float ax = fabsf(n.x), ay = fabsf(n.y), az = fabsf(n.z);
        q->shade = ay >= ax && ay >= az ? (n.y > 0 ? 1.0f : 0.5f) : az >= ax ? 0.8f : 0.6f;
    }
}

/* ----------------------------------------------------------------- models */

typedef struct {
    J *textures;   /* merged texture map (owned) */
    J *elements;   /* owned clone or NULL */
    J *chain_top;  /* not used */
    int generated, entity;
    char err[400];
    char chain[1200]; /* id -> parent -> ... */
} RModel;

static void rmodel_free(RModel *m) { json_free(m->textures); json_free(m->elements); memset(m, 0, sizeof *m); }

static int resolve_model(const char *id, RModel *m, Stamps *watch) {
    memset(m, 0, sizeof *m);
    m->textures = jnew(J_OBJ);
    J *stack[40];
    int ns = 0;
    char cur[600];
    snprintf(cur, sizeof cur, "%s", id);
    while (ns < 40) {
        RId r;
        if (!strcmp(cur, "builtin/generated") || !strcmp(cur, "minecraft:builtin/generated")) { m->generated = 1; break; }
        if (!strcmp(cur, "builtin/entity") || !strcmp(cur, "minecraft:builtin/entity")) { m->entity = 1; break; }
        if (rid_parse(cur, &r, "block")) { snprintf(m->err, sizeof m->err, "bad model id: %s", cur); break; }
        char key[600], path[PATH_MAX], e[200];
        rid_str(&r, key, sizeof key);
        size_t cl = strlen(m->chain);
        snprintf(m->chain + cl, sizeof m->chain - cl, "%s%s", cl ? " -> " : "", key);
        if (!res_find("models", &r, ".json", path, sizeof path, watch)) {
            snprintf(m->err, sizeof m->err, "model %s not found", key);
            break;
        }
        J *j = json_load(path, e, sizeof e);
        if (!j) { snprintf(m->err, sizeof m->err, "%s: %s", path, e); break; }
        stack[ns++] = j;
        const char *parent = jstr(jget(j, "parent"));
        if (!parent) break;
        snprintf(cur, sizeof cur, "%s", parent);
    }
    /* parents first, children override */
    for (int i = ns - 1; i >= 0; i--) {
        J *t = jget(stack[i], "textures");
        if (t && t->t == J_OBJ)
            for (int k = 0; k < t->n; k++) {
                J *v = t->items[k];
                /* 26.x also allows {"sprite": ID, "force_translucent": true} */
                if (v->t == J_OBJ && jstr(jget(v, "sprite"))) jset(m->textures, t->keys[k], jnew_str(jstr(jget(v, "sprite"))));
                else if (v->t == J_STR) jset(m->textures, t->keys[k], jclone(v));
            }
    }
    for (int i = 0; i < ns && !m->elements; i++) {
        J *e = jget(stack[i], "elements");
        if (e && e->t == J_ARR) m->elements = jclone(e);
    }
    for (int i = 0; i < ns; i++) json_free(stack[i]);
    return m->err[0] ? -1 : 0;
}

/* Follow #references; returns a texture id or NULL. */
static const char *resolve_ref(const J *map, const char *ref) {
    for (int guard = 0; ref && guard < 32; guard++) {
        if (ref[0] != '#') return ref;
        ref = jstr(jget(map, ref + 1));
    }
    return NULL;
}

/* a face's "texture" names a slot of the model's textures, with or without '#'
   (TextureSlots.getMaterial); it is never a texture id itself */
static const char *face_ref(const J *map, const char *ref) {
    if (!ref || !*ref) return NULL;
    if (ref[0] == '#') ref++;
    return resolve_ref(map, jstr(jget(map, ref)));
}

static void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *fmt, ...) {
    char b[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (scene_note.buf && strstr(scene_note.buf, b)) return;
    sappend(&scene_note, "%s%s", scene_note.len ? "; " : "", b);
}

static void build_generated(const RModel *m, Xform xf) {
    for (int layer = 0; layer < 8; layer++) {
        char k[16];
        snprintf(k, sizeof k, "layer%d", layer);
        const char *ref = resolve_ref(m->textures, jstr(jget(m->textures, k)));
        if (!ref) { if (layer == 0) note("item model has no layer0"); break; }
        RId r;
        char id[600];
        if (rid_parse(ref, &r, "item")) continue;
        rid_str(&r, id, sizeof id);
        Tex *t = tex_get(id);
        if (!t->src) note("%s", t->err);
        float z0 = 7.5f - layer * 0.01f, z1 = 8.5f + layer * 0.01f;
        float f[3] = {0, 0, z0}, to[3] = {16, 16, z1}, uv[4] = {0, 0, 16, 16}, uvb[4] = {16, 0, 0, 16};
        V3 c[4];
        B.lint = 1; B.cull = -1; B.emit = 0; B.elem = layer;
        B.ext[0] = B.ext[1] = 16; B.span[0] = B.span[1] = 16;
        B.dir = D_SOUTH;
        face_corners(D_SOUTH, f, to, c);
        add_quad(c, uv, 0, t, 0, 1, -1, &xf);
        B.dir = D_NORTH;
        face_corners(D_NORTH, f, to, c);
        add_quad(c, uvb, 0, t, 0, 1, -1, &xf);
        B.lint = 0;
        /* 1-texel side walls along transparent edges, like the game's extrusion */
        TexFrame fr = tex_frame(t, 0);
        int fw = t->fw, fh = t->fh;
        float sx = 16.0f / fw, sy = 16.0f / fh;
#define OPA(X, Y) ((X) >= 0 && (Y) >= 0 && (X) < fw && (Y) < fh && (fr.a[(size_t)(Y) * fr.stride + (X)] >> 24) > 0)
        for (int y = 0; y < fh; y++)
            for (int x = 0; x < fw; x++) {
                if (!OPA(x, y)) continue;
                float bf[3] = {x * sx, 16 - (y + 1) * sy, z0}, bt[3] = {(x + 1) * sx, 16 - y * sy, z1};
                float puv[4] = {x * sx, y * sy, (x + 1) * sx, (y + 1) * sy};
                static const int dx[4] = {-1, 1, 0, 0}, dy[4] = {0, 0, -1, 1};
                static const Dir dd[4] = {D_WEST, D_EAST, D_UP, D_DOWN};
                for (int s = 0; s < 4; s++) {
                    if (OPA(x + dx[s], y + dy[s])) continue;
                    face_corners(dd[s], bf, bt, c);
                    add_quad(c, puv, 0, t, 0, 1, -1, &xf);
                }
            }
#undef OPA
    }
}

static int full_opaque_hit; /* set when a model has an opaque full cube element */
static int tex_opaque(Tex *t);

static int dir_after_variant(int d, float vx, float vy) {
    V3 v = DIRV[d];
    v = rotx(v, rad(-vx));
    v = roty(v, rad(-vy));
    int best = d;
    float bd = -2;
    for (int k = 0; k < 6; k++) { float dd = dot(v, DIRV[k]); if (dd > bd) { bd = dd; best = k; } }
    return best;
}

static void build_model(const char *id, float vx, float vy) {
    RModel m;
    if (resolve_model(id, &m, &scene_watch)) note("%s", m.err);
    {
        List *bm = built_models_p();
        int k;
        for (k = 0; k < bm->n && strcmp(bm->v[k], id); k++) {}
        if (k == bm->n) list_add(bm, id);
        B.model = k;
    }
    Xform xf = {0};
    xf.vx = vx; xf.vy = vy;
    if (m.generated) { build_generated(&m, xf); rmodel_free(&m); return; }
    if (m.entity) note("%s is drawn by game code (builtin/entity); nothing to show", id);
    J *els = m.elements;
    if (!els && !m.entity && !m.err[0]) note("%s has no elements", id);
    for (int i = 0; els && i < els->n; i++) {
        J *e = els->items[i];
        J *jf = jget(e, "from"), *jt = jget(e, "to"), *faces = jget(e, "faces");
        if (!jf || !jt || jf->n != 3 || jt->n != 3 || !faces) { note("%s: element %d is missing from/to/faces", id, i); continue; }
        float f[3], t[3];
        for (int k = 0; k < 3; k++) { f[k] = (float)jnum(jat(jf, k), 0); t[k] = (float)jnum(jat(jt, k), 0); }
        Xform x = xf;
        J *rot = jget(e, "rotation");
        if (rot) {
            J *o = jget(rot, "origin");
            x.erot = 1;
            x.eorigin = v3((float)jnum(jat(o, 0), 8), (float)jnum(jat(o, 1), 8), (float)jnum(jat(o, 2), 8));
            const char *ax = jstr(jget(rot, "axis"));
            if (ax) {
                x.eaxis = ax[0] == 'x' ? 0 : ax[0] == 'y' ? 1 : 2;
                x.eangle = (float)jnum(jget(rot, "angle"), 0);
                x.erescale = jbool(jget(rot, "rescale"), 0);
            } else {
                x.exyz = 1;
                x.ex = (float)jnum(jget(rot, "x"), 0); x.ey = (float)jnum(jget(rot, "y"), 0); x.ez = (float)jnum(jget(rot, "z"), 0);
            }
        }
        B.elem = i;
        B.emit = (int)jnum(jget(e, "light_emission"), 0);
        int is_full = !rot && f[0] <= 0 && f[1] <= 0 && f[2] <= 0 && t[0] >= 16 && t[1] >= 16 && t[2] >= 16;
        int full_faces = 0, full_opaque = 1;
        /* 26.x's element loader no longer reads "shade" (only shade_direction_override) */
        int shaded = 1;
        if (jget(e, "shade")) note("%s: \"shade\" is ignored by Minecraft 26.x; use \"shade_direction_override\": \"up\" for full brightness", id);
        float fixed = -1;
        const char *sdo = jstr(jget(e, "shade_direction_override"));
        if (sdo) for (int d = 0; d < 6; d++) if (!strcmp(sdo, DIRN[d])) fixed = dir_shade(d);
        for (int d = 0; d < 6; d++) {
            J *fc = jget(faces, DIRN[d]);
            if (!fc) continue;
            float uv[4];
            J *ju = jget(fc, "uv");
            if (ju && ju->n == 4) for (int k = 0; k < 4; k++) uv[k] = (float)jnum(jat(ju, k), 0);
            else default_uv((Dir)d, f, t, uv);
            const char *ref = jstr(jget(fc, "texture"));
            const char *tid = face_ref(m.textures, ref);
            Tex *tex;
            if (!tid) { note("%s: texture %s is not defined", id, ref ? ref : "(none)"); tex = &missing_tex; }
            else {
                tex = tex_get(tid);
                if (!tex->src) note("%s", tex->err);
            }
            V3 c[4];
            face_corners((Dir)d, f, t, c);
            /* face extent along the texture's u and v, and the uv span used */
            float ex = fabsf(t[0] - f[0]), ey = fabsf(t[1] - f[1]), ez = fabsf(t[2] - f[2]);
            B.ext[0] = (d == D_WEST || d == D_EAST) ? ez : ex;
            B.ext[1] = (d == D_UP || d == D_DOWN) ? ez : ey;
            B.span[0] = fabsf(uv[2] - uv[0]);
            B.span[1] = fabsf(uv[3] - uv[1]);
            B.lint = B.ext[0] > 0.01f && B.ext[1] > 0.01f && B.span[0] > 0.001f && B.span[1] > 0.001f;
            B.dir = d;
            const char *cf = jstr(jget(fc, "cullface"));
            B.cull = -1;
            if (cf) for (int k = 0; k < 6; k++) if (!strcmp(cf, DIRN[k])) B.cull = dir_after_variant(k, x.vx, x.vy);
            if (is_full) { full_faces++; if (!tex_opaque(tex)) full_opaque = 0; }
            add_quad(c, uv, (int)jnum(jget(fc, "rotation"), 0), tex, jget(fc, "tintindex") != NULL, shaded, fixed, &x);
        }
        if (is_full && full_faces == 6 && full_opaque) full_opaque_hit = 1;
    }
    B.cull = -1; B.emit = 0;
    rmodel_free(&m);
}

/* ------------------------------------------------------------- blockstate */

static int prop_match(const char *want_list, const char *have) {
    /* "a|b|c" matches have */
    char buf[256];
    snprintf(buf, sizeof buf, "%s", want_list);
    for (char *s = strtok(buf, "|"); s; s = strtok(NULL, "|")) if (!strcmp(s, have)) return 1;
    return 0;
}

typedef struct { char k[64], v[64]; } Prop;

/* values that usually make up a block's default state, used for properties not given */
static const char *defaults[] = {"straight", "bottom", "false", "y", "north", "none", "0", "1", "lower", "floor", "single", "head", NULL};
static int is_default_value(const char *v) {
    for (int d = 0; defaults[d]; d++) if (!strcmp(v, defaults[d])) return 1;
    return 0;
}

static const char *prop_get(const Prop *p, int n, const char *k) {
    for (int i = 0; i < n; i++) if (!strcmp(p[i].k, k)) return p[i].v;
    return NULL;
}

static int when_match(const J *w, const Prop *p, int np) {
    if (!w) return 1;
    J *or = jget(w, "OR"), *and = jget(w, "AND");
    if (or) { for (int i = 0; i < or->n; i++) if (when_match(or->items[i], p, np)) return 1; return 0; }
    if (and) { for (int i = 0; i < and->n; i++) if (!when_match(and->items[i], p, np)) return 0; return 1; }
    for (int i = 0; i < w->n; i++) {
        const char *have = prop_get(p, np, w->keys[i]);
        char want[256];
        const J *v = w->items[i];
        if (v->t == J_STR) snprintf(want, sizeof want, "%s", v->str);
        else if (v->t == J_BOOL) snprintf(want, sizeof want, "%s", v->num ? "true" : "false");
        else snprintf(want, sizeof want, "%g", v->num);
        if (!have) {
            int any = 0;
            for (char *s = strtok(want, "|"); s && !any; s = strtok(NULL, "|")) any = is_default_value(s);
            if (!any) return 0;
        } else if (!prop_match(want, have)) return 0;
    }
    return 1;
}

/* Weighted variant lists: a single block shows the first entry; scene placements pick by
   weight from a hash of their position (stable, and different per block like the game's,
   though not the same choice the game makes). */
static long long vpick_seed = -1;
static int vpick_salt;
static void apply_variant(const J *v) {
    if (v && v->t == J_ARR) {
        int idx = 0;
        if (vpick_seed >= 0 && v->n > 1) {
            double tot = 0;
            for (int i = 0; i < v->n; i++) tot += jnum(jget(v->items[i], "weight"), 1);
            unsigned long long h = (unsigned long long)vpick_seed * 0x9E3779B97F4A7C15ULL + (unsigned long long)(vpick_salt++) * 0xBF58476D1CE4E5B9ULL;
            h ^= h >> 31; h *= 0x94D049BB133111EBULL; h ^= h >> 29;
            double r = (double)(h >> 11) / 9007199254740992.0 * tot;
            for (idx = 0; idx < v->n - 1; idx++) { r -= jnum(jget(v->items[idx], "weight"), 1); if (r < 0) break; }
        }
        v = jat(v, idx);
    }
    const char *model = jstr(jget(v, "model"));
    if (!model) { note("variant without a model"); return; }
    build_model(model, (float)jnum(jget(v, "x"), 0), (float)jnum(jget(v, "y"), 0));
}

static int build_block(const char *name, const Prop *p, int np, Str *chosen) {
    RId r;
    char path[PATH_MAX], e[200];
    if (rid_parse(name, &r, NULL)) { note("bad block id %s", name); return -1; }
    if (!res_find("blockstates", &r, ".json", path, sizeof path, &scene_watch)) { note("blockstate %s:%s not found", r.ns, r.path); return -1; }
    J *bs = json_load(path, e, sizeof e);
    if (!bs) { note("%s", e); return -1; }
    J *vars = jget(bs, "variants"), *mp = jget(bs, "multipart");
    if (vars && vars->t == J_OBJ) {
        int pick = -1, best = -1;
        for (int i = 0; i < vars->n; i++) {
            /* key "facing=east,half=bottom" matches when every given prop agrees */
            char key[512];
            snprintf(key, sizeof key, "%s", vars->keys[i]);
            int ok = 1;
            for (int k = 0; k < np && ok; k++) {
                char needle[140];
                snprintf(needle, sizeof needle, "%s=", p[k].k);
                char *at = NULL;
                for (char *s = key; (s = strstr(s, needle)); s++)
                    if (s == key || s[-1] == ',') { at = s; break; }
                if (!at) continue; /* prop not used by this blockstate */
                char *val = at + strlen(needle), *end = strchr(val, ',');
                size_t vl = end ? (size_t)(end - val) : strlen(val);
                if (strlen(p[k].v) != vl || strncmp(val, p[k].v, vl)) ok = 0;
            }
            if (!ok) continue;
            /* unspecified properties: prefer the usual default states */
            int score = 0;
            char kb[512];
            snprintf(kb, sizeof kb, "%s", vars->keys[i]);
            for (char *pr = strtok(kb, ","); pr; pr = strtok(NULL, ",")) {
                char *eq = strchr(pr, '=');
                if (!eq) continue;
                *eq = 0;
                if (prop_get(p, np, pr)) continue;
                score += is_default_value(eq + 1);
            }
            if (score > best) { best = score; pick = i; }
        }
        if (pick < 0) { note("no variant of %s matches the given properties", name); json_free(bs); return -1; }
        sappend(chosen, "variant \"%s\"", vars->keys[pick]);
        if (vars->items[pick]->t == J_ARR && vars->items[pick]->n > 1)
            sappend(chosen, ", first of %d random models (scenes mix them by weight)", vars->items[pick]->n);
        apply_variant(vars->items[pick]);
    } else if (mp && mp->t == J_ARR) {
        int nparts = 0;
        for (int i = 0; i < mp->n; i++) {
            J *c = mp->items[i];
            if (!when_match(jget(c, "when"), p, np)) continue;
            apply_variant(jget(c, "apply"));
            nparts++;
        }
        sappend(chosen, "multipart, %d part%s", nparts, nparts == 1 ? "" : "s");
    } else note("%s: blockstate has neither variants nor multipart", name);
    json_free(bs);
    return 0;
}

/* ------------------------------------------------------------------ scene */

typedef enum { SHOW_MODEL, SHOW_BLOCK, SHOW_SCENE } ShowKind;
static struct {
    ShowKind kind;
    char id[600];
    Prop props[32];
    int nprops;
    float vx, vy;
} show;

/* scene placements: blocks (via blockstate) or models at integer block positions */
typedef struct {
    int x, y, z;
    int is_block;
    char id[300];
    Prop props[16];
    int nprops;
    float vx, vy;
    int light;   /* block light the placed block emits (Java luminance; not in model files) */
    int opaque;  /* filled in by the build */
} Place;
static Place *places;
static int nplaces, capplaces;
static List built_models;
static List *built_models_p(void) { return &built_models; }

static void relight(void);

static void build_place(int is_block, const char *id, const Prop *p, int np, float vx, float vy, Str *chosen) {
    if (is_block) build_block(id, p, np, chosen);
    else build_model(id, vx, vy);
}

/* opaque-neighbour lookup for culling and lighting */
static long long pkey(int x, int y, int z) { return ((long long)(x + 1048576) << 42) | ((long long)(y + 1048576) << 21) | (long long)(z + 1048576); }
static long long *hkeys;
static int *hvals, hcap;
static void hclear(int n) {
    hcap = 16;
    while (hcap < n * 2 + 16) hcap *= 2;
    hkeys = realloc(hkeys, sizeof(long long) * hcap);
    hvals = realloc(hvals, sizeof(int) * hcap);
    for (int i = 0; i < hcap; i++) hkeys[i] = -1;
}
static void hput(long long k, int v) {
    unsigned long long h = (unsigned long long)k * 0x9E3779B97F4A7C15ULL;
    int i = (int)(h >> 40) & (hcap - 1);
    while (hkeys[i] != -1 && hkeys[i] != k) i = (i + 1) & (hcap - 1);
    hkeys[i] = k; hvals[i] = v;
}
static int hget(long long k) {
    if (!hcap) return -1;
    unsigned long long h = (unsigned long long)k * 0x9E3779B97F4A7C15ULL;
    int i = (int)(h >> 40) & (hcap - 1);
    while (hkeys[i] != -1) { if (hkeys[i] == k) return hvals[i]; i = (i + 1) & (hcap - 1); }
    return -1;
}

static void scene_rebuild(void) {
    nquad = 0;
    scene_watch.n = 0;
    scene_note.len = 0;
    if (scene_note.buf) scene_note.buf[0] = 0;
    list_free(&built_models);
    Str chosen = {0};
    sputn(&chosen, "", 0);
    memset(&B, 0, sizeof B);
    B.cull = -1;
    hclear(show.kind == SHOW_SCENE ? nplaces : 1);
    if (show.kind == SHOW_SCENE) {
        int mn[3] = {0, 0, 0}, mx[3] = {0, 0, 0};
        for (int i = 0; i < nplaces; i++) {
            Place *pl = &places[i];
            B.off = v3(pl->x * 16.0f, pl->y * 16.0f, pl->z * 16.0f);
            B.place = i;
            full_opaque_hit = 0;
            chosen.len = 0;
            chosen.buf[0] = 0;
            vpick_seed = (long long)(pkey(pl->x, pl->y, pl->z) & 0x7fffffffffffffffLL);
            vpick_salt = 0;
            build_place(pl->is_block, pl->id, pl->props, pl->nprops, pl->vx, pl->vy, &chosen);
            vpick_seed = -1;
            pl->opaque = full_opaque_hit;
            hput(pkey(pl->x, pl->y, pl->z), i);
            int c[3] = {pl->x, pl->y, pl->z};
            for (int k = 0; k < 3; k++) {
                if (!i || c[k] < mn[k]) mn[k] = c[k];
                if (!i || c[k] > mx[k]) mx[k] = c[k];
            }
        }
        /* drop faces whose cullface neighbour is an opaque full block, like the game */
        int w = 0;
        for (int i = 0; i < nquad; i++) {
            Quad *q = &quads[i];
            if (q->cull >= 0 && q->place >= 0) {
                Place *pl = &places[q->place];
                int nb = hget(pkey(pl->x + (int)DIRV[q->cull].x, pl->y + (int)DIRV[q->cull].y, pl->z + (int)DIRV[q->cull].z));
                if (nb >= 0 && places[nb].opaque) continue;
            }
            quads[w++] = *q;
        }
        nquad = w;
        if (!nplaces) note("the scene is empty (scene add ...)");
        S.target = v3((mn[0] + mx[0]) * 0.5f, (mn[1] + mx[1]) * 0.5f, (mn[2] + mx[2]) * 0.5f);
        S.floor_y = mn[1] - 0.5f;
        float ex = (float)(mx[0] - mn[0]), ey = (float)(mx[1] - mn[1]), ez = (float)(mx[2] - mn[2]);
        S.extent = fmaxf(1, fmaxf(ex, fmaxf(ey, ez)) + 1);
        snprintf(scene_desc, sizeof scene_desc, "scene, %d placement%s", nplaces, nplaces == 1 ? "" : "s");
    } else {
        B.place = 0;
        full_opaque_hit = 0;
        if (show.kind == SHOW_MODEL) build_model(show.id, show.vx, show.vy);
        else build_block(show.id, show.props, show.nprops, &chosen);
        S.target = v3(0, 0, 0);
        S.floor_y = -0.5f;
        S.extent = 1;
        if (show.kind == SHOW_MODEL)
            snprintf(scene_desc, sizeof scene_desc, "model %s%s", show.id, show.vx || show.vy ? " (rotated)" : "");
        else {
            Str d = {0};
            sappend(&d, "block %s", show.id);
            for (int i = 0; i < show.nprops; i++) sappend(&d, "%s%s=%s", i ? "," : " ", show.props[i].k, show.props[i].v);
            sappend(&d, " [%s]", chosen.buf);
            snprintf(scene_desc, sizeof scene_desc, "%s", d.buf);
            sfree(&d);
        }
    }
    sfree(&chosen);
    relight();
    S.dirty = 1;
}

/* ------------------------------------------------------------------ light */

static float light_curve(float level) {
    /* the game's lightmap: overworld curve, then the Brightness (gamma) slider */
    float f = level / 15.0f;
    if (f < 0) f = 0;
    if (f > 1) f = 1;
    float v = f / (4.0f - 3.0f * f);
    float ng = 1.0f - powf(1.0f - v, 4.0f);
    v = v + (ng - v) * L.gamma;
    return 0.04f + 0.96f * v;
}

static struct { int ox, oy, oz, nx, ny, nz; unsigned char *op, *sky, *blk; } G;

static int gidx(int x, int y, int z) {
    x -= G.ox; y -= G.oy; z -= G.oz;
    if (x < 0 || y < 0 || z < 0 || x >= G.nx || y >= G.ny || z >= G.nz) return -1;
    return (y * G.nz + z) * G.nx + x;
}
static int cell_opaque(int x, int y, int z) { int i = gidx(x, y, z); return i >= 0 && G.op[i]; }
static int cell_light(int x, int y, int z) {
    int i = gidx(x, y, z);
    if (i < 0) return L.sky;
    return G.sky[i] > G.blk[i] ? G.sky[i] : G.blk[i];
}

static void flood(unsigned char *lv) {
    int n = G.nx * G.ny * G.nz, *queue = malloc(sizeof(int) * (size_t)n * 7 + 16), qh = 0, qt = 0;
    for (int i = 0; i < n; i++) if (lv[i] > 1) queue[qt++] = i;
    static const int d[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    while (qh < qt) {
        int i = queue[qh++];
        int x = i % G.nx, z = (i / G.nx) % G.nz, y = i / (G.nx * G.nz);
        for (int k = 0; k < 6; k++) {
            int X = x + d[k][0], Y = y + d[k][1], Z = z + d[k][2];
            if (X < 0 || Y < 0 || Z < 0 || X >= G.nx || Y >= G.ny || Z >= G.nz) continue;
            int j = (Y * G.nz + Z) * G.nx + X;
            if (G.op[j] || lv[j] + 1 >= lv[i]) continue;
            lv[j] = (unsigned char)(lv[i] - 1);
            if (lv[j] > 1 && qt < n * 7) queue[qt++] = j;
        }
    }
    free(queue);
}

static void relight(void) {
    for (int i = 0; i < nquad; i++) for (int k = 0; k < 4; k++) quads[i].light[k] = 1;
    if (!L.on) return;
    /* cells: scene placements, or the single shown block at 0,0,0 */
    int mn[3] = {0, 0, 0}, mx[3] = {0, 0, 0};
    int nc = show.kind == SHOW_SCENE ? nplaces : 1;
    for (int i = 0; i < nc && show.kind == SHOW_SCENE; i++) {
        int c[3] = {places[i].x, places[i].y, places[i].z};
        for (int k = 0; k < 3; k++) { if (!i || c[k] < mn[k]) mn[k] = c[k]; if (!i || c[k] > mx[k]) mx[k] = c[k]; }
    }
    G.ox = mn[0] - 2; G.oy = mn[1] - 2; G.oz = mn[2] - 2;
    G.nx = mx[0] - mn[0] + 5; G.ny = mx[1] - mn[1] + 5; G.nz = mx[2] - mn[2] + 5;
    long long cells = (long long)G.nx * G.ny * G.nz;
    if (cells > 8000000) { note("scene too large for the light simulation; lighting off"); return; }
    free(G.op); free(G.sky); free(G.blk);
    G.op = calloc((size_t)cells, 1); G.sky = calloc((size_t)cells, 1); G.blk = calloc((size_t)cells, 1);
    if (show.kind == SHOW_SCENE) {
        for (int i = 0; i < nplaces; i++) {
            int gi = gidx(places[i].x, places[i].y, places[i].z);
            if (places[i].opaque) G.op[gi] = 1;
            if (places[i].light > G.blk[gi]) G.blk[gi] = (unsigned char)places[i].light;
        }
    } else G.op[gidx(0, 0, 0)] = (unsigned char)full_opaque_hit;
    /* sky light falls straight down until something opaque, then spreads sideways */
    for (int z = 0; z < G.nz; z++)
        for (int x = 0; x < G.nx; x++) {
            int lv = L.sky;
            for (int y = G.ny - 1; y >= 0; y--) {
                int i = (y * G.nz + z) * G.nx + x;
                if (G.op[i]) lv = 0;
                G.sky[i] = (unsigned char)lv;
            }
        }
    flood(G.sky);
    flood(G.blk);
    for (int qi = 0; qi < nquad; qi++) {
        Quad *q = &quads[qi];
        V3 n = vcross(vsub(q->p[3], q->p[0]), vsub(q->p[1], q->p[0]));
        float an = vlen(n);
        if (an < 1e-9f) continue;
        n = vscale(n, 1 / an);
        V3 c = vscale(vadd(vadd(q->p[0], q->p[1]), vadd(q->p[2], q->p[3])), 0.25f);
        int axis = fabsf(n.x) > 0.999f ? 0 : fabsf(n.y) > 0.999f ? 1 : fabsf(n.z) > 0.999f ? 2 : -1;
        float emit = q->emit > 0 ? light_curve((float)q->emit) : 0;
        if (axis < 0) { /* angled face: light of the cell in front of its centre */
            V3 f = vadd(c, vscale(n, 0.01f));
            float b = light_curve((float)cell_light((int)floorf(f.x + 0.5f), (int)floorf(f.y + 0.5f), (int)floorf(f.z + 0.5f)));
            for (int k = 0; k < 4; k++) q->light[k] = fmaxf(b, emit);
            continue;
        }
        /* smooth lighting + ambient occlusion: blend the 4 cells around each corner in the layer in front */
        float fc[3] = {c.x + n.x * 0.01f, c.y + n.y * 0.01f, c.z + n.z * 0.01f};
        int front = (int)floorf(fc[axis] + 0.5f);
        int t1 = (axis + 1) % 3, t2 = (axis + 2) % 3;
        for (int k = 0; k < 4; k++) {
            float v[3] = {q->p[k].x, q->p[k].y, q->p[k].z};
            /* nudge toward the face centre so corners on cell borders pick this face's cells */
            float vc[3] = {c.x, c.y, c.z};
            for (int a = 0; a < 3; a++) v[a] += (vc[a] - v[a]) * 0.001f;
            float lo1 = floorf(v[t1]), lo2 = floorf(v[t2]);
            float w1 = v[t1] - lo1, w2 = v[t2] - lo2;
            float sum_l = 0, sum_w = 0, ao = 0;
            for (int a = 0; a < 2; a++)
                for (int b = 0; b < 2; b++) {
                    int cc[3];
                    cc[axis] = front;
                    cc[t1] = (int)lo1 + a;
                    cc[t2] = (int)lo2 + b;
                    float wt = (a ? w1 : 1 - w1) * (b ? w2 : 1 - w2);
                    int opq = cell_opaque(cc[0], cc[1], cc[2]);
                    ao += wt * (opq && L.ao ? 0.2f : 1.0f);
                    if (!opq) { sum_l += wt * (float)cell_light(cc[0], cc[1], cc[2]); sum_w += wt; }
                }
            float lvl = sum_w > 0 ? sum_l / sum_w : 0;
            q->light[k] = fmaxf(light_curve(lvl) * ao, emit);
        }
    }
}

static int scene_animated(void) {
    for (int i = 0; i < nquad; i++) if (tex_animated(quads[i].tex)) return 1;
    return 0;
}

/* Pick up on-disk edits (by me, by hand, or by another tool). */
static void watch_poll(void) {
    int tex_changed = 0;
    for (int i = 0; i < ntex; i++)
        if (stamps_changed(&texs[i]->watch)) { tex_load(texs[i]); tex_changed = 1; }
    if (tex_changed || stamps_changed(&scene_watch)) scene_rebuild();
}

/* ------------------------------------------------------------ rasterizer */

typedef struct { int w, h; uint32_t *px; float *zb; } Target;
typedef struct { float x, y, z, u, v, l; } CV;
typedef struct { float sx, sy, iw, uw, vw, lw; } PV;
typedef struct { V3 pos, right, up, back; float f; } View;

#define NEAR 0.01f

static int clip_near(const CV *in, int n, CV *out) {
    int m = 0;
    for (int i = 0; i < n; i++) {
        CV a = in[i], b = in[(i + 1) % n];
        int ain = a.z <= -NEAR, bin = b.z <= -NEAR;
        if (ain) out[m++] = a;
        if (ain != bin) {
            float t = (-NEAR - a.z) / (b.z - a.z);
            CV c = {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, -NEAR, a.u + (b.u - a.u) * t, a.v + (b.v - a.v) * t,
                    a.l + (b.l - a.l) * t};
            out[m++] = c;
        }
    }
    return m;
}

static PV project(const Target *t, float f, CV c) {
    float iw = 1.0f / -c.z;
    PV p = {t->w * 0.5f + c.x * f * iw, t->h * 0.5f - c.y * f * iw, iw, c.u * iw, c.v * iw, c.l * iw};
    return p;
}

static CV to_cam(const View *vw, V3 p) {
    V3 d = vsub(p, vw->pos);
    CV c = {dot(d, vw->right), dot(d, vw->up), dot(d, vw->back), 0, 0, 1};
    return c;
}

static inline float edge(float ax, float ay, float bx, float by, float px, float py) {
    return (bx - ax) * (py - ay) - (by - ay) * (px - ax);
}

static uint32_t lerp_px(uint32_t a, uint32_t b, float t) {
    if (t <= 0) return a;
    uint32_t r = 0;
    for (int s = 0; s < 32; s += 8) {
        float ca = (float)((a >> s) & 255), cb = (float)((b >> s) & 255);
        r |= (uint32_t)(ca + (cb - ca) * t + 0.5f) << s;
    }
    return r;
}

typedef struct { TexFrame fr; int fw, fh; float shade; uint32_t tint; int use_tint, cutout; } QuadPaint;

static void raster_tri(Target *t, PV a, PV b, PV c, const QuadPaint *qp, int pass) {
    float area = edge(a.sx, a.sy, b.sx, b.sy, c.sx, c.sy);
    if (fabsf(area) < 1e-8f) return;
    float minx = fminf(a.sx, fminf(b.sx, c.sx)), maxx = fmaxf(a.sx, fmaxf(b.sx, c.sx));
    float miny = fminf(a.sy, fminf(b.sy, c.sy)), maxy = fmaxf(a.sy, fmaxf(b.sy, c.sy));
    int x0 = (int)floorf(minx), x1 = (int)ceilf(maxx), y0 = (int)floorf(miny), y1 = (int)ceilf(maxy);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > t->w - 1) x1 = t->w - 1;
    if (y1 > t->h - 1) y1 = t->h - 1;
    float inv = 1.0f / area;
    float tr = ((qp->tint >> 16) & 255) / 255.0f, tg = ((qp->tint >> 8) & 255) / 255.0f, tb = (qp->tint & 255) / 255.0f;
    for (int y = y0; y <= y1; y++) {
        float py = y + 0.5f;
        for (int x = x0; x <= x1; x++) {
            float px = x + 0.5f;
            float w0 = edge(b.sx, b.sy, c.sx, c.sy, px, py) * inv;
            float w1 = edge(c.sx, c.sy, a.sx, a.sy, px, py) * inv;
            float w2 = 1.0f - w0 - w1;
            if (w0 < 0 || w1 < 0 || w2 < 0) continue;
            float iw = w0 * a.iw + w1 * b.iw + w2 * c.iw;
            size_t k = (size_t)y * t->w + x;
            if (iw <= t->zb[k]) continue;
            float u = (w0 * a.uw + w1 * b.uw + w2 * c.uw) / iw;
            float v = (w0 * a.vw + w1 * b.vw + w2 * c.vw) / iw;
            int tx = (int)floorf(u * qp->fw), ty = (int)floorf(v * qp->fh);
            /* uv outside 0..1 wraps like the game's atlas sprite would not; clamp */
            tx = tx < 0 ? 0 : tx > qp->fw - 1 ? qp->fw - 1 : tx;
            ty = ty < 0 ? 0 : ty > qp->fh - 1 ? qp->fh - 1 : ty;
            size_t o = (size_t)ty * qp->fr.stride + tx;
            uint32_t col = lerp_px(qp->fr.a[o], qp->fr.b[o], qp->fr.wb);
            uint32_t al = col >> 24;
            if (qp->cutout && al) al = al < 26 ? 0 : 255; /* cutout layers test alpha, no blending */
            if (!al) continue;
            if (pass == 0 ? al < 255 : al == 255) continue;
            float sh = qp->shade * (w0 * a.lw + w1 * b.lw + w2 * c.lw) / iw;
            float rr = ((col >> 16) & 255) * sh, gg = ((col >> 8) & 255) * sh, bb = (col & 255) * sh;
            if (qp->use_tint) { rr *= tr; gg *= tg; bb *= tb; }
            if (pass == 0) {
                t->zb[k] = iw;
                t->px[k] = 0xff000000u | (uint32_t)rr << 16 | (uint32_t)gg << 8 | (uint32_t)bb;
            } else {
                float af = al / 255.0f;
                uint32_t d = t->px[k];
                uint32_t r = (uint32_t)(((d >> 16) & 255) * (1 - af) + rr * af);
                uint32_t g = (uint32_t)(((d >> 8) & 255) * (1 - af) + gg * af);
                uint32_t bl = (uint32_t)((d & 255) * (1 - af) + bb * af);
                t->px[k] = 0xff000000u | r << 16 | g << 8 | bl;
            }
        }
    }
}

static uint32_t blend(uint32_t dst, uint32_t src, float a) {
    if (a <= 0) return dst;
    if (a > 1) a = 1;
    uint32_t r = (uint32_t)(((dst >> 16) & 255) * (1 - a) + ((src >> 16) & 255) * a);
    uint32_t g = (uint32_t)(((dst >> 8) & 255) * (1 - a) + ((src >> 8) & 255) * a);
    uint32_t b = (uint32_t)((dst & 255) * (1 - a) + (src & 255) * a);
    return 0xff000000u | r << 16 | g << 8 | b;
}

static void raster_line(Target *t, const View *vw, V3 p0, V3 p1, float a0, float a1, uint32_t col) {
    CV c[2] = {to_cam(vw, p0), to_cam(vw, p1)};
    c[0].u = a0; c[1].u = a1; /* u carries alpha */
    int in0 = c[0].z <= -NEAR, in1 = c[1].z <= -NEAR;
    if (!in0 && !in1) return;
    if (in0 != in1) {
        CV *o = in0 ? &c[1] : &c[0], *i = in0 ? &c[0] : &c[1];
        float tt = (-NEAR - i->z) / (o->z - i->z);
        o->x = i->x + (o->x - i->x) * tt; o->y = i->y + (o->y - i->y) * tt;
        o->u = i->u + (o->u - i->u) * tt; o->z = -NEAR;
    }
    PV a = project(t, vw->f, c[0]), b = project(t, vw->f, c[1]);
    float dx = b.sx - a.sx, dy = b.sy - a.sy;
    float steps = fmaxf(fabsf(dx), fabsf(dy));
    if (steps > 20000) steps = 20000;
    int n = (int)ceilf(steps);
    if (n < 1) n = 1;
    for (int s = 0; s <= n; s++) {
        float tt = (float)s / n;
        int x = (int)floorf(a.sx + dx * tt), y = (int)floorf(a.sy + dy * tt);
        if (x < 0 || y < 0 || x >= t->w || y >= t->h) continue;
        float iw = a.iw + (b.iw - a.iw) * tt;
        size_t k = (size_t)y * t->w + x;
        /* drawn after the model without depth writes; must be clearly in front */
        if (t->zb[k] > 0 && iw < t->zb[k] * 1.02f) continue;
        t->px[k] = blend(t->px[k], col, (a.uw + (b.uw - a.uw) * tt) / iw);
    }
}

typedef struct { int i; float d; } QOrd;
static int qord_cmp(const void *a, const void *b) {
    float x = ((const QOrd *)a)->d, y = ((const QOrd *)b)->d;
    return x < y ? 1 : x > y ? -1 : 0; /* far first */
}

static void render(Target *t, double tick) {
    for (size_t i = 0, n = (size_t)t->w * t->h; i < n; i++) { t->px[i] = 0xff000000u | S.bg; t->zb[i] = 0; }
    View vw;
    vw.pos = S.cam.pos;
    cam_basis(&S.cam, &vw.right, &vw.up, &vw.back);
    vw.f = (t->h * 0.5f) / tanf(rad(S.cam.fov) * 0.5f);

    QOrd *ord = malloc(sizeof(QOrd) * (nquad + 1));
    int nvis = 0;
    for (int i = 0; i < nquad; i++) {
        Quad *q = &quads[i];
        V3 n = vcross(vsub(q->p[3], q->p[0]), vsub(q->p[1], q->p[0]));
        if (dot(n, vsub(S.cam.pos, q->p[0])) <= 0) continue; /* back face */
        V3 c = vscale(vadd(vadd(q->p[0], q->p[1]), vadd(q->p[2], q->p[3])), 0.25f);
        ord[nvis].i = i;
        ord[nvis++].d = vlen(vsub(c, S.cam.pos));
    }
    qsort(ord, (size_t)nvis, sizeof *ord, qord_cmp);
    for (int pass = 0; pass < 2; pass++) {
        for (int oi = 0; oi < nvis; oi++) {
            Quad *q = &quads[ord[pass == 0 ? nvis - 1 - oi : oi].i]; /* opaque near-first, translucent far-first */
            QuadPaint qp;
            qp.fr = tex_frame(q->tex, tick);
            qp.fw = q->tex->fw; qp.fh = q->tex->fh;
            qp.shade = (S.shading && q->shaded) ? q->shade : 1.0f;
            qp.tint = S.tint; qp.use_tint = q->tint;
            qp.cutout = 0;
            CV in[4], out[8];
            for (int k = 0; k < 4; k++) {
                in[k] = to_cam(&vw, q->p[k]);
                in[k].u = q->uv[k][0]; in[k].v = q->uv[k][1]; in[k].l = q->light[k];
            }
            int m = clip_near(in, 4, out);
            if (m < 3) continue;
            PV p[8];
            for (int k = 0; k < m; k++) p[k] = project(t, vw.f, out[k]);
            for (int k = 1; k + 1 < m; k++) raster_tri(t, p[0], p[k], p[k + 1], &qp, pass);
        }
    }
    free(ord);

    if (S.grid) {
        int E = (int)ceilf(S.extent * 0.5f) + 9;
        int ox = (int)floorf(S.target.x + 0.5f), oz = (int)floorf(S.target.z + 0.5f);
        float FLOOR = S.floor_y;
        for (int i = -E; i <= E; i++)
            for (int j = -E; j < E; j++) {
                float a0 = 0.45f * (1.0f - hypotf((float)i, (float)j) / E);
                float a1 = 0.45f * (1.0f - hypotf((float)i, (float)(j + 1)) / E);
                if (a0 < 0) a0 = 0;
                if (a1 < 0) a1 = 0;
                if (a0 <= 0 && a1 <= 0) continue;
                /* lines on block edges; the coloured axes run through block 0,0,0 */
                int gx = ox + i, gz = oz + i;
                uint32_t cx = gx == 0 ? 0x3d6fd6 : 0x8a8a8a, cz = gz == 0 ? 0xd64545 : 0x8a8a8a;
                float bx0 = gx == 0 ? a0 * 2 : a0, bx1 = gx == 0 ? a1 * 2 : a1;
                float bz0 = gz == 0 ? a0 * 2 : a0, bz1 = gz == 0 ? a1 * 2 : a1;
                raster_line(t, &vw, v3(gx - 0.5f, FLOOR, oz + j - 0.5f), v3(gx - 0.5f, FLOOR, oz + j + 0.5f), bx0, bx1, cx);
                raster_line(t, &vw, v3(ox + j - 0.5f, FLOOR, gz - 0.5f), v3(ox + j + 0.5f, FLOOR, gz - 0.5f), bz0, bz1, cz);
            }
    }
}

static int target_alloc(Target *t, int w, int h) {
    t->w = w; t->h = h;
    t->px = malloc((size_t)w * h * 4);
    t->zb = malloc((size_t)w * h * sizeof(float));
    return t->px && t->zb;
}
static void target_free(Target *t) { free(t->px); free(t->zb); t->px = NULL; t->zb = NULL; }

/* ---------------------------------------------------------- arg helpers */

typedef struct { Str line; Str data; int has_data; } Reply;

#define ERR(...) do { sappend(&r->line, "err " __VA_ARGS__); return; } while (0)

static int parse_color(const char *s, uint32_t *out) {
    if (!strcmp(s, "none") || !strcmp(s, "transparent") || !strcmp(s, ".")) { *out = 0; return 0; }
    if (*s == '#') s++;
    size_t n = strlen(s);
    if (n != 6 && n != 8) return -1;
    uint32_t v = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return -1;
        v = v << 4 | (uint32_t)d;
    }
    *out = n == 6 ? 0xff000000u | v : (v >> 8) | (v & 255) << 24;
    return 0;
}

static void fmt_color(Str *o, uint32_t c) {
    if ((c >> 24) == 0) sappend(o, ".");
    else if ((c >> 24) == 255) sappend(o, "#%06x", c & 0xffffff);
    else sappend(o, "#%06x%02x", c & 0xffffff, c >> 24);
}

static int parse_f(const char *s, float *out) {
    char *e;
    errno = 0;
    double d = strtod(s, &e);
    if (e == s || *e || errno || !isfinite(d)) return -1;
    *out = (float)d;
    return 0;
}

static int parse_i(const char *s, int *out) {
    char *e;
    long v = strtol(s, &e, 10);
    if (e == s || *e) return -1;
    *out = (int)v;
    return 0;
}

/* remove "--name VALUE" from args; returns VALUE or NULL */
static char *take_opt(char **a, int *n, const char *name) {
    for (int i = 0; i < *n; i++)
        if (!strcmp(a[i], name)) {
            char *v = i + 1 < *n ? a[i + 1] : (char *)"";
            int drop = i + 1 < *n ? 2 : 1;
            memmove(a + i, a + i + drop, sizeof(char *) * (size_t)(*n - i - drop));
            *n -= drop;
            return v;
        }
    return NULL;
}
static int take_flag(char **a, int *n, const char *name) {
    for (int i = 0; i < *n; i++)
        if (!strcmp(a[i], name)) { memmove(a + i, a + i + 1, sizeof(char *) * (size_t)(*n - i - 1)); (*n)--; return 1; }
    return 0;
}

/* --------------------------------------------------------- listing files */

static int strp_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void walk(const char *dir, const char *rel, const char *ext, List *out) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[PATH_MAX], r[PATH_MAX];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        snprintf(r, sizeof r, "%s%s%s", rel, *rel ? "/" : "", e->d_name);
        struct stat st;
        if (stat(p, &st)) continue;
        if (S_ISDIR(st.st_mode)) walk(p, r, ext, out);
        else {
            size_t l = strlen(r), el = strlen(ext);
            if (l > el && !strcmp(r + l - el, ext)) { r[l - el] = 0; list_add(out, r); }
        }
    }
    closedir(d);
}

static int cmp_strp(const void *x, const void *y) { return strcmp(*(char *const *)x, *(char *const *)y); }
static void walk_sorted(const char *dir, const char *ext, List *out) {
    walk(dir, "", ext, out);
    if (out->n > 1) qsort(out->v, (size_t)out->n, sizeof out->v[0], cmp_strp);
}

/* every "ns:path" of a resource kind across project + vanilla; marks project ones */
static void list_resources(const char *kind, const char *ext, const char *filter, Str *o, int *count) {
    List all = {0};
    const char *roots[2] = {S.project, S.vanilla};
    for (int ri = 0; ri < 2; ri++) {
        char ad[PATH_MAX];
        snprintf(ad, sizeof ad, "%s/assets", roots[ri]);
        DIR *d = opendir(ad);
        if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.') continue;
            char kd[PATH_MAX];
            snprintf(kd, sizeof kd, "%s/%s/%s", ad, e->d_name, kind);
            List l = {0};
            walk(kd, "", ext, &l);
            for (int i = 0; i < l.n; i++) {
                char id[PATH_MAX];
                snprintf(id, sizeof id, "%s:%s%s", e->d_name, l.v[i], ri == 0 ? "\t*" : "");
                list_add(&all, id);
            }
            list_free(&l);
        }
        closedir(d);
    }
    qsort(all.v, (size_t)all.n, sizeof(char *), strp_cmp);
    *count = 0;
    for (int i = 0; i < all.n;) {
        size_t idl = strcspn(all.v[i], "\t");
        int proj = 0, k = i;
        /* "id" and "id\t*" sort next to each other: one line per id */
        while (k < all.n && strcspn(all.v[k], "\t") == idl && !strncmp(all.v[k], all.v[i], idl)) proj |= all.v[k++][idl] == '\t';
        char id[PATH_MAX];
        snprintf(id, sizeof id, "%.*s", (int)idl, all.v[i]);
        i = k;
        if (filter && !strstr(id, filter)) continue;
        sappend(o, "%s%s\n", id, proj ? "  (project)" : "");
        (*count)++;
    }
    list_free(&all);
}

/* -------------------------------------------------------------- commands */

static void cam_report(Reply *r) {
    sappend(&r->line, "ok pos %.4g %.4g %.4g rot %.4g %.4g %.4g fov %.4g target %.4g %.4g %.4g", S.cam.pos.x, S.cam.pos.y,
            S.cam.pos.z, S.cam.yaw, S.cam.pitch, S.cam.roll, S.cam.fov, S.target.x, S.target.y, S.target.z);
}

static void cmd_camera(Reply *r, char **a, int n) {
    if (n == 1) { cam_report(r); return; }
    const char *sub = a[1];
    float v[6];
    if (!strcmp(sub, "pos") || !strcmp(sub, "move") || !strcmp(sub, "lookat")) {
        if (n != 5) ERR("usage: camera %s X Y Z", sub);
        for (int i = 0; i < 3; i++) if (parse_f(a[2 + i], &v[i])) ERR("bad number: %s", a[2 + i]);
        V3 p = v3(v[0], v[1], v[2]);
        if (!strcmp(sub, "pos")) S.cam.pos = p;
        else if (!strcmp(sub, "move")) S.cam.pos = vadd(S.cam.pos, p);
        else {
            if (vlen(vsub(p, S.cam.pos)) < 1e-6f) ERR("lookat target equals camera position");
            cam_lookat(&S.cam, p);
        }
    } else if (!strcmp(sub, "rot")) {
        if (n != 4 && n != 5) ERR("usage: camera rot YAW PITCH [ROLL]");
        for (int i = 0; i < n - 2; i++) if (parse_f(a[2 + i], &v[i])) ERR("bad number: %s", a[2 + i]);
        S.cam.yaw = wrap180(v[0]); S.cam.pitch = v[1]; S.cam.roll = n == 5 ? wrap180(v[2]) : 0;
    } else if (!strcmp(sub, "set")) {
        if (n != 7 && n != 8) ERR("usage: camera set X Y Z YAW PITCH [ROLL]");
        for (int i = 0; i < n - 2; i++) if (parse_f(a[2 + i], &v[i])) ERR("bad number: %s", a[2 + i]);
        S.cam.pos = v3(v[0], v[1], v[2]);
        S.cam.yaw = wrap180(v[3]); S.cam.pitch = v[4]; S.cam.roll = n == 8 ? wrap180(v[5]) : 0;
    } else if (!strcmp(sub, "orbit")) {
        if (n != 5) ERR("usage: camera orbit YAW ELEV DIST");
        for (int i = 0; i < 3; i++) if (parse_f(a[2 + i], &v[i])) ERR("bad number: %s", a[2 + i]);
        if (v[2] <= 0) ERR("DIST must be > 0");
        cam_orbit(v[0], v[1], v[2]);
    } else if (!strcmp(sub, "fov")) {
        if (n != 3 || parse_f(a[2], &v[0])) ERR("usage: camera fov DEGREES");
        if (v[0] < 1 || v[0] > 170) ERR("fov must be in [1, 170]");
        S.cam.fov = v[0];
    } else if (!strcmp(sub, "reset") || !strcmp(sub, "frame")) {
        float yaw = 40, elev = 30;
        if (n == 4 && (parse_f(a[2], &yaw) || parse_f(a[3], &elev))) ERR("usage: camera frame [YAW ELEV]");
        if (n != 2 && n != 4) ERR("usage: camera frame [YAW ELEV]");
        cam_frame(yaw, elev);
    } else ERR("unknown camera command: %s", sub);
    S.dirty = 1;
    cam_report(r);
}

static void show_report(Reply *r) {
    sappend(&r->line, "ok %s, %d quads", scene_desc, nquad);
    if (scene_note.len) sappend(&r->line, "; note: %s", scene_note.buf);
}

static void cmd_show(Reply *r, char **a, int n) {
    if (n == 1) { show_report(r); return; }
    char *x = take_opt(a, &n, "--x"), *y = take_opt(a, &n, "--y");
    float vx = 0, vy = 0;
    if ((x && parse_f(x, &vx)) || (y && parse_f(y, &vy))) ERR("--x/--y take degrees");
    if (n == 2 && !strcmp(a[1], "scene")) {
        show.kind = SHOW_SCENE;
        scene_rebuild();
        show_report(r);
        return;
    }
    if (n < 3) ERR("usage: show model ID [--x DEG --y DEG] | show block NAME [PROP=VALUE ...] | show scene");
    __typeof__(show) prev = show;
    RId rid;
    if (!strcmp(a[1], "model")) {
        if (n != 3) ERR("usage: show model ID [--x DEG --y DEG]");
        if (rid_parse(a[2], &rid, "block")) ERR("bad id: %s", a[2]);
        show.kind = SHOW_MODEL;
        rid_str(&rid, show.id, sizeof show.id);
        show.vx = vx; show.vy = vy; show.nprops = 0;
    } else if (!strcmp(a[1], "block") || !strcmp(a[1], "item")) {
        if (rid_parse(a[2], &rid, NULL)) ERR("bad id: %s", a[2]);
        if (!strcmp(a[1], "item")) {
            /* items/NAME.json -> model; fall back to models/item/NAME */
            char path[PATH_MAX], e[200], mid[600] = "";
            if (res_find("items", &rid, ".json", path, sizeof path, NULL)) {
                J *it = json_load(path, e, sizeof e);
                J *m = jget(it, "model");
                const char *mm = jstr(jget(m, "model"));
                if (mm) snprintf(mid, sizeof mid, "%s", mm);
                json_free(it);
            }
            if (!mid[0]) snprintf(mid, sizeof mid, "%s:item/%s", rid.ns, rid.path);
            show.kind = SHOW_MODEL;
            snprintf(show.id, sizeof show.id, "%s", mid);
            show.vx = show.vy = 0; show.nprops = 0;
        } else {
            show.kind = SHOW_BLOCK;
            rid_str(&rid, show.id, sizeof show.id);
            show.nprops = 0;
            for (int i = 3; i < n; i++) {
                for (char *s = strtok(a[i], ","); s; s = strtok(NULL, ",")) {
                    char *eq = strchr(s, '=');
                    if (!eq || show.nprops == 32) ERR("properties look like facing=east");
                    *eq = 0;
                    snprintf(show.props[show.nprops].k, 64, "%s", s);
                    snprintf(show.props[show.nprops].v, 64, "%s", eq + 1);
                    show.nprops++;
                }
            }
        }
    } else ERR("usage: show model ID | show block NAME [PROP=VALUE ...] | show item NAME");
    scene_rebuild();
    if (!nquad && scene_note.len && strstr(scene_note.buf, "not found")) {
        sappend(&r->line, "err %s", scene_note.buf);
        show = prev;
        scene_rebuild();
        return;
    }
    if (prev.kind == SHOW_SCENE) cam_frame(40, 30); /* the scene camera is far off for one block */
    show_report(r);
}

static Tex *tex_arg(Reply *r, const char *id) {
    RId rid;
    if (rid_parse(id, &rid, "block")) { sappend(&r->line, "err bad texture id: %s", id); return NULL; }
    char key[600];
    rid_str(&rid, key, sizeof key);
    return tex_get(key);
}

/* frame selector: -1 all */
static int frame_arg(Reply *r, Tex *t, const char *s, int def) {
    if (!s) return def;
    if (!strcmp(s, "all")) return -1;
    int f;
    if (parse_i(s, &f) || f < 0 || f >= t->nfr) { sappend(&r->line, "err frame must be 0..%d or all", t->nfr - 1); return -2; }
    return f;
}

static uint32_t *sheet_copy(const Tex *t) {
    uint32_t *p = malloc(sizeof(uint32_t) * t->w * t->h);
    memcpy(p, t->px, sizeof(uint32_t) * t->w * t->h);
    return p;
}

static void frame_xy(const Tex *t, int f, int *ox, int *oy) {
    int per = t->w / t->fw;
    if (per < 1) per = 1;
    *ox = (f % per) * t->fw;
    *oy = (f / per) * t->fh;
}

static void tex_info(Reply *r, Tex *t) {
    sappend(&r->line, "ok %s %s %dx%d", t->id, t->src == 1 ? "project" : t->src == 2 ? "vanilla" : "missing", t->w, t->h);
    if (t->src) {
        sappend(&r->line, " frame %dx%d frames %d", t->fw, t->fh, t->nfr);
        if (t->meta[0]) {
            sappend(&r->line, " anim seq %d ticks %d%s", t->nseq, t->total, t->interp ? " interpolate" : "");
        }
        sappend(&r->line, " png %s", t->png);
    }
    if (t->err[0]) sappend(&r->line, " err %s", t->err);
}

/* Parse a texture grid payload: rows of colors; "# ..." lines or blank lines separate frames. */
static int parse_grid(const char *d, size_t n, uint32_t **out, int *w, int *h, int *frames, char *err, size_t errn) {
    Str cells = {0};
    int fw = -1, rows = 0, fr = 0, inframe = 0, frows = -1;
    const char *p = d, *end = d + n;
    uint32_t *px = NULL;
    size_t cnt = 0, cap = 0;
    while (p < end) {
        const char *e = memchr(p, '\n', (size_t)(end - p));
        if (!e) e = end;
        char line[16384];
        size_t ll = (size_t)(e - p);
        if (ll >= sizeof line) { snprintf(err, errn, "line too long"); free(px); return -1; }
        memcpy(line, p, ll);
        line[ll] = 0;
        p = e + 1;
        char *s = line;
        while (*s == ' ' || *s == '\t' || *s == '\r') s++;
        int is_row = 0;
        if (*s) {
            char first[32];
            size_t fl = strcspn(s, " \t\r,");
            uint32_t tmpc;
            if (fl < sizeof first) { memcpy(first, s, fl); first[fl] = 0; is_row = !parse_color(first, &tmpc); }
        }
        if (!is_row) {
            if (*s && *s != '#') { snprintf(err, errn, "bad row: %.40s", s); free(px); return -1; }
            {
                if (inframe) {
                    if (frows < 0) frows = rows;
                    else if (rows != frows) { snprintf(err, errn, "frame %d has %d rows, expected %d", fr, rows, frows); free(px); return -1; }
                    fr++;
                    inframe = 0;
                    rows = 0;
                }
                continue;
            }
        }
        int cols = 0;
        for (char *tok = strtok(s, " \t\r,"); tok; tok = strtok(NULL, " \t\r,")) {
            uint32_t c;
            if (parse_color(tok, &c)) { snprintf(err, errn, "bad color '%s'", tok); free(px); return -1; }
            if (cnt == cap) { cap = cap ? cap * 2 : 1024; px = realloc(px, cap * 4); }
            px[cnt++] = c;
            cols++;
        }
        if (fw < 0) fw = cols;
        else if (cols != fw) { snprintf(err, errn, "row has %d colors, expected %d", cols, fw); free(px); return -1; }
        rows++;
        inframe = 1;
    }
    if (inframe) {
        if (frows >= 0 && rows != frows) { snprintf(err, errn, "last frame has %d rows, expected %d", rows, frows); free(px); return -1; }
        if (frows < 0) frows = rows;
        fr++;
    }
    sfree(&cells);
    if (fw <= 0 || frows <= 0) { snprintf(err, errn, "no pixels"); free(px); return -1; }
    *out = px; *w = fw; *h = frows; *frames = fr;
    return 0;
}

static void emit_grid(Str *o, const Tex *t, int f) {
    int ox, oy;
    frame_xy(t, f, &ox, &oy);
    for (int y = 0; y < t->fh; y++) {
        for (int x = 0; x < t->fw; x++) {
            if (x) sputn(o, " ", 1);
            fmt_color(o, t->px[(size_t)(oy + y) * t->w + ox + x]);
        }
        sputn(o, "\n", 1);
    }
}

static void write_view(Reply *r, Tex *t, const char *path, int scale, int frame) {
    /* frames side by side, checkerboard behind transparency, texel grid when large */
    int nf = frame < 0 ? t->nfr : 1, f0 = frame < 0 ? 0 : frame, gap = nf > 1 ? scale : 0;
    int W = nf * t->fw * scale + (nf - 1) * gap, H = t->fh * scale;
    if ((long long)W * H > 64LL * 1024 * 1024) ERR("image too large; lower the scale");
    uint32_t *img = malloc(sizeof(uint32_t) * W * H);
    for (int i = 0; i < W * H; i++) img[i] = 0xff202020u;
    for (int k = 0; k < nf; k++) {
        int ox, oy;
        frame_xy(t, f0 + k, &ox, &oy);
        int bx = k * (t->fw * scale + gap);
        for (int y = 0; y < H; y++)
            for (int x = 0; x < t->fw * scale; x++) {
                int tx = x / scale, ty = y / scale;
                uint32_t c = t->px[(size_t)(oy + ty) * t->w + ox + tx];
                uint32_t chk = (((x / (scale > 4 ? scale / 2 : 4)) + (y / (scale > 4 ? scale / 2 : 4))) & 1) ? 0xff9a9a9au : 0xff6a6a6au;
                uint32_t o = blend(chk, c, (c >> 24) / 255.0f);
                if (scale >= 8 && (x % scale == 0 || y % scale == 0)) o = blend(o, 0xff000000u, 0.25f);
                img[(size_t)y * W + bx + x] = o;
            }
    }
    int rc = png_write(path, img, W, H, 0);
    free(img);
    if (rc) ERR("cannot write %s", path);
    sappend(&r->line, "ok %s %dx%d", path, W, H);
}

static void cmd_texture(Reply *r, char **a, int n, const char *payload, size_t plen) {
    if (n < 2) ERR("usage: texture list|info|get|set|view|new|copy|import|fill|rect|frames|anim ...");
    const char *sub = a[1];
    if (!strcmp(sub, "list")) {
        int count;
        r->has_data = 1;
        list_resources("textures", ".png", n > 2 ? a[2] : NULL, &r->data, &count);
        sappend(&r->line, "ok %d", count);
        return;
    }
    if (n < 3) ERR("usage: texture %s ID ...", sub);
    char *fopt = take_opt(a, &n, "--frame");
    Tex *t = tex_arg(r, a[2]);
    if (!t) return;
    char err[400] = "";
    if (!strcmp(sub, "info")) { tex_info(r, t); return; }
    if (!strcmp(sub, "delete")) {
        /* remove the project file (+ .mcmeta); a vanilla original shows again */
        RId rid; rid_parse(t->id, &rid, "block");
        char pp[PATH_MAX], mp[PATH_MAX];
        res_path(pp, sizeof pp, S.project, "textures", &rid, ".png");
        snprintf(mp, sizeof mp, "%s.mcmeta", pp);
        if (unlink(pp)) ERR("%s is not in the project", t->id);
        unlink(mp);
        tex_load(t);
        scene_rebuild();
        tex_info(r, t);
        return;
    }
    if (!strcmp(sub, "new")) {
        int w, h, frames = 1;
        uint32_t c = 0;
        char *fr = take_opt(a, &n, "--frames");
        int force = take_flag(a, &n, "--force");
        if (n < 5 || n > 6 || parse_i(a[3], &w) || parse_i(a[4], &h) || w < 1 || h < 1 || w > 4096 || h > 4096 ||
            (n == 6 && parse_color(a[5], &c)) || (fr && (parse_i(fr, &frames) || frames < 1 || frames > 1024)))
            ERR("usage: texture new ID W H [COLOR] [--frames N]");
        if (t->src == 1 && !force) ERR("%s already exists in the project", t->id);
        uint32_t *px = malloc(sizeof(uint32_t) * w * h * frames);
        for (int i = 0; i < w * h * frames; i++) px[i] = c;
        if (frames > 1) { /* MC needs a .mcmeta to treat a stacked sheet as an animation */
            RId rid; rid_parse(t->id, &rid, "block");
            char mp[PATH_MAX]; res_path(mp, sizeof mp, S.project, "textures", &rid, ".png.mcmeta");
            const char *m = "{\n  \"animation\": {\n    \"frametime\": 2\n  }\n}\n";
            if (write_file(mp, m, strlen(m))) { free(px); ERR("cannot write %s", mp); }
        }
        int rc = tex_save(t, px, w, h * frames, err, sizeof err);
        free(px);
        if (rc) ERR("%s", err);
        tex_info(r, t);
        return;
    }
    if (!strcmp(sub, "copy") || !strcmp(sub, "import")) {
        if (n < 4) ERR("usage: %s", !strcmp(sub, "copy") ? "texture copy SRC DST" : "texture import ID FILE.png [FILE.mcmeta]");
        const char *srcpng, *srcmeta;
        char sp[PATH_MAX], sm[PATH_MAX];
        if (!strcmp(sub, "copy")) {
            /* a[2] is SRC (already t), a[3] is DST */
            if (!t->src) ERR("%s", t->err);
            snprintf(sp, sizeof sp, "%s", t->png);
            snprintf(sm, sizeof sm, "%s", t->meta);
            t = tex_arg(r, a[3]);
            if (!t) return;
        } else {
            snprintf(sp, sizeof sp, "%s", a[3]);
            snprintf(sm, sizeof sm, "%s", n > 4 ? a[4] : "");
            if (!sm[0]) { char guess[PATH_MAX]; snprintf(guess, sizeof guess, "%s.mcmeta", sp); if (access(guess, R_OK) == 0) snprintf(sm, sizeof sm, "%s", guess); }
        }
        srcpng = sp; srcmeta = sm;
        int w, h;
        uint32_t *px;
        if (png_read(srcpng, &w, &h, &px, err, sizeof err)) ERR("%s", err);
        RId rid; rid_parse(t->id, &rid, "block");
        char mp[PATH_MAX]; res_path(mp, sizeof mp, S.project, "textures", &rid, ".png.mcmeta");
        if (srcmeta[0]) {
            size_t ml;
            char *md = read_file(srcmeta, &ml);
            char je[200];
            J *chk = md ? json_parse(md, ml, je, sizeof je) : NULL;
            if (!chk) { free(md); free(px); ERR("%s: %s", srcmeta, md ? je : strerror(errno)); }
            json_free(chk);
            int wr = write_file(mp, md, ml);
            free(md);
            if (wr) { free(px); ERR("cannot write %s", mp); }
        } else unlink(mp);
        int rc = tex_save(t, px, w, h, err, sizeof err);
        free(px);
        if (rc) ERR("%s", err);
        tex_info(r, t);
        return;
    }
    if (!strcmp(sub, "set")) {
        if (!payload) ERR("texture set reads the grid from stdin");
        uint32_t *g;
        int gw, gh, gf;
        if (parse_grid(payload, plen, &g, &gw, &gh, &gf, err, sizeof err)) ERR("%s", err);
        if (fopt) {
            if (!t->src) { free(g); ERR("%s", t->err); }
            int f = frame_arg(r, t, fopt, 0);
            if (f == -2) { free(g); return; }
            if (f < 0 || gf != 1 || gw != t->fw || gh != t->fh) { free(g); ERR("--frame N needs one %dx%d grid", t->fw, t->fh); }
            uint32_t *px = sheet_copy(t);
            int ox, oy;
            frame_xy(t, f, &ox, &oy);
            for (int y = 0; y < gh; y++) memcpy(px + (size_t)(oy + y) * t->w + ox, g + (size_t)y * gw, sizeof(uint32_t) * gw);
            int rc = tex_save(t, px, t->w, t->h, err, sizeof err);
            free(px); free(g);
            if (rc) ERR("%s", err);
        } else {
            /* whole texture: frames stacked vertically, like the game's sheets */
            int rc = tex_save(t, g, gw, gh * gf, err, sizeof err);
            free(g);
            if (rc) ERR("%s", err);
            if (gf > 1 && !t->meta[0]) {
                if (tex_write_meta(t, "{\n  \"animation\": {\n    \"frametime\": 2\n  }\n}\n", err, sizeof err)) ERR("%s", err);
            }
        }
        tex_info(r, t);
        return;
    }
    if (!t->src) ERR("%s", t->err);
    if (!strcmp(sub, "get")) {
        int f = frame_arg(r, t, fopt, -1);
        if (f == -2) return;
        r->has_data = 1;
        if (f >= 0) emit_grid(&r->data, t, f);
        else for (int k = 0; k < t->nfr; k++) {
            if (t->nfr > 1) sappend(&r->data, "# frame %d\n", k);
            emit_grid(&r->data, t, k);
        }
        sappend(&r->line, "ok %dx%d frames %d", t->fw, t->fh, t->nfr);
        return;
    }
    if (!strcmp(sub, "view")) {
        int scale = 16;
        char *sc = take_opt(a, &n, "--scale");
        if (sc && (parse_i(sc, &scale) || scale < 1 || scale > 64)) ERR("--scale 1..64");
        if (n != 4 || a[3][0] != '/') ERR("usage: texture view ID PATH [--scale N] [--frame N]");
        int f = frame_arg(r, t, fopt, -1);
        if (f == -2) return;
        write_view(r, t, a[3], scale, f);
        return;
    }
    if (!strcmp(sub, "fill") || !strcmp(sub, "rect")) {
        int x0 = 0, y0 = 0, x1 = t->fw - 1, y1 = t->fh - 1;
        uint32_t c;
        if (!strcmp(sub, "fill")) {
            if (n != 4 || parse_color(a[3], &c)) ERR("usage: texture fill ID COLOR [--frame N|all]");
        } else if (n != 8 || parse_i(a[3], &x0) || parse_i(a[4], &y0) || parse_i(a[5], &x1) || parse_i(a[6], &y1) || parse_color(a[7], &c))
            ERR("usage: texture rect ID X0 Y0 X1 Y1 COLOR [--frame N|all] (inclusive)");
        if (x0 > x1) { int s = x0; x0 = x1; x1 = s; }
        if (y0 > y1) { int s = y0; y0 = y1; y1 = s; }
        if (x0 < 0 || y0 < 0 || x1 >= t->fw || y1 >= t->fh) ERR("rect out of range: frame is %dx%d", t->fw, t->fh);
        int f = frame_arg(r, t, fopt, -1);
        if (f == -2) return;
        uint32_t *px = sheet_copy(t);
        for (int k = f < 0 ? 0 : f; k < (f < 0 ? t->nfr : f + 1); k++) {
            int ox, oy;
            frame_xy(t, k, &ox, &oy);
            for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) px[(size_t)(oy + y) * t->w + ox + x] = c;
        }
        int rc = tex_save(t, px, t->w, t->h, err, sizeof err);
        free(px);
        if (rc) ERR("%s", err);
        sappend(&r->line, "ok");
        return;
    }
    if (!strcmp(sub, "frames")) {
        int nf;
        if (n != 4 || parse_i(a[3], &nf) || nf < 1 || nf > 1024) ERR("usage: texture frames ID N");
        if (t->w != t->fw) ERR("only vertically stacked sheets can be resized");
        uint32_t *px = malloc(sizeof(uint32_t) * t->fw * t->fh * nf);
        for (int k = 0; k < nf; k++) {
            int src = k < t->nfr ? k : t->nfr - 1;
            int ox, oy;
            frame_xy(t, src, &ox, &oy);
            for (int y = 0; y < t->fh; y++)
                memcpy(px + (size_t)(k * t->fh + y) * t->fw, t->px + (size_t)(oy + y) * t->w + ox, sizeof(uint32_t) * t->fw);
        }
        int had_meta = t->meta[0] != 0, fh = t->fh;
        int rc = tex_save(t, px, t->fw, fh * nf, err, sizeof err);
        free(px);
        if (rc) ERR("%s", err);
        if (nf > 1 && !had_meta && tex_write_meta(t, "{\n  \"animation\": {\n    \"frametime\": 2\n  }\n}\n", err, sizeof err)) ERR("%s", err);
        tex_info(r, t);
        return;
    }
    if (!strcmp(sub, "anim")) {
        /* texture anim ID            -> print the .mcmeta
         * texture anim ID -          -> replace it from stdin (payload)
         * texture anim ID none       -> remove it
         * texture anim ID KEY=VALUE.. -> frametime=N interpolate=true frames=0,1,2:5 (index:time) */
        if (n == 3 && !payload) {
            r->has_data = 1;
            if (t->meta[0]) { size_t ml; char *md = read_file(t->meta, &ml); if (md) { sputn(&r->data, md, ml); free(md); } }
            sappend(&r->line, "ok %s", t->meta[0] ? t->meta : "no .mcmeta");
            return;
        }
        if (payload) {
            char je[200];
            J *j = json_parse(payload, plen, je, sizeof je);
            if (!j) ERR("mcmeta: %s", je);
            json_free(j);
            char *copy = strndup(payload, plen);
            int rc = tex_write_meta(t, copy, err, sizeof err);
            free(copy);
            if (rc) ERR("%s", err);
            tex_info(r, t);
            return;
        }
        if (n == 4 && !strcmp(a[3], "none")) {
            if (tex_write_meta(t, NULL, err, sizeof err)) ERR("%s", err);
            tex_info(r, t);
            return;
        }
        J *root = NULL;
        if (t->meta[0]) root = json_load(t->meta, NULL, 0);
        if (!root || root->t != J_OBJ) { json_free(root); root = jnew(J_OBJ); }
        J *an = jget(root, "animation");
        if (!an || an->t != J_OBJ) { an = jnew(J_OBJ); jset(root, "animation", an); }
        for (int i = 3; i < n; i++) {
            char *eq = strchr(a[i], '=');
            if (!eq) { json_free(root); ERR("expected KEY=VALUE, got %s", a[i]); }
            *eq = 0;
            const char *k = a[i], *v = eq + 1;
            if (!strcmp(k, "frametime") || !strcmp(k, "width") || !strcmp(k, "height")) {
                int iv;
                if (parse_i(v, &iv) || iv < 1) { json_free(root); ERR("%s must be a positive integer", k); }
                jset(an, k, jnew_num(iv));
            } else if (!strcmp(k, "interpolate")) {
                J *b = jnew(J_BOOL); b->num = !strcmp(v, "true") || !strcmp(v, "on") || !strcmp(v, "1");
                jset(an, k, b);
            } else if (!strcmp(k, "frames")) {
                if (!strcmp(v, "none") || !*v) { jdel(an, "frames"); continue; }
                J *arr = jnew(J_ARR);
                char buf[4096];
                snprintf(buf, sizeof buf, "%s", v);
                for (char *s = strtok(buf, ","); s; s = strtok(NULL, ",")) {
                    char *colon = strchr(s, ':');
                    int idx, tm;
                    if (colon) *colon = 0;
                    if (parse_i(s, &idx) || idx < 0 || (colon && (parse_i(colon + 1, &tm) || tm < 1))) {
                        json_free(arr); json_free(root); ERR("frames look like 0,1,2:10 (index[:ticks])");
                    }
                    if (colon) { J *o = jnew(J_OBJ); jset(o, "index", jnew_num(idx)); jset(o, "time", jnew_num(tm)); jpush(arr, o); }
                    else jpush(arr, jnew_num(idx));
                }
                jset(an, "frames", arr);
            } else { json_free(root); ERR("unknown animation key %s (frametime interpolate frames width height)", k); }
        }
        Str js = {0};
        json_write(&js, root, 0);
        sputn(&js, "\n", 1);
        json_free(root);
        int rc = tex_write_meta(t, js.buf, err, sizeof err);
        sfree(&js);
        if (rc) ERR("%s", err);
        tex_info(r, t);
        return;
    }
    ERR("unknown texture command: %s", sub);
}

static void cmd_pixel(Reply *r, char **a, int n) {
    char *fopt = take_opt(a, &n, "--frame");
    int x, y;
    if (n != 4 && n != 5) ERR("usage: pixel TEXTURE X Y [COLOR] [--frame N|all]");
    Tex *t = tex_arg(r, a[1]);
    if (!t) return;
    if (!t->src) ERR("%s", t->err);
    if (parse_i(a[2], &x) || parse_i(a[3], &y) || x < 0 || y < 0 || x >= t->fw || y >= t->fh)
        ERR("X Y must be within the %dx%d frame", t->fw, t->fh);
    int f = frame_arg(r, t, fopt, 0);
    if (f == -2) return;
    if (n == 4) {
        int ox, oy;
        frame_xy(t, f < 0 ? 0 : f, &ox, &oy);
        sappend(&r->line, "ok ");
        fmt_color(&r->line, t->px[(size_t)(oy + y) * t->w + ox + x]);
        return;
    }
    uint32_t c;
    if (parse_color(a[4], &c)) ERR("bad color: %s", a[4]);
    uint32_t *px = sheet_copy(t);
    for (int k = f < 0 ? 0 : f; k < (f < 0 ? t->nfr : f + 1); k++) {
        int ox, oy;
        frame_xy(t, k, &ox, &oy);
        px[(size_t)(oy + y) * t->w + ox + x] = c;
    }
    char err[400];
    int rc = tex_save(t, px, t->w, t->h, err, sizeof err);
    free(px);
    if (rc) ERR("%s", err);
    sappend(&r->line, "ok");
}

/* texture variables a model needs that its chain does not define */
static void collect_refs(const J *j, List *refs) {
    if (!j) return;
    if (j->t == J_STR && j->str[0] == '#') {
        for (int i = 0; i < refs->n; i++) if (!strcmp(refs->v[i], j->str + 1)) return;
        list_add(refs, j->str + 1);
        return;
    }
    for (int i = 0; i < j->n; i++) collect_refs(j->items[i], refs);
}

static void model_vars(Str *o, const char *id, int *missing) {
    RModel m;
    resolve_model(id, &m, NULL);
    List refs = {0};
    J *faces_only = m.elements;
    collect_refs(faces_only, &refs);
    for (int i = 0; i < m.textures->n; i++) {
        int seen = 0;
        for (int k = 0; k < refs.n; k++) if (!strcmp(refs.v[k], m.textures->keys[i])) seen = 1;
        if (!seen) list_add(&refs, m.textures->keys[i]);
    }
    *missing = 0;
    for (int i = 0; i < refs.n; i++) {
        char hash[200];
        snprintf(hash, sizeof hash, "#%s", refs.v[i]);
        const char *res = resolve_ref(m.textures, hash);
        if (!res) (*missing)++;
        sappend(o, "%s\t%s\n", refs.v[i], res ? res : "MISSING");
    }
    list_free(&refs);
    rmodel_free(&m);
}

static int model_write(const char *id, const J *j, char *err, size_t errn) {
    RId rid;
    if (rid_parse(id, &rid, "block")) { snprintf(err, errn, "bad id %s", id); return -1; }
    char p[PATH_MAX];
    res_path(p, sizeof p, S.project, "models", &rid, ".json");
    Str s = {0};
    json_write(&s, j, 0);
    sputn(&s, "\n", 1);
    int rc = write_file(p, s.buf, s.len);
    sfree(&s);
    if (rc) { snprintf(err, errn, "cannot write %s: %s", p, strerror(errno)); return -1; }
    S.dirty = 1;
    return 0;
}

/* presets: vanilla templates other models use as parents */
static void list_presets(Str *o, const char *filter) {
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/assets/minecraft/models", S.vanilla);
    List l = {0};
    walk(dir, "", ".json", &l);
    typedef struct { char id[300]; int uses; } PC;
    PC *pc = NULL;
    int npc = 0;
    for (int i = 0; i < l.n; i++) {
        char p[PATH_MAX];
        snprintf(p, sizeof p, "%s/%s.json", dir, l.v[i]);
        J *j = json_load(p, NULL, 0);
        const char *par = jstr(jget(j, "parent"));
        if (par && strncmp(par, "builtin/", 8) && !strstr(par, ":builtin/")) {
            RId r;
            char key[600];
            if (!rid_parse(par, &r, "block")) {
                rid_str(&r, key, sizeof key);
                int k;
                for (k = 0; k < npc && strcmp(pc[k].id, key); k++) {}
                if (k == npc) { pc = realloc(pc, sizeof(PC) * (npc + 1)); snprintf(pc[npc].id, sizeof pc[npc].id, "%s", key); pc[npc++].uses = 0; }
                pc[k].uses++;
            }
        }
        json_free(j);
    }
    list_free(&l);
    for (int i = 0; i < npc; i++)
        for (int k = i + 1; k < npc; k++)
            if (pc[k].uses > pc[i].uses || (pc[k].uses == pc[i].uses && strcmp(pc[k].id, pc[i].id) < 0)) { PC s = pc[i]; pc[i] = pc[k]; pc[k] = s; }
    for (int i = 0; i < npc; i++) {
        if (pc[i].uses < 2 || (filter && !strstr(pc[i].id, filter))) continue;
        if (!strncmp(pc[i].id, "minecraft:block/block", 22) && !pc[i].id[21]) continue;
        Str v = {0};
        int miss;
        sputn(&v, "", 0);
        model_vars(&v, pc[i].id, &miss);
        /* only the variables a child must fill in: chain ends of unresolved refs */
        Str need = {0};
        sputn(&need, "", 0);
        RModel pm;
        resolve_model(pc[i].id, &pm, NULL);
        if (pm.generated) sappend(&need, "layer0");
        for (char *line = strtok(v.buf, "\n"); line; line = strtok(NULL, "\n")) {
            char *tab = strchr(line, '\t');
            if (!tab || strcmp(tab + 1, "MISSING")) continue;
            *tab = 0;
            const char *leaf = line;
            for (int g = 0; g < 32; g++) {
                const char *nx = jstr(jget(pm.textures, leaf));
                if (!nx || nx[0] != '#') break;
                leaf = nx + 1;
            }
            char pat[200];
            snprintf(pat, sizeof pat, " %s ", leaf);
            Str chk = {0};
            sappend(&chk, " %s ", need.buf);
            if (!strstr(chk.buf, pat)) sappend(&need, "%s%s", need.len ? " " : "", leaf);
            sfree(&chk);
        }
        rmodel_free(&pm);
        sappend(o, "%-48s uses %-4d needs: %s\n", pc[i].id, pc[i].uses, need.len ? need.buf : "-");
        sfree(&v); sfree(&need);
    }
    free(pc);
}

static void cmd_model(Reply *r, char **a, int n, const char *payload, size_t plen) {
    if (n < 2) ERR("usage: model list|presets|get|set|new|texture|vars ...");
    const char *sub = a[1];
    char err[400] = "";
    if (!strcmp(sub, "list")) {
        int count;
        r->has_data = 1;
        list_resources("models", ".json", n > 2 ? a[2] : NULL, &r->data, &count);
        sappend(&r->line, "ok %d", count);
        return;
    }
    if (!strcmp(sub, "presets")) {
        r->has_data = 1;
        list_presets(&r->data, n > 2 ? a[2] : NULL);
        sappend(&r->line, "ok");
        return;
    }
    if (n < 3) ERR("usage: model %s ID ...", sub);
    RId rid;
    char id[600];
    if (rid_parse(a[2], &rid, "block")) ERR("bad model id %s", a[2]);
    rid_str(&rid, id, sizeof id);
    if (!strcmp(sub, "get")) {
        int resolved = take_flag(a, &n, "--resolved");
        r->has_data = 1;
        if (resolved) {
            RModel m;
            if (resolve_model(id, &m, NULL)) { rmodel_free(&m); ERR("%s", m.err); }
            J *o = jnew(J_OBJ);
            if (m.generated) jset(o, "parent", jnew_str("builtin/generated"));
            jset(o, "textures", jclone(m.textures));
            if (m.elements) jset(o, "elements", jclone(m.elements));
            json_write(&r->data, o, 0);
            sputn(&r->data, "\n", 1);
            json_free(o);
            sappend(&r->line, "ok chain %s", m.chain);
            rmodel_free(&m);
        } else {
            char p[PATH_MAX];
            int src = res_find("models", &rid, ".json", p, sizeof p, NULL);
            if (!src) ERR("model %s not found", id);
            size_t l;
            char *d = read_file(p, &l);
            if (!d) ERR("%s: %s", p, strerror(errno));
            sputn(&r->data, d, l);
            free(d);
            sappend(&r->line, "ok %s %s", src == 1 ? "project" : "vanilla", p);
        }
        return;
    }
    if (!strcmp(sub, "delete")) {
        char p[PATH_MAX];
        res_path(p, sizeof p, S.project, "models", &rid, ".json");
        if (unlink(p)) ERR("%s is not in the project", id);
        scene_rebuild();
        sappend(&r->line, "ok deleted %s", p);
        return;
    }
    if (!strcmp(sub, "vars")) {
        int miss;
        r->has_data = 1;
        model_vars(&r->data, id, &miss);
        sappend(&r->line, "ok %d missing", miss);
        return;
    }
    if (!strcmp(sub, "set")) {
        if (!payload) ERR("model set reads the model JSON from stdin");
        char je[200];
        J *j = json_parse(payload, plen, je, sizeof je);
        if (!j) ERR("model JSON: %s", je);
        if (j->t != J_OBJ) { json_free(j); ERR("model JSON must be an object"); }
        json_free(j);
        char p[PATH_MAX];
        res_path(p, sizeof p, S.project, "models", &rid, ".json");
        if (write_file(p, payload, plen)) ERR("cannot write %s", p);
        S.dirty = 1;
    } else if (!strcmp(sub, "new")) {
        /* model new ID PARENT [VAR=TEXTURE ...] */
        int force = take_flag(a, &n, "--force");
        if (n < 4) ERR("usage: model new ID PARENT [VAR=TEXTURE ...] [--force]");
        char p[PATH_MAX];
        res_path(p, sizeof p, S.project, "models", &rid, ".json");
        if (access(p, F_OK) == 0 && !force) ERR("%s already exists (use model set/texture, or --force)", id);
        J *j = jnew(J_OBJ);
        jset(j, "parent", jnew_str(a[3]));
        J *tx = jnew(J_OBJ);
        for (int i = 4; i < n; i++) {
            char *eq = strchr(a[i], '=');
            if (!eq) { json_free(j); json_free(tx); ERR("expected VAR=TEXTURE, got %s", a[i]); }
            *eq = 0;
            jset(tx, a[i], jnew_str(eq + 1));
        }
        if (tx->n) jset(j, "textures", tx); else json_free(tx);
        int rc = model_write(id, j, err, sizeof err);
        json_free(j);
        if (rc) ERR("%s", err);
    } else if (!strcmp(sub, "texture")) {
        /* model texture ID VAR=TEXTURE ... (copy-on-write for vanilla models) */
        if (n < 4) ERR("usage: model texture ID VAR=TEXTURE ...");
        char p[PATH_MAX];
        if (!res_find("models", &rid, ".json", p, sizeof p, NULL)) ERR("model %s not found", id);
        J *j = json_load(p, err, sizeof err);
        if (!j) ERR("%s", err);
        J *tx = jget(j, "textures");
        if (!tx) { tx = jnew(J_OBJ); jset(j, "textures", tx); }
        for (int i = 3; i < n; i++) {
            char *eq = strchr(a[i], '=');
            if (!eq) { json_free(j); ERR("expected VAR=TEXTURE, got %s", a[i]); }
            *eq = 0;
            if (!eq[1]) jdel(tx, a[i]); else jset(tx, a[i], jnew_str(eq + 1));
        }
        int rc = model_write(id, j, err, sizeof err);
        json_free(j);
        if (rc) ERR("%s", err);
    } else ERR("unknown model command: %s", sub);
    /* show what we just touched */
    show.kind = SHOW_MODEL;
    snprintf(show.id, sizeof show.id, "%s", id);
    show.vx = show.vy = 0;
    scene_rebuild();
    int miss;
    Str v = {0};
    sputn(&v, "", 0);
    model_vars(&v, id, &miss);
    sfree(&v);
    sappend(&r->line, "ok %s, %d quads, %d missing texture variable%s", id, nquad, miss, miss == 1 ? "" : "s");
    if (scene_note.len) sappend(&r->line, "; note: %s", scene_note.buf);
}

/* -------------------------------------------------------------- export */

static void log_once(Str *log, const char *path) {
    char pat[PATH_MAX + 2];
    snprintf(pat, sizeof pat, "%s\n", path);
    for (const char *q = log->buf; q && (q = strstr(q, pat)); q++) if (q == log->buf || q[-1] == '\n') return;
    sappend(log, "%s", pat);
}

static int copy_file(const char *src, const char *dst) {
    size_t n;
    char *d = read_file(src, &n);
    if (!d) return -1;
    int rc = write_file(dst, d, n);
    free(d);
    return rc;
}

/* copy a model, its project-side parents and every project texture they use */
static void export_deps(const char *id, const char *dir, Str *log, int depth) {
    if (depth > 32 || !strcmp(dir, S.project)) return;
    RId rid;
    if (rid_parse(id, &rid, "block")) return;
    char p[PATH_MAX], d[PATH_MAX];
    if (res_find("models", &rid, ".json", p, sizeof p, NULL) != 1) return;
    res_path(d, sizeof d, dir, "models", &rid, ".json");
    if (!copy_file(p, d)) log_once(log, d);
    J *j = json_load(p, NULL, 0);
    J *tx = jget(j, "textures");
    for (int i = 0; tx && i < tx->n; i++) {
        const char *v = jstr(tx->items[i]);
        if (!v || v[0] == '#') continue;
        RId tr;
        char tp[PATH_MAX], td[PATH_MAX];
        if (rid_parse(v, &tr, "block") || res_find("textures", &tr, ".png", tp, sizeof tp, NULL) != 1) continue;
        res_path(td, sizeof td, dir, "textures", &tr, ".png");
        if (!copy_file(tp, td)) log_once(log, td);
        char mp[PATH_MAX], md[PATH_MAX];
        snprintf(mp, sizeof mp, "%s.mcmeta", tp);
        snprintf(md, sizeof md, "%s.mcmeta", td);
        if (access(mp, R_OK) == 0 && !copy_file(mp, md)) log_once(log, md);
    }
    const char *par = jstr(jget(j, "parent"));
    if (par) export_deps(par, dir, log, depth + 1);
    json_free(j);
}

static void cmd_export(Reply *r, char **a, int n) {
    /* export MODEL_ID [DIR] [--like VANILLA_BLOCK] [--name BLOCK] */
    char *like = take_opt(a, &n, "--like"), *bname = take_opt(a, &n, "--name");
    if (n < 2 || n > 3) ERR("usage: export MODEL_ID [DIR] [--like VANILLA_BLOCK] [--name BLOCK]");
    const char *dir = n == 3 ? a[2] : S.project;
    if (dir[0] != '/') ERR("DIR must be absolute");
    RId rid;
    if (rid_parse(a[1], &rid, "block")) ERR("bad model id %s", a[1]);
    char id[600], p[PATH_MAX], err[400];
    rid_str(&rid, id, sizeof id);
    if (!res_find("models", &rid, ".json", p, sizeof p, NULL)) ERR("model %s not found", id);
    const char *base = strrchr(rid.path, '/');
    base = base ? base + 1 : rid.path;
    char name[256];
    snprintf(name, sizeof name, "%s", bname ? bname : base);
    RId brid;
    snprintf(brid.ns, sizeof brid.ns, "%s", rid.ns);
    snprintf(brid.path, sizeof brid.path, "%s", name);
    r->has_data = 1;
    Str *log = &r->data;
    char bsp[PATH_MAX], itp[PATH_MAX];
    res_path(bsp, sizeof bsp, dir, "blockstates", &brid, ".json");
    res_path(itp, sizeof itp, dir, "items", &brid, ".json");
    J *bs = NULL;
    if (like) {
        /* reuse a vanilla block's blockstate; its models named after that block are
         * renamed after ours and created (parent + our textures) when missing */
        RId lr;
        char lp[PATH_MAX], lid[300];
        if (rid_parse(like, &lr, NULL)) ERR("bad block %s", like);
        if (!res_find("blockstates", &lr, ".json", lp, sizeof lp, NULL)) ERR("blockstate %s not found", like);
        snprintf(lid, sizeof lid, "%s", lr.path);
        bs = json_load(lp, err, sizeof err);
        if (!bs) ERR("%s", err);
        RModel ours;
        resolve_model(id, &ours, NULL);
        J *ourtex = jclone(ours.textures);
        rmodel_free(&ours);
        /* walk every "model" string */
        J *stack[4096];
        int sp = 0;
        stack[sp++] = bs;
        while (sp) {
            J *j = stack[--sp];
            for (int i = 0; i < j->n; i++) {
                J *it = j->items[i];
                if (j->t == J_OBJ && !strcmp(j->keys[i], "model") && it->t == J_STR) {
                    RId mr;
                    if (rid_parse(it->str, &mr, "block")) continue;
                    char *hit = strstr(mr.path, lid);
                    if (!hit) continue; /* shared vanilla model: keep */
                    char np[600];
                    snprintf(np, sizeof np, "%s:%.*s%s%s", rid.ns, (int)(hit - mr.path), mr.path, name, hit + strlen(lid));
                    RId nr;
                    rid_parse(np, &nr, "block");
                    char existing[PATH_MAX];
                    if (!res_find("models", &nr, ".json", existing, sizeof existing, NULL)) {
                        char vp[PATH_MAX];
                        J *nm = jnew(J_OBJ);
                        J *vm = res_find("models", &mr, ".json", vp, sizeof vp, NULL) ? json_load(vp, NULL, 0) : NULL;
                        const char *vpar = jstr(jget(vm, "parent"));
                        /* vanilla model with its own elements: inherit it; else inherit its template */
                        char mrid[600];
                        rid_str(&mr, mrid, sizeof mrid);
                        jset(nm, "parent", jnew_str(jget(vm, "elements") || !vpar ? mrid : vpar));
                        jset(nm, "textures", jclone(ourtex));
                        if (model_write(np, nm, err, sizeof err) == 0) {
                            res_path(existing, sizeof existing, S.project, "models", &nr, ".json");
                            sappend(log, "%s\n", existing);
                        }
                        json_free(nm); json_free(vm);
                    }
                    free(it->str);
                    it->str = strdup(np);
                } else if ((it->t == J_OBJ || it->t == J_ARR) && sp < 4096) stack[sp++] = it;
            }
        }
        json_free(ourtex);
    } else {
        bs = jnew(J_OBJ);
        J *vars = jnew(J_OBJ), *v = jnew(J_OBJ);
        jset(v, "model", jnew_str(id));
        jset(vars, "", v);
        jset(bs, "variants", vars);
    }
    Str s = {0};
    json_write(&s, bs, 0);
    sputn(&s, "\n", 1);
    json_free(bs);
    if (write_file(bsp, s.buf, s.len)) { sfree(&s); ERR("cannot write %s", bsp); }
    sappend(log, "%s\n", bsp);
    sfree(&s);
    J *it = jnew(J_OBJ), *m = jnew(J_OBJ);
    jset(m, "type", jnew_str("minecraft:model"));
    jset(m, "model", jnew_str(id));
    jset(it, "model", m);
    json_write(&s, it, 0);
    sputn(&s, "\n", 1);
    json_free(it);
    if (write_file(itp, s.buf, s.len)) { sfree(&s); ERR("cannot write %s", itp); }
    sappend(log, "%s\n", itp);
    sfree(&s);
    export_deps(id, dir, log, 0);
    if (like) {
        /* the renamed sibling models too */
        J *b2 = json_load(bsp, NULL, 0);
        J *stack[4096];
        int sp = 0;
        if (b2) stack[sp++] = b2;
        while (sp) {
            J *j = stack[--sp];
            for (int i = 0; i < j->n; i++) {
                J *x = j->items[i];
                if (j->t == J_OBJ && !strcmp(j->keys[i], "model") && x->t == J_STR) export_deps(x->str, dir, log, 0);
                else if ((x->t == J_OBJ || x->t == J_ARR) && sp < 4096) stack[sp++] = x;
            }
        }
        json_free(b2);
    }
    sappend(&r->line, "ok block %s:%s", brid.ns, name);
}

/* --------------------------------------------------------------- dispatch */

static int on_off(const char *s) { return !strcmp(s, "on") ? 1 : !strcmp(s, "off") ? 0 : -1; }

/* ---------------------------------------------------------------- scene */

static void place_put(const Place *pl) {
    for (int i = 0; i < nplaces; i++)
        if (places[i].x == pl->x && places[i].y == pl->y && places[i].z == pl->z) { places[i] = *pl; return; }
    if (nplaces == capplaces) { capplaces = capplaces ? capplaces * 2 : 64; places = realloc(places, sizeof(Place) * capplaces); }
    places[nplaces++] = *pl;
}

static int scene_tail(Reply *r, char **a, int n, Place *pl) {
    /* a[0] = block|model, a[1] = ID, then props / --x --y --light */
    char *x = take_opt(a, &n, "--x"), *y = take_opt(a, &n, "--y"), *li = take_opt(a, &n, "--light");
    memset(pl, 0, sizeof *pl);
    if ((x && parse_f(x, &pl->vx)) || (y && parse_f(y, &pl->vy))) { sappend(&r->line, "err --x/--y take degrees"); return -1; }
    if (li && (parse_i(li, &pl->light) || pl->light < 0 || pl->light > 15)) { sappend(&r->line, "err --light takes 0..15"); return -1; }
    if (n < 2 || (strcmp(a[0], "block") && strcmp(a[0], "model"))) { sappend(&r->line, "err expected: block NAME [PROP=VALUE ...] | model ID [--x DEG --y DEG]  [--light N]"); return -1; }
    RId rid;
    pl->is_block = !strcmp(a[0], "block");
    if (rid_parse(a[1], &rid, pl->is_block ? NULL : "block")) { sappend(&r->line, "err bad id: %s", a[1]); return -1; }
    rid_str(&rid, pl->id, sizeof pl->id);
    if (pl->is_block) {
        char path[PATH_MAX];
        if (!res_find("blockstates", &rid, ".json", path, sizeof path, NULL)) { sappend(&r->line, "err blockstate %s not found", a[1]); return -1; }
    }
    for (int i = 2; i < n; i++) {
        if (!pl->is_block) { sappend(&r->line, "err models take no properties (use --x/--y)"); return -1; }
        for (char *t = strtok(a[i], ","); t; t = strtok(NULL, ",")) {
            char *eq = strchr(t, '=');
            if (!eq || pl->nprops == 16) { sappend(&r->line, "err properties look like facing=east"); return -1; }
            *eq = 0;
            snprintf(pl->props[pl->nprops].k, 64, "%s", t);
            snprintf(pl->props[pl->nprops].v, 64, "%s", eq + 1);
            pl->nprops++;
        }
    }
    return 0;
}

static void scene_list(Str *o) {
    for (int i = 0; i < nplaces; i++) {
        Place *pl = &places[i];
        sappend(o, "add %d %d %d %s %s", pl->x, pl->y, pl->z, pl->is_block ? "block" : "model", pl->id);
        for (int k = 0; k < pl->nprops; k++) sappend(o, "%s%s=%s", k ? "," : " ", pl->props[k].k, pl->props[k].v);
        if (pl->vx) sappend(o, " --x %g", pl->vx);
        if (pl->vy) sappend(o, " --y %g", pl->vy);
        if (pl->light) sappend(o, " --light %d", pl->light);
        sappend(o, "\n");
    }
}

/* one scene sub-command; returns 0 on success (error already in r->line otherwise) */
static int scene_op(Reply *r, char **a, int n) {
    int v[6];
    if (n >= 1 && !strcmp(a[0], "add")) {
        if (n < 6) { sappend(&r->line, "err usage: scene add X Y Z block NAME [PROP=VALUE ...] [--light N] | model ID [--x D --y D]"); return -1; }
        for (int i = 0; i < 3; i++) if (parse_i(a[1 + i], &v[i])) { sappend(&r->line, "err X Y Z are block coordinates: %s", a[1 + i]); return -1; }
        Place pl;
        if (scene_tail(r, a + 4, n - 4, &pl)) return -1;
        pl.x = v[0]; pl.y = v[1]; pl.z = v[2];
        place_put(&pl);
    } else if (n >= 1 && !strcmp(a[0], "fill")) {
        if (n < 9) { sappend(&r->line, "err usage: scene fill X1 Y1 Z1 X2 Y2 Z2 block NAME [PROP=VALUE ...] | model ID ..."); return -1; }
        for (int i = 0; i < 6; i++) if (parse_i(a[1 + i], &v[i])) { sappend(&r->line, "err bad coordinate: %s", a[1 + i]); return -1; }
        int lo[3], hi[3];
        for (int k = 0; k < 3; k++) { lo[k] = v[k] < v[k + 3] ? v[k] : v[k + 3]; hi[k] = v[k] < v[k + 3] ? v[k + 3] : v[k]; }
        long long cnt = (long long)(hi[0] - lo[0] + 1) * (hi[1] - lo[1] + 1) * (hi[2] - lo[2] + 1);
        if (cnt > 65536) { sappend(&r->line, "err fill of %lld blocks; max 65536", cnt); return -1; }
        Place pl;
        if (scene_tail(r, a + 7, n - 7, &pl)) return -1;
        int w = 0;
        for (int i = 0; i < nplaces; i++) {
            Place *q = &places[i];
            if (q->x >= lo[0] && q->x <= hi[0] && q->y >= lo[1] && q->y <= hi[1] && q->z >= lo[2] && q->z <= hi[2]) continue;
            places[w++] = *q;
        }
        nplaces = w;
        for (int y = lo[1]; y <= hi[1]; y++)
            for (int z = lo[2]; z <= hi[2]; z++)
                for (int x = lo[0]; x <= hi[0]; x++) {
                    if (nplaces == capplaces) { capplaces = capplaces ? capplaces * 2 : 64; places = realloc(places, sizeof(Place) * capplaces); }
                    pl.x = x; pl.y = y; pl.z = z;
                    places[nplaces++] = pl;
                }
    } else if (n >= 1 && !strcmp(a[0], "remove")) {
        if (n != 4 && n != 7) { sappend(&r->line, "err usage: scene remove X Y Z [X2 Y2 Z2]"); return -1; }
        for (int i = 0; i < n - 1; i++) if (parse_i(a[1 + i], &v[i])) { sappend(&r->line, "err bad coordinate: %s", a[1 + i]); return -1; }
        if (n == 4) { v[3] = v[0]; v[4] = v[1]; v[5] = v[2]; }
        int w = 0;
        for (int i = 0; i < nplaces; i++) {
            Place *q = &places[i];
            int in = 1;
            int c[3] = {q->x, q->y, q->z};
            for (int k = 0; k < 3; k++) {
                int lo = v[k] < v[k + 3] ? v[k] : v[k + 3], hi = v[k] < v[k + 3] ? v[k + 3] : v[k];
                if (c[k] < lo || c[k] > hi) in = 0;
            }
            if (!in) places[w++] = *q;
        }
        nplaces = w;
    } else if (n == 1 && !strcmp(a[0], "clear")) {
        nplaces = 0;
    } else {
        sappend(&r->line, "err usage: scene add|fill|remove|clear|list|load|save (cube -h)");
        return -1;
    }
    return 0;
}

static void scene_report(Reply *r) {
    sappend(&r->line, "ok %d placement%s, %d quads", nplaces, nplaces == 1 ? "" : "s", nquad);
    if (nplaces) sappend(&r->line, ", centre %.3g %.3g %.3g", S.target.x, S.target.y, S.target.z);
    if (scene_note.len) sappend(&r->line, "; note: %s", scene_note.buf);
}

static void cmd_scene(Reply *r, char **a, int n, const char *payload, size_t plen) {
    if (n == 1 || (n == 2 && !strcmp(a[1], "list"))) {
        r->has_data = 1;
        scene_list(&r->data);
        sappend(&r->line, "ok %d placement%s", nplaces, nplaces == 1 ? "" : "s");
        return;
    }
    if (n >= 2 && !strcmp(a[1], "commands")) {
        char *drop = take_opt(a, &n, "--drop");
        if (n != 2) ERR("usage: scene commands [--drop PROP,...]");
        char dl[1024] = ",";
        if (drop) snprintf(dl, sizeof dl, ",%s,", drop);
        r->has_data = 1;
        int skipped = 0;
        for (int i = 0; i < nplaces; i++) {
            Place *pl = &places[i];
            if (!pl->is_block) { skipped++; sappend(&r->data, "# model %s at %d %d %d has no block\n", pl->id, pl->x, pl->y, pl->z); continue; }
            sappend(&r->data, "/setblock ~%d ~%d ~%d %s", pl->x, pl->y, pl->z, pl->id);
            int k2 = 0;
            for (int k = 0; k < pl->nprops; k++) {
                char key[80];
                snprintf(key, sizeof key, ",%s,", pl->props[k].k);
                if (strstr(dl, key)) continue;
                sappend(&r->data, "%s%s=%s", k2++ ? "," : "[", pl->props[k].k, pl->props[k].v);
            }
            sappend(&r->data, "%s\n", k2 ? "]" : "");
        }
        sappend(&r->line, "ok %d command%s", nplaces - skipped, nplaces - skipped == 1 ? "" : "s");
        if (skipped) sappend(&r->line, "; %d model placement%s skipped (models are not blocks)", skipped, skipped == 1 ? "" : "s");
        return;
    }
    if (n == 3 && !strcmp(a[1], "save")) {
        if (a[2][0] != '/') ERR("PATH must be absolute");
        Str o = {0};
        sputn(&o, "", 0);
        scene_list(&o);
        int rc = mkdirs_for(a[2]) || write_file(a[2], o.buf, o.len);
        sfree(&o);
        if (rc) ERR("cannot write %s", a[2]);
        sappend(&r->line, "ok %s, %d placements", a[2], nplaces);
        return;
    }
    Place *saved = NULL;
    int nsaved = nplaces;
    if (nplaces) { saved = malloc(sizeof(Place) * nplaces); memcpy(saved, places, sizeof(Place) * nplaces); }
    int fail = 0;
    if (n >= 2 && !strcmp(a[1], "load")) {
        /* payload (or file): one sub-command per line ("add ...", "fill ..."), '#' comments; replaces the scene */
        char *buf = NULL;
        size_t len = 0;
        if (n == 3) {
            if (a[2][0] != '/') { free(saved); ERR("PATH must be absolute"); }
            buf = read_file(a[2], &len);
            if (!buf) { free(saved); ERR("cannot read %s", a[2]); }
        } else if (n == 2 && payload) {
            buf = malloc(plen + 1); memcpy(buf, payload, plen); buf[plen] = 0; len = plen;
        } else { free(saved); ERR("usage: scene load PATH | scene load <<N (payload)"); }
        nplaces = 0;
        int lineno = 0;
        for (char *ln = buf, *nx; ln && *ln && !fail; ln = nx) {
            nx = strchr(ln, '\n');
            if (nx) *nx++ = 0;
            lineno++;
            char *h = strchr(ln, '#');
            if (h) *h = 0;
            char *t[128];
            int tn = 0;
            for (char *p = strtok(ln, " \t\r"); p && tn < 128; p = strtok(NULL, " \t\r")) t[tn++] = p;
            if (!tn) continue;
            if (!strcmp(t[0], "scene")) { memmove(t, t + 1, sizeof(char *) * (size_t)--tn); if (!tn) continue; }
            if (scene_op(r, t, tn)) {
                fail = 1;
                Str m = {0};
                sappend(&m, "line %d: %s", lineno, r->line.buf + (strncmp(r->line.buf, "err ", 4) ? 0 : 4));
                r->line.len = 0;
                sappend(&r->line, "err %s", m.buf);
                sfree(&m);
            }
        }
        free(buf);
    } else fail = scene_op(r, a + 1, n - 1) != 0;
    if (fail) {
        nplaces = nsaved;
        if (nsaved) memcpy(places, saved, sizeof(Place) * nsaved);
        free(saved);
        return;
    }
    free(saved);
    show.kind = SHOW_SCENE;
    scene_rebuild();
    scene_report(r);
}

static void cmd_light(Reply *r, char **a, int n) {
    float f;
    int i;
    if (n == 2 && on_off(a[1]) >= 0) L.on = on_off(a[1]);
    else if (n == 3 && !strcmp(a[1], "sky") && !parse_i(a[2], &i) && i >= 0 && i <= 15) { L.sky = i; L.on = 1; }
    else if (n == 3 && !strcmp(a[1], "gamma") && !parse_f(a[2], &f) && f >= 0 && f <= 1) { L.gamma = f; L.on = 1; }
    else if (n == 3 && !strcmp(a[1], "ao") && on_off(a[2]) >= 0) L.ao = on_off(a[2]);
    else if (n != 1) ERR("usage: light [on|off | sky 0..15 | gamma 0..1 | ao on|off]");
    if (n > 1) { relight(); S.dirty = 1; }
    sappend(&r->line, "ok light %s sky %d gamma %g ao %s", L.on ? "on" : "off", L.sky, L.gamma, L.ao ? "on" : "off");
    if (scene_note.len && strstr(scene_note.buf, "light")) sappend(&r->line, "; note: %s", scene_note.buf);
}

/* ------------------------------------------------------------ style lint */

/* Measurable parts of the vanilla look, per texture frame (opaque pixels only):
   colours  distinct colours            vanilla 16px blocks: few (p50 ~8)
   steps    adjacent pixels that differ by a barely visible amount (|dluma| < 4): smooth gradients
   same     adjacent pixels with the same colour: flat runs / clusters
   speckle  pixels unlike all their neighbours: per-pixel noise
   contrast luma standard deviation */
enum { M_COLOURS, M_STEPS, M_SAME, M_SPECKLE, M_CONTRAST, NMET };
static const char *MET_NAME[NMET] = {"colours", "steps", "same", "speckle", "contrast"};
typedef struct { int ok, px, n; double m[NMET]; double luma; } Style;

static int u32cmp(const void *a, const void *b) { uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return x < y ? -1 : x > y; }
static double luma_of(uint32_t c) { return 0.299 * ((c >> 16) & 255) + 0.587 * ((c >> 8) & 255) + 0.114 * (c & 255); }

static Style style_of(const uint32_t *px, int stride, int w, int h) {
    Style s = {0};
    s.px = w;
    uint32_t *cols = malloc(sizeof(uint32_t) * (size_t)w * h);
    int n = 0, iso = 0, isn = 0, pairs = 0, same = 0, tiny = 0;
    double sum = 0, sum2 = 0;
#define OP(x, y) ((px[(size_t)(y) * stride + (x)] >> 24) >= 128)
#define RGB(x, y) (px[(size_t)(y) * stride + (x)] & 0xffffff)
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            if (!OP(x, y)) continue;
            uint32_t c = RGB(x, y);
            cols[n++] = c;
            double l = luma_of(c);
            sum += l; sum2 += l * l;
            int nb = 0, differ = 1;
            static const int d[4][2] = {{1, 0}, {0, 1}, {-1, 0}, {0, -1}};
            for (int k = 0; k < 4; k++) {
                int X = x + d[k][0], Y = y + d[k][1];
                if (X < 0 || Y < 0 || X >= w || Y >= h || !OP(X, Y)) continue;
                nb++;
                if (RGB(X, Y) == c) differ = 0;
                if (k < 2) {
                    pairs++;
                    if (RGB(X, Y) == c) same++;
                    else if (fabs(luma_of(RGB(X, Y)) - l) < 4) tiny++;
                }
            }
            if (nb) { isn++; iso += differ; }
        }
#undef OP
#undef RGB
    if (n >= 16) {
        qsort(cols, (size_t)n, sizeof *cols, u32cmp);
        int distinct = 0;
        for (int i = 0; i < n; i++) if (!i || cols[i] != cols[i - 1]) distinct++;
        s.ok = 1;
        s.n = n;
        s.m[M_COLOURS] = distinct;
        s.m[M_STEPS] = pairs ? (double)tiny / pairs : 0;
        s.m[M_SAME] = pairs ? (double)same / pairs : 0;
        s.m[M_SPECKLE] = isn ? (double)iso / isn : 0;
        double mean = sum / n;
        s.luma = mean;
        s.m[M_CONTRAST] = sqrt(fmax(0, sum2 / n - mean * mean));
    }
    free(cols);
    return s;
}

static Style tex_style(Tex *t) {
    int ox, oy;
    frame_xy(t, 0, &ox, &oy);
    return style_of(t->px + (size_t)oy * t->w + ox, t->w, t->fw, t->fh);
}

/* vanilla baseline: every 16px block texture (frame 0), computed once */
static struct { int n; char **name; Style *st; double p5[NMET], p50[NMET], p95[NMET]; int done; } VB;
static int dcmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
static void vanilla_baseline(void) {
    if (VB.done) return;
    VB.done = 1;
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/assets/minecraft/textures/block", S.vanilla);
    List l = {0};
    walk_sorted(dir, ".png", &l);
    VB.name = calloc((size_t)l.n + 1, sizeof(char *));
    VB.st = calloc((size_t)l.n + 1, sizeof(Style));
    for (int i = 0; i < l.n; i++) {
        char p[PATH_MAX], e[200];
        snprintf(p, sizeof p, "%s/%s.png", dir, l.v[i]);
        int w, h;
        uint32_t *px;
        if (png_read(p, &w, &h, &px, e, sizeof e)) continue;
        if (w == 16 && h >= 16) {
            Style s = style_of(px, w, 16, 16);
            if (s.ok) { VB.name[VB.n] = strdup(l.v[i]); VB.st[VB.n++] = s; }
        }
        free(px);
    }
    list_free(&l);
    if (!VB.n) return;
    double *v = malloc(sizeof(double) * VB.n);
    for (int m = 0; m < NMET; m++) {
        for (int i = 0; i < VB.n; i++) v[i] = VB.st[i].m[m];
        qsort(v, (size_t)VB.n, sizeof *v, dcmp);
        VB.p5[m] = v[(int)(0.05 * (VB.n - 1) + 0.5)];
        VB.p50[m] = v[(int)(0.50 * (VB.n - 1) + 0.5)];
        VB.p95[m] = v[(int)(0.95 * (VB.n - 1) + 0.5)];
    }
    free(v);
}

static double met_norm(int m, double v) {
    if (m == M_COLOURS) return log2(1 + v) / 2.0;
    if (m == M_CONTRAST) return v / 20.0;
    return v * 2.5;
}

static const char *met_hint(int m, int high) {
    switch (m) {
    case M_COLOURS: return high ? "too many colours: vanilla uses a small hand-picked ramp (texture quantize ID N [--palette-from TEX])" : "very few colours";
    case M_STEPS: return high ? "smooth gradient: neighbours differ by barely visible amounts; vanilla shades step in clear jumps" : "";
    case M_SAME: return high ? "large flat areas: vanilla breaks flat colour with a few darker/lighter pixels" : "no flat runs: vanilla groups same-colour pixels into small clusters and lines";
    case M_SPECKLE: return high ? "per-pixel noise: most pixels differ from every neighbour" : "";
    case M_CONTRAST: return high ? "very high contrast" : "very low contrast: looks flat at normal viewing distance";
    }
    return "";
}

/* flags = number of metrics outside vanilla p5..p95 */
static int style_flags(const Style *s, int *hi_lo) {
    int f = 0;
    for (int m = 0; m < NMET; m++) {
        hi_lo[m] = 0;
        if (!VB.n) continue;
        if (s->m[m] > VB.p95[m] + 1e-9) hi_lo[m] = 1;
        else if (s->m[m] < VB.p5[m] - 1e-9) hi_lo[m] = -1;
        /* low steps/speckle are fine; few colours is fine for flat parts (light tubes, needles) */
        if (hi_lo[m] && !(hi_lo[m] < 0 && (m == M_STEPS || m == M_SPECKLE || m == M_COLOURS))) f++;
        else hi_lo[m] = 0;
    }
    return f;
}

static void style_similar(const Style *s, Str *o, int k) {
    int best[8];
    double bd[8];
    int nb = 0;
    for (int i = 0; i < VB.n; i++) {
        double d = 0;
        for (int m = 0; m < NMET; m++) { double x = met_norm(m, s->m[m]) - met_norm(m, VB.st[i].m[m]); d += x * x; }
        d += pow((s->luma - VB.st[i].luma) / 60.0, 2);
        if (nb == k && d >= bd[k - 1]) continue;
        int j = nb < k ? nb++ : k - 1;
        while (j > 0 && bd[j - 1] > d) { bd[j] = bd[j - 1]; best[j] = best[j - 1]; j--; }
        bd[j] = d; best[j] = i;
    }
    for (int i = 0; i < nb; i++) sappend(o, "%s%s", i ? ", " : "", VB.name[best[i]]);
}

static int style_line(Str *o, Tex *t, int verbose) {
    vanilla_baseline();
    Style s = tex_style(t);
    if (!s.ok) { sappend(o, "%-36s  (mostly transparent, skipped)\n", t->id); return 0; }
    int hl[NMET];
    int f = style_flags(&s, hl);
    int res_off = t->fw != 16 || t->fh != 16;
    sappend(o, "%-36s %s  %dpx  colours %d  steps %.2f  same %.2f  speckle %.2f  contrast %.1f%s\n", t->id,
            f + res_off == 0 ? "ok       " : f + res_off == 1 ? "check    " : "off-style", t->fw, (int)s.m[M_COLOURS], s.m[M_STEPS],
            s.m[M_SAME], s.m[M_SPECKLE], s.m[M_CONTRAST], t->src == 2 ? "  (vanilla)" : "");
    if (res_off) sappend(o, "    resolution %dx%d: block textures are 16x16 (texture resize ID 16 16)\n", t->fw, t->fh);
    for (int m = 0; m < NMET; m++)
        if (hl[m])
            sappend(o, "    %s %s (vanilla p5..p95 %.3g..%.3g, median %.3g): %s\n", MET_NAME[m], hl[m] > 0 ? "high" : "low", VB.p5[m],
                    VB.p95[m], VB.p50[m], met_hint(m, hl[m] > 0));
    if (verbose || f) {
        sappend(o, "    nearest vanilla by these numbers: ");
        style_similar(&s, o, 5);
        sappend(o, "\n");
    }
    return f + res_off;
}

/* texel density: texture pixels per block along each face axis; vanilla keeps 16 */
typedef struct { int model, elem, dir; Tex *tex; float du, dv; int n; } DIssue;

static int model_in_project(const char *id) {
    RId rid;
    char p[PATH_MAX];
    return !rid_parse(id, &rid, "block") && res_find("models", &rid, ".json", p, sizeof p, NULL) == 1;
}


static void density_scan(int all, Str *o, int *faces, int *off, Str *hist, int *hcount) {
    DIssue *iss = NULL;
    int ni = 0;
    int *inproj = calloc((size_t)built_models.n + 1, sizeof(int));
    for (int i = 0; i < built_models.n; i++) inproj[i] = all || model_in_project(built_models.v[i]);
    for (int i = 0; i < nquad; i++) {
        Quad *q = &quads[i];
        if (!q->lint || !inproj[q->model] || q->tex == &missing_tex) continue;
        float du = q->ext[0] > 0.05f ? q->span[0] * q->tex->fw / q->ext[0] : -1;
        float dv = q->ext[1] > 0.05f ? q->span[1] * q->tex->fh / q->ext[1] : -1;
        if (du < 0 && dv < 0) continue;
        (*faces)++;
        float dd[2] = {du, dv};
        for (int k = 0; k < 2; k++) {
            if (dd[k] < 0) continue;
            int b = dd[k] < 6 ? 0 : dd[k] < 10 ? 1 : dd[k] < 14 ? 2 : dd[k] <= 18 ? 3 : dd[k] <= 26 ? 4 : dd[k] <= 40 ? 5 : 6;
            hcount[b]++;
        }
        int bad = 0;
        for (int k = 0; k < 2; k++) if (dd[k] >= 0 && (dd[k] < 14.0f || dd[k] > 18.0f)) bad = 1;
        if (du > 0 && dv > 0 && fmaxf(du, dv) / fminf(du, dv) > 1.25f) bad = 1;
        if (!bad) continue;
        (*off)++;
        int j;
        for (j = 0; j < ni; j++)
            if (iss[j].model == q->model && iss[j].elem == q->elem && iss[j].tex == q->tex && fabsf(iss[j].du - du) < 0.05f &&
                fabsf(iss[j].dv - dv) < 0.05f) break;
        if (j == ni) {
            iss = realloc(iss, sizeof(DIssue) * (ni + 1));
            DIssue d = {q->model, q->elem, 0, q->tex, du, dv, 0};
            iss[ni++] = d;
        }
        iss[j].dir |= 1 << q->dir;
        iss[j].n++;
    }
    (void)hist;
    for (int j = 0; j < ni && j < 60; j++) {
        DIssue *d = &iss[j];
        sappend(o, "  %s element %d [", built_models.v[d->model], d->elem);
        int first = 1;
        for (int k = 0; k < 6; k++) if (d->dir >> k & 1) { sappend(o, "%s%s", first ? "" : ",", DIRN[k]); first = 0; }
        sappend(o, "] %s: ", d->tex->id);
        if (d->du >= 0) sappend(o, "%.1f", d->du); else sappend(o, "-");
        sappend(o, " x ");
        if (d->dv >= 0) sappend(o, "%.1f", d->dv); else sappend(o, "-");
        sappend(o, " px/block");
        float lo = d->du >= 0 && d->dv >= 0 ? fminf(d->du, d->dv) : fmaxf(d->du, d->dv);
        float hi = fmaxf(d->du, d->dv);
        if (hi > 18) sappend(o, " (texels %.2gx too small: uv span larger than the face)", hi / 16);
        else if (lo < 14) sappend(o, " (texels %.2gx too big: uv span smaller than the face, pixels stretched)", 16 / lo);
        else sappend(o, " (texels not square)");
        sappend(o, "\n");
    }
    if (ni > 60) sappend(o, "  ... %d more\n", ni - 60);
    free(iss);
    free(inproj);
}

static void collect_textures(int all, List *out) {
    for (int i = 0; i < nquad; i++) {
        Tex *t = quads[i].tex;
        if (t == &missing_tex || (!all && t->src != 1)) continue;
        int k;
        for (k = 0; k < out->n && strcmp(out->v[k], t->id); k++) {}
        if (k == out->n) list_add(out, t->id);
    }
}

static void cmd_lint(Reply *r, char **a, int n) {
    int all = take_flag(a, &n, "--all");
    __typeof__(show) prev = show;
    int restore = 0;
    List models = {0}, textures = {0};
    Str dens = {0}, styl = {0};
    sputn(&dens, "", 0);
    sputn(&styl, "", 0);
    int faces = 0, off = 0, hcount[7] = {0};
    const char *what = "the current view";
    if (n >= 2 && !strcmp(a[1], "texture")) {
        if (n < 3) ERR("usage: lint texture ID ...");
        for (int i = 2; i < n; i++) list_add(&textures, a[i]);
        what = NULL;
    } else if (n >= 2 && (!strcmp(a[1], "model") || !strcmp(a[1], "block"))) {
        if (n < 3) ERR("usage: lint model ID | lint block NAME [PROP=VALUE ...]");
        char line[2048] = "show";
        for (int i = 1; i < n; i++) { strncat(line, " ", sizeof line - strlen(line) - 1); strncat(line, a[i], sizeof line - strlen(line) - 1); }
        Reply tmp = {0};
        char *ta[64];
        int tn = 0;
        for (char *p = strtok(line, " "); p && tn < 64; p = strtok(NULL, " ")) ta[tn++] = p;
        restore = 1;
        cmd_show(&tmp, ta, tn);
        if (!strncmp(tmp.line.buf, "err", 3)) { sappend(&r->line, "%s", tmp.line.buf); sfree(&tmp.line); sfree(&tmp.data); show = prev; scene_rebuild(); return; }
        sfree(&tmp.line); sfree(&tmp.data);
        all = 1;
        what = a[2];
        density_scan(all, &dens, &faces, &off, NULL, hcount);
        collect_textures(all, &textures);
    } else if (n >= 2 && !strcmp(a[1], "project")) {
        /* every model and texture the project defines (optionally one namespace) */
        const char *ns = n >= 3 ? a[2] : NULL;
        char ad[PATH_MAX];
        snprintf(ad, sizeof ad, "%s/assets", S.project);
        DIR *d = opendir(ad);
        struct dirent *e;
        restore = 1;
        while (d && (e = readdir(d))) {
            if (e->d_name[0] == '.' || (ns && strcmp(ns, e->d_name))) continue;
            char kd[PATH_MAX];
            List l = {0};
            snprintf(kd, sizeof kd, "%s/%s/models", ad, e->d_name);
            walk(kd, "", ".json", &l);
            for (int i = 0; i < l.n; i++) {
                char id[PATH_MAX];
                snprintf(id, sizeof id, "%s:%s", e->d_name, l.v[i]);
                list_add(&models, id);
            }
            list_free(&l);
            snprintf(kd, sizeof kd, "%s/%s/textures", ad, e->d_name);
            walk(kd, "", ".png", &l);
            for (int i = 0; i < l.n; i++) {
                if (strncmp(l.v[i], "block/", 6) && strncmp(l.v[i], "item/", 5)) continue;
                char id[PATH_MAX];
                snprintf(id, sizeof id, "%s:%s", e->d_name, l.v[i]);
                list_add(&textures, id);
            }
            list_free(&l);
        }
        if (d) closedir(d);
        qsort(models.v, (size_t)models.n, sizeof(char *), strp_cmp);
        qsort(textures.v, (size_t)textures.n, sizeof(char *), strp_cmp);
        for (int i = 0; i < models.n; i++) {
            show.kind = SHOW_MODEL;
            snprintf(show.id, sizeof show.id, "%s", models.v[i]);
            show.vx = show.vy = 0; show.nprops = 0;
            scene_rebuild();
            /* only this model's own elements count (parents in the project are linted on their own) */
            int keep = 0;
            for (int q = 0; q < nquad; q++) if (quads[q].model == 0) quads[keep++] = quads[q];
            nquad = keep;
            density_scan(1, &dens, &faces, &off, NULL, hcount);
        }
        what = "the project";
    } else if (n == 1) {
        density_scan(all, &dens, &faces, &off, NULL, hcount);
        collect_textures(all, &textures);
    } else ERR("usage: lint [--all] | lint model ID | lint block NAME [PROPS] | lint texture ID ... | lint project [NAMESPACE]");

    int nstyle_off = 0, ntex = 0;
    for (int i = 0; i < textures.n; i++) {
        Tex *t = tex_get(textures.v[i]);
        if (t == &missing_tex || !t->src) { sappend(&styl, "%-36s  not found\n", textures.v[i]); continue; }
        ntex++;
        if (style_line(&styl, t, what == NULL) >= 2) nstyle_off++;
    }
    r->has_data = 1;
    if (what) {
        sappend(&r->data, "texel density (texture pixels per block; vanilla: 16 on every face, square texels;\n"
                          "  95%% of vanilla block faces comply, the rest are miniatures like potted plants and\n"
                          "  repeater torches, signs, tripwire)\n");
        sappend(&r->data, "  px/block  <6 %d | 6-10 %d | 10-14 %d | 14-18 %d | 18-26 %d | 26-40 %d | >40 %d   (face axes)\n", hcount[0], hcount[1],
                hcount[2], hcount[3], hcount[4], hcount[5], hcount[6]);
        if (dens.len) sappend(&r->data, "%s", dens.buf);
        else if (faces) sappend(&r->data, "  all faces within 14..18 px/block\n");
        sappend(&r->data, "\n");
    }
    if (textures.n) {
        sappend(&r->data, "texture style vs %d vanilla 16px block textures (flag = outside vanilla p5..p95)\n", VB.n);
        sappend(&r->data, "%s", styl.buf);
    }
    if (what) sappend(&r->line, "ok %s: %d/%d faces off 16 px/block; %d/%d textures off-style", what, off, faces, nstyle_off, ntex);
    else sappend(&r->line, "ok %d/%d textures off-style", nstyle_off, ntex);
    if (what && !all && !faces && nquad) sappend(&r->line, " (vanilla parts skipped; --all includes them)");
    list_free(&models);
    list_free(&textures);
    sfree(&dens);
    sfree(&styl);
    if (restore) { show = prev; scene_rebuild(); }
}

/* ------------------------------------------------- texture resize/quantize */

static uint32_t *resample(const uint32_t *src, int stride, int w, int h, int W, int H) {
    uint32_t *o = malloc(sizeof(uint32_t) * (size_t)W * H);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            if (W >= w && H >= h) { o[y * W + x] = src[(size_t)(y * h / H) * stride + x * w / W]; continue; }
            /* box filter over the source area, alpha-weighted */
            int x0 = x * w / W, x1 = (x + 1) * w / W, y0 = y * h / H, y1 = (y + 1) * h / H;
            if (x1 <= x0) x1 = x0 + 1;
            if (y1 <= y0) y1 = y0 + 1;
            double ra = 0, ga = 0, ba = 0, aa = 0;
            int cnt = 0;
            for (int yy = y0; yy < y1; yy++)
                for (int xx = x0; xx < x1; xx++) {
                    uint32_t c = src[(size_t)yy * stride + xx];
                    double al = (c >> 24) / 255.0;
                    ra += ((c >> 16) & 255) * al; ga += ((c >> 8) & 255) * al; ba += (c & 255) * al; aa += al;
                    cnt++;
                }
            uint32_t A = (uint32_t)(aa / cnt * 255 + 0.5);
            if (aa <= 0) { o[y * W + x] = 0; continue; }
            o[y * W + x] = A << 24 | (uint32_t)(ra / aa + 0.5) << 16 | (uint32_t)(ga / aa + 0.5) << 8 | (uint32_t)(ba / aa + 0.5);
        }
    return o;
}

typedef struct { uint32_t *c; int n; } Box;
static int g_axis;
static int axcmp(const void *a, const void *b) {
    int x = (*(const uint32_t *)a >> (16 - 8 * g_axis)) & 255, y = (*(const uint32_t *)b >> (16 - 8 * g_axis)) & 255;
    return x - y;
}
/* median cut: returns k colours */
static int median_cut(uint32_t *c, int n, int k, uint32_t *pal) {
    Box *bx = malloc(sizeof(Box) * k);
    int nb = 1;
    bx[0].c = c; bx[0].n = n;
    while (nb < k) {
        int bi = -1, bax = 0, brange = 0;
        for (int i = 0; i < nb; i++) {
            if (bx[i].n < 2) continue;
            for (int ax = 0; ax < 3; ax++) {
                int lo = 255, hi = 0;
                for (int j = 0; j < bx[i].n; j++) {
                    int v = (bx[i].c[j] >> (16 - 8 * ax)) & 255;
                    if (v < lo) lo = v;
                    if (v > hi) hi = v;
                }
                if (hi - lo > brange) { brange = hi - lo; bi = i; bax = ax; }
            }
        }
        if (bi < 0) break;
        g_axis = bax;
        qsort(bx[bi].c, (size_t)bx[bi].n, sizeof(uint32_t), axcmp);
        int h = bx[bi].n / 2;
        bx[nb].c = bx[bi].c + h; bx[nb].n = bx[bi].n - h;
        bx[bi].n = h;
        nb++;
    }
    for (int i = 0; i < nb; i++) {
        double r = 0, g = 0, b = 0;
        for (int j = 0; j < bx[i].n; j++) { r += (bx[i].c[j] >> 16) & 255; g += (bx[i].c[j] >> 8) & 255; b += bx[i].c[j] & 255; }
        int m = bx[i].n ? bx[i].n : 1;
        pal[i] = (uint32_t)(r / m + 0.5) << 16 | (uint32_t)(g / m + 0.5) << 8 | (uint32_t)(b / m + 0.5);
    }
    free(bx);
    return nb;
}

static uint32_t nearest_col(uint32_t c, const uint32_t *pal, int np) {
    int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255, best = 0;
    long bd = -1;
    for (int i = 0; i < np; i++) {
        int dr = r - (int)((pal[i] >> 16) & 255), dg = g - (int)((pal[i] >> 8) & 255), db = b - (int)(pal[i] & 255);
        long d = 3L * dr * dr + 4L * dg * dg + 2L * db * db;
        if (bd < 0 || d < bd) { bd = d; best = i; }
    }
    return pal[best];
}

static void cmd_texture_v3(Reply *r, char **a, int n) {
    const char *sub = a[1];
    if (!strcmp(sub, "stats")) {
        if (n != 3) ERR("usage: texture stats ID");
        Tex *t = tex_arg(r, a[2]);
        if (!t) return;
        if (!t->src) ERR("texture %s not found", a[2]);
        r->has_data = 1;
        int f = style_line(&r->data, t, 1);
        sappend(&r->line, "ok %s", f == 0 ? "vanilla-like" : f == 1 ? "check" : "off-style");
        return;
    }
    if (!strcmp(sub, "resize")) {
        int W, H;
        if (n != 5 || parse_i(a[3], &W) || parse_i(a[4], &H) || W < 1 || H < 1 || W > 4096 || H > 4096) ERR("usage: texture resize ID W H  (per frame)");
        Tex *t = tex_arg(r, a[2]);
        if (!t) return;
        if (!t->src) ERR("texture %s not found", a[2]);
        int per = t->w / t->fw, rows = t->h / t->fh;
        if (per < 1) per = 1;
        if (rows < 1) rows = 1;
        int SW = per * W, SH = rows * H;
        uint32_t *sheet = calloc((size_t)SW * SH, sizeof(uint32_t));
        for (int f = 0; f < per * rows; f++) {
            int ox, oy;
            frame_xy(t, f, &ox, &oy);
            uint32_t *o = resample(t->px + (size_t)oy * t->w + ox, t->w, t->fw, t->fh, W, H);
            int dx = (f % per) * W, dy = (f / per) * H;
            for (int y = 0; y < H; y++) memcpy(sheet + (size_t)(dy + y) * SW + dx, o + (size_t)y * W, sizeof(uint32_t) * W);
            free(o);
        }
        int ofw = t->fw, ofh = t->fh, nfr = per * rows;
        char e[300];
        /* explicit frame size in the .mcmeta must follow */
        char *metasrc = t->meta[0] ? read_file(t->meta, NULL) : NULL;
        int rc = tex_save(t, sheet, SW, SH, e, sizeof e);
        free(sheet);
        if (rc) { free(metasrc); ERR("%s", e); }
        if (metasrc) {
            char pe[200];
            J *mm = json_parse(metasrc, strlen(metasrc), pe, sizeof pe);
            J *an = jget(mm, "animation");
            if (an && (jget(an, "width") || jget(an, "height"))) {
                if (jget(an, "width")) jset(an, "width", jnew_num(W));
                if (jget(an, "height")) jset(an, "height", jnew_num(H));
                Str js = {0};
                json_write(&js, mm, 0);
                tex_write_meta(t, js.buf, e, sizeof e);
                sfree(&js);
            }
            json_free(mm);
            free(metasrc);
        }
        sappend(&r->line, "ok %s %dx%d -> %dx%d per frame, %d frame%s", t->id, ofw, ofh, W, H, nfr, nfr == 1 ? "" : "s");
        return;
    }
    if (!strcmp(sub, "quantize")) {
        char *pf = take_opt(a, &n, "--palette-from");
        int k = 0;
        if (n != 4 || parse_i(a[3], &k) || k < 1 || k > 256) ERR("usage: texture quantize ID N [--palette-from TEX]");
        Tex *t = tex_arg(r, a[2]);
        if (!t) return;
        if (!t->src) ERR("texture %s not found", a[2]);
        uint32_t pal[256];
        int np = 0;
        size_t total = (size_t)t->w * t->h;
        uint32_t *cols;
        size_t nc = 0;
        if (pf) {
            Tex *p = tex_arg(r, pf);
            if (!p) return;
            if (!p->src) ERR("palette texture %s not found", pf);
            cols = malloc(sizeof(uint32_t) * (size_t)p->fw * p->fh);
            int ox, oy;
            frame_xy(p, 0, &ox, &oy);
            for (int y = 0; y < p->fh; y++)
                for (int x = 0; x < p->fw; x++) {
                    uint32_t c = p->px[(size_t)(oy + y) * p->w + ox + x];
                    if ((c >> 24) >= 128) cols[nc++] = c & 0xffffff;
                }
        } else {
            cols = malloc(sizeof(uint32_t) * total);
            for (size_t i = 0; i < total; i++) if ((t->px[i] >> 24) >= 128) cols[nc++] = t->px[i] & 0xffffff;
        }
        if (!nc) { free(cols); ERR("no opaque pixels to take colours from"); }
        np = median_cut(cols, (int)nc, k, pal);
        free(cols);
        uint32_t *sheet = malloc(sizeof(uint32_t) * total);
        for (size_t i = 0; i < total; i++) {
            uint32_t c = t->px[i];
            sheet[i] = (c >> 24) ? (c & 0xff000000u) | nearest_col(c & 0xffffff, pal, np) : 0;
        }
        char e[300];
        int rc = tex_save(t, sheet, t->w, t->h, e, sizeof e);
        free(sheet);
        if (rc) ERR("%s", e);
        sappend(&r->line, "ok %s: %d colour%s%s%s", t->id, np, np == 1 ? "" : "s", pf ? " from " : "", pf ? pf : "");
        return;
    }
    ERR("unknown texture command: %s", sub);
}

/* ------------------------------------------------------------ text, sheets */

static void draw_text(uint32_t *px, int w, int h, int x, int y, const char *s, uint32_t col) {
    for (; *s; s++, x += FONT_W) {
        int c = (unsigned char)*s;
        if (c < 32 || c > 126) c = '?';
        for (int yy = 0; yy < FONT_H; yy++)
            for (int xx = 0; xx < FONT_W; xx++)
                if (FONT[c - 32][yy] >> (FONT_W - 1 - xx) & 1) {
                    int X = x + xx, Y = y + yy;
                    if (X >= 0 && Y >= 0 && X < w && Y < h) px[(size_t)Y * w + X] = 0xff000000u | col;
                }
    }
}

/* text clipped to max chars per line, up to 2 lines (breaks after ',' or ' ') */
static void draw_label(uint32_t *px, int w, int h, int x, int y, int maxw, const char *s, uint32_t col) {
    int per = maxw / FONT_W;
    if (per < 1) return;
    char line[256];
    for (int ln = 0; ln < 2 && *s; ln++) {
        int n = (int)strlen(s);
        if (n > per) {
            n = per;
            for (int k = per; k > per / 2; k--) if (s[k - 1] == ',' || s[k - 1] == ' ') { n = k; break; }
        }
        if (n > 255) n = 255;
        memcpy(line, s, (size_t)n);
        line[n] = 0;
        if (ln == 1 && (int)strlen(s) > n && n >= 2) { line[n - 1] = '.'; line[n - 2] = '.'; }
        draw_text(px, w, h, x, y + ln * (FONT_H + 1), line, col);
        s += n;
    }
}

typedef struct { int w, h; uint32_t *px; } Sheet;
static int sheet_new(Sheet *s, int w, int h) {
    s->w = w; s->h = h;
    s->px = malloc(sizeof(uint32_t) * (size_t)w * h);
    if (!s->px) return -1;
    for (size_t i = 0, n = (size_t)w * h; i < n; i++) s->px[i] = 0xff1c1c1cu;
    return 0;
}
static void sheet_blit(Sheet *s, const uint32_t *src, int sw, int sh, int x, int y) {
    for (int yy = 0; yy < sh; yy++) {
        if (y + yy < 0 || y + yy >= s->h) continue;
        for (int xx = 0; xx < sw; xx++)
            if (x + xx >= 0 && x + xx < s->w) s->px[(size_t)(y + yy) * s->w + x + xx] = src[(size_t)yy * sw + xx];
    }
}

/* ----------------------------------------------------- blockstate states */

typedef struct { char k[64]; char v[32][64]; int nv; } PDom;

static void pdom_add(PDom *d, int *nd, const char *k, const char *v) {
    int i;
    for (i = 0; i < *nd && strcmp(d[i].k, k); i++) {}
    if (i == *nd) {
        if (*nd == 32) return;
        memset(&d[i], 0, sizeof d[i]);
        snprintf(d[i].k, sizeof d[i].k, "%s", k);
        (*nd)++;
    }
    for (int j = 0; j < d[i].nv; j++) if (!strcmp(d[i].v[j], v)) return;
    if (d[i].nv < 32) snprintf(d[i].v[d[i].nv++], 64, "%s", v);
}

static void collect_when(const J *w, PDom *d, int *nd) {
    if (!w || w->t != J_OBJ) return;
    J *or = jget(w, "OR"), *and = jget(w, "AND");
    if (or || and) {
        J *l = or ? or : and;
        for (int i = 0; l->t == J_ARR && i < l->n; i++) collect_when(l->items[i], d, nd);
        return;
    }
    for (int i = 0; i < w->n; i++) {
        char want[256];
        const J *v = w->items[i];
        if (v->t == J_STR) snprintf(want, sizeof want, "%s", v->str);
        else if (v->t == J_BOOL) snprintf(want, sizeof want, "%s", v->num ? "true" : "false");
        else snprintf(want, sizeof want, "%g", v->num);
        for (char *s = strtok(want, "|"); s; s = strtok(NULL, "|")) pdom_add(d, nd, w->keys[i], s);
    }
}

/* value of k in a variant key "a=b,c=d": 1 equal, 0 different, -1 absent */
static int key_has(const char *key, const char *k, const char *v) {
    size_t kl = strlen(k);
    for (const char *s = key; *s;) {
        const char *e = strchr(s, ',');
        size_t n = e ? (size_t)(e - s) : strlen(s);
        if (n > kl && !strncmp(s, k, kl) && s[kl] == '=') return strlen(v) == n - kl - 1 && !strncmp(s + kl + 1, v, n - kl - 1);
        s += n + (e ? 1 : 0);
    }
    return -1;
}

static void render_states(Reply *r, char **a, int n) {
    /* render states PATH NAME [PROP=VALUE ...] [--vary P1,P2 | P=v1|v2,...] [--cell PX] [--cols N] [--angle YAW,ELEV] */
    char *vary = take_opt(a, &n, "--vary"), *cell_s = take_opt(a, &n, "--cell"), *cols_s = take_opt(a, &n, "--cols"),
         *ang_s = take_opt(a, &n, "--angle");
    if (n < 4) ERR("usage: render states PATH NAME [PROP=VALUE ...] [--vary P1,P2|P=v1|v2] [--cell PX] [--cols N] [--angle YAW,ELEV]");
    const char *path = a[2];
    if (path[0] != '/') ERR("PATH must be absolute");
    int cell = 192, cols = 0;
    float yaw = 40, elev = 30;
    if (cell_s && (parse_i(cell_s, &cell) || cell < 32 || cell > 1024)) ERR("--cell takes 32..1024");
    if (cols_s && (parse_i(cols_s, &cols) || cols < 1 || cols > 64)) ERR("--cols takes 1..64");
    if (ang_s && sscanf(ang_s, "%f,%f", &yaw, &elev) != 2) ERR("--angle takes YAW,ELEV");
    RId rid;
    char bpath[PATH_MAX], e[200], name[600];
    if (rid_parse(a[3], &rid, NULL) || !res_find("blockstates", &rid, ".json", bpath, sizeof bpath, NULL)) ERR("blockstate %s not found", a[3]);
    rid_str(&rid, name, sizeof name);
    J *bs = json_load(bpath, e, sizeof e);
    if (!bs) ERR("%s: %s", bpath, e);
    Prop fixed[32];
    int nfixed = 0;
    for (int i = 4; i < n; i++)
        for (char *t = strtok(a[i], ","); t; t = strtok(NULL, ",")) {
            char *eq = strchr(t, '=');
            if (!eq || nfixed == 32) { json_free(bs); ERR("properties look like facing=east"); }
            *eq = 0;
            snprintf(fixed[nfixed].k, 64, "%s", t);
            snprintf(fixed[nfixed].v, 64, "%s", eq + 1);
            nfixed++;
        }
    static PDom dom[32];
    int nd = 0;
    J *vars = jget(bs, "variants"), *mp = jget(bs, "multipart");
    int is_var = vars && vars->t == J_OBJ;
    if (is_var) {
        for (int i = 0; i < vars->n; i++) {
            char kb[512];
            snprintf(kb, sizeof kb, "%s", vars->keys[i]);
            for (char *pr = strtok(kb, ","); pr; pr = strtok(NULL, ",")) {
                char *eq = strchr(pr, '=');
                if (eq) { *eq = 0; pdom_add(dom, &nd, pr, eq + 1); }
            }
        }
    } else if (mp && mp->t == J_ARR) {
        for (int i = 0; i < mp->n; i++) collect_when(jget(mp->items[i], "when"), dom, &nd);
        /* values a condition never names still exist: the other boolean, or "none" for side
           connections; --vary P=v1|v2 overrides */
        for (int i = 0; i < nd; i++) {
            int has_t = 0, has_f = 0, has_none = 0;
            for (int j = 0; j < dom[i].nv; j++) {
                has_t |= !strcmp(dom[i].v[j], "true");
                has_f |= !strcmp(dom[i].v[j], "false");
                has_none |= !strcmp(dom[i].v[j], "none");
            }
            if (has_t && !has_f) pdom_add(dom, &nd, dom[i].k, "false");
            else if (has_f && !has_t) pdom_add(dom, &nd, dom[i].k, "true");
            else if (!has_t && !has_f && !has_none) {
                static const char *sides[] = {"north", "south", "east", "west", "up", "down", NULL};
                for (int k = 0; sides[k]; k++) if (!strcmp(dom[i].k, sides[k])) { pdom_add(dom, &nd, dom[i].k, "none"); break; }
            }
        }
    }
    /* which properties vary */
    int vidx[32], nv = 0;
    if (vary) {
        char vb[2048];
        snprintf(vb, sizeof vb, "%s", vary);
        char *save = NULL;
        for (char *t = strtok_r(vb, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            char *eq = strchr(t, '=');
            if (eq) *eq = 0;
            int i;
            for (i = 0; i < nd && strcmp(dom[i].k, t); i++) {}
            int dup = 0;
            for (int q = 0; q < nv; q++) dup |= vidx[q] == i && i < nd;
            if (dup) continue;
            if (nv == 32 || (i == nd && nd == 32)) { json_free(bs); ERR("too many properties in --vary"); }
            if (i == nd) {
                if (!eq) {
                    sappend(&r->line, "err %s has no property %s; its blockstate names:", name, t);
                    for (int q = 0; q < nd; q++) sappend(&r->line, " %s", dom[q].k);
                    if (!nd) sappend(&r->line, " none");
                    json_free(bs);
                    return;
                }
                pdom_add(dom, &nd, t, "x");
                dom[i].nv = 0;
            }
            if (eq) {
                dom[i].nv = 0;
                char *s2 = NULL;
                for (char *v = strtok_r(eq + 1, "|", &s2); v; v = strtok_r(NULL, "|", &s2)) snprintf(dom[i].v[dom[i].nv++], 64, "%s", v);
            }
            vidx[nv++] = i;
        }
    } else
        for (int i = 0; i < nd; i++) if (!prop_get(fixed, nfixed, dom[i].k)) vidx[nv++] = i;
    /* enumerate */
    typedef struct { Prop p[32]; int np; } Combo;
    int cap = 512, nc = 0;
    Combo *cs = malloc(sizeof(Combo) * cap);
    int odo[32] = {0};
    long long total = 1;
    for (int i = 0; i < nv; i++) total *= dom[vidx[i]].nv ? dom[vidx[i]].nv : 1;
    if (total > 256) {
        sappend(&r->line, "err %s has %lld combinations of", name, total);
        for (int i = 0; i < nv; i++) sappend(&r->line, " %s(%d)", dom[vidx[i]].k, dom[vidx[i]].nv);
        sappend(&r->line, "; max 256: fix some (PROP=VALUE) or pick a few with --vary P1,P2");
        free(cs);
        json_free(bs);
        return;
    }
    for (long long it = 0; it < total && nc < cap; it++) {
        Combo c;
        c.np = 0;
        for (int i = 0; i < nfixed; i++) c.p[c.np++] = fixed[i];
        for (int i = 0; i < nv; i++) {
            if (!dom[vidx[i]].nv) continue;
            snprintf(c.p[c.np].k, 64, "%s", dom[vidx[i]].k);
            snprintf(c.p[c.np].v, 64, "%s", dom[vidx[i]].v[odo[i]]);
            c.np++;
        }
        for (int i = nv - 1; i >= 0; i--) { if (++odo[i] < (dom[vidx[i]].nv ? dom[vidx[i]].nv : 1)) break; odo[i] = 0; }
        if (is_var) { /* only combinations some variant key has */
            int found = 0;
            for (int k = 0; k < vars->n && !found; k++) {
                int ok = 1;
                for (int q = 0; q < c.np && ok; q++) if (key_has(vars->keys[k], c.p[q].k, c.p[q].v) == 0) ok = 0;
                found = ok;
            }
            if (!found) continue;
        }
        cs[nc++] = c;
    }
    json_free(bs);
    if (!nc) { free(cs); ERR("no states to show"); }
    if (!cols) { cols = 1; while (cols * cols < nc) cols++; if (cols > 8) cols = 8; }
    int rows = (nc + cols - 1) / cols, lab = 2 * (FONT_H + 1) + 6;
    Sheet sh;
    if (sheet_new(&sh, cols * cell, rows * (cell + lab))) { free(cs); ERR("out of memory"); }
    Target t;
    if (!target_alloc(&t, cell, cell)) { free(sh.px); free(cs); ERR("out of memory"); }
    __typeof__(show) prev = show;
    Camera pcam = S.cam;
    r->has_data = 1;
    int bad = 0;
    for (int i = 0; i < nc; i++) {
        show.kind = SHOW_BLOCK;
        snprintf(show.id, sizeof show.id, "%s", name);
        show.nprops = cs[i].np;
        memcpy(show.props, cs[i].p, sizeof(Prop) * cs[i].np);
        scene_rebuild();
        cam_frame(yaw, elev);
        render(&t, cur_tick());
        int x = (i % cols) * cell, y = (i / cols) * (cell + lab);
        sheet_blit(&sh, t.px, cell, cell, x, y);
        Str lb = {0};
        sputn(&lb, "", 0);
        for (int q = nfixed; q < cs[i].np; q++) sappend(&lb, "%s%s", q > nfixed ? "," : "", cs[i].p[q].v);
        char num[16];
        snprintf(num, sizeof num, "%d", i + 1);
        draw_text(sh.px, sh.w, sh.h, x + 3, y + 3, num, 0xffffff);
        draw_label(sh.px, sh.w, sh.h, x + 3, y + cell + 3, cell - 6, lb.len ? lb.buf : "(default)", 0xd8d8d8);
        sappend(&r->data, "%d\t", i + 1);
        for (int q = 0; q < cs[i].np; q++) sappend(&r->data, "%s%s=%s", q ? "," : "", cs[i].p[q].k, cs[i].p[q].v);
        if (!nquad) { sappend(&r->data, "\tdraws nothing"); bad++; }
        if (scene_note.len) { sappend(&r->data, "\tnote: %s", scene_note.buf); if (strstr(scene_note.buf, "not found") || strstr(scene_note.buf, "no variant")) bad++; }
        sappend(&r->data, "\n");
        sfree(&lb);
    }
    show = prev;
    S.cam = pcam;
    scene_rebuild();
    int rc = png_write(path, sh.px, sh.w, sh.h, 0);
    target_free(&t);
    free(sh.px);
    if (rc) { free(cs); ERR("cannot write %s", path); }
    sappend(&r->line, "ok %s: %d state%s (%dx%d), labels show", path, nc, nc == 1 ? "" : "s", sh.w, sh.h);
    for (int i = 0; i < nv; i++) sappend(&r->line, "%s%s", i ? "," : " ", dom[vidx[i]].k);
    if (!nv) sappend(&r->line, " nothing (no property varies)");
    for (int i = 0; i < nfixed; i++) {
        int q;
        for (q = 0; q < nd && strcmp(dom[q].k, fixed[i].k); q++) {}
        if (q == nd) sappend(&r->line, "; %s is not named by the blockstate, so it changes nothing", fixed[i].k);
    }
    if (bad) sappend(&r->line, "; %d draw nothing or have notes (see list)", bad);
    free(cs);
}

/* ------------------------------------------------------ ticks, gif, timeline */

static int tick_range(Reply *r, char **a, int *n, float *from, float *to, float *step) {
    char *f = take_opt(a, n, "--from"), *t = take_opt(a, n, "--to"), *s = take_opt(a, n, "--step");
    *from = 0; *to = 40; *step = 2;
    if ((f && parse_f(f, from)) || (t && parse_f(t, to)) || (s && parse_f(s, step)) || *step <= 0 || *to < *from) {
        sappend(&r->line, "err --from T --to T --step S (ticks, 20 per second)");
        return -1;
    }
    return 0;
}

static void render_ticks(Reply *r, char **a, int n) {
    float from, to, step;
    if (tick_range(r, a, &n, &from, &to, &step)) return;
    char *cell_s = take_opt(a, &n, "--cell"), *cols_s = take_opt(a, &n, "--cols");
    int cw = 256, ch = 192, cols = 0;
    if (cell_s && (sscanf(cell_s, "%dx%d", &cw, &ch) != 2 || cw < 32 || ch < 32 || cw > 2048 || ch > 2048)) ERR("--cell WxH");
    if (cols_s && (parse_i(cols_s, &cols) || cols < 1)) ERR("--cols N");
    if (n != 3 || a[2][0] != '/') ERR("usage: render ticks PATH [--from T --to T --step S] [--cell WxH] [--cols N]");
    int nf = (int)floorf((to - from) / step + 1e-4f) + 1;
    if (nf > 400) ERR("%d frames; max 400 (raise --step)", nf);
    if (!cols) { cols = 1; while (cols * cols < nf) cols++; }
    int rows = (nf + cols - 1) / cols, lab = FONT_H + 6;
    Sheet sh;
    if (sheet_new(&sh, cols * cw, rows * (ch + lab))) ERR("out of memory");
    Target t;
    if (!target_alloc(&t, cw, ch)) { free(sh.px); ERR("out of memory"); }
    for (int i = 0; i < nf; i++) {
        float tk = from + step * i;
        render(&t, tk);
        int x = (i % cols) * cw, y = (i / cols) * (ch + lab);
        sheet_blit(&sh, t.px, cw, ch, x, y);
        char lb[64];
        snprintf(lb, sizeof lb, "t=%g (%.2fs)", tk, tk / 20.0f);
        draw_text(sh.px, sh.w, sh.h, x + 3, y + ch + 3, lb, 0xd8d8d8);
    }
    int rc = png_write(a[2], sh.px, sh.w, sh.h, 0);
    target_free(&t);
    free(sh.px);
    if (rc) ERR("cannot write %s", a[2]);
    sappend(&r->line, "ok %s: %d frames, ticks %g..%g step %g", a[2], nf, from, to, step);
}

/* minimal GIF89a writer: one global palette, LZW */
typedef struct { FILE *f; unsigned char buf[256]; int n; uint32_t acc; int nb; } GifOut;
static void gif_flush(GifOut *g) { if (g->n) { fputc(g->n, g->f); fwrite(g->buf, 1, (size_t)g->n, g->f); g->n = 0; } }
static void gif_code(GifOut *g, int code, int size) {
    g->acc |= (uint32_t)code << g->nb;
    g->nb += size;
    while (g->nb >= 8) { g->buf[g->n++] = g->acc & 255; g->acc >>= 8; g->nb -= 8; if (g->n == 255) gif_flush(g); }
}
static void gif_lzw(FILE *f, const unsigned char *idx, int npx) {
    GifOut g = {f, {0}, 0, 0, 0};
    fputc(8, f);
    int *dict = malloc(sizeof(int) * 4096 * 256); /* child table: code*256+byte -> code */
    int next, size;
#define LZW_RESET() do { memset(dict, 0xff, sizeof(int) * 4096 * 256); next = 258; size = 9; } while (0)
    LZW_RESET();
    gif_code(&g, 256, size);
    int cur = idx[0];
    for (int i = 1; i < npx; i++) {
        int c = idx[i], *slot = &dict[cur * 256 + c];
        if (*slot >= 0) { cur = *slot; continue; }
        gif_code(&g, cur, size);
        if (next < 4096) {
            if (next == (1 << size)) size++;
            *slot = next++;
        } else {
            gif_code(&g, 256, size);
            LZW_RESET();
        }
        cur = c;
    }
    gif_code(&g, cur, size);
    gif_code(&g, 257, size);
    if (g.nb) { g.buf[g.n++] = g.acc & 255; }
    gif_flush(&g);
    fputc(0, f);
    free(dict);
#undef LZW_RESET
}

static void render_gif(Reply *r, char **a, int n) {
    float from, to, step;
    if (tick_range(r, a, &n, &from, &to, &step)) return;
    int w = S.w, h = S.h;
    if (n == 5 && (parse_i(a[3], &w) || parse_i(a[4], &h) || w < 16 || h < 16 || w > 2048 || h > 2048)) ERR("W H in 16..2048");
    if ((n != 3 && n != 5) || a[2][0] != '/') ERR("usage: render gif PATH [W H] [--from T --to T --step S]");
    int nf = (int)floorf((to - from) / step + 1e-4f) + 1;
    if ((long long)nf * w * h > 60000000LL) ERR("too big: %d frames of %dx%d; lower the size or raise --step", nf, w, h);
    uint32_t *all = malloc(sizeof(uint32_t) * (size_t)nf * w * h);
    Target t;
    if (!all || !target_alloc(&t, w, h)) { free(all); ERR("out of memory"); }
    for (int i = 0; i < nf; i++) { render(&t, from + step * i); memcpy(all + (size_t)i * w * h, t.px, sizeof(uint32_t) * (size_t)w * h); }
    target_free(&t);
    size_t tot = (size_t)nf * w * h, stride = tot / 200000 + 1, ns = 0;
    uint32_t *sample = malloc(sizeof(uint32_t) * (tot / stride + 1));
    for (size_t i = 0; i < tot; i += stride) sample[ns++] = all[i] & 0xffffff;
    uint32_t pal[256];
    int np = median_cut(sample, (int)ns, 256, pal);
    free(sample);
    short *cache = malloc(sizeof(short) * 32768);
    for (int i = 0; i < 32768; i++) cache[i] = -1;
    unsigned char *idx = malloc((size_t)w * h);
    FILE *f = fopen(a[2], "wb");
    if (!f) { free(all); free(cache); free(idx); ERR("cannot write %s", a[2]); }
    fwrite("GIF89a", 1, 6, f);
    unsigned char lsd[7] = {(unsigned char)(w & 255), (unsigned char)(w >> 8), (unsigned char)(h & 255), (unsigned char)(h >> 8), 0xf7, 0, 0};
    fwrite(lsd, 1, 7, f);
    for (int i = 0; i < 256; i++) {
        uint32_t c = i < np ? pal[i] : 0;
        fputc((c >> 16) & 255, f); fputc((c >> 8) & 255, f); fputc(c & 255, f);
    }
    static const unsigned char loop[19] = {0x21, 0xff, 0x0b, 'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0', 3, 1, 0, 0, 0};
    fwrite(loop, 1, 19, f);
    int delay = (int)lroundf(step * 5); /* 1 tick = 5/100 s */
    if (delay < 2) delay = 2;
    for (int fi = 0; fi < nf; fi++) {
        const uint32_t *px = all + (size_t)fi * w * h;
        for (size_t i = 0; i < (size_t)w * h; i++) {
            uint32_t c = px[i];
            int key = (int)(((c >> 19) & 31) << 10 | ((c >> 11) & 31) << 5 | ((c >> 3) & 31));
            if (cache[key] < 0) {
                uint32_t q = nearest_col(c & 0xffffff, pal, np);
                int k;
                for (k = 0; k < np && pal[k] != q; k++) {}
                cache[key] = (short)k;
            }
            idx[i] = (unsigned char)cache[key];
        }
        unsigned char gce[8] = {0x21, 0xf9, 4, 0, (unsigned char)(delay & 255), (unsigned char)(delay >> 8), 0, 0};
        fwrite(gce, 1, 8, f);
        unsigned char id[10] = {0x2c, 0, 0, 0, 0, (unsigned char)(w & 255), (unsigned char)(w >> 8), (unsigned char)(h & 255), (unsigned char)(h >> 8), 0};
        fwrite(id, 1, 10, f);
        gif_lzw(f, idx, w * h);
    }
    fputc(0x3b, f);
    fclose(f);
    free(all); free(cache); free(idx);
    sappend(&r->line, "ok %s: %d frames %dx%d, ticks %g..%g step %g (%.2fs per frame)", a[2], nf, w, h, from, to, step, delay / 100.0);
}

static double frame_luma(const Tex *t, int f) {
    int ox, oy;
    frame_xy(t, f, &ox, &oy);
    double s = 0;
    int n = 0;
    for (int y = 0; y < t->fh; y++)
        for (int x = 0; x < t->fw; x++) {
            uint32_t c = t->px[(size_t)(oy + y) * t->w + ox + x];
            if ((c >> 24) < 128) continue;
            s += luma_of(c);
            n++;
        }
    return n ? s / n : 0;
}

static void texture_timeline(Reply *r, char **a, int n) {
    char *tk = take_opt(a, &n, "--ticks");
    if (n != 4 || a[3][0] != '/') ERR("usage: texture timeline ID PATH [--ticks N]");
    Tex *t = tex_arg(r, a[2]);
    if (!t) return;
    if (!t->src) ERR("texture %s not found", a[2]);
    if (t->nfr < 2) ERR("%s is not animated (no .png.mcmeta animation with 2+ frames)", a[2]);
    int N = t->total * 3 > 200 ? t->total * 3 : 200; /* a few cycles */
    if (N > 2400) N = 2400;
    if (tk && (parse_i(tk, &N) || N < 1 || N > 20000)) ERR("--ticks 1..20000");
    if (N < 1) N = 1;
    double *L = malloc(sizeof(double) * N);
    int *F = malloc(sizeof(int) * N);
    double *fl = malloc(sizeof(double) * t->nfr);
    for (int f = 0; f < t->nfr; f++) fl[f] = frame_luma(t, f);
    double lmin = 1e9, lmax = -1e9;
    for (int i = 0; i < N; i++) {
        int m = t->total ? i % t->total : 0, k = 0;
        while (k < t->nseq - 1 && m >= t->stime[k]) { m -= t->stime[k]; k++; }
        double wb = t->interp ? (double)m / t->stime[k] : 0;
        F[i] = t->sidx[k];
        L[i] = fl[t->sidx[k]] * (1 - wb) + fl[t->sidx[(k + 1) % t->nseq]] * wb;
        if (L[i] < lmin) lmin = L[i];
        if (L[i] > lmax) lmax = L[i];
    }
    /* image: legend of frames, then colour strip and brightness graph */
    int W = N <= 1200 ? N * (1200 / N > 4 ? 4 : 1200 / N > 0 ? 1200 / N : 1) : 1200;
    if (W < 200) W = 200;
    int thumb = 48, legend_h = thumb + FONT_H + 8, strip = 18, graph = 90, axis = FONT_H + 6;
    int Wt = W + 60;
    int nleg = t->nfr < 24 ? t->nfr : 24;
    if (Wt < nleg * (thumb + 10) + 10) Wt = nleg * (thumb + 10) + 10;
    Sheet sh;
    if (sheet_new(&sh, Wt, legend_h + strip + graph + axis + 12)) { free(L); free(F); free(fl); ERR("out of memory"); }
    long long *time_in = calloc((size_t)t->nfr, sizeof(long long));
    for (int i = 0; i < N; i++) time_in[F[i]]++;
    for (int f = 0; f < nleg; f++) {
        int ox, oy;
        frame_xy(t, f, &ox, &oy);
        int x0 = 10 + f * (thumb + 10);
        for (int y = 0; y < thumb; y++)
            for (int x = 0; x < thumb; x++) {
                uint32_t c = t->px[(size_t)(oy + y * t->fh / thumb) * t->w + ox + x * t->fw / thumb];
                if ((c >> 24) < 128) c = ((x / 6 + y / 6) & 1) ? 0x555555 : 0x777777;
                sh.px[(size_t)(4 + y) * Wt + x0 + x] = 0xff000000u | c;
            }
        char lb[32];
        double pc = 100.0 * time_in[f] / N;
        if (pc > 0 && pc < 0.5) snprintf(lb, sizeof lb, "%d:<1%%", f);
        else snprintf(lb, sizeof lb, "%d:%d%%", f, (int)(pc + 0.5));
        draw_text(sh.px, sh.w, sh.h, x0, 6 + thumb, lb, 0xd8d8d8);
    }
    int sy = legend_h, gy = legend_h + strip + 4;
    double span = lmax - lmin < 1 ? 1 : lmax - lmin;
    for (int x = 0; x < W; x++) {
        int i = (int)((long long)x * N / W);
        int g = (int)(L[i]);
        if (g > 255) g = 255;
        for (int y = 0; y < strip; y++) sh.px[(size_t)(sy + y) * Wt + 50 + x] = 0xff000000u | (uint32_t)g << 16 | (uint32_t)g << 8 | (uint32_t)g;
        int yv = gy + graph - 1 - (int)((L[i] - lmin) / span * (graph - 2));
        for (int y = yv; y < gy + graph; y++) sh.px[(size_t)y * Wt + 50 + x] = y == yv ? 0xfff0c040u : 0xff3a3320u;
    }
    char lb[64];
    snprintf(lb, sizeof lb, "%.0f", lmax);
    draw_text(sh.px, sh.w, sh.h, 4, gy, lb, 0xb0b0b0);
    snprintf(lb, sizeof lb, "%.0f", lmin);
    draw_text(sh.px, sh.w, sh.h, 4, gy + graph - FONT_H, lb, 0xb0b0b0);
    for (int s = 0; s <= 10; s++) {
        int x = 50 + s * (W - 1) / 10;
        snprintf(lb, sizeof lb, "%.1fs", (double)N * s / 10 / 20.0);
        draw_text(sh.px, sh.w, sh.h, x - 8, gy + graph + 4, lb, 0x909090);
    }
    int rc = png_write(a[3], sh.px, sh.w, sh.h, 0);
    free(sh.px);
    /* numbers. A blink is a brightness jump, not a frame change: fire changes frame every
       tick but drifts smoothly. Jumps are steps larger than a quarter of the brightness range. */
    r->has_data = 1;
    int changes = 0;
    for (int i = 1; i < N; i++) changes += F[i] != F[i - 1];
    sappend(&r->data, "cycle %d ticks (%.1fs), %d frames in sequence, %s\n", t->total, t->total / 20.0, t->nseq, t->interp ? "interpolated" : "not interpolated");
    sappend(&r->data, "over %d ticks (%.1fs): %d frame changes, brightness %.0f..%.0f\n", N, N / 20.0, changes, lmin, lmax);
    double thr = fmax(6, (lmax - lmin) * 0.25);
    int nj = 0, last = -1, gmin = 1 << 30, gmax = 0, ng = 0;
    double gs = 0, gs2 = 0;
    for (int i = 1; i < N; i++) {
        if (fabs(L[i] - L[i - 1]) < thr) continue;
        nj++;
        if (last >= 0) {
            int g = i - last;
            ng++; gs += g; gs2 += (double)g * g;
            if (g < gmin) gmin = g;
            if (g > gmax) gmax = g;
        }
        last = i;
    }
    if (lmax - lmin < 6) sappend(&r->data, "brightness steady: no visible blink\n");
    else if (!nj) sappend(&r->data, "brightness changes gradually (no jumps): reads as a smooth shimmer, not a blink\n");
    else if (ng && gmin == t->total && gmax == t->total)
        sappend(&r->data, "one brightness jump per cycle (every %.1fs), gradual otherwise: a faint pulse at the loop seam\n", t->total / 20.0);
    else if (ng < 3) sappend(&r->data, "%d brightness jump%s: too few to judge the rhythm (raise --ticks)\n", nj, nj == 1 ? "" : "s");
    else {
        double mean = gs / ng, cv = sqrt(fmax(0, gs2 / ng - mean * mean)) / mean;
        sappend(&r->data, "%d brightness jumps, %d..%d ticks apart (mean %.1f, variation %.0f%%): %s\n", nj, gmin, gmax, mean, cv * 100,
                cv < 0.15 ? "REGULAR, reads as a steady mechanical blink" : cv < 0.4 ? "somewhat irregular" : "irregular, reads as a flicker");
    }
    for (int f = 0; f < t->nfr; f++)
        sappend(&r->data, "frame %d: %.1f%% of the time, brightness %.0f\n", f, 100.0 * time_in[f] / N, fl[f]);
    free(time_in); free(L); free(F); free(fl);
    if (rc) ERR("cannot write %s", a[3]);
    sappend(&r->line, "ok %s: %d ticks", a[3], N);
}

/* ------------------------------------------------------------------ check */

typedef struct { Str out; int err, warn, info, files; } Chk;

static void ck(Chk *c, int sev, const char *file, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static void ck(Chk *c, int sev, const char *file, const char *fmt, ...) {
    char b[800];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (sev == 2) c->err++;
    else if (sev == 1) c->warn++;
    else c->info++;
    sappend(&c->out, "%-5s %s: %s\n", sev == 2 ? "error" : sev == 1 ? "warn" : "info", file, b);
}

static int is_dir_name(const char *s) {
    for (int k = 0; k < 6; k++) if (!strcmp(s, DIRN[k])) return 1;
    return 0;
}
static int key_in(const char *k, const char *const *list) {
    for (int i = 0; list[i]; i++) if (!strcmp(k, list[i])) return 1;
    return 0;
}
static int num3(const J *j, double lo, double hi) {
    if (!j || j->t != J_ARR || j->n != 3) return 0;
    for (int i = 0; i < 3; i++) { J *v = j->items[i]; if (v->t != J_NUM || v->num < lo || v->num > hi) return 0; }
    return 1;
}
static int res_exists(const char *kind, const char *id, const char *defdir, const char *ext) {
    RId r;
    char p[PATH_MAX];
    if (rid_parse(id, &r, defdir)) return 0;
    return res_find(kind, &r, ext, p, sizeof p, NULL) != 0;
}

/* The game bakes model textures only from the block and item atlases
   (MaterialBaker): textures under block/ and item/, a few singles, and
   generated trim permutations. A file anywhere else shows as missing. */
typedef struct { int kind; char a[300], b[300]; } AtlasSrc; /* 0 dir (a=source b=prefix), 1 single (a=id), 2 generated (a=id) */
static AtlasSrc *atl;
static int natl, catl, atl_vanilla;

static void atlas_add(int kind, const char *a, const char *b) {
    if (natl == catl) { catl = catl ? catl * 2 : 64; atl = realloc(atl, sizeof(AtlasSrc) * catl); }
    atl[natl].kind = kind;
    snprintf(atl[natl].a, sizeof atl[natl].a, "%s", a);
    snprintf(atl[natl].b, sizeof atl[natl].b, "%s", b ? b : "");
    natl++;
}

static void atlas_load_file(const char *path) {
    char e[200];
    J *j = json_load(path, e, sizeof e);
    J *src = jget(j, "sources");
    for (int i = 0; src && src->t == J_ARR && i < src->n; i++) {
        J *s = src->items[i];
        const char *ty = jstr(jget(s, "type"));
        if (!ty) continue;
        if (!strncmp(ty, "minecraft:", 10)) ty += 10;
        if (!strcmp(ty, "directory") && jstr(jget(s, "source")))
            atlas_add(0, jstr(jget(s, "source")), jstr(jget(s, "prefix")));
        else if (!strcmp(ty, "single") && jstr(jget(s, "resource"))) {
            RId r;
            char id[600];
            const char *sp = jstr(jget(s, "sprite"));
            if (!rid_parse(sp ? sp : jstr(jget(s, "resource")), &r, NULL)) { rid_str(&r, id, sizeof id); atlas_add(1, id, NULL); }
        } else if (!strcmp(ty, "paletted_permutations")) {
            J *tx = jget(s, "textures"), *pm = jget(s, "permutations");
            const char *sep = jstr(jget(s, "separator"));
            for (int k = 0; tx && tx->t == J_ARR && k < tx->n; k++)
                for (int q = 0; pm && pm->t == J_OBJ && q < pm->n; q++) {
                    RId r;
                    char id[600], full[700];
                    if (!jstr(tx->items[k]) || rid_parse(jstr(tx->items[k]), &r, NULL)) continue;
                    rid_str(&r, id, sizeof id);
                    snprintf(full, sizeof full, "%s%s%s", id, sep ? sep : "_", pm->keys[q]);
                    atlas_add(2, full, NULL);
                }
        }
    }
    json_free(j);
}

static void atlas_load(void) {
    natl = 0;
    char vd[PATH_MAX];
    snprintf(vd, sizeof vd, "%s/assets/minecraft/atlases", S.vanilla);
    atl_vanilla = !access(vd, R_OK);
    const char *roots[2] = {S.vanilla, S.project};
    for (int ri = 0; ri < 2; ri++) {
        char ad[PATH_MAX];
        snprintf(ad, sizeof ad, "%s/assets", roots[ri]);
        DIR *d = opendir(ad);
        struct dirent *de;
        while (d && (de = readdir(d))) {
            if (de->d_name[0] == '.') continue;
            static const char *AT[] = {"blocks", "items"};
            for (int k = 0; k < 2; k++) {
                char p[PATH_MAX];
                snprintf(p, sizeof p, "%s/%s/atlases/%s.json", ad, de->d_name, AT[k]);
                if (!access(p, R_OK)) atlas_load_file(p);
            }
        }
        if (d) closedir(d);
    }
    if (!atl_vanilla) { atlas_add(0, "block", "block/"); atlas_add(0, "item", "item/"); } /* older extract without atlases/ */
}

/* 1 baked, 0 no file, -1 file exists but outside both atlases */
static int sprite_ok(const char *id) {
    RId r;
    char key[600], p[PATH_MAX];
    if (rid_parse(id, &r, NULL)) return 0;
    rid_str(&r, key, sizeof key);
    if (!strcmp(key, "minecraft:missingno")) return 1;
    if (!atl_vanilla && !strncmp(key, "minecraft:trims/", 16)) return 1; /* generated; unknown without atlases/ */
    int file = res_find("textures", &r, ".png", p, sizeof p, NULL) != 0;
    for (int i = 0; i < natl; i++) {
        const AtlasSrc *s = &atl[i];
        if (s->kind == 2 && !strcmp(s->a, key)) return 1;
        if (s->kind == 1 && !strcmp(s->a, key)) return file ? 1 : 0;
        if (s->kind == 0) {
            size_t pl = strlen(s->b);
            if (strncmp(r.path, s->b, pl)) continue;
            RId f = r;
            snprintf(f.path, sizeof f.path, "%s/%s", s->a, r.path + pl);
            if (res_find("textures", &f, ".png", p, sizeof p, NULL)) return 1;
        }
    }
    return file ? -1 : 0;
}

static void check_model_file(Chk *c, const char *file, const char *id, J *j, List *texrefs) {
    static const char *TOP[] = {"parent", "elements", "textures", "display", "ambientocclusion", "groups", "texture_size", "gui_light", "__comment", "credit", NULL};
    static const char *EL[] = {"from", "to", "faces", "rotation", "shade", "shade_direction_override", "light_emission", "name", "__comment", "color", "uuid", NULL};
    static const char *FACE[] = {"texture", "uv", "rotation", "cullface", "tintindex", NULL};
    static const char *DISP[] = {"gui", "fixed", "head", "ground", "thirdperson_righthand", "thirdperson_lefthand", "firstperson_righthand", "firstperson_lefthand", "on_shelf", NULL};
    (void)id;
    if (j->t != J_OBJ) { ck(c, 2, file, "not a JSON object"); return; }
    for (int i = 0; i < j->n; i++) if (!key_in(j->keys[i], TOP)) ck(c, 1, file, "unknown key \"%s\" (the game ignores it)", j->keys[i]);
    J *par = jget(j, "parent");
    if (par) {
        const char *p = jstr(par);
        if (!p) ck(c, 2, file, "parent must be a string");
        else if (strncmp(p, "builtin/", 8) && strncmp(p, "minecraft:builtin/", 18) && !res_exists("models", p, "block", ".json"))
            ck(c, 2, file, "parent %s not found", p);
    }
    J *tx = jget(j, "textures");
    if (tx) {
        if (tx->t != J_OBJ) ck(c, 2, file, "textures must be an object");
        else
            for (int i = 0; i < tx->n; i++) {
                J *v = tx->items[i];
                const char *s = v->t == J_STR ? v->str : jstr(jget(v, "sprite"));
                if (!s) { ck(c, 2, file, "texture \"%s\" must be a string or {\"sprite\": ...}", tx->keys[i]); continue; }
                if (s[0] == '#') continue;
                list_add(texrefs, s);
                int ok = sprite_ok(s);
                if (!ok) ck(c, 2, file, "texture \"%s\" = %s: file not found (shows as the missing texture)", tx->keys[i], s);
                else if (ok < 0) ck(c, 2, file, "texture \"%s\" = %s is outside the block and item atlases (only textures under block/ and item/ are baked), so it shows as the missing texture", tx->keys[i], s);
            }
    }
    J *els = jget(j, "elements");
    if (els && els->t != J_ARR) ck(c, 2, file, "elements must be an array");
    for (int ei = 0; els && els->t == J_ARR && ei < els->n; ei++) {
        J *e = els->items[ei];
        if (e->t != J_OBJ) { ck(c, 2, file, "element %d is not an object", ei); continue; }
        for (int i = 0; i < e->n; i++) if (!key_in(e->keys[i], EL)) ck(c, 1, file, "element %d: unknown key \"%s\" (ignored)", ei, e->keys[i]);
        if (!num3(jget(e, "from"), -16, 32) || !num3(jget(e, "to"), -16, 32)) { ck(c, 2, file, "element %d: from/to must be 3 numbers in -16..32", ei); continue; }
        for (int k = 0; k < 3; k++)
            if (jget(e, "from")->items[k]->num > jget(e, "to")->items[k]->num) ck(c, 0, file, "element %d: from > to on axis %c, so its faces point inward (vanilla does this on purpose for inner faces)", ei, "xyz"[k]);
        if (jget(e, "shade")) ck(c, 1, file, "element %d: \"shade\" is ignored by 26.x; use \"shade_direction_override\": \"up\" or light_emission", ei);
        J *sdo = jget(e, "shade_direction_override");
        if (sdo && (!jstr(sdo) || !is_dir_name(jstr(sdo)))) ck(c, 2, file, "element %d: shade_direction_override must be a direction", ei);
        J *le = jget(e, "light_emission");
        if (le && (le->t != J_NUM || le->num < 0 || le->num > 15 || le->num != floor(le->num))) ck(c, 2, file, "element %d: light_emission must be an integer 0..15", ei);
        J *ro = jget(e, "rotation");
        if (ro) {
            if (ro->t != J_OBJ || !num3(jget(ro, "origin"), -1e9, 1e9)) ck(c, 2, file, "element %d: rotation needs origin [x,y,z]", ei);
            else if (jget(ro, "axis")) {
                const char *ax = jstr(jget(ro, "axis"));
                if (!ax || (strcmp(ax, "x") && strcmp(ax, "y") && strcmp(ax, "z"))) ck(c, 2, file, "element %d: rotation axis must be x, y or z", ei);
                if (!jget(ro, "angle") || jget(ro, "angle")->t != J_NUM) ck(c, 2, file, "element %d: rotation needs a numeric angle", ei);
            } else if (!jget(ro, "x") && !jget(ro, "y") && !jget(ro, "z")) ck(c, 2, file, "element %d: rotation needs axis+angle or x/y/z", ei);
        }
        J *fs = jget(e, "faces");
        if (!fs || fs->t != J_OBJ) { ck(c, 2, file, "element %d: faces must be an object", ei); continue; }
        if (!fs->n) ck(c, 1, file, "element %d: no faces (invisible)", ei);
        for (int fi = 0; fi < fs->n; fi++) {
            const char *dn = fs->keys[fi];
            J *f = fs->items[fi];
            if (!is_dir_name(dn)) { ck(c, 2, file, "element %d: \"%s\" is not a face direction", ei, dn); continue; }
            if (f->t != J_OBJ) { ck(c, 2, file, "element %d %s: face must be an object", ei, dn); continue; }
            for (int i = 0; i < f->n; i++) if (!key_in(f->keys[i], FACE)) ck(c, 1, file, "element %d %s: unknown key \"%s\" (ignored)", ei, dn, f->keys[i]);
            const char *tt = jstr(jget(f, "texture"));
            if (!tt || !*tt) ck(c, 2, file, "element %d %s: face needs a texture", ei, dn);
            else if (strchr(tt, ':') || strchr(tt, '/'))
                ck(c, 2, file, "element %d %s: face texture \"%s\" must name a slot of \"textures\" (like \"#side\"), not a texture id", ei, dn, tt);
            J *uv = jget(f, "uv");
            if (uv) {
                int ok = uv->t == J_ARR && uv->n == 4;
                for (int k = 0; ok && k < 4; k++) ok = uv->items[k]->t == J_NUM;
                if (!ok) ck(c, 2, file, "element %d %s: uv must be 4 numbers", ei, dn);
                else for (int k = 0; k < 4; k++) if (uv->items[k]->num < 0 || uv->items[k]->num > 16) { ck(c, 1, file, "element %d %s: uv outside 0..16 reads past the texture edge (in game that shows a neighbouring sprite from the atlas)", ei, dn); break; }
            }
            J *fr = jget(f, "rotation");
            if (fr && (fr->t != J_NUM || ((int)fr->num % 90) || fr->num < 0 || fr->num > 270)) ck(c, 2, file, "element %d %s: face rotation must be 0, 90, 180 or 270", ei, dn);
            J *cf = jget(f, "cullface");
            if (cf && (!jstr(cf) || (!is_dir_name(jstr(cf)) && strcmp(jstr(cf), "bottom")))) ck(c, 2, file, "element %d %s: cullface must be a direction", ei, dn);
            J *ti = jget(f, "tintindex");
            if (ti && ti->t != J_NUM) ck(c, 2, file, "element %d %s: tintindex must be a number", ei, dn);
        }
    }
    J *ds = jget(j, "display");
    if (ds && ds->t == J_OBJ)
        for (int i = 0; i < ds->n; i++) {
            if (!key_in(ds->keys[i], DISP)) ck(c, 1, file, "display: unknown slot \"%s\"", ds->keys[i]);
            J *d = ds->items[i];
            static const char *TR[] = {"rotation", "translation", "scale", NULL};
            for (int k = 0; TR[k]; k++) if (jget(d, TR[k]) && !num3(jget(d, TR[k]), -1e9, 1e9)) ck(c, 2, file, "display %s: %s must be 3 numbers", ds->keys[i], TR[k]);
        }
}

/* a model the game bakes (used by a blockstate or item): every face texture must resolve */
static void check_baked_model(Chk *c, const char *from, const char *mid, int code_drawn) {
    RModel m;
    if (resolve_model(mid, &m, NULL)) { ck(c, 2, from, "model %s: %s", mid, m.err); rmodel_free(&m); return; }
    if (m.generated) {
        if (!jget(m.textures, "layer0")) ck(c, 2, from, "model %s: item/generated without layer0", mid);
    } else if (!m.entity) {
        if ((!m.elements || !m.elements->n) && !code_drawn && !strstr(mid, "air"))
            ck(c, 0, from, "model %s has no elements: draws nothing unless code renders the block (block entity, fluid)", mid);
        List undef = {0};
        for (int ei = 0; m.elements && ei < m.elements->n; ei++) {
            J *fs = jget(m.elements->items[ei], "faces");
            for (int fi = 0; fs && fs->t == J_OBJ && fi < fs->n; fi++) {
                const char *tt = jstr(jget(fs->items[fi], "texture"));
                if (!tt || strchr(tt, ':') || strchr(tt, '/')) continue; /* reported on the model file */
                if (!face_ref(m.textures, tt)) list_add(&undef, tt[0] == '#' ? tt + 1 : tt);
            }
        }
        for (int i = 0; i < undef.n; i++) {
            int dup = 0;
            for (int k = 0; k < i && !dup; k++) dup = !strcmp(undef.v[k], undef.v[i]);
            if (!dup) ck(c, 2, from, "model %s: texture slot #%s is used by faces but never defined (missing texture in game)", mid, undef.v[i]);
        }
        list_free(&undef);
        const char *pt = resolve_ref(m.textures, "#particle");
        if (!pt) ck(c, 1, from, "model %s: no particle texture (breaking particles show the missing texture)", mid);
    }
    rmodel_free(&m);
}

static void check_variant_obj(Chk *c, const char *file, const char *where, const J *v, List *baked) {
    static const char *VK[] = {"model", "x", "y", "z", "uvlock", "weight", NULL};
    const J *list = v;
    int n = v->t == J_ARR ? v->n : 1;
    if (v->t == J_ARR && !v->n) { ck(c, 2, file, "%s: empty model list", where); return; }
    for (int i = 0; i < n; i++) {
        const J *o = v->t == J_ARR ? list->items[i] : v;
        if (o->t != J_OBJ) { ck(c, 2, file, "%s: entry must be an object", where); continue; }
        for (int k = 0; k < o->n; k++) if (!key_in(o->keys[k], VK)) ck(c, 1, file, "%s: unknown key \"%s\" (ignored)", where, o->keys[k]);
        const char *m = jstr(jget(o, "model"));
        if (!m) { ck(c, 2, file, "%s: entry needs a model", where); continue; }
        if (!res_exists("models", m, "block", ".json")) ck(c, 2, file, "%s: model %s not found", where, m);
        else list_add(baked, m);
        static const char *ROT[] = {"x", "y", "z", NULL};
        for (int k = 0; ROT[k]; k++) {
            J *r = jget(o, ROT[k]);
            if (r && (r->t != J_NUM || ((int)r->num % 90) || r->num != floor(r->num))) ck(c, 2, file, "%s: %s rotation must be a multiple of 90", where, ROT[k]);
        }
        J *w = jget(o, "weight");
        if (w && (w->t != J_NUM || w->num < 1)) ck(c, 2, file, "%s: weight must be a positive integer", where);
    }
}

static void check_when(Chk *c, const char *file, int part, const J *w) {
    if (w->t != J_OBJ) { ck(c, 2, file, "multipart %d: when must be an object", part); return; }
    J *or = jget(w, "OR"), *and = jget(w, "AND");
    if (or || and) {
        J *l = or ? or : and;
        if (w->n != 1) ck(c, 2, file, "multipart %d: OR/AND must be the only key", part);
        if (l->t != J_ARR) { ck(c, 2, file, "multipart %d: OR/AND takes a list", part); return; }
        for (int i = 0; i < l->n; i++) check_when(c, file, part, l->items[i]);
        return;
    }
    for (int i = 0; i < w->n; i++)
        if (w->items[i]->t != J_STR && w->items[i]->t != J_BOOL && w->items[i]->t != J_NUM)
            ck(c, 2, file, "multipart %d: condition %s must be a value like \"a|b\"", part, w->keys[i]);
}

static void check_blockstate(Chk *c, const char *file, const char *ns, const char *name, J *j, List *baked, int want_items, int want_lang, const J *lang) {
    if (j->t != J_OBJ) { ck(c, 2, file, "not a JSON object"); return; }
    J *vars = jget(j, "variants"), *mp = jget(j, "multipart");
    for (int i = 0; i < j->n; i++)
        if (strcmp(j->keys[i], "variants") && strcmp(j->keys[i], "multipart")) ck(c, 1, file, "unknown key \"%s\" (ignored)", j->keys[i]);
    if (vars && mp) ck(c, 2, file, "has both variants and multipart");
    if (!vars && !mp) ck(c, 2, file, "needs variants or multipart");
    if (vars) {
        if (vars->t != J_OBJ) ck(c, 2, file, "variants must be an object");
        else {
            static PDom dom[32];
            int nd = 0;
            char props0[512] = "";
            int mixed = 0;
            for (int i = 0; i < vars->n; i++) {
                char where[600], kb[512], names[512] = "";
                snprintf(where, sizeof where, "variant \"%s\"", vars->keys[i]);
                check_variant_obj(c, file, where, vars->items[i], baked);
                snprintf(kb, sizeof kb, "%s", vars->keys[i]);
                for (char *pr = strtok(kb, ","); pr; pr = strtok(NULL, ",")) {
                    char *eq = strchr(pr, '=');
                    if (!eq) { if (*pr) ck(c, 2, file, "variant key \"%s\": expected prop=value", vars->keys[i]); continue; }
                    *eq = 0;
                    pdom_add(dom, &nd, pr, eq + 1);
                    strncat(names, pr, sizeof names - strlen(names) - 2);
                    strcat(names, ",");
                }
                if (!i) snprintf(props0, sizeof props0, "%s", names);
                else if (strcmp(props0, names)) mixed = 1;
            }
            if (mixed) ck(c, 1, file, "variant keys use different property sets; every block state must match exactly one key");
            else if (nd) {
                long long prod = 1;
                for (int i = 0; i < nd; i++) prod *= dom[i].nv;
                if (prod > vars->n && prod <= 100000) {
                    /* list a few missing combinations */
                    int odo[32] = {0}, shown = 0;
                    long long missing = 0;
                    for (long long it = 0; it < prod; it++) {
                        int found = 0;
                        for (int k = 0; k < vars->n && !found; k++) {
                            int ok = 1;
                            for (int q = 0; q < nd && ok; q++) if (key_has(vars->keys[k], dom[q].k, dom[q].v[odo[q]]) != 1) ok = 0;
                            found = ok;
                        }
                        if (!found) {
                            missing++;
                            if (shown++ < 4) {
                                Str s = {0};
                                for (int q = 0; q < nd; q++) sappend(&s, "%s%s=%s", q ? "," : "", dom[q].k, dom[q].v[odo[q]]);
                                ck(c, 1, file, "no variant for %s (if the block has that state, it renders as the missing model)", s.buf);
                                sfree(&s);
                            }
                        }
                        for (int q = nd - 1; q >= 0; q--) { if (++odo[q] < dom[q].nv) break; odo[q] = 0; }
                    }
                    if (missing > 4) ck(c, 1, file, "... %lld combinations without a variant in all", missing);
                }
            }
        }
    }
    if (mp) {
        if (mp->t != J_ARR) ck(c, 2, file, "multipart must be a list");
        else
            for (int i = 0; i < mp->n; i++) {
                J *p = mp->items[i];
                char where[64];
                snprintf(where, sizeof where, "multipart %d", i);
                if (p->t != J_OBJ || !jget(p, "apply")) { ck(c, 2, file, "%s: needs apply", where); continue; }
                for (int k = 0; k < p->n; k++) if (strcmp(p->keys[k], "when") && strcmp(p->keys[k], "apply")) ck(c, 1, file, "%s: unknown key \"%s\"", where, p->keys[k]);
                check_variant_obj(c, file, where, jget(p, "apply"), baked);
                if (jget(p, "when")) check_when(c, file, i, jget(p, "when"));
            }
    }
    if (want_items) {
        char id[700];
        snprintf(id, sizeof id, "%s:%s", ns, name);
        RId r;
        char p[PATH_MAX];
        if (!rid_parse(id, &r, NULL) && !res_find("items", &r, ".json", p, sizeof p, NULL))
            ck(c, 1, file, "no items/%s.json: if the block has an item, it shows as missing in inventories", name);
    }
    if (want_lang) {
        char key[700];
        snprintf(key, sizeof key, "block.%s.%s", ns, name);
        if (!jget(lang, key)) ck(c, 1, file, "no \"%s\" in lang/en_us.json (the name shows as the raw key)", key);
    }
}

/* one item model node, walked the way ItemModels' codecs read them */
static void check_item_node(Chk *c, const char *file, const char *where, const J *o, List *baked) {
    if (!o || o->t != J_OBJ) { ck(c, 2, file, "%s must be an item model object", where); return; }
    const char *ty = jstr(jget(o, "type"));
    if (!ty) { ck(c, 2, file, "%s needs a \"type\"", where); return; }
    if (!strncmp(ty, "minecraft:", 10)) ty += 10;
    char sub[300];
    if (!strcmp(ty, "model") || !strcmp(ty, "special")) {
        const char *key = !strcmp(ty, "model") ? "model" : "base", *m = jstr(jget(o, key));
        if (!m) { ck(c, 2, file, "%s: %s needs \"%s\"", where, ty, key); return; }
        if (!res_exists("models", m, "item", ".json")) ck(c, 2, file, "%s: model %s not found", where, m);
        else list_add(baked, m);
        if (!strcmp(ty, "special") && !jget(o, "model")) ck(c, 2, file, "%s: special needs a \"model\" (the renderer)", where);
    } else if (!strcmp(ty, "composite")) {
        J *ms = jget(o, "models");
        if (!ms || ms->t != J_ARR) ck(c, 2, file, "%s: composite needs a \"models\" list", where);
        for (int i = 0; ms && ms->t == J_ARR && i < ms->n; i++) { snprintf(sub, sizeof sub, "%s.models[%d]", where, i); check_item_node(c, file, sub, ms->items[i], baked); }
    } else if (!strcmp(ty, "condition")) {
        static const char *K[] = {"on_true", "on_false"};
        for (int k = 0; k < 2; k++) { snprintf(sub, sizeof sub, "%s.%s", where, K[k]); check_item_node(c, file, sub, jget(o, K[k]), baked); }
    } else if (!strcmp(ty, "select") || !strcmp(ty, "range_dispatch")) {
        int sel = !strcmp(ty, "select");
        J *cs = jget(o, sel ? "cases" : "entries");
        if (!cs || cs->t != J_ARR) ck(c, 2, file, "%s: %s needs a \"%s\" list", where, ty, sel ? "cases" : "entries");
        for (int i = 0; cs && cs->t == J_ARR && i < cs->n; i++) {
            snprintf(sub, sizeof sub, "%s.%s[%d].model", where, sel ? "cases" : "entries", i);
            check_item_node(c, file, sub, jget(cs->items[i], "model"), baked);
        }
        if (jget(o, "fallback")) { snprintf(sub, sizeof sub, "%s.fallback", where); check_item_node(c, file, sub, jget(o, "fallback"), baked); }
    } else if (strcmp(ty, "empty") && strcmp(ty, "bundle/selected_item"))
        ck(c, 1, file, "%s: unknown item model type %s (fine only if a mod registers it)", where, jstr(jget(o, "type")));
}

static void check_texture(Chk *c, const char *file, const char *png) {
    int w, h;
    uint32_t *px;
    char e[200];
    if (png_read(png, &w, &h, &px, e, sizeof e)) { ck(c, 2, file, "cannot read PNG: %s", e); return; }
    free(px);
    char mp[PATH_MAX];
    snprintf(mp, sizeof mp, "%s.mcmeta", png);
    if (access(mp, R_OK)) return;
    J *m = json_load(mp, e, sizeof e);
    if (!m) { ck(c, 2, file, ".mcmeta: %s", e); return; }
    J *an = jget(m, "animation");
    if (an) {
        int mn = w < h ? w : h;
        int fw = (int)jnum(jget(an, "width"), mn), fh = (int)jnum(jget(an, "height"), mn);
        if (fw < 1 || fh < 1 || w % fw || h % fh) ck(c, 2, file, "animation frame %dx%d does not divide the %dx%d image", fw, fh, w, h);
        else {
            int nfr = (w / fw) * (h / fh);
            J *fr = jget(an, "frames");
            for (int i = 0; fr && fr->t == J_ARR && i < fr->n; i++) {
                J *f = fr->items[i];
                int idx = (int)jnum(f->t == J_OBJ ? jget(f, "index") : f, -1);
                if (idx < 0 || idx >= nfr) ck(c, 2, file, "animation frame %d: index %d out of range 0..%d", i, idx, nfr - 1);
                if (f->t == J_OBJ && jget(f, "time") && jnum(jget(f, "time"), 1) < 1) ck(c, 2, file, "animation frame %d: time must be >= 1", i);
            }
            J *ft = jget(an, "frametime");
            if (ft && jnum(ft, 1) < 1) ck(c, 2, file, "frametime must be >= 1");
        }
    }
    json_free(m);
}

static void cmd_check(Reply *r, char **a, int n) {
    int vanilla = take_flag(a, &n, "--vanilla");
    atlas_load();
    const char *root = vanilla ? S.vanilla : S.project;
    Chk c = {{0}, 0, 0, 0, 0};
    List baked = {0}, texrefs = {0}, projtex = {0}, models = {0};
    char ad[PATH_MAX];
    snprintf(ad, sizeof ad, "%s/assets", root);
    DIR *d = opendir(ad);
    if (!d) ERR("no assets/ under %s", root);
    struct dirent *de;
    List nss = {0};
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        int want = n < 2;
        for (int i = 1; i < n; i++) if (!strcmp(a[i], de->d_name)) want = 1;
        if (want) list_add(&nss, de->d_name);
    }
    closedir(d);
    if (nss.n > 1) qsort(nss.v, (size_t)nss.n, sizeof nss.v[0], cmp_strp);
    if (!nss.n) { list_free(&nss); ERR("no matching namespace under %s/assets", root); }
    sputn(&c.out, "", 0);
    if (!atl_vanilla) ck(&c, 1, "vanilla", "the vanilla extract has no atlases/ (made by an older cube): run `cube assets fetch` again for exact atlas checks");
    for (int ni = 0; ni < nss.n; ni++) {
        const char *ns = nss.v[ni];
        char dir[PATH_MAX], rel[PATH_MAX], path[PATH_MAX], e[300];
        /* models: shape of each file */
        List l = {0};
        snprintf(dir, sizeof dir, "%s/%s/models", ad, ns);
        walk_sorted(dir, ".json", &l);
        for (int i = 0; i < l.n; i++) {
            snprintf(path, sizeof path, "%s/%s.json", dir, l.v[i]);
            snprintf(rel, sizeof rel, "%s/models/%s.json", ns, l.v[i]);
            c.files++;
            J *j = json_load(path, e, sizeof e);
            if (!j) { ck(&c, 2, rel, "%s", e); continue; }
            char id[PATH_MAX];
            snprintf(id, sizeof id, "%s:%s", ns, l.v[i]);
            list_add(&models, id);
            check_model_file(&c, rel, id, j, &texrefs);
            json_free(j);
        }
        list_free(&l);
        /* blockstates */
        J *lang = NULL;
        snprintf(path, sizeof path, "%s/%s/lang/en_us.json", ad, ns);
        int want_lang = !vanilla && !access(path, R_OK);
        if (want_lang) lang = json_load(path, e, sizeof e);
        if (!vanilla && !want_lang) {
            snprintf(dir, sizeof dir, "%s/%s/blockstates", ad, ns);
            if (!access(dir, R_OK)) ck(&c, 1, ns, "no lang/en_us.json: block names show as raw keys");
        }
        snprintf(dir, sizeof dir, "%s/%s/blockstates", ad, ns);
        walk_sorted(dir, ".json", &l);
        for (int i = 0; i < l.n; i++) {
            snprintf(path, sizeof path, "%s/%s.json", dir, l.v[i]);
            snprintf(rel, sizeof rel, "%s/blockstates/%s.json", ns, l.v[i]);
            c.files++;
            J *j = json_load(path, e, sizeof e);
            if (!j) { ck(&c, 2, rel, "%s", e); continue; }
            List bk = {0};
            check_blockstate(&c, rel, ns, l.v[i], j, &bk, !vanilla, want_lang && lang, lang);
            for (int k = 0; k < bk.n; k++) { list_add(&baked, bk.v[k]); }
            /* every model the blockstate bakes must resolve its textures */
            for (int k = 0; k < bk.n; k++) {
                int dup = 0;
                for (int q = 0; q < k && !dup; q++) dup = !strcmp(bk.v[q], bk.v[k]);
                if (!dup) check_baked_model(&c, rel, bk.v[k], 0);
            }
            list_free(&bk);
            json_free(j);
        }
        list_free(&l);
        json_free(lang);
        /* items */
        snprintf(dir, sizeof dir, "%s/%s/items", ad, ns);
        walk_sorted(dir, ".json", &l);
        for (int i = 0; i < l.n; i++) {
            snprintf(path, sizeof path, "%s/%s.json", dir, l.v[i]);
            snprintf(rel, sizeof rel, "%s/items/%s.json", ns, l.v[i]);
            c.files++;
            J *j = json_load(path, e, sizeof e);
            if (!j) { ck(&c, 2, rel, "%s", e); continue; }
            static const char *ITK[] = {"model", "hand_animation_on_swap", "oversized_in_gui", "swap_animation_scale", NULL};
            for (int k = 0; j->t == J_OBJ && k < j->n; k++) if (!key_in(j->keys[k], ITK)) ck(&c, 1, rel, "unknown key \"%s\" (ignored)", j->keys[k]);
            List bk = {0};
            if (!jget(j, "model")) ck(&c, 2, rel, "needs \"model\"");
            else check_item_node(&c, rel, "model", jget(j, "model"), &bk);
            for (int k = 0; k < bk.n; k++) {
                int dup = 0;
                for (int q = 0; q < k && !dup; q++) dup = !strcmp(bk.v[q], bk.v[k]);
                if (!dup) check_baked_model(&c, rel, bk.v[k], 1);
                list_add(&baked, bk.v[k]);
            }
            list_free(&bk);
            json_free(j);
        }
        list_free(&l);
        /* textures */
        snprintf(dir, sizeof dir, "%s/%s/textures", ad, ns);
        walk_sorted(dir, ".png", &l);
        for (int i = 0; i < l.n; i++) {
            snprintf(path, sizeof path, "%s/%s.png", dir, l.v[i]);
            snprintf(rel, sizeof rel, "%s/textures/%s.png", ns, l.v[i]);
            c.files++;
            check_texture(&c, rel, path);
            char id[PATH_MAX];
            snprintf(id, sizeof id, "%s:%s", ns, l.v[i]);
            list_add(&projtex, id);
        }
        list_free(&l);
    }
    /* unused files (project only): textures no model names, models nothing bakes or inherits */
    if (!vanilla) {
        for (int i = 0; i < models.n; i++) {
            RModel m;
            if (!resolve_model(models.v[i], &m, NULL))
                for (int k = 0; k < m.textures->n; k++) if (m.textures->items[k]->t == J_STR) list_add(&texrefs, m.textures->items[k]->str);
            rmodel_free(&m);
        }
        for (int i = 0; i < projtex.n; i++) {
            int used = 0;
            for (int k = 0; k < texrefs.n && !used; k++) {
                RId rr;
                char key[600];
                if (texrefs.v[k][0] == '#' || rid_parse(texrefs.v[k], &rr, "block")) continue;
                rid_str(&rr, key, sizeof key);
                used = !strcmp(key, projtex.v[i]);
            }
            if (!used && (strstr(projtex.v[i], ":block/") || strstr(projtex.v[i], ":item/"))) ck(&c, 0, projtex.v[i], "texture not used by any model");
        }
        for (int i = 0; i < models.n; i++) {
            int used = 0;
            for (int k = 0; k < baked.n && !used; k++) {
                RId rr;
                char key[600];
                if (rid_parse(baked.v[k], &rr, "block")) continue;
                rid_str(&rr, key, sizeof key);
                used = !strcmp(key, models.v[i]);
            }
            for (int k = 0; k < models.n && !used; k++) {
                RId rr;
                char p[PATH_MAX], e2[200], key[600];
                if (rid_parse(models.v[k], &rr, "block") || !res_find("models", &rr, ".json", p, sizeof p, NULL)) continue;
                J *j = json_load(p, e2, sizeof e2);
                const char *par = jstr(jget(j, "parent"));
                if (par && !rid_parse(par, &rr, "block")) { rid_str(&rr, key, sizeof key); used = !strcmp(key, models.v[i]); }
                json_free(j);
            }
            if (!used) ck(&c, 0, models.v[i], "model not used by any blockstate, item or child model");
        }
    }
    r->has_data = 1;
    sappend(&r->data, "%s", c.out.buf);
    sappend(&r->line, "ok %s: %d files, %d error%s, %d warning%s, %d note%s", vanilla ? "vanilla" : "project", c.files, c.err, c.err == 1 ? "" : "s",
            c.warn, c.warn == 1 ? "" : "s", c.info, c.info == 1 ? "" : "s");
    sfree(&c.out);
    list_free(&baked); list_free(&texrefs); list_free(&projtex); list_free(&models); list_free(&nss);
}

static void state_report(Reply *r) {
    sappend(&r->line, "ok pos %.4g %.4g %.4g rot %.4g %.4g %.4g fov %.4g", S.cam.pos.x, S.cam.pos.y, S.cam.pos.z,
            S.cam.yaw, S.cam.pitch, S.cam.roll, S.cam.fov);
    r->has_data = 1;
    Str *o = &r->data;
    sappend(o, "showing\t%s (%d quads)\n", scene_desc, nquad);
    if (scene_note.len) sappend(o, "note\t%s\n", scene_note.buf);
    sappend(o, "project\t%s\n", S.project);
    char van[PATH_MAX];
    snprintf(van, sizeof van, "%s/assets/minecraft/models", S.vanilla);
    sappend(o, "vanilla\t%s%s\n", S.vanilla, access(van, R_OK) ? "  (MISSING: run `cube assets fetch`)" : "");
    sappend(o, "anim\t%s tick %.1f speed %g%s\n", S.playing ? "playing" : "paused", cur_tick(), S.speed, scene_animated() ? "" : " (nothing animated)");
    sappend(o, "view\tsize %dx%d grid %s shading %s bg #%06x tint #%06x\n", S.w, S.h, S.grid ? "on" : "off",
            S.shading ? "on" : "off", S.bg, S.tint);
    sappend(o, "light\t%s sky %d gamma %g ao %s\n", L.on ? "on" : "off", L.sky, L.gamma, L.ao ? "on" : "off");
    sappend(o, "scene\t%d placements%s\n", nplaces, show.kind == SHOW_SCENE ? " (showing)" : " (show scene)");
    sappend(o, "target\t%.4g %.4g %.4g\n", S.target.x, S.target.y, S.target.z);
}

static void cmd_render(Reply *r, char **a, int n) {
    char *tk = take_opt(a, &n, "--tick");
    int w = S.w, h = S.h;
    float tick = (float)cur_tick();
    if (tk && parse_f(tk, &tick)) ERR("--tick takes a number");
    if (n != 2 && n != 4) ERR("usage: render PATH [W H] [--tick T]");
    if (n == 4 && (parse_i(a[2], &w) || parse_i(a[3], &h) || w < 1 || h < 1 || w > 8192 || h > 8192)) ERR("W H must be in 1..8192");
    if (a[1][0] != '/') ERR("PATH must be absolute");
    Target t;
    if (!target_alloc(&t, w, h)) { target_free(&t); ERR("out of memory"); }
    render(&t, tick);
    int rc = png_write(a[1], t.px, w, h, 0);
    target_free(&t);
    if (rc) ERR("cannot write %s: %s", a[1], strerror(errno));
    sappend(&r->line, "ok %s %dx%d tick %.1f", a[1], w, h, tick);
}


static void set_root(char *dst, const char *src) {
    char b[PATH_MAX];
    snprintf(b, sizeof b, "%s", src);
    size_t l = strlen(b);
    while (l > 1 && b[l - 1] == '/') b[--l] = 0;
    snprintf(dst, PATH_MAX, "%s", b);
}

static void reload_all(void) {
    for (int i = 0; i < ntex; i++) tex_load(texs[i]);
    scene_rebuild();
}

static void dispatch(Reply *r, char *line, const char *payload, size_t plen) {
    char *a[512];
    int n = 0;
    for (char *p = strtok(line, " \t\r"); p; p = strtok(NULL, " \t\r")) {
        if (n == 512) ERR("too many arguments");
        a[n++] = p;
    }
    if (!n) ERR("empty command");
    watch_poll();
    const char *c = a[0];
    if (!strcmp(c, "ping")) sappend(&r->line, "ok pong");
    else if (!strcmp(c, "camera")) cmd_camera(r, a, n);
    else if (!strcmp(c, "show")) cmd_show(r, a, n);
    else if (!strcmp(c, "texture") && n >= 2 && !strcmp(a[1], "timeline")) texture_timeline(r, a, n);
    else if (!strcmp(c, "texture") && n >= 2 && (!strcmp(a[1], "stats") || !strcmp(a[1], "resize") || !strcmp(a[1], "quantize")))
        cmd_texture_v3(r, a, n);
    else if (!strcmp(c, "texture")) cmd_texture(r, a, n, payload, plen);
    else if (!strcmp(c, "pixel")) cmd_pixel(r, a, n);
    else if (!strcmp(c, "model")) cmd_model(r, a, n, payload, plen);
    else if (!strcmp(c, "scene")) cmd_scene(r, a, n, payload, plen);
    else if (!strcmp(c, "light")) cmd_light(r, a, n);
    else if (!strcmp(c, "lint")) cmd_lint(r, a, n);
    else if (!strcmp(c, "block")) {
        if (n >= 2 && !strcmp(a[1], "list")) {
            int count;
            r->has_data = 1;
            list_resources("blockstates", ".json", n > 2 ? a[2] : NULL, &r->data, &count);
            sappend(&r->line, "ok %d", count);
        } else if (n == 3 && !strcmp(a[1], "get")) {
            RId rid;
            char p[PATH_MAX];
            if (rid_parse(a[2], &rid, NULL) || !res_find("blockstates", &rid, ".json", p, sizeof p, NULL)) ERR("blockstate %s not found", a[2]);
            size_t l;
            char *d = read_file(p, &l);
            r->has_data = 1;
            if (d) { sputn(&r->data, d, l); free(d); }
            sappend(&r->line, "ok %s", p);
        } else ERR("usage: block list [FILTER] | block get NAME");
    }
    else if (!strcmp(c, "export")) cmd_export(r, a, n);
    else if (!strcmp(c, "render") && n >= 2 && !strcmp(a[1], "states")) render_states(r, a, n);
    else if (!strcmp(c, "render") && n >= 2 && !strcmp(a[1], "ticks")) render_ticks(r, a, n);
    else if (!strcmp(c, "render") && n >= 2 && !strcmp(a[1], "gif")) render_gif(r, a, n);
    else if (!strcmp(c, "render")) cmd_render(r, a, n);
    else if (!strcmp(c, "check")) cmd_check(r, a, n);
    else if (!strcmp(c, "anim")) {
        float v;
        if (n == 2 && !strcmp(a[1], "play")) { if (!S.playing) { S.tick_t0 = now_s(); S.playing = 1; } }
        else if (n == 2 && !strcmp(a[1], "pause")) { S.tick_base = cur_tick(); S.playing = 0; }
        else if (n == 3 && !strcmp(a[1], "tick") && !parse_f(a[2], &v)) { S.tick_base = v; S.tick_t0 = now_s(); }
        else if (n == 3 && !strcmp(a[1], "speed") && !parse_f(a[2], &v) && v >= 0) { S.tick_base = cur_tick(); S.tick_t0 = now_s(); S.speed = v; }
        else if (n != 1) ERR("usage: anim [play|pause|tick T|speed X]");
        S.dirty = 1;
        sappend(&r->line, "ok %s tick %.1f speed %g", S.playing ? "playing" : "paused", cur_tick(), S.speed);
    } else if (!strcmp(c, "grid") || !strcmp(c, "shading")) {
        int v;
        if (n != 2 || (v = on_off(a[1])) < 0) ERR("usage: %s on|off", c);
        *(!strcmp(c, "grid") ? &S.grid : &S.shading) = v;
        S.dirty = 1;
        sappend(&r->line, "ok");
    } else if (!strcmp(c, "bg") || !strcmp(c, "tint")) {
        uint32_t col;
        if (n != 2 || parse_color(a[1], &col)) ERR("usage: %s COLOR", c);
        *(!strcmp(c, "bg") ? &S.bg : &S.tint) = col & 0xffffff;
        S.dirty = 1;
        sappend(&r->line, "ok");
    } else if (!strcmp(c, "project") || !strcmp(c, "assets")) {
        char *dst = !strcmp(c, "project") ? S.project : S.vanilla;
        if (n == 2) {
            if (a[1][0] != '/') ERR("path must be absolute");
            set_root(dst, a[1]);
            reload_all();
        } else if (n != 1) ERR("usage: %s [DIR]", c);
        sappend(&r->line, "ok %s", dst);
    } else if (!strcmp(c, "reload")) {
        reload_all();
        show_report(r);
    } else if (!strcmp(c, "state")) state_report(r);
    else if (!strcmp(c, "quit")) { S.quit = 1; sappend(&r->line, "ok"); }
    else ERR("unknown command: %s (cube -h)", c);
}

/* ---------------------------------------------------------------- socket */

static char g_sock[sizeof(((struct sockaddr_un *)0)->sun_path)];

static int sock_path(const char *opt) {
    const char *p = opt ? opt : getenv("CUBE_SOCKET");
    char buf[PATH_MAX];
    if (!p || !*p) {
        const char *rt = getenv("XDG_RUNTIME_DIR");
        if (rt && *rt) snprintf(buf, sizeof buf, "%s/cube.sock", rt);
        else snprintf(buf, sizeof buf, "/tmp/cube-%d.sock", (int)getuid());
        p = buf;
    }
    if (strlen(p) >= sizeof g_sock) { fprintf(stderr, "cube: socket path too long: %s\n", p); return -1; }
    strcpy(g_sock, p);
    return 0;
}

static int sock_connect(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    strcpy(sa.sun_path, g_sock);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) { close(fd); return -1; }
    return fd;
}

static int write_all(int fd, const char *p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) { struct pollfd pf = {fd, POLLOUT, 0}; poll(&pf, 1, 1000); continue; }
            return -1;
        }
        p += w; n -= (size_t)w;
    }
    return 0;
}

/* Protocol: one command per line. A line ending in "<<N" is followed by N raw
 * payload bytes. Replies: "ok ...", "err ...", or "ok ... <<N" + N bytes. */
typedef struct { int fd; Str in; } Client;
static Client cli[MAXCLI];
static int lfd = -1;
#define INMAX (64 * 1024 * 1024)

static void client_drop(Client *c) { close(c->fd); sfree(&c->in); c->fd = -1; }

static int handle_one(Client *c) {
    char *nl = c->in.len ? memchr(c->in.buf, '\n', c->in.len) : NULL;
    if (!nl) return 0;
    size_t linelen = (size_t)(nl - c->in.buf);
    char *line = strndup(c->in.buf, linelen);
    size_t plen = 0, used = linelen + 1;
    int has_payload = 0;
    char *mark = strstr(line, "<<");
    if (mark && (mark == line || mark[-1] == ' ')) {
        char *e;
        unsigned long long v = strtoull(mark + 2, &e, 10);
        if (e != mark + 2 && !*e && v <= INMAX) {
            if (c->in.len - used < v) { free(line); return 0; } /* wait for the rest */
            plen = (size_t)v;
            has_payload = 1;
            *mark = 0;
        }
    }
    Reply r = {0};
    sputn(&r.line, "", 0);
    sputn(&r.data, "", 0);
    dispatch(&r, line, has_payload ? c->in.buf + used : NULL, plen);
    if (has_payload) used += plen;
    free(line);
    Str out = {0};
    if (r.has_data && !strncmp(r.line.buf, "ok", 2)) {
        sappend(&out, "%s <<%zu\n", r.line.buf, r.data.len);
        sputn(&out, r.data.buf, r.data.len);
    } else sappend(&out, "%s\n", r.line.buf);
    int bad = write_all(c->fd, out.buf, out.len);
    sfree(&out); sfree(&r.line); sfree(&r.data);
    memmove(c->in.buf, c->in.buf + used, c->in.len - used);
    c->in.len -= used;
    if (bad) { client_drop(c); return 0; }
    return 1;
}

static void client_read(Client *c) {
    char buf[65536];
    for (;;) {
        ssize_t n = read(c->fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) break;
        if (n <= 0) { client_drop(c); return; }
        sputn(&c->in, buf, (size_t)n);
        if (c->in.len > INMAX + 65536) { write_all(c->fd, "err request too large\n", 22); client_drop(c); return; }
    }
    while (c->fd >= 0 && handle_one(c)) {}
}

static int server_listen(void) {
    int probe = sock_connect();
    if (probe >= 0) { close(probe); fprintf(stderr, "cube: already serving on %s\n", g_sock); return -1; }
    unlink(g_sock);
    lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    strcpy(sa.sun_path, g_sock);
    mode_t old = umask(077);
    int rc = bind(lfd, (struct sockaddr *)&sa, sizeof sa);
    umask(old);
    if (rc < 0 || listen(lfd, 16) < 0) { fprintf(stderr, "cube: %s: %s\n", g_sock, strerror(errno)); return -1; }
    fcntl(lfd, F_SETFL, O_NONBLOCK);
    for (int i = 0; i < MAXCLI; i++) cli[i].fd = -1;
    return 0;
}

static void server_poll(int timeout_ms) {
    struct pollfd pf[MAXCLI + 1];
    int map[MAXCLI + 1], n = 0;
    pf[n].fd = lfd; pf[n].events = POLLIN; map[n++] = -1;
    for (int i = 0; i < MAXCLI; i++)
        if (cli[i].fd >= 0) { pf[n].fd = cli[i].fd; pf[n].events = POLLIN; map[n++] = i; }
    if (poll(pf, (nfds_t)n, timeout_ms) <= 0) return;
    for (int k = 0; k < n; k++) {
        if (!pf[k].revents) continue;
        if (map[k] < 0) {
            int fd;
            while ((fd = accept(lfd, NULL, NULL)) >= 0) {
                int i;
                for (i = 0; i < MAXCLI && cli[i].fd >= 0; i++) {}
                if (i == MAXCLI) { write_all(fd, "err too many clients\n", 21); close(fd); continue; }
                fcntl(fd, F_SETFL, O_NONBLOCK);
                cli[i].fd = fd;
                memset(&cli[i].in, 0, sizeof cli[i].in);
            }
        } else client_read(&cli[map[k]]);
    }
}

static void server_close(void) {
    for (int i = 0; i < MAXCLI; i++) if (cli[i].fd >= 0) client_drop(&cli[i]);
    if (lfd >= 0) { close(lfd); unlink(g_sock); }
}

static void on_signal(int s) { (void)s; S.quit = 1; }

/* ---------------------------------------------------------------- window */

#ifndef CUBE_NO_SDL
static void orbit_drag(float dx, float dy) {
    V3 p = vsub(S.cam.pos, S.target);
    float r = vlen(p);
    if (r < 1e-4f) return;
    float yaw = atan2f(p.x, p.z), pitch = asinf(p.y / r);
    yaw -= dx * 0.008f;
    pitch += dy * 0.008f;
    float lim = rad(89.0f);
    pitch = pitch > lim ? lim : pitch < -lim ? -lim : pitch;
    S.cam.pos = vadd(S.target, v3(sinf(yaw) * cosf(pitch) * r, sinf(pitch) * r, cosf(yaw) * cosf(pitch) * r));
    cam_lookat(&S.cam, S.target);
}

static int run_window(void) {
    if (SDL_Init(SDL_INIT_VIDEO) != 0) { fprintf(stderr, "cube: SDL: %s\n", SDL_GetError()); return 1; }
    SDL_Window *win = SDL_CreateWindow("cube", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, S.w, S.h,
                                       SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!win) { fprintf(stderr, "cube: SDL window: %s\n", SDL_GetError()); return 1; }
    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_PRESENTVSYNC);
    if (!ren) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    if (!ren) { fprintf(stderr, "cube: SDL renderer: %s\n", SDL_GetError()); return 1; }
    SDL_Texture *tx = NULL;
    Target t = {0};
    int tw = 0, th = 0;
    Uint64 last = SDL_GetPerformanceCounter();
    double last_watch = 0;
    char last_title[800] = "";
    S.dirty = 1;
    while (!S.quit) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) S.quit = 1;
            else if (e.type == SDL_WINDOWEVENT) S.dirty = 1;
            else if (e.type == SDL_MOUSEMOTION && (e.motion.state & SDL_BUTTON_LMASK)) {
                orbit_drag((float)e.motion.xrel, (float)e.motion.yrel);
                S.dirty = 1;
            } else if (e.type == SDL_MOUSEMOTION && (e.motion.state & SDL_BUTTON_RMASK)) {
                S.cam.yaw = wrap180(S.cam.yaw - e.motion.xrel * 0.25f);
                S.cam.pitch -= e.motion.yrel * 0.25f;
                if (S.cam.pitch > 89) S.cam.pitch = 89;
                if (S.cam.pitch < -89) S.cam.pitch = -89;
                S.dirty = 1;
            } else if (e.type == SDL_MOUSEWHEEL) {
                V3 rel = vsub(S.cam.pos, S.target);
                float r = vlen(rel), k = powf(0.9f, (float)e.wheel.y);
                if (r * k > 0.3f || k > 1) S.cam.pos = vadd(S.target, vscale(rel, k));
                S.dirty = 1;
            } else if (e.type == SDL_KEYDOWN && !e.key.repeat) {
                if (e.key.keysym.sym == SDLK_r) { cam_frame(40, 30); S.dirty = 1; }
                else if (e.key.keysym.sym == SDLK_p) {
                    if (S.playing) { S.tick_base = cur_tick(); S.playing = 0; }
                    else { S.tick_t0 = now_s(); S.playing = 1; }
                    S.dirty = 1;
                }
            }
        }
        Uint64 nowc = SDL_GetPerformanceCounter();
        float dt = (float)(nowc - last) / (float)SDL_GetPerformanceFrequency();
        last = nowc;
        if (dt > 0.1f) dt = 0.1f;
        const Uint8 *k = SDL_GetKeyboardState(NULL);
        V3 rr, u, b, mv = v3(0, 0, 0);
        cam_basis(&S.cam, &rr, &u, &b);
        V3 fwd = v3(-b.x, 0, -b.z), side = v3(rr.x, 0, rr.z);
        float fl = vlen(fwd), sl = vlen(side);
        if (fl > 1e-6f) fwd = vscale(fwd, 1 / fl);
        if (sl > 1e-6f) side = vscale(side, 1 / sl);
        if (k[SDL_SCANCODE_W]) mv = vadd(mv, fwd);
        if (k[SDL_SCANCODE_S]) mv = vsub(mv, fwd);
        if (k[SDL_SCANCODE_D]) mv = vadd(mv, side);
        if (k[SDL_SCANCODE_A]) mv = vsub(mv, side);
        if (k[SDL_SCANCODE_SPACE] || k[SDL_SCANCODE_E]) mv.y += 1;
        if (k[SDL_SCANCODE_LSHIFT] || k[SDL_SCANCODE_Q]) mv.y -= 1;
        float turn = 90.0f * dt;
        if (k[SDL_SCANCODE_LEFT]) { S.cam.yaw = wrap180(S.cam.yaw + turn); S.dirty = 1; }
        if (k[SDL_SCANCODE_RIGHT]) { S.cam.yaw = wrap180(S.cam.yaw - turn); S.dirty = 1; }
        if (k[SDL_SCANCODE_UP]) { S.cam.pitch = fminf(89, S.cam.pitch + turn); S.dirty = 1; }
        if (k[SDL_SCANCODE_DOWN]) { S.cam.pitch = fmaxf(-89, S.cam.pitch - turn); S.dirty = 1; }
        if (vlen(mv) > 0) { S.cam.pos = vadd(S.cam.pos, vscale(mv, 2.5f * dt)); S.dirty = 1; }

        server_poll(0);
        double tnow = now_s();
        if (tnow - last_watch > 0.25) { watch_poll(); last_watch = tnow; }
        if (S.playing && scene_animated()) S.dirty = 1;

        int ow, oh;
        SDL_GetRendererOutputSize(ren, &ow, &oh);
        if (ow < 1) ow = 1;
        if (oh < 1) oh = 1;
        if (ow != tw || oh != th) {
            if (tx) SDL_DestroyTexture(tx);
            target_free(&t);
            tx = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, ow, oh);
            if (!tx || !target_alloc(&t, ow, oh)) { fprintf(stderr, "cube: out of memory\n"); return 1; }
            tw = ow; th = oh;
            int lw, lh;
            SDL_GetWindowSize(win, &lw, &lh);
            S.w = lw; S.h = lh;
            S.dirty = 1;
        }
        if (S.dirty) {
            render(&t, cur_tick());
            SDL_UpdateTexture(tx, NULL, t.px, tw * 4);
            S.dirty = 0;
            char title[800];
            snprintf(title, sizeof title, "cube  %s", scene_desc);
            if (strcmp(title, last_title)) { SDL_SetWindowTitle(win, title); snprintf(last_title, sizeof last_title, "%s", title); }
        }
        SDL_RenderClear(ren);
        SDL_RenderCopy(ren, tx, NULL, NULL);
        SDL_RenderPresent(ren);
        Uint32 fl2 = SDL_GetWindowFlags(win);
        if (!(fl2 & SDL_WINDOW_SHOWN) || (fl2 & SDL_WINDOW_MINIMIZED)) SDL_Delay(16);
    }
    target_free(&t);
    if (tx) SDL_DestroyTexture(tx);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
#endif

static void default_roots(void) {
    const char *home = getenv("HOME");
    const char *p = getenv("CUBE_PROJECT"), *v = getenv("CUBE_ASSETS");
    char b[PATH_MAX];
    if (p && *p) set_root(S.project, p);
    else { snprintf(b, sizeof b, "%s/.local/share/cube/pack", home ? home : "/tmp"); set_root(S.project, b); }
    if (v && *v) set_root(S.vanilla, v);
    else { snprintf(b, sizeof b, "%s/.cache/cube/vanilla/current", home ? home : "/tmp"); set_root(S.vanilla, b); }
}

static int serve(int argc, char **argv) {
    int headless = 0;
    S.w = 960; S.h = 720;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--headless")) headless = 1;
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) {
            if (sscanf(argv[++i], "%dx%d", &S.w, &S.h) != 2 || S.w < 1 || S.h < 1 || S.w > 8192 || S.h > 8192) {
                fprintf(stderr, "cube: --size WxH\n");
                return 2;
            }
        } else if (!strcmp(argv[i], "--project") && i + 1 < argc) set_root(S.project, argv[++i]);
        else if (!strcmp(argv[i], "--assets") && i + 1 < argc) set_root(S.vanilla, argv[++i]);
        else { fprintf(stderr, "cube: serve: unknown option %s\n", argv[i]); return 2; }
    }
#ifdef CUBE_NO_SDL
    headless = 1;
#endif
    S.cam = default_camera();
    S.grid = 1; S.shading = 1; S.bg = 0x3a3a3a; S.tint = 0x91bd59; S.speed = 1;
    S.playing = 1; S.tick_t0 = now_s();
    tex_make_missing(&missing_tex);
    snprintf(missing_tex.id, sizeof missing_tex.id, "missingno");
    missing_tex.nseq = 1;
    static int z = 0, one = 1;
    missing_tex.sidx = &z; missing_tex.stime = &one; missing_tex.total = 1;
    sputn(&scene_note, "", 0);
    show.kind = SHOW_BLOCK;
    snprintf(show.id, sizeof show.id, "minecraft:grass_block");
    scene_rebuild();
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    if (server_listen()) return 1;
    fprintf(stderr, "cube: serving on %s%s\n  project %s\n  vanilla %s\n", g_sock, headless ? " (headless)" : "", S.project, S.vanilla);
    int rc = 0;
    if (headless) while (!S.quit) server_poll(-1);
#ifndef CUBE_NO_SDL
    else rc = run_window();
#endif
    server_close();
    return rc;
}

/* ---------------------------------------------------------------- client */

static int read_reply(int fd, Str *line, Str *data, Str *pending) {
    line->len = 0; data->len = 0;
    char buf[65536];
    for (;;) {
        char *nl = pending->len ? memchr(pending->buf, '\n', pending->len) : NULL;
        if (nl) {
            size_t ll = (size_t)(nl - pending->buf);
            sputn(line, pending->buf, ll);
            size_t used = ll + 1, want = 0;
            char *mark = strstr(line->buf, " <<");
            if (mark && !strncmp(line->buf, "ok", 2)) {
                want = (size_t)strtoull(mark + 3, NULL, 10);
                *mark = 0;
                line->len = (size_t)(mark - line->buf);
                while (pending->len - used < want) {
                    ssize_t n = read(fd, buf, sizeof buf);
                    if (n < 0 && errno == EINTR) continue;
                    if (n <= 0) return -1;
                    sputn(pending, buf, (size_t)n);
                }
                sputn(data, pending->buf + used, want);
                used += want;
            }
            memmove(pending->buf, pending->buf + used, pending->len - used);
            pending->len -= used;
            return 0;
        }
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        sputn(pending, buf, (size_t)n);
    }
}

static int print_reply(const Str *line, const Str *data) {
    if (!strncmp(line->buf, "err", 3)) { fprintf(stderr, "cube: %s\n", line->buf[3] ? line->buf + 4 : "error"); return 1; }
    const char *body = line->buf[2] ? line->buf + 3 : "";
    if (data->len) {
        if (*body) fprintf(stderr, "%s\n", body); /* summary to stderr, data to stdout */
        fwrite(data->buf, 1, data->len, stdout);
    } else if (*body) puts(body);
    return 0;
}

static int abs_arg(char *out, size_t n, const char *arg) {
    if (arg[0] == '/') { snprintf(out, n, "%s", arg); return 0; }
    if (arg[0] == '~' && arg[1] == '/') { snprintf(out, n, "%s%s", getenv("HOME") ? getenv("HOME") : "", arg + 1); return 0; }
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd)) return -1;
    snprintf(out, n, "%s/%s", cwd, arg);
    return 0;
}

static int opt_has_value(const char *o) {
    static const char *v[] = {"--light", "--palette-from", "--drop", "--vary", "--cell", "--cols", "--angle", "--from", "--to", "--step", "--ticks", "--like", "--name", "--frame", "--frames", "--scale", "--tick", "--x", "--y", "--size", "--project", "--assets", NULL};
    for (int k = 0; v[k]; k++) if (!strcmp(o, v[k])) return 1;
    return 0;
}

/* which positional arguments are local file paths, per command */
static int is_path_arg(int argc, char **argv, int i) {
    const char *c = argv[0], *s = argc > 1 ? argv[1] : "";
    /* map argv index to its positional index, skipping --options and their values */
    int pos = 0;
    for (int k = 0; k <= i; k++) {
        if (!strncmp(argv[k], "--", 2)) { if (k == i) return 0; if (opt_has_value(argv[k])) { k++; if (k == i) return 0; } continue; }
        if (k == i) break;
        pos++;
    }
    i = pos;
    if (!strcmp(c, "render")) return (!strcmp(s, "states") || !strcmp(s, "ticks") || !strcmp(s, "gif")) ? i == 2 : i == 1;
    if (!strcmp(c, "texture") && !strcmp(s, "timeline")) return i == 3;
    if (!strcmp(c, "project") || !strcmp(c, "assets")) return i == 1;
    if (!strcmp(c, "export")) return i == 2 && strncmp(argv[i - 1], "--", 2);
    if (!strcmp(c, "texture") && !strcmp(s, "view")) return i == 3;
    if (!strcmp(c, "scene") && (!strcmp(s, "load") || !strcmp(s, "save"))) return i == 2 && strcmp(argv[2], "-");
    if (!strcmp(c, "texture") && !strcmp(s, "import")) return i == 3 || i == 4;
    return 0;
}

static int needs_stdin(int argc, char **argv) {
    if (argc < 3) return 0;
    if (!strcmp(argv[0], "model") && !strcmp(argv[1], "set")) return 1;
    if (!strcmp(argv[0], "texture") && !strcmp(argv[1], "set")) return 1;
    if (!strcmp(argv[0], "texture") && !strcmp(argv[1], "anim") && argc == 4 && !strcmp(argv[3], "-")) return 1;
    if (!strcmp(argv[0], "scene") && !strcmp(argv[1], "load") && !strcmp(argv[2], "-")) return 1;
    return 0;
}

static int client(int argc, char **argv) {
    Str line = {0};
    sputn(&line, "", 0);
    int pay = needs_stdin(argc, argv);
    if (pay && !strcmp(argv[argc - 1], "-")) argc--;
    for (int i = 0; i < argc; i++) {
        if (strpbrk(argv[i], " \t\r\n") || !*argv[i]) { fprintf(stderr, "cube: arguments may not be empty or contain whitespace\n"); return 2; }
        const char *arg = argv[i];
        char absb[PATH_MAX];
        if (is_path_arg(argc, argv, i)) { if (abs_arg(absb, sizeof absb, arg)) { perror("cube: getcwd"); return 1; } arg = absb; }
        sappend(&line, "%s%s", i ? " " : "", arg);
    }
    Str payload = {0};
    if (pay) {
        char buf[65536];
        size_t n;
        sputn(&payload, "", 0);
        while ((n = fread(buf, 1, sizeof buf, stdin)) > 0) sputn(&payload, buf, n);
        sappend(&line, " <<%zu", payload.len);
    }
    sputn(&line, "\n", 1);
    int fd = sock_connect();
    if (fd < 0) { fprintf(stderr, "cube: no server on %s (start one with: cube serve)\n", g_sock); return 1; }
    signal(SIGPIPE, SIG_IGN);
    if (write_all(fd, line.buf, line.len) || (pay && write_all(fd, payload.buf, payload.len))) { perror("cube: write"); return 1; }
    Str rl = {0}, rd = {0}, pend = {0};
    sputn(&rl, "", 0); sputn(&rd, "", 0); sputn(&pend, "", 0);
    if (read_reply(fd, &rl, &rd, &pend)) { fprintf(stderr, "cube: server closed the connection\n"); return 1; }
    close(fd);
    return print_reply(&rl, &rd);
}

static int batch(void) {
    int fd = sock_connect();
    if (fd < 0) { fprintf(stderr, "cube: no server on %s (start one with: cube serve)\n", g_sock); return 1; }
    signal(SIGPIPE, SIG_IGN);
    char *ln = NULL;
    size_t cap = 0;
    ssize_t n;
    int rc = 0;
    Str rl = {0}, rd = {0}, pend = {0};
    sputn(&rl, "", 0); sputn(&rd, "", 0); sputn(&pend, "", 0);
    while ((n = getline(&ln, &cap, stdin)) > 0) {
        while (n && (ln[n - 1] == '\n' || ln[n - 1] == '\r')) ln[--n] = 0;
        char *p = ln;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') continue;
        if (write_all(fd, p, strlen(p)) || write_all(fd, "\n", 1) || read_reply(fd, &rl, &rd, &pend)) {
            fprintf(stderr, "cube: server closed the connection\n");
            return 1;
        }
        puts(rl.buf);
        if (rd.len) fwrite(rd.buf, 1, rd.len, stdout);
        if (!strncmp(rl.buf, "err", 3)) rc = 1;
    }
    close(fd);
    return rc;
}

/* -------------------------------------------------------- assets fetch */

static int run(char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) { execvp(argv[0], argv); _exit(127); }
    int st;
    while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int vercmp(const char *a, const char *b) {
    while (*a || *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            long x = strtol(a, (char **)&a, 10), y = strtol(b, (char **)&b, 10);
            if (x != y) return x < y ? -1 : 1;
        } else {
            if (*a != *b) return (unsigned char)*a < (unsigned char)*b ? -1 : 1;
            a++; b++;
        }
    }
    return 0;
}

static int fetch_json(const char *url, const char *tmp, J **out) {
    char *cv[] = {"curl", "-fsSL", "--retry", "2", "-o", (char *)tmp, (char *)url, NULL};
    if (run(cv)) { fprintf(stderr, "cube: download failed: %s\n", url); return -1; }
    char e[200];
    *out = json_load(tmp, e, sizeof e);
    if (!*out) { fprintf(stderr, "cube: %s: %s\n", url, e); return -1; }
    return 0;
}

static int assets_fetch(int argc, char **argv) {
    const char *home = getenv("HOME");
    char ver[128] = "", dest[PATH_MAX], jar[PATH_MAX] = "", tmp[PATH_MAX];
    if (argc > 0) snprintf(ver, sizeof ver, "%s", argv[0]);
    snprintf(dest, sizeof dest, "%s/.cache/cube/vanilla", home);
    snprintf(tmp, sizeof tmp, "%s/.cache/cube/tmp-%d", home, (int)getpid());
    mkdirs_for(tmp);
    if (!ver[0] || !strcmp(ver, "latest")) {
        /* newest version a local jar exists for (loom cache, Prism), else Mojang's latest release */
        const char *dirs[][2] = {
            {"%s/.gradle/caches/fabric-loom", "%s/%s/minecraft-client.jar"},
            {"%s/Library/Application Support/PrismLauncher/libraries/com/mojang/minecraft", "%s/%s/minecraft-%s-client.jar"},
            {"%s/.local/share/PrismLauncher/libraries/com/mojang/minecraft", "%s/%s/minecraft-%s-client.jar"},
        };
        for (size_t k = 0; k < sizeof dirs / sizeof *dirs; k++) {
            char base[PATH_MAX];
            snprintf(base, sizeof base, dirs[k][0], home);
            DIR *d = opendir(base);
            struct dirent *e;
            while (d && (e = readdir(d))) {
                if (e->d_name[0] == '.' || !isdigit((unsigned char)e->d_name[0])) continue;
                char p[PATH_MAX];
                snprintf(p, sizeof p, dirs[k][1], base, e->d_name, e->d_name);
                if (access(p, R_OK) == 0 && (!ver[0] || vercmp(e->d_name, ver) > 0)) snprintf(ver, sizeof ver, "%s", e->d_name);
            }
            if (d) closedir(d);
        }
        if (!strcmp(ver, "latest")) ver[0] = 0;
    }
    const char *cands[] = {
        "%s/.gradle/caches/fabric-loom/%s/minecraft-client.jar",
        "%s/Library/Application Support/PrismLauncher/libraries/com/mojang/minecraft/%s/minecraft-%s-client.jar",
        "%s/.local/share/PrismLauncher/libraries/com/mojang/minecraft/%s/minecraft-%s-client.jar",
        "%s/Library/Application Support/minecraft/versions/%s/%s.jar",
        "%s/.minecraft/versions/%s/%s.jar",
    };
    for (size_t i = 0; ver[0] && i < sizeof cands / sizeof *cands && !jar[0]; i++) {
        char p[PATH_MAX];
        snprintf(p, sizeof p, cands[i], home, ver, ver);
        if (access(p, R_OK) == 0) snprintf(jar, sizeof jar, "%s", p);
    }
    char dl[PATH_MAX];
    snprintf(dl, sizeof dl, "%s.jar", tmp);
    if (!jar[0]) {
        J *man;
        char mp[PATH_MAX];
        snprintf(mp, sizeof mp, "%s.manifest.json", tmp);
        if (fetch_json("https://piston-meta.mojang.com/mc/game/version_manifest_v2.json", mp, &man)) return 1;
        if (!ver[0]) snprintf(ver, sizeof ver, "%s", jstr(jget(jget(man, "latest"), "release")) ? jstr(jget(jget(man, "latest"), "release")) : "");
        const char *vurl = NULL;
        J *vs = jget(man, "versions");
        for (int i = 0; vs && i < vs->n; i++)
            if (jstr(jget(vs->items[i], "id")) && !strcmp(jstr(jget(vs->items[i], "id")), ver)) vurl = jstr(jget(vs->items[i], "url"));
        if (!vurl) { fprintf(stderr, "cube: unknown Minecraft version %s\n", ver); unlink(mp); return 1; }
        J *vj;
        char vp[PATH_MAX];
        snprintf(vp, sizeof vp, "%s.version.json", tmp);
        if (fetch_json(vurl, vp, &vj)) return 1;
        const char *jurl = jstr(jget(jget(jget(vj, "downloads"), "client"), "url"));
        if (!jurl) { fprintf(stderr, "cube: no client download for %s\n", ver); return 1; }
        fprintf(stderr, "cube: downloading the %s client jar from Mojang\n", ver);
        char *cv[] = {"curl", "-fL", "--retry", "2", "-#", "-o", dl, (char *)jurl, NULL};
        if (run(cv)) { fprintf(stderr, "cube: download failed\n"); return 1; }
        snprintf(jar, sizeof jar, "%s", dl);
        unlink(mp); unlink(vp);
        json_free(man); json_free(vj);
    }
    char out[PATH_MAX], cur[PATH_MAX];
    snprintf(out, sizeof out, "%s/%s", dest, ver);
    fprintf(stderr, "cube: extracting %s\n  from %s\n", out, jar);
    mkdir(dest, 0755);
    char *uv[] = {"unzip", "-q", "-o", jar, "assets/minecraft/models/*", "assets/minecraft/textures/*",
                  "assets/minecraft/blockstates/*", "assets/minecraft/items/*", "assets/minecraft/atlases/*", "-d", out, NULL};
    int rc = run(uv);
    unlink(dl);
    if (rc) { fprintf(stderr, "cube: unzip failed (%d)\n", rc); return 1; }
    snprintf(cur, sizeof cur, "%s/current", dest);
    unlink(cur);
    if (symlink(ver, cur)) { perror("cube: symlink"); return 1; }
    printf("%s\n", out);
    int fd = sock_connect(); /* a running server picks it up */
    if (fd >= 0) { write_all(fd, "reload\n", 7); char b[512]; (void)!read(fd, b, sizeof b); close(fd); }
    return 0;
}

/* ------------------------------------------------------------------ main */

static void usage(FILE *f) {
    fputs(
        "cube — Minecraft block/item model viewer and editor over a Unix socket\n"
        "\n"
        "Usage: cube [-s SOCKET] COMMAND ...\n"
        "\n"
        "Doing Minecraft modelling/texturing with cube? Read `cube brief` first: the quality\n"
        "bar, workflow and lessons. `cube style` has the texture rules with vanilla's numbers.\n"
        "\n"
        "Files are Minecraft's own formats in a resource-pack layout (ROOT/assets/NS/...):\n"
        "model JSON, PNG + .png.mcmeta, blockstates, items. Reads look in the project\n"
        "first, then vanilla; every write goes to the project (editing a vanilla model\n"
        "or texture writes a project override). Files edited by hand are picked up live.\n"
        "IDs: ns:path; no ns means minecraft; a bare name means block/NAME.\n"
        "\n"
        "Setup:\n"
        "  assets fetch [VERSION]            extract vanilla models/textures (local jar or Mojang)\n"
        "  serve [--headless] [--size WxH] [--project DIR] [--assets DIR]\n"
        "  project [DIR] | assets [DIR]      show/set roots ($CUBE_PROJECT, $CUBE_ASSETS)\n"
        "  state | reload | ping | quit\n"
        "\n"
        "View:\n"
        "  show                              what is shown (+ notes on missing things)\n"
        "  show block NAME [PROP=VAL ...]    via its blockstate: show block oak_stairs facing=east,shape=outer_left\n"
        "  show model ID [--x DEG --y DEG]   one model, optionally rotated like a variant\n"
        "  show item NAME                    via items/NAME.json (item models, extruded sprites)\n"
        "  render PATH [W H] [--tick T]      write the view as PNG (T = game ticks, 20/s)\n"
        "  anim [play|pause|tick T|speed X]  animation clock\n"
        "  render states PATH NAME [PROP=VAL ...] [--vary P1,P2 | --vary P=a|b,...] [--cell PX]\n"
        "         [--cols N] [--angle YAW,ELEV]   every blockstate configuration in one labelled\n"
        "      grid; the reply maps cell numbers to states and flags states that draw nothing.\n"
        "      Varies every property not fixed (max 256 states); --vary picks which, P=a|b sets\n"
        "      the values (quote the |); multipart domains come from the conditions\n"
        "  render ticks PATH [--from T --to T --step S] [--cell WxH] [--cols N]\n"
        "                                    the view at many ticks, labelled, in one sheet\n"
        "  render gif PATH [W H] [--from T --to T --step S]   the view as a looping GIF\n"
        "  camera [pos X Y Z | rot YAW PITCH [ROLL] | set X Y Z YAW PITCH [ROLL] |\n"
        "         move DX DY DZ | lookat X Y Z | orbit YAW ELEV DIST | fov DEG | frame [YAW ELEV]]\n"
        "  (orbit: aim at the target from DIST; YAW 0 = from the south, ELEV > 0 = from above.\n"
        "   The target is the shown block, or the centre of the scene; frame fits it all in view)\n"
        "  grid on|off | shading on|off | bg COLOR | tint COLOR (for tintindex faces)\n"
        "  light on|off | light sky 0..15 | light gamma 0..1 | light ao on|off\n"
        "      approximate in-game lighting: sky light from above, block light from --light\n"
        "      placements, smooth lighting + ambient occlusion, light_emission (off = flat)\n"
        "\n"
        "Scenes (several blocks; your block next to vanilla ones, rooms, tiling checks):\n"
        "  scene add X Y Z block NAME [PROP=VAL ...] [--light N]   block coordinates; replaces\n"
        "  scene add X Y Z model ID [--x DEG --y DEG] [--light N]\n"
        "  scene fill X1 Y1 Z1 X2 Y2 Z2 block NAME ... | model ID ...\n"
        "  scene remove X Y Z [X2 Y2 Z2] | scene clear | scene list | show scene\n"
        "  scene save PATH | scene load PATH | scene load - < lines (\"add ...\", \"fill ...\")\n"
        "  scene commands [--drop PROP,...]  in-game /setblock lines (relative ~X ~Y ~Z); --drop leaves out\n"
        "                                    properties the game computes itself (connections)\n"
        "      Faces with a cullface touching an opaque full block are dropped, like the game.\n"
        "      Weighted random variants are mixed by position (a single show block shows the first).\n"
        "      --light N: block light the placement emits (Java luminance; not in model files)\n"
        "\n"
        "Style (cube style: how vanilla textures look, as rules and numbers):\n"
        "  lint [--all]                      texel density of every face + texture style, for\n"
        "                                    what is shown (project parts; --all adds vanilla)\n"
        "  lint model ID | lint block NAME [PROPS] | lint texture ID ... | lint project [NS]\n"
        "  texture stats ID                  style numbers vs vanilla + nearest vanilla textures\n"
        "  texture resize ID W H             per frame (box filter down, nearest up)\n"
        "  texture quantize ID N [--palette-from TEX]   N colours (median cut), or N picked\n"
        "                                    from another texture's colours\n"
        "\n"
        "Check (the strict pass before handing over):\n"
        "  check [NS ...] [--vanilla]        every project model, blockstate, item, texture and\n"
        "      .mcmeta the way the game reads them: parse errors, missing parents/models/textures,\n"
        "      textures outside the block/item atlases, undefined #slots, bad ranges/rotations/\n"
        "      directions, unknown or ignored keys (\"shade\"), uvs past the texture edge, blockstate\n"
        "      combinations without a variant, missing items/ files and lang names, bad animation\n"
        "      frames; notes unused textures and models. Vanilla checks clean (--vanilla).\n"
        "\n"
        "Models:\n"
        "  model presets [FILTER]            vanilla templates (parents) + variables they need\n"
        "  model list [FILTER] | block list [FILTER] | block get NAME\n"
        "  model get ID [--resolved]         JSON as on disk, or flattened (textures + elements)\n"
        "  model vars ID                     texture variables and what they resolve to\n"
        "  model new ID PARENT [VAR=TEX ...] e.g. model new mymod:block/ruby_stairs block/stairs side=mymod:block/ruby\n"
        "  model set ID < model.json         any custom model (elements, rotations, uv, tintindex)\n"
        "  model texture ID VAR=TEX ...      set/replace texture variables (VAR= removes)\n"
        "  model delete ID                   remove the project file (vanilla shows again)\n"
        "\n"
        "Textures (COLOR: #rrggbb, #rrggbbaa, '.' = transparent):\n"
        "  texture list [FILTER] | texture info ID\n"
        "  texture view ID PATH [--scale N] [--frame N]   enlarged PNG; all frames side by side\n"
        "  texture get ID [--frame N]        grid of colors, one row per line; '# frame N' headers\n"
        "  texture set ID [--frame N] < grid whole texture (frames separated by '#' lines) or one frame\n"
        "  pixel ID X Y [COLOR] [--frame N|all]   get/set a texel (default frame 0)\n"
        "  texture fill ID COLOR [--frame N|all] | texture rect ID X0 Y0 X1 Y1 COLOR [--frame N|all]\n"
        "  texture new ID W H [COLOR] [--frames N] | texture copy SRC DST | texture import ID FILE.png [FILE.mcmeta]\n"
        "  texture frames ID N               resize an animation (new frames copy the last)\n"
        "  texture delete ID                 remove the project file + .mcmeta\n"
        "  texture anim ID                   print .mcmeta;  texture anim ID - < mcmeta.json\n"
        "  texture anim ID frametime=N interpolate=true frames=0,1,2:10 (index[:ticks]) | none\n"
        "  texture timeline ID PATH [--ticks N]   which frame shows when, brightness over time,\n"
        "      share of time per frame, and whether brightness jumps read as a regular blink or\n"
        "      an irregular flicker (default: 3 cycles, at least 10 s)\n"
        "\n"
        "Export:\n"
        "  export MODEL_ID [DIR] [--like VANILLA_BLOCK] [--name BLOCK]\n"
        "      writes assets/NS/blockstates/BLOCK.json and assets/NS/items/BLOCK.json (DIR\n"
        "      defaults to the project; with a DIR the model, project parents and textures\n"
        "      are copied too). --like oak_stairs copies that blockstate and creates our\n"
        "      inner/outer/... models from the vanilla ones with our textures.\n"
        "  batch                             stdin lines are commands; one reply each\n"
        "  brief                             the standing brief for modelling work (no server needed)\n"
        "  style                             the vanilla texture style guide (no server needed)\n"
        "\n"
        "World: Y up, block X,Y,Z spans X-0.5..X+0.5 (model units 0..16); the grid lies under\n"
        "the lowest block.\n"
        "Yaw 0 looks north (-Z), yaw 90 west (-X); positive pitch looks up.\n"
        "Window: left-drag orbit, right-drag look, wheel zoom, WASD/QE/Space/Shift fly,\n"
        "arrows turn, P pause animation, R frame the view.\n",
        f);
}


static void style_guide(void) {
    fputs(
        "Vanilla block style: what makes a texture read as Minecraft\n"
        "\n"
        "Numbers are from the 1229 vanilla 16x16 block textures (frame 0). `cube lint` and\n"
        "`cube texture stats ID` measure these for you; passing them is the floor, not the goal.\n"
        "\n"
        "1. One texel size everywhere: 16 texture pixels per block on every face.\n"
        "   A face's uv span must equal its size in model units: a 4-unit-wide pipe face\n"
        "   uses a 4-pixel-wide uv strip, not the whole 16x16 sheet squeezed in (texels too\n"
        "   small) and not a 2-pixel strip stretched (texels too big). Sub-block parts take\n"
        "   their own small region of a 16x16 sheet (see lantern, chain, lever, hopper).\n"
        "   Never use 32x32+ textures on a block; texels must be square.\n"
        "\n"
        "2. Few colours: median 8 per texture, 95% use 37 or fewer. Build a ramp of 3-6\n"
        "   shades of one hue plus 1-2 accents, and reuse it across a block family.\n"
        "   `texture quantize ID 8` or `--palette-from block/VANILLA` pulls it into line.\n"
        "\n"
        "3. Shades step, they do not blend: neighbouring pixels are either the same colour\n"
        "   or clearly different. No smooth gradients, blur, photo or Perlin noise straight\n"
        "   into the texture (the 'steps' number: median 0, high above 0.31).\n"
        "\n"
        "4. Clusters, not static: about a third of neighbouring pixels share a colour\n"
        "   ('same' 0.08-0.54). Darker/lighter pixels form 1-3 px clumps, short lines and\n"
        "   dents; a surface where nearly every pixel differs from all neighbours reads as\n"
        "   TV static ('speckle' above 0.78).\n"
        "\n"
        "5. Features are made of whole pixels at the 16-px scale: 1 px lines are the\n"
        "   thinnest thing there is; a stripe, seam or bevel is 1-2 px; bevels are a 1 px\n"
        "   light edge on the top/left and a 1 px dark edge on the bottom/right (planks,\n"
        "   stone bricks). Wallpaper-like repeats run every 4-8 px.\n"
        "\n"
        "6. Do not bake lighting: the game already darkens faces (top 1.0, north/south 0.8,\n"
        "   east/west 0.6, bottom 0.5), adds smooth lighting and corner shadow. Baked\n"
        "   gradients or shadows double up. Only bevels and small dents are drawn in.\n"
        "\n"
        "7. Medium contrast (luma std median 22): readable at 3-8 blocks, not busy.\n"
        "\n"
        "8. Tiling: a block that builds walls/floors must tile seamlessly and should not\n"
        "   show a strong feature that repeats every block (the grid becomes obvious).\n"
        "   Check with a 4x3 wall: scene fill 0 0 0 3 2 0 block mymod:my_wall.\n"
        "\n"
        "Check it the way a player sees it:\n"
        "  scene fill -3 -1 -3 3 -1 3 block stone          floor\n"
        "  scene fill -3 0 3 3 2 3 block mymod:my_wall      your block as a wall\n"
        "  scene add 0 0 2 block oak_planks                 vanilla neighbours for scale\n"
        "  light on; camera pos 0 1.6 -2; camera lookat 0 1 3; camera fov 70\n"
        "  render /tmp/v.png 854 480\n"
        "Then: lint (pixel size + style flags), fix, render again.\n",
        stdout);
}

int main(int argc, char **argv) {
    const char *sock = NULL;
    int i = 1;
    while (i < argc && argv[i][0] == '-') {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(stdout); return 0; }
        if (!strcmp(argv[i], "-s") && i + 1 < argc) { sock = argv[i + 1]; i += 2; continue; }
        fprintf(stderr, "cube: unknown option %s\n", argv[i]);
        return 2;
    }
    if (i >= argc) { usage(stderr); return 2; }
    if (sock_path(sock)) return 2;
    default_roots();
    if (!strcmp(argv[i], "serve")) return serve(argc - i - 1, argv + i + 1);
    if (!strcmp(argv[i], "batch")) return batch();
    if (!strcmp(argv[i], "help")) { usage(stdout); return 0; }
    if (!strcmp(argv[i], "style")) { style_guide(); return 0; }
    if (!strcmp(argv[i], "brief")) { fputs(BRIEF_TEXT, stdout); return 0; }
    if (!strcmp(argv[i], "assets") && i + 1 < argc && !strcmp(argv[i + 1], "fetch")) return assets_fetch(argc - i - 2, argv + i + 2);
    return client(argc - i, argv + i);
}
