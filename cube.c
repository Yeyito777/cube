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
#include "entitydump.h"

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
static V3 vnorm(V3 a) { float l = sqrtf(a.x * a.x + a.y * a.y + a.z * a.z); return l > 1e-12f ? v3(a.x / l, a.y / l, a.z / l) : a; }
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
/* distance fog (environment fog: linear between start and end, by distance from the eye) */
static struct { int on; uint32_t col; float start, end; } FOG = {0, 0xc0d8ff, 12, 72};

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
    if (S.extent == 1.0f) d = 2.7f; /* a single block; bare item models set their own extent */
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
    int part;       /* which blockstate apply (multipart part) made it */
    int uvlock;     /* its variant has uvlock (the game keeps the texture world-aligned; cube draws it unlocked) */
    int emit;       /* light_emission 0..15 */
    int elem, dir;  /* element index / face direction in its model */
    int model;      /* index into built_models */
    float light[4]; /* per-vertex brightness from the light simulation (1 when off) */
    uint32_t tcol;  /* item tint colour (0xff000000 | rgb) when set; else the global tint */
    int ent;        /* entity quads: 1 + the entity's index (scene) or 1 (shown entity); 0 otherwise */
    int ekind;      /* entity layer: 1 body, 2 glow (full bright, drawn over the body), 3 shadow */
    int cutout;     /* alpha test instead of blending (entityCutout) */
    float alpha;    /* alpha multiplier */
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
    int place, part, uvlock, model, elem, dir, cull, emit, lint;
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
    q->tcol = 0;
    q->shaded = shaded;
    q->shade_dir = fixed_shade;
    q->ext[0] = B.ext[0]; q->ext[1] = B.ext[1];
    /* a 90/270 uv rotation swaps which face axis the texture's u runs along */
    q->span[0] = (k & 1) ? B.span[1] : B.span[0];
    q->span[1] = (k & 1) ? B.span[0] : B.span[1];
    q->lint = B.lint; q->cull = B.cull; q->place = B.place; q->part = B.part; q->uvlock = B.uvlock; q->emit = B.emit;
    q->elem = B.elem; q->dir = B.dir; q->model = B.model;
    q->ent = 0; q->ekind = 0; q->cutout = 0; q->alpha = 1;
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
        add_quad(c, uv, 0, t, layer + 1, 1, -1, &xf);
        quads[nquad - 1].tcol = 0xffffffffu; /* layer N takes tint N; white unless an item supplies it */
        B.dir = D_NORTH;
        face_corners(D_NORTH, f, to, c);
        add_quad(c, uvb, 0, t, layer + 1, 1, -1, &xf);
        quads[nquad - 1].tcol = 0xffffffffu;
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
                    add_quad(c, puv, 0, t, layer + 1, 1, -1, &xf);
                    quads[nquad - 1].tcol = 0xffffffffu;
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
            add_quad(c, uv, (int)jnum(jget(fc, "rotation"), 0), tex, jget(fc, "tintindex") ? (int)jnum(jget(fc, "tintindex"), 0) + 1 : 0, shaded, fixed, &x);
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
    B.part++;
    B.uvlock = jbool(jget(v, "uvlock"), 0);
    build_model(model, (float)jnum(jget(v, "x"), 0), (float)jnum(jget(v, "y"), 0));
    B.uvlock = 0;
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

typedef enum { SHOW_MODEL, SHOW_BLOCK, SHOW_SCENE, SHOW_ITEM, SHOW_ENTITY } ShowKind;
static struct {
    ShowKind kind;
    char id[600];
    Prop props[32];
    int nprops;
    float vx, vy;
    int ictx; /* SHOW_ITEM: display context, -1 = the model alone */
} show;
static void item_build(void);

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
/* entities (entity.c) */
static void ent_build_all(double tick, int frame);
static void ent_light(void);
static void ent_tick(double tick);
static int ent_animated(void);
static void ecache_clear(void);
static void item_lights_init(void);
static void scene_entities_list(Str *o);
static int scene_entities_count(void);
static void *scene_entities_save(int *n);
static void scene_entities_restore(void *saved, int n);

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
    ecache_clear();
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
    } else if (show.kind == SHOW_ITEM) {
        B.place = 0;
        item_build();
    } else if (show.kind == SHOW_ENTITY) {
        S.target = v3(0, 0, 0);
        S.floor_y = -0.5f;
        S.extent = 1;
        snprintf(scene_desc, sizeof scene_desc, "entity %s", show.id);
    } else {
        B.place = 0;
        full_opaque_hit = 0;
        if (show.kind == SHOW_MODEL) build_model(show.id, show.vx, show.vy);
        else build_block(show.id, show.props, show.nprops, &chosen);
        S.target = v3(0, 0, 0);
        S.floor_y = -0.5f;
        S.extent = 1;
        if (show.kind == SHOW_MODEL && nquad) { /* small models (items, parts) are framed by their own size */
            V3 lo = v3(1e9f, 1e9f, 1e9f), hi = v3(-1e9f, -1e9f, -1e9f);
            for (int i = 0; i < nquad; i++)
                for (int k = 0; k < 4; k++) {
                    V3 q = quads[i].p[k];
                    lo = v3(fminf(lo.x, q.x), fminf(lo.y, q.y), fminf(lo.z, q.z));
                    hi = v3(fmaxf(hi.x, q.x), fmaxf(hi.y, q.y), fmaxf(hi.z, q.z));
                }
            V3 sz = vsub(hi, lo);
            int cubeish = sz.x > 0.95f && sz.y > 0.95f && sz.z > 0.95f && sz.x < 1.05f && sz.y < 1.05f && sz.z < 1.05f;
            if (!cubeish) {
                S.target = vscale(vadd(lo, hi), 0.5f);
                S.extent = fmaxf(0.2f, vlen(sz) * 0.5f / 0.87f);
            }
        }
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
    item_lights_init();
    ent_build_all(cur_tick(), 1);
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

static void relight_blocks(void);
static void relight(void) {
    relight_blocks();
    ent_light();
}
static void relight_blocks(void) {
    for (int i = 0; i < nquad; i++) for (int k = 0; k < 4; k++) quads[i].light[k] = 1;
    if (!L.on || show.kind == SHOW_ITEM) return; /* item views light themselves */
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
    return ent_animated();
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

typedef struct { TexFrame fr; int fw, fh; float shade; uint32_t tint; int use_tint, cutout, decal; float amul, fogi; } QuadPaint;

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
            if (qp->decal ? iw < t->zb[k] * 0.9995f : iw <= t->zb[k]) continue;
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
            if (qp->amul < 1) al = (uint32_t)(al * qp->amul);
            if (!al) continue;
            if (pass == 0 ? al < 255 : al == 255) continue;
            float sh = qp->shade * (w0 * a.lw + w1 * b.lw + w2 * c.lw) / iw;
            float rr = ((col >> 16) & 255) * sh, gg = ((col >> 8) & 255) * sh, bb = (col & 255) * sh;
            if (qp->use_tint) { rr *= tr; gg *= tg; bb *= tb; }
            if (FOG.on) {
                float dx = (px - t->w * 0.5f) * qp->fogi, dy = (py - t->h * 0.5f) * qp->fogi; /* depth -> distance along the ray */
                float f = (sqrtf(1 + dx * dx + dy * dy) / iw - FOG.start) / (FOG.end - FOG.start);
                f = f < 0 ? 0 : f > 1 ? 1 : f;
                rr += (((FOG.col >> 16) & 255) - rr) * f; gg += (((FOG.col >> 8) & 255) - gg) * f; bb += ((FOG.col & 255) - bb) * f;
            }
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
    ent_tick(tick);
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
            qp.tint = q->tcol ? q->tcol & 0xffffff : S.tint; qp.use_tint = q->tint != 0;
            qp.cutout = q->cutout;
            qp.decal = q->ekind == 2;
            qp.amul = q->alpha > 0 ? q->alpha : 1;
            qp.fogi = 1.0f / vw.f;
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

    if (S.grid && !(show.kind == SHOW_ITEM && show.ictx >= 0)) {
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
static int show_entity(Reply *r, char **a, int n);
static int scene_entity_op(Reply *r, char **a, int n);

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
            S.target = p; /* camera orbit/frame turn around it from now on */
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

/* ------------------------------------------------------------------ items
   Item display contexts, rendered with the game's own transforms (26.3 sources):
   ItemTransform.apply, FirstPersonHandsAndItemsRenderer, ItemInHandLayer +
   HumanoidModel (ITEM arm pose) + AvatarRenderer, ItemEntityRenderer,
   ItemFrameRenderer, CustomHeadLayer, GuiItemAtlas. Items are lit by the two
   entity lights (light.glsl), never by block face shading; each face uses its
   nearest cardinal normal (BakedQuad.direction). */

typedef struct { float m[4][4]; } M4;
static M4 m4_id(void) { M4 r; memset(&r, 0, sizeof r); for (int i = 0; i < 4; i++) r.m[i][i] = 1; return r; }
static M4 m4_mul(M4 a, M4 b) {
    M4 r;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) { float s = 0; for (int k = 0; k < 4; k++) s += a.m[i][k] * b.m[k][j]; r.m[i][j] = s; }
    return r;
}
static void pose_t(M4 *p, float x, float y, float z) { M4 t = m4_id(); t.m[0][3] = x; t.m[1][3] = y; t.m[2][3] = z; *p = m4_mul(*p, t); }
static void pose_s(M4 *p, float x, float y, float z) { M4 t = m4_id(); t.m[0][0] = x; t.m[1][1] = y; t.m[2][2] = z; *p = m4_mul(*p, t); }
static void pose_r(M4 *p, int axis, float radians) {
    float c = cosf(radians), s = sinf(radians);
    M4 t = m4_id();
    if (axis == 0) { t.m[1][1] = c; t.m[1][2] = -s; t.m[2][1] = s; t.m[2][2] = c; }
    else if (axis == 1) { t.m[0][0] = c; t.m[0][2] = s; t.m[2][0] = -s; t.m[2][2] = c; }
    else { t.m[0][0] = c; t.m[0][1] = -s; t.m[1][0] = s; t.m[1][1] = c; }
    *p = m4_mul(*p, t);
}
static void pose_rd(M4 *p, int axis, float deg) { pose_r(p, axis, rad(deg)); }
static V3 m4_pt(const M4 *m, V3 p) {
    return v3(m->m[0][0] * p.x + m->m[0][1] * p.y + m->m[0][2] * p.z + m->m[0][3],
              m->m[1][0] * p.x + m->m[1][1] * p.y + m->m[1][2] * p.z + m->m[1][3],
              m->m[2][0] * p.x + m->m[2][1] * p.y + m->m[2][2] * p.z + m->m[2][3]);
}
static V3 m4_nrm(const M4 *m, V3 n) { /* inverse transpose of the 3x3 part, like PoseStack's normal matrix */
    float a = m->m[0][0], b = m->m[0][1], c = m->m[0][2], d = m->m[1][0], e = m->m[1][1], f = m->m[1][2], g = m->m[2][0], h = m->m[2][1], i = m->m[2][2];
    float C00 = e * i - f * h, C01 = -(d * i - f * g), C02 = d * h - e * g;
    float C10 = -(b * i - c * h), C11 = a * i - c * g, C12 = -(a * h - b * g);
    float C20 = b * f - c * e, C21 = -(a * f - c * d), C22 = a * e - b * d;
    float det = a * C00 + b * C01 + c * C02;
    V3 r = v3(C00 * n.x + C01 * n.y + C02 * n.z, C10 * n.x + C11 * n.y + C12 * n.z, C20 * n.x + C21 * n.y + C22 * n.z);
    if (det < 0) r = vscale(r, -1);
    float l = vlen(r);
    return l > 1e-9f ? vscale(r, 1 / l) : v3(0, 1, 0);
}

enum { CX_GUI, CX_FPR, CX_FPL, CX_TPR, CX_TPL, CX_GROUND, CX_FIXED, CX_HEAD, CX_SHELF, NCX };
static const char *CTXN[NCX] = {"gui", "firstperson_righthand", "firstperson_lefthand", "thirdperson_righthand", "thirdperson_lefthand",
                                "ground", "fixed", "head", "on_shelf"};
static int cx_left(int c) { return c == CX_FPL || c == CX_TPL; }
static int cx_parse(const char *s) {
    static const struct { const char *a; int c; } AL[] = {{"firstperson", CX_FPR}, {"fp", CX_FPR}, {"thirdperson", CX_TPR}, {"tp", CX_TPR},
                                                          {"frame", CX_FIXED}, {"inventory", CX_GUI}, {"shelf", CX_SHELF}, {NULL, 0}};
    for (int i = 0; i < NCX; i++) if (!strcmp(s, CTXN[i])) return i;
    for (int i = 0; AL[i].a; i++) if (!strcmp(s, AL[i].a)) return AL[i].c;
    return -1;
}

/* the item's lights: LEVEL (world space, held/dropped/framed items) and the two GUI setups
   (Lighting: ITEMS_FLAT for gui_light front, ITEMS_3D for side), expressed in cube's
   y-up GUI space (the game's GUI pose flips y) */
static V3 LV0, LV1, GF0, GF1, G30, G31;
static void item_lights_init(void) {
    static int done;
    if (done) return;
    done = 1;
    V3 l0 = vnorm(v3(0.2f, 1, -0.7f)), l1 = vnorm(v3(-0.2f, 1, 0.7f));
    LV0 = l0; LV1 = l1;
    M4 f = m4_id();
    pose_r(&f, 1, (float)(-M_PI / 8)); pose_r(&f, 0, (float)(M_PI * 3 / 4));
    M4 t = m4_id();
    pose_s(&t, 1, -1, 1);
    pose_r(&t, 1, 1.0821041f); pose_r(&t, 0, 3.2375858f);
    pose_r(&t, 1, (float)(-M_PI / 8)); pose_r(&t, 0, (float)(M_PI * 3 / 4));
    V3 a = m4_nrm(&f, l0), b = m4_nrm(&f, l1), c = m4_pt(&t, l0), d = m4_pt(&t, l1);
    (void)a; (void)b;
    GF0 = m4_pt(&f, l0); GF1 = m4_pt(&f, l1);
    G30 = vnorm(c); G31 = vnorm(d);
    GF0.y = -GF0.y; GF1.y = -GF1.y; G30.y = -G30.y; G31.y = -G31.y;
}
static float item_light(V3 n, V3 l0, V3 l1) {
    float a = dot(l0, n), b = dot(l1, n);
    if (a < 0) a = 0;
    if (b < 0) b = 0;
    float v = (a + b) * 0.6f + 0.4f;
    return v > 1 ? 1 : v;
}

/* apply a pose to quads [from, nquad); lit: shade them like items/entities with l0/l1 */
static void xform_quads(int from, int to, const M4 *m, int lit, V3 l0, V3 l1) {
    for (int i = from; i < to; i++) {
        Quad *q = &quads[i];
        V3 n = vcross(vsub(q->p[3], q->p[0]), vsub(q->p[1], q->p[0]));
        float an = vlen(n);
        V3 s = v3(0, 1, 0);
        if (an > 1e-9f) {
            n = vscale(n, 1 / an);
            float ax = fabsf(n.x), ay = fabsf(n.y), az = fabsf(n.z);
            s = ay >= ax && ay >= az ? v3(0, n.y > 0 ? 1 : -1, 0) : az >= ax ? v3(0, 0, n.z > 0 ? 1 : -1) : v3(n.x > 0 ? 1 : -1, 0, 0);
        }
        for (int k = 0; k < 4; k++) q->p[k] = m4_pt(m, q->p[k]);
        if (lit) {
            q->shade = item_light(m4_nrm(m, s), l0, l1);
            q->shaded = 1;
            q->shade_dir = -1;
        }
        q->lint = 0;
    }
}

/* one textured quad in world space; v[] in the game's ModelPart order (CCW), uv 0..1 */
static void push_quad_ccw(const V3 v[4], const float uv[4][2], Tex *t, float shade) {
    if (nquad == capquad) { capquad = capquad ? capquad * 2 : 256; quads = realloc(quads, sizeof(Quad) * capquad); }
    Quad *q = &quads[nquad++];
    memset(q, 0, sizeof *q);
    static const int ord[4] = {0, 3, 2, 1}; /* cube's winding is the reverse */
    for (int k = 0; k < 4; k++) { q->p[k] = v[ord[k]]; q->uv[k][0] = uv[ord[k]][0]; q->uv[k][1] = uv[ord[k]][1]; }
    q->tex = t; q->shade = shade; q->shaded = 1; q->shade_dir = -1;
    q->cull = -1; q->place = -1; q->model = -1; q->alpha = 1;
    for (int k = 0; k < 4; k++) q->light[k] = 1;
}

/* ModelPart.Cube: box at pixel coords, texture offset u,v on a tw x th sheet */
static void push_box(const M4 *pose, Tex *t, float tw, float th, int u, int v, float x, float y, float z, float w, float h, float d,
                     float grow, V3 l0, V3 l1) {
    float x0 = x - grow, y0 = y - grow, z0 = z - grow, x1 = x + w + grow, y1 = y + h + grow, z1 = z + d + grow;
    V3 T0 = v3(x0, y0, z0), T1 = v3(x1, y0, z0), T2 = v3(x1, y1, z0), T3 = v3(x0, y1, z0);
    V3 L0 = v3(x0, y0, z1), L1 = v3(x1, y0, z1), L2 = v3(x1, y1, z1), L3 = v3(x0, y1, z1);
    float u0 = u, u1 = u + d, u2 = u + d + w, u22 = u + d + w + w, u3 = u + d + w + d, u4 = u + d + w + d + w;
    float v0 = v, v1 = v + d, v2 = v + d + h;
    struct { V3 p[4]; float a, b, c, e; V3 n; } F[6] = {
        {{L1, L0, T0, T1}, u1, v0, u2, v1, {0, -1, 0}}, {{T2, T3, L3, L2}, u2, v1, u22, v0, {0, 1, 0}},
        {{T0, L0, L3, T3}, u0, v1, u1, v2, {-1, 0, 0}}, {{T1, T0, T3, T2}, u1, v1, u2, v2, {0, 0, -1}},
        {{L1, T1, T2, L2}, u2, v1, u3, v2, {1, 0, 0}}, {{L0, L1, L2, L3}, u3, v1, u4, v2, {0, 0, 1}}};
    for (int f = 0; f < 6; f++) {
        V3 p[4];
        for (int k = 0; k < 4; k++) p[k] = m4_pt(pose, vscale(F[f].p[k], 1.0f / 16));
        float uv[4][2] = {{F[f].c / tw, F[f].b / th}, {F[f].a / tw, F[f].b / th}, {F[f].a / tw, F[f].e / th}, {F[f].c / tw, F[f].e / th}};
        push_quad_ccw(p, uv, t, item_light(m4_nrm(pose, F[f].n), l0, l1));
    }
}

/* the player (wide arms, Steve) standing at the pose's origin; arm poses in radians */
typedef struct { float rx, rz; } ArmPose;
static M4 player_root(V3 at, float body_rot_deg) {
    M4 p = m4_id();
    pose_t(&p, at.x, at.y, at.z);
    pose_rd(&p, 1, 180 - body_rot_deg);
    pose_s(&p, -1, -1, 1);
    pose_s(&p, 0.9375f, 0.9375f, 0.9375f);
    pose_t(&p, 0, -1.501f, 0);
    return p;
}
static M4 player_part(M4 root, float px, float py, float pz, float rx, float ry, float rz) {
    pose_t(&root, px / 16, py / 16, pz / 16);
    if (rx || ry || rz) { pose_r(&root, 2, rz); pose_r(&root, 1, ry); pose_r(&root, 0, rx); }
    return root;
}
static void push_player(M4 root, ArmPose ra, ArmPose la) {
    Tex *t = tex_get("minecraft:entity/player/wide/steve");
    if (!t->src) { note("steve skin missing (re-run cube assets fetch)"); return; }
    M4 head = player_part(root, 0, 0, 0, 0, 0, 0), body = head;
    M4 rarm = player_part(root, -5, 2, 0, ra.rx, 0, ra.rz), larm = player_part(root, 5, 2, 0, la.rx, 0, la.rz);
    M4 rleg = player_part(root, -1.9f, 12, 0, 0, 0, 0), lleg = player_part(root, 1.9f, 12, 0, 0, 0, 0);
    push_box(&head, t, 64, 64, 0, 0, -4, -8, -4, 8, 8, 8, 0, LV0, LV1);
    push_box(&head, t, 64, 64, 32, 0, -4, -8, -4, 8, 8, 8, 0.5f, LV0, LV1);
    push_box(&body, t, 64, 64, 16, 16, -4, 0, -2, 8, 12, 4, 0, LV0, LV1);
    push_box(&body, t, 64, 64, 16, 32, -4, 0, -2, 8, 12, 4, 0.25f, LV0, LV1);
    push_box(&rarm, t, 64, 64, 40, 16, -3, -2, -2, 4, 12, 4, 0, LV0, LV1);
    push_box(&rarm, t, 64, 64, 40, 32, -3, -2, -2, 4, 12, 4, 0.25f, LV0, LV1);
    push_box(&larm, t, 64, 64, 32, 48, -1, -2, -2, 4, 12, 4, 0, LV0, LV1);
    push_box(&larm, t, 64, 64, 48, 48, -1, -2, -2, 4, 12, 4, 0.25f, LV0, LV1);
    push_box(&rleg, t, 64, 64, 0, 16, -2, 0, -2, 4, 12, 4, 0, LV0, LV1);
    push_box(&rleg, t, 64, 64, 0, 32, -2, 0, -2, 4, 12, 4, 0.25f, LV0, LV1);
    push_box(&lleg, t, 64, 64, 16, 48, -2, 0, -2, 4, 12, 4, 0, LV0, LV1);
    push_box(&lleg, t, 64, 64, 0, 48, -2, 0, -2, 4, 12, 4, 0.25f, LV0, LV1);
}

/* display transforms: the first model up the parent chain that has the slot; a model
   without a lefthand slot uses its righthand one (ItemTransforms deserializer) */
typedef struct { float r[3], t[3], s[3]; int set; char from[300]; } DT;
static int dt_parse(const J *d, DT *o) {
    for (int k = 0; k < 3; k++) { o->r[k] = 0; o->t[k] = 0; o->s[k] = 1; }
    J *r = jget(d, "rotation"), *t = jget(d, "translation"), *s = jget(d, "scale");
    for (int k = 0; k < 3; k++) {
        if (r && r->t == J_ARR && r->n == 3) o->r[k] = (float)jnum(r->items[k], 0);
        if (t && t->t == J_ARR && t->n == 3) { float v = (float)jnum(t->items[k], 0) * 0.0625f; o->t[k] = v < -5 ? -5 : v > 5 ? 5 : v; }
        if (s && s->t == J_ARR && s->n == 3) { float v = (float)jnum(s->items[k], 1); o->s[k] = v < -4 ? -4 : v > 4 ? 4 : v; }
    }
    o->set = 1;
    return 0;
}
static int dt_find(const char *mid, int cx, DT *o) {
    memset(o, 0, sizeof *o);
    for (int k = 0; k < 3; k++) o->s[k] = 1;
    char cur[600];
    snprintf(cur, sizeof cur, "%s", mid);
    for (int guard = 0; guard < 64; guard++) {
        RId r;
        char p[PATH_MAX], e[200];
        if (!strncmp(cur, "builtin/", 8) || !strncmp(cur, "minecraft:builtin/", 18)) return 0;
        if (rid_parse(cur, &r, "block") || !res_find("models", &r, ".json", p, sizeof p, NULL)) return 0;
        J *j = json_load(p, e, sizeof e);
        if (!j) return 0;
        J *ds = jget(j, "display"), *d = jget(ds, CTXN[cx]);
        if (!d && cx_left(cx)) d = jget(ds, CTXN[cx == CX_FPL ? CX_FPR : CX_TPR]);
        if (d && d->t == J_OBJ) {
            dt_parse(d, o);
            rid_str(&r, o->from, sizeof o->from);
            json_free(j);
            return 1;
        }
        const char *par = jstr(jget(j, "parent"));
        if (!par) { json_free(j); return 0; }
        snprintf(cur, sizeof cur, "%s", par);
        json_free(j);
    }
    return 0;
}
static void pose_dt(M4 *p, const DT *d, int left) {
    if (!d->set) return; /* NO_TRANSFORM: only the final -0.5 (cube's quads are centred already) */
    pose_t(p, left ? -d->t[0] : d->t[0], d->t[1], d->t[2]);
    pose_rd(p, 0, d->r[0]);
    pose_rd(p, 1, left ? -d->r[1] : d->r[1]);
    pose_rd(p, 2, left ? -d->r[2] : d->r[2]);
    pose_s(p, d->s[0], d->s[1], d->s[2]);
}
static int gui_light_front(const char *mid) {
    char cur[600];
    snprintf(cur, sizeof cur, "%s", mid);
    for (int guard = 0; guard < 64; guard++) {
        RId r;
        char p[PATH_MAX], e[200];
        if (!strncmp(cur, "builtin/", 8) || !strncmp(cur, "minecraft:builtin/", 18)) return 1;
        if (rid_parse(cur, &r, "block") || !res_find("models", &r, ".json", p, sizeof p, NULL)) return 0;
        J *j = json_load(p, e, sizeof e);
        if (!j) return 0;
        const char *gl = jstr(jget(j, "gui_light")), *par = jstr(jget(j, "parent"));
        if (gl) { int f = !strcmp(gl, "front"); json_free(j); return f; }
        if (!par) { json_free(j); return 0; }
        snprintf(cur, sizeof cur, "%s", par);
        json_free(j);
    }
    return 0;
}

/* item tint sources at their defaults (ItemTintSources); grass reads the colormap */
static uint32_t rgb_codec(const J *v, uint32_t def) {
    if (!v) return def;
    if (v->t == J_NUM) return (uint32_t)(long long)v->num & 0xffffff;
    if (v->t == J_ARR && v->n == 3) {
        uint32_t c = 0;
        for (int k = 0; k < 3; k++) { double f = jnum(v->items[k], 0); c = c << 8 | (uint32_t)(f < 0 ? 0 : f > 1 ? 255 : f * 255 + 0.5); }
        return c;
    }
    return def;
}
static uint32_t tint_source(const J *t) {
    const char *ty = jstr(jget(t, "type"));
    if (!ty) return 0xffffff;
    if (!strncmp(ty, "minecraft:", 10)) ty += 10;
    if (!strcmp(ty, "constant")) return rgb_codec(jget(t, "value"), 0xffffff);
    if (!strcmp(ty, "grass")) {
        double temp = jnum(jget(t, "temperature"), 0.5), down = jnum(jget(t, "downfall"), 1) * temp;
        Tex *g = tex_get("minecraft:colormap/grass");
        if (!g->src || g->w < 256 || g->h < 256) return 0x91bd59;
        int x = (int)((1 - temp) * 255), y = (int)((1 - down) * 255);
        return g->px[(size_t)y * g->w + x] & 0xffffff;
    }
    return rgb_codec(jget(t, "default"), 0xffffff); /* dye, potion, firework, team, custom_model_data */
}
/* one drawn layer: a baked model (or a special renderer with its base model for the
   display transform), its tints and the item definition's composed "transformation" */
typedef struct { char id[600]; int nt; uint32_t tc[16]; M4 local; int special; } ItemPart;
static ItemPart iparts[32];
static int niparts;

static void quat_m4(const J *q, M4 *o) { /* [x,y,z,w] or {"angle": rad, "axis": [x,y,z]} */
    double x = 0, y = 0, z = 0, w = 1;
    if (q && q->t == J_ARR && q->n == 4) { x = jnum(q->items[0], 0); y = jnum(q->items[1], 0); z = jnum(q->items[2], 0); w = jnum(q->items[3], 1); }
    else if (q && q->t == J_OBJ) {
        J *ax = jget(q, "axis");
        double an = jnum(jget(q, "angle"), 0), ax3[3] = {0, 0, 0};
        for (int k = 0; ax && ax->t == J_ARR && ax->n == 3 && k < 3; k++) ax3[k] = jnum(ax->items[k], 0);
        double l = sqrt(ax3[0] * ax3[0] + ax3[1] * ax3[1] + ax3[2] * ax3[2]);
        if (l > 1e-12) { double sn = sin(an / 2) / l; x = ax3[0] * sn; y = ax3[1] * sn; z = ax3[2] * sn; w = cos(an / 2); }
    }
    double n = sqrt(x * x + y * y + z * z + w * w);
    if (n < 1e-12) n = 1;
    x /= n; y /= n; z /= n; w /= n;
    *o = m4_id();
    o->m[0][0] = (float)(1 - 2 * (y * y + z * z)); o->m[0][1] = (float)(2 * (x * y - z * w)); o->m[0][2] = (float)(2 * (x * z + y * w));
    o->m[1][0] = (float)(2 * (x * y + z * w)); o->m[1][1] = (float)(1 - 2 * (x * x + z * z)); o->m[1][2] = (float)(2 * (y * z - x * w));
    o->m[2][0] = (float)(2 * (x * z - y * w)); o->m[2][1] = (float)(2 * (y * z + x * w)); o->m[2][2] = (float)(1 - 2 * (x * x + y * y));
}
/* Transformation.EXTENDED_CODEC: 16 floats row-major, or translation . left . scale . right */
static int xf_parse(const J *t, M4 *o) {
    *o = m4_id();
    if (!t) return 0;
    if (t->t == J_ARR) {
        if (t->n != 16) return -1;
        for (int i = 0; i < 16; i++) o->m[i >> 2][i & 3] = (float)jnum(t->items[i], 0);
        return 0;
    }
    if (t->t != J_OBJ) return -1;
    J *tr = jget(t, "translation"), *sc = jget(t, "scale");
    if (tr && tr->t == J_ARR && tr->n == 3) pose_t(o, (float)jnum(tr->items[0], 0), (float)jnum(tr->items[1], 0), (float)jnum(tr->items[2], 0));
    M4 l, r;
    quat_m4(jget(t, "left_rotation"), &l);
    *o = m4_mul(*o, l);
    if (sc && sc->t == J_ARR && sc->n == 3) pose_s(o, (float)jnum(sc->items[0], 1), (float)jnum(sc->items[1], 1), (float)jnum(sc->items[2], 1));
    quat_m4(jget(t, "right_rotation"), &r);
    *o = m4_mul(*o, r);
    return 0;
}
static void ipart_add(const char *m, const J *ts, M4 local, int special) {
    if (niparts >= 32) return;
    ItemPart *ip = &iparts[niparts++];
    snprintf(ip->id, sizeof ip->id, "%s", m);
    ip->nt = 0;
    for (int i = 0; ts && ts->t == J_ARR && i < ts->n && i < 16; i++) ip->tc[ip->nt++] = tint_source(ts->items[i]);
    ip->local = local;
    ip->special = special;
}

/* which models an item definition draws in a context */
static void item_eval_x(const J *n, int cx, List *ids, int depth, M4 local);
static void item_eval(const J *n, int cx, List *ids, int depth) { item_eval_x(n, cx, ids, depth, m4_id()); }
static void item_eval_x(const J *n, int cx, List *ids, int depth, M4 local) {
    if (!n || n->t != J_OBJ || depth > 16) return;
    const char *ty = jstr(jget(n, "type"));
    if (!ty) return;
    if (!strncmp(ty, "minecraft:", 10)) ty += 10;
    if (jget(n, "transformation")) {
        M4 t;
        if (xf_parse(jget(n, "transformation"), &t)) note("bad \"transformation\" (ignored)");
        else local = m4_mul(local, t);
    }
#define item_eval(N, C, I, D) item_eval_x(N, C, I, D, local)
    if (!strcmp(ty, "model")) {
        const char *m = jstr(jget(n, "model"));
        if (m) {
            list_add(ids, m);
            ipart_add(m, jget(n, "tints"), local, 0);
        }
    } else if (!strcmp(ty, "special")) {
        const char *m = jstr(jget(n, "base")), *st = jstr(jget(jget(n, "model"), "type"));
        if (st && !strncmp(st, "minecraft:", 10)) st += 10;
        int tri = st && !strcmp(st, "trident");
        if (!tri) note("%s is drawn by game code; cube shows only its base model", st ? st : "a special model");
        if (m) { list_add(ids, m); ipart_add(m, NULL, local, tri ? 1 : 2); }
    } else if (!strcmp(ty, "composite")) {
        J *ms = jget(n, "models");
        for (int i = 0; ms && ms->t == J_ARR && i < ms->n; i++) item_eval(ms->items[i], cx, ids, depth + 1);
    } else if (!strcmp(ty, "condition")) {
        note("condition %s: showing on_false", jstr(jget(n, "property")) ? jstr(jget(n, "property")) : "?");
        item_eval(jget(n, "on_false"), cx, ids, depth + 1);
    } else if (!strcmp(ty, "select")) {
        const char *prop = jstr(jget(n, "property"));
        if (prop && !strncmp(prop, "minecraft:", 10)) prop += 10;
        J *cs = jget(n, "cases");
        if (prop && !strcmp(prop, "display_context")) {
            for (int i = 0; cs && cs->t == J_ARR && i < cs->n; i++) {
                J *w = jget(cs->items[i], "when");
                int hit = 0;
                if (w && w->t == J_STR) hit = !strcmp(w->str, CTXN[cx]);
                for (int k = 0; w && w->t == J_ARR && k < w->n && !hit; k++) hit = jstr(w->items[k]) && !strcmp(jstr(w->items[k]), CTXN[cx]);
                if (hit) { item_eval(jget(cs->items[i], "model"), cx, ids, depth + 1); return; }
            }
            item_eval(jget(n, "fallback"), cx, ids, depth + 1);
        } else {
            note("select on %s: showing the %s", prop ? prop : "?", jget(n, "fallback") ? "fallback" : "first case");
            if (jget(n, "fallback")) item_eval(jget(n, "fallback"), cx, ids, depth + 1);
            else if (cs && cs->t == J_ARR && cs->n) item_eval(jget(cs->items[0], "model"), cx, ids, depth + 1);
        }
    } else if (!strcmp(ty, "range_dispatch")) {
        J *es = jget(n, "entries");
        note("range_dispatch on %s: showing the %s", jstr(jget(n, "property")) ? jstr(jget(n, "property")) : "?", jget(n, "fallback") ? "fallback" : "first entry");
        if (jget(n, "fallback")) item_eval(jget(n, "fallback"), cx, ids, depth + 1);
        else if (es && es->t == J_ARR && es->n) item_eval(jget(es->items[0], "model"), cx, ids, depth + 1);
    } else if (strcmp(ty, "empty") && strcmp(ty, "bundle/selected_item"))
        note("unknown item model type %s", ty);
#undef item_eval
}
/* returns 1 when items/NAME.json exists */
static int item_models(const char *name, int cx, List *ids) {
    niparts = 0;
    RId rid;
    char path[PATH_MAX], e[200];
    if (rid_parse(name, &rid, NULL)) return 0;
    if (res_find("items", &rid, ".json", path, sizeof path, &scene_watch)) {
        J *it = json_load(path, e, sizeof e);
        if (!it) { note("items/%s.json: %s", rid.path, e); return 1; }
        item_eval(jget(it, "model"), cx, ids, 0);
        json_free(it);
        return 1;
    }
    char m[700];
    snprintf(m, sizeof m, "%s:item/%s", rid.ns, rid.path);
    list_add(ids, m);
    ipart_add(m, NULL, m4_id(), 0);
    note("no items/%s.json; showing %s", rid.path, m);
    return 0;
}

static Camera item_cam;
static int item_gui_front; /* last built GUI item used front light */

/* superflat grass out to the horizon: tinted grass tops at y 0.5 (blocks at y 0) */
static void floor_plane(int r) {
    Tex *t = tex_get("minecraft:block/grass_block_top");
    static const float uv[4][2] = {{0, 0}, {0, 1}, {1, 1}, {1, 0}};
    for (int x = -r; x <= r; x++)
        for (int z = -r; z <= r; z++) {
            V3 v[4] = {v3(x - 0.5f, 0.5f, z - 0.5f), v3(x - 0.5f, 0.5f, z + 0.5f), v3(x + 0.5f, 0.5f, z + 0.5f), v3(x + 0.5f, 0.5f, z - 0.5f)};
            push_quad_ccw(v, uv, t, 1);
            quads[nquad - 1].tint = 1;
        }
}

/* the vanilla trident (TridentModel), drawn by its special renderer; pose in model pixels */
static void push_trident(const M4 *pose, V3 l0, V3 l1) {
    Tex *t = tex_get("minecraft:entity/trident/trident");
    if (!t->src) { note("trident texture missing (re-run cube assets fetch)"); return; }
    push_box(pose, t, 32, 32, 0, 6, -0.5f, 2, -0.5f, 1, 25, 1, 0, l0, l1);
    push_box(pose, t, 32, 32, 4, 0, -1.5f, 0, -0.5f, 3, 2, 1, 0, l0, l1);
    push_box(pose, t, 32, 32, 4, 3, -2.5f, -3, -0.5f, 1, 4, 1, 0, l0, l1);
    push_box(pose, t, 32, 32, 0, 0, -0.5f, -4, -0.5f, 1, 4, 1, 0, l0, l1);
    push_box(pose, t, 32, 32, 4, 3, 1.5f, -3, -0.5f, 1, 4, 1, 0, l0, l1);
}

/* every layer posed by its own model's display transform (ItemStackRenderState layers) */
static void item_parts(int cx, M4 base, V3 l0, V3 l1, int *from, int *to) {
    int left = cx_left(cx);
    *from = nquad;
    for (int i = 0; i < niparts; i++) {
        ItemPart *ip = &iparts[i];
        DT dt;
        if (!dt_find(ip->id, cx, &dt)) memset(&dt, 0, sizeof dt);
        M4 m = base;
        pose_dt(&m, &dt, left);
        if (ip->special == 1) {
            pose_t(&m, -0.5f, -0.5f, -0.5f);
            m = m4_mul(m, ip->local);
            push_trident(&m, l0, l1);
            continue;
        }
        int f0 = nquad;
        build_model(ip->id, 0, 0);
        /* tinted faces take the layer's tint list by tintindex; past its end they are white */
        for (int q = f0; q < nquad; q++)
            if (quads[q].tint) quads[q].tcol = 0xff000000u | (quads[q].tint - 1 < ip->nt ? ip->tc[quads[q].tint - 1] : 0xffffff);
        pose_t(&m, -0.5f, -0.5f, -0.5f);
        m = m4_mul(m, ip->local);
        pose_t(&m, 0.5f, 0.5f, 0.5f); /* cube's model quads are centred */
        xform_quads(f0, nquad, &m, 1, l0, l1);
    }
    *to = nquad;
}
static V3 quads_centre(int from, int to, float *miny) {
    V3 lo = v3(1e9f, 1e9f, 1e9f), hi = v3(-1e9f, -1e9f, -1e9f);
    for (int i = from; i < to; i++)
        for (int k = 0; k < 4; k++) {
            V3 p = quads[i].p[k];
            lo = v3(fminf(lo.x, p.x), fminf(lo.y, p.y), fminf(lo.z, p.z));
            hi = v3(fmaxf(hi.x, p.x), fmaxf(hi.y, p.y), fmaxf(hi.z, p.z));
        }
    if (from >= to) { if (miny) *miny = 0; return v3(0, 0, 0); }
    if (miny) *miny = lo.y;
    return vscale(vadd(lo, hi), 0.5f);
}

/* first person: the lowest visible (non-transparent) point of quads [from,to) on screen,
   as screen-heights above the bottom edge (negative: it runs off the bottom). The hand fov
   is vertical, so this does not depend on the window's aspect. Camera at EYE facing -Z. */
static float fp_low_edge(int from, int to, V3 eye) {
    float th = tanf(rad(70) * 0.5f), low = 1e9f;
    enum { G = 24 };
    for (int i = from; i < to; i++) {
        Quad *q = &quads[i];
        Tex *t = q->tex;
        const uint32_t *px = t && t->px ? frame_ptr(t, 0) : NULL;
        for (int a = 0; a < G; a++)
            for (int b = 0; b < G; b++) {
                float u = (a + 0.5f) / G, v = (b + 0.5f) / G;
                float w0 = (1 - u) * (1 - v), w1 = u * (1 - v), w2 = u * v, w3 = (1 - u) * v;
                if (px) {
                    float tu = w0 * q->uv[0][0] + w1 * q->uv[1][0] + w2 * q->uv[2][0] + w3 * q->uv[3][0];
                    float tv = w0 * q->uv[0][1] + w1 * q->uv[1][1] + w2 * q->uv[2][1] + w3 * q->uv[3][1];
                    int x = (int)floorf(tu * t->fw), y = (int)floorf(tv * t->fh);
                    if (x < 0) x = 0;
                    if (y < 0) y = 0;
                    if (x >= t->fw) x = t->fw - 1;
                    if (y >= t->fh) y = t->fh - 1;
                    if (!(px[(size_t)y * t->w + x] >> 24)) continue;
                }
                V3 p = vadd(vadd(vscale(q->p[0], w0), vscale(q->p[1], w1)), vadd(vscale(q->p[2], w2), vscale(q->p[3], w3)));
                float dz = eye.z - p.z;
                if (dz < 0.02f) continue;
                float ny = (p.y - eye.y) / dz / th; /* -1 = bottom edge */
                if (ny + 1 < low) low = ny + 1;
            }
    }
    return low > 0.5e9f ? 1e9f : low * 0.5f;
}
static float item_fp_low = 1e9f; /* last first-person build's fp_low_edge */

static void item_build(void) {
    item_lights_init();
    int cx = show.ictx;
    List ids = {0};
    item_models(show.id, cx < 0 ? CX_GUI : cx, &ids);
    S.target = v3(0, 0, 0);
    S.floor_y = -0.5f;
    S.extent = 1;
    if (cx < 0) { /* the model alone, untransformed */
        int f0 = nquad;
        for (int i = 0; i < ids.n; i++) build_model(ids.v[i], 0, 0);
        if (nquad > f0) {
            V3 lo = v3(1e9f, 1e9f, 1e9f), hi = v3(-1e9f, -1e9f, -1e9f);
            for (int i = f0; i < nquad; i++)
                for (int k = 0; k < 4; k++) {
                    V3 q = quads[i].p[k];
                    lo = v3(fminf(lo.x, q.x), fminf(lo.y, q.y), fminf(lo.z, q.z));
                    hi = v3(fmaxf(hi.x, q.x), fmaxf(hi.y, q.y), fmaxf(hi.z, q.z));
                }
            S.target = vscale(vadd(lo, hi), 0.5f);
            S.extent = fmaxf(0.2f, vlen(vsub(hi, lo)) * 0.5f / 0.87f);
            S.floor_y = lo.y;
        }
        snprintf(scene_desc, sizeof scene_desc, "item %s (model view: %s%s)", show.id, ids.n ? ids.v[0] : "nothing", ids.n > 1 ? ", ..." : "");
        list_free(&ids);
        return;
    }
    int left = cx_left(cx);
    DT dt;
    int has = niparts ? dt_find(iparts[0].id, cx, &dt) : 0;
    M4 p = m4_id();
    V3 l0 = LV0, l1 = LV1;
    Camera cam = {v3(0, 0, 0), 0, 0, 0, 70};
    item_gui_front = niparts ? gui_light_front(iparts[0].id) : 1;
    int from = nquad, to = nquad;
    V3 c = v3(0, 0, 0);
    if (cx == CX_GUI) {
        if (item_gui_front) { l0 = GF0; l1 = GF1; } else { l0 = G30; l1 = G31; }
        item_parts(cx, p, l0, l1, &from, &to);
        cam.pos = v3(0, 0, 1000);
        cam.fov = 2 * atanf(0.5f / 1000) * 180 / (float)M_PI;
    } else if (cx == CX_FPR || cx == CX_FPL) {
        V3 eye = v3(0, 0.5f + 1.62f, 0);
        pose_t(&p, eye.x, eye.y, eye.z);
        pose_t(&p, left ? -0.56f : 0.56f, -0.52f, -0.72f);
        item_parts(cx, p, l0, l1, &from, &to);
        cam.pos = eye;
        c = quads_centre(from, to, NULL);
        item_fp_low = to > from ? fp_low_edge(from, to, eye) : 1e9f;
    } else if (cx == CX_TPR || cx == CX_TPL || cx == CX_HEAD) {
        M4 root = player_root(v3(0, 0.5f, 0), 0);
        ArmPose ra = {0, 0.05f}, la = {0, -0.05f};
        if (cx == CX_TPR) ra.rx = (float)(-M_PI / 10);
        if (cx == CX_TPL) la.rx = (float)(-M_PI / 10);
        if (cx == CX_HEAD) {
            p = player_part(root, 0, 0, 0, 0, 0, 0);
            pose_t(&p, 0, -0.25f, 0);
            pose_rd(&p, 1, 180);
            pose_s(&p, 0.625f, -0.625f, -0.625f);
        } else {
            ArmPose a = left ? la : ra;
            p = player_part(root, left ? 5 : -5, 2, 0, a.rx, 0, a.rz);
            pose_rd(&p, 0, -90);
            pose_rd(&p, 1, 180);
            pose_t(&p, (left ? -1 : 1) / 16.0f, 2 / 16.0f, -10 / 16.0f);
        }
        item_parts(cx, p, l0, l1, &from, &to);
        push_player(root, ra, la);
        c = m4_pt(&p, v3(0, 0, 0));
        if (cx == CX_HEAD) { cam.pos = vadd(c, v3(1.1f, 0.35f, 1.6f)); cam_lookat(&cam, vadd(c, v3(0, -0.15f, 0))); }
        else {
            V3 look = v3(c.x * 0.5f, (c.y + 1.3f) * 0.5f, c.z * 0.5f);
            cam.pos = vadd(look, v3(left ? 1.55f : -1.55f, 0.35f, 2.05f));
            cam_lookat(&cam, look);
        }
        cam.fov = 60;
    } else if (cx == CX_GROUND) {
        /* posed by the display transform, then lifted so the lowest point rests 1/16 above
           the ground plus the bob (ItemEntityRenderer; resting bob height 0.1) */
        item_parts(cx, p, l0, l1, &from, &to);
        float miny;
        quads_centre(from, to, &miny);
        M4 lift = m4_id();
        pose_t(&lift, 0, 0.5f + 0.1f + (-miny + 0.0625f), 0);
        xform_quads(from, to, &lift, 0, l0, l1);
        p = lift;
        c = quads_centre(from, to, NULL);
        cam.pos = vadd(c, v3(0.75f, 0.55f, 1.05f));
        cam_lookat(&cam, c);
        cam.fov = 60;
    } else if (cx == CX_FIXED || cx == CX_SHELF) {
        /* a frame facing south on a wall at eye height; ON_SHELF is shown in a frame too */
        pose_t(&p, 0, 2.0f, 0);
        pose_rd(&p, 1, 180);
        pose_t(&p, 0, 0, 0.4375f);
        pose_s(&p, 0.5f, 0.5f, 0.5f);
        item_parts(cx, p, l0, l1, &from, &to);
        c = m4_pt(&p, v3(0, 0, 0));
        cam.pos = v3(0.35f, 2.12f, 1.25f);
        cam_lookat(&cam, v3(0, 2.0f, -0.44f));
        cam.fov = 60;
    }
    /* surroundings */
    if (cx != CX_GUI) {
        floor_plane(64);
        if (cx == CX_FIXED || cx == CX_SHELF) {
            Str ch = {0};
            sputn(&ch, "", 0);
            for (int x = -1; x <= 1; x++)
                for (int y = 1; y <= 2; y++) { B.off = v3(x * 16.0f, y * 16.0f, -16.0f); ch.len = 0; build_block("minecraft:oak_planks", NULL, 0, &ch); }
            B.off = v3(0, 0, 0);
            int ff = nquad;
            build_model("minecraft:block/item_frame", 0, 0);
            M4 fp = m4_id();
            pose_t(&fp, 0, 2.0f, 0);
            pose_rd(&fp, 1, 180);
            xform_quads(ff, nquad, &fp, 0, l0, l1);
            sfree(&ch);
        }
    }
    (void)from; (void)to;
    item_cam = cam;
    S.target = c;
    Str d = {0};
    sappend(&d, "item %s, %s: ", show.id, CTXN[cx]);
    for (int i = 0; i < ids.n; i++) sappend(&d, "%s%s", i ? " + " : "", ids.v[i]);
    if (!ids.n) sappend(&d, "nothing");
    if (niparts && iparts[0].special == 1) sappend(&d, " (trident renderer)");
    if (has) sappend(&d, "; display from %s", dt.from);
    else sappend(&d, "; no display transform (identity)");
    if (cx == CX_GUI) sappend(&d, "; gui_light %s", item_gui_front ? "front" : "side");
    if ((cx == CX_FPR || cx == CX_FPL) && to > from) {
        if (item_fp_low > 0.5e9f) sappend(&d, "; nothing visible (every pixel transparent?)");
        else if (item_fp_low < 0) sappend(&d, "; runs off the bottom edge (%.0f%% of the screen height below it)", -item_fp_low * 100);
        else sappend(&d, "; FLOATS: its lowest point is %.0f%% of the screen height above the bottom edge "
                         "(vanilla items all run off the bottom, which hides the missing arm)", item_fp_low * 100);
    }
    snprintf(scene_desc, sizeof scene_desc, "%s", d.buf);
    sfree(&d);
    list_free(&ids);
}

static int zf_count(void);
static void show_report(Reply *r) {
    sappend(&r->line, "ok %s, %d quads", scene_desc, nquad);
    int zf = zf_count();
    if (zf) sappend(&r->line, "; %d flickering face pair%s (cube zfight)", zf, zf == 1 ? "" : "s");
    if (scene_note.len) sappend(&r->line, "; note: %s", scene_note.buf);
}

static void cmd_show(Reply *r, char **a, int n) {
    if (n == 1) { show_report(r); return; }
    char *x = take_opt(a, &n, "--x"), *y = take_opt(a, &n, "--y"), *ctx = take_opt(a, &n, "--context");
    int left = take_flag(a, &n, "--left");
    float vx = 0, vy = 0;
    if ((x && parse_f(x, &vx)) || (y && parse_f(y, &vy))) ERR("--x/--y take degrees");
    int ictx = -1;
    if (ctx && (ictx = cx_parse(ctx)) < 0) ERR("contexts: gui firstperson thirdperson ground fixed head (or the game's names, e.g. firstperson_lefthand)");
    if (left && ictx == CX_FPR) ictx = CX_FPL;
    if (left && ictx == CX_TPR) ictx = CX_TPL;
    if (n == 2 && !strcmp(a[1], "scene")) {
        show.kind = SHOW_SCENE;
        scene_rebuild();
        show_report(r);
        return;
    }
    if (n < 3) ERR("usage: show model ID [--x DEG --y DEG] | show block NAME [PROP=VALUE ...] | show item NAME | show entity ID | show scene");
    __typeof__(show) prev = show;
    RId rid;
    if (!strcmp(a[1], "entity")) {
        if (show_entity(r, a, n)) return;
        scene_rebuild();
        cam_frame(30, 12);
        show_report(r);
        return;
    }
    if (!strcmp(a[1], "model")) {
        if (n != 3) ERR("usage: show model ID [--x DEG --y DEG]");
        if (rid_parse(a[2], &rid, "block")) ERR("bad id: %s", a[2]);
        show.kind = SHOW_MODEL;
        rid_str(&rid, show.id, sizeof show.id);
        show.vx = vx; show.vy = vy; show.nprops = 0;
    } else if (!strcmp(a[1], "block") || !strcmp(a[1], "item")) {
        if (rid_parse(a[2], &rid, NULL)) ERR("bad id: %s", a[2]);
        if (!strcmp(a[1], "item")) {
            if (n != 3) ERR("usage: show item NAME [--context CONTEXT] [--left]");
            show.kind = SHOW_ITEM;
            rid_str(&rid, show.id, sizeof show.id);
            show.ictx = ictx;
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
    if (show.kind == SHOW_ITEM && show.ictx >= 0) S.cam = item_cam;
    else if (prev.kind == SHOW_SCENE || (prev.kind == SHOW_ITEM && prev.ictx >= 0)) cam_frame(40, 30); /* the old camera is far off for one block */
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

static int num3(const J *j, double lo, double hi);
static void draw_text(uint32_t *px, int w, int h, int x, int y, const char *s, uint32_t col);
/* ---------------------------------------------------- uv packing, extrusion */

/* shelf packing, tallest first, into the smallest square sheet (multiple of 16) */
static int pack_rects(int n, const int *w, const int *h, int *x, int *y, int fixed) {
    int *ord = malloc(sizeof(int) * (n ? n : 1));
    for (int i = 0; i < n; i++) ord[i] = i;
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && (h[ord[j]] > h[ord[j - 1]] || (h[ord[j]] == h[ord[j - 1]] && w[ord[j]] > w[ord[j - 1]])); j--) { int t = ord[j]; ord[j] = ord[j - 1]; ord[j - 1] = t; }
    int sizes[] = {16, 32, 48, 64, 96, 128, 192, 256, 384, 512}, S = 0;
    for (int si = 0; si < 10 && !S; si++) {
        int s = fixed ? fixed : sizes[si], cx = 0, cy = 0, rowh = 0, ok = 1;
        for (int k = 0; k < n && ok; k++) {
            int i = ord[k];
            if (w[i] > s) { ok = 0; break; }
            if (cx + w[i] > s) { cx = 0; cy += rowh; rowh = 0; }
            if (cy + h[i] > s) { ok = 0; break; }
            x[i] = cx; y[i] = cy;
            cx += w[i];
            if (h[i] > rowh) rowh = h[i];
        }
        if (ok) S = s;
        if (fixed) break;
    }
    free(ord);
    return S;
}

static void face_size(int d, const float f[3], const float t[3], float *fw, float *fh) {
    float sx = fabsf(t[0] - f[0]), sy = fabsf(t[1] - f[1]), sz = fabsf(t[2] - f[2]);
    if (d == D_NORTH || d == D_SOUTH) { *fw = sx; *fh = sy; }
    else if (d == D_EAST || d == D_WEST) { *fw = sz; *fh = sy; }
    else { *fw = sx; *fh = sz; }
}

/* frame-0 texel of a texture at uv (0..16 units) */
static uint32_t tex_at_uv(Tex *t, float u, float v) {
    if (!t || !t->src || !t->px) return 0xff808080u;
    int ox, oy;
    frame_xy(t, 0, &ox, &oy);
    int x = (int)floorf(u / 16 * t->fw), y = (int)floorf(v / 16 * t->fh);
    x = x < 0 ? 0 : x >= t->fw ? t->fw - 1 : x;
    y = y < 0 ? 0 : y >= t->fh ? t->fh - 1 : y;
    return t->px[(size_t)(oy + y) * t->w + ox + x];
}

static int write_sheet(const char *texid, const uint32_t *px, int S, Str *log, char *err, size_t errn) {
    RId tr;
    char key[600];
    if (rid_parse(texid, &tr, "block")) { snprintf(err, errn, "bad texture id %s", texid); return -1; }
    rid_str(&tr, key, sizeof key);
    Tex *t = tex_get(key);
    if (tex_save(t, px, S, S, err, errn)) return -1;
    sappend(log, "sheet %s %dx%d\n", key, S, S);
    return 0;
}

/* model uvpack ID [TEXTURE] [--size N] [--map PATH] */
static void model_uvpack(Reply *r, char **a, int n) {
    char *sz = take_opt(a, &n, "--size"), *map = take_opt(a, &n, "--map");
    if (n < 3 || n > 4) ERR("usage: model uvpack ID [TEXTURE] [--size N] [--map PATH]");
    int fixed = 0;
    if (sz && (parse_i(sz, &fixed) || fixed < 16 || fixed % 16 || fixed > 512)) ERR("--size: a multiple of 16 up to 512");
    if (map && map[0] != '/') ERR("--map PATH must be absolute");
    RId mr;
    char mid[600], path[PATH_MAX], e[300], err[400];
    if (rid_parse(a[2], &mr, "block")) ERR("bad model id %s", a[2]);
    rid_str(&mr, mid, sizeof mid);
    if (!res_find("models", &mr, ".json", path, sizeof path, NULL) || strncmp(path, S.project, strlen(S.project))) ERR("%s is not a project model", mid);
    J *m = json_load(path, e, sizeof e);
    if (!m) ERR("%s", e);
    J *els = jget(m, "elements");
    if (!els || els->t != J_ARR || !els->n) { json_free(m); ERR("%s has no elements of its own", mid); }
    char texid[700];
    if (n == 4) snprintf(texid, sizeof texid, "%s", a[3]);
    else snprintf(texid, sizeof texid, "%s:%s_sheet", mr.ns, mr.path);
    RModel rm;
    resolve_model(mid, &rm, NULL);
    /* every face with an area */
    int cap = els->n * 6, nf = 0;
    int *fe = malloc(sizeof(int) * cap), *fd = malloc(sizeof(int) * cap), *w = malloc(sizeof(int) * cap), *h = malloc(sizeof(int) * cap);
    int *x = malloc(sizeof(int) * cap), *y = malloc(sizeof(int) * cap);
    float *fwv = malloc(sizeof(float) * cap), *fhv = malloc(sizeof(float) * cap);
    for (int i = 0; i < els->n; i++) {
        J *el = els->items[i], *fs = jget(el, "faces"), *fr = jget(el, "from"), *to = jget(el, "to");
        if (!fs || fs->t != J_OBJ || !num3(fr, -16, 32) || !num3(to, -16, 32)) continue;
        float f3[3], t3[3];
        for (int k = 0; k < 3; k++) { f3[k] = (float)jnum(fr->items[k], 0); t3[k] = (float)jnum(to->items[k], 0); }
        for (int k = 0; k < fs->n; k++) {
            int d = -1;
            for (int q = 0; q < 6; q++) if (!strcmp(fs->keys[k], DIRN[q])) d = q;
            if (d < 0) continue;
            float fw, fh;
            face_size(d, f3, t3, &fw, &fh);
            if (fw < 1e-4f || fh < 1e-4f) continue;
            fe[nf] = i; fd[nf] = d; fwv[nf] = fw; fhv[nf] = fh;
            w[nf] = (int)ceilf(fw - 1e-4f); h[nf] = (int)ceilf(fh - 1e-4f);
            nf++;
        }
    }
    int S = pack_rects(nf, w, h, x, y, fixed);
    if (!S) { rmodel_free(&rm); json_free(m); free(fe); free(fd); free(w); free(h); free(x); free(y); free(fwv); free(fhv); ERR("the faces do not fit in %d x %d", fixed ? fixed : 512, fixed ? fixed : 512); }
    uint32_t *px = calloc((size_t)S * S, sizeof(uint32_t));
    r->has_data = 1;
    for (int q = 0; q < nf; q++) {
        J *el = els->items[fe[q]], *f = jget(jget(el, "faces"), DIRN[fd[q]]);
        float f3[3], t3[3], uv[4];
        for (int k = 0; k < 3; k++) { f3[k] = (float)jnum(jget(el, "from")->items[k], 0); t3[k] = (float)jnum(jget(el, "to")->items[k], 0); }
        J *ou = jget(f, "uv");
        if (ou && ou->t == J_ARR && ou->n == 4) for (int k = 0; k < 4; k++) uv[k] = (float)jnum(ou->items[k], 0);
        else default_uv(fd[q], f3, t3, uv);
        int rot = (int)jnum(jget(f, "rotation"), 0);
        const char *tid = face_ref(rm.textures, jstr(jget(f, "texture")));
        Tex *ot = tid ? tex_get(tid) : NULL;
        /* keep how the face looked: sample its old texture over the new region */
        for (int j = 0; j < h[q]; j++)
            for (int i = 0; i < w[q]; i++) {
                float s = (i + 0.5f) / fwv[q], t = (j + 0.5f) / fhv[q], ss = s, tt = t;
                if (s > 1 || t > 1) continue;
                if (rot == 90) { ss = t; tt = 1 - s; }
                else if (rot == 180) { ss = 1 - s; tt = 1 - t; }
                else if (rot == 270) { ss = 1 - t; tt = s; }
                px[(size_t)(y[q] + j) * S + x[q] + i] = tex_at_uv(ot, uv[0] + ss * (uv[2] - uv[0]), uv[1] + tt * (uv[3] - uv[1]));
            }
        J *nu = jnew(J_ARR);
        float k16 = 16.0f / S;
        float v4[4] = {x[q] * k16, y[q] * k16, (x[q] + fwv[q]) * k16, (y[q] + fhv[q]) * k16};
        for (int k = 0; k < 4; k++) jpush(nu, jnew_num(roundf(v4[k] * 10000) / 10000));
        jset(f, "uv", nu);
        jdel(f, "rotation");
        jset(f, "texture", jnew_str("#sheet"));
        const char *nm = jstr(jget(el, "name"));
        sappend(&r->data, "element %d%s%s%s %-5s  x %d y %d  %dx%d\n", fe[q], nm ? " (" : "", nm ? nm : "", nm ? ")" : "", DIRN[fd[q]], x[q], y[q], w[q], h[q]);
    }
    J *tx = jget(m, "textures");
    if (!tx || tx->t != J_OBJ) { jset(m, "textures", jnew(J_OBJ)); tx = jget(m, "textures"); }
    RId tr;
    char tkey[600];
    rid_parse(texid, &tr, "block");
    rid_str(&tr, tkey, sizeof tkey);
    jset(tx, "sheet", jnew_str(tkey));
    if (!jget(tx, "particle")) jset(tx, "particle", jnew_str(tkey));
    rmodel_free(&rm);
    int rc = write_sheet(tkey, px, S, &r->data, err, sizeof err) || model_write(mid, m, err, sizeof err);
    if (!rc && map) {
        /* the layout at 8x: each face region outlined and numbered element.face */
        int sc = 512 / S < 2 ? 2 : 512 / S, M = S * sc;
        uint32_t *mp = malloc(sizeof(uint32_t) * (size_t)M * M);
        for (int yy = 0; yy < M; yy++)
            for (int xx = 0; xx < M; xx++) {
                uint32_t c = px[(size_t)(yy / sc) * S + xx / sc];
                mp[(size_t)yy * M + xx] = (c >> 24) ? (0xff000000u | (c & 0xffffff)) : (((xx / sc + yy / sc) & 1) ? 0xff2a2a2au : 0xff333333u);
            }
        for (int q = 0; q < nf; q++) {
            int X0 = x[q] * sc, Y0 = y[q] * sc, X1 = (x[q] + w[q]) * sc - 1, Y1 = (y[q] + h[q]) * sc - 1;
            for (int xx = X0; xx <= X1; xx++) { mp[(size_t)Y0 * M + xx] = 0xffffd040u; mp[(size_t)Y1 * M + xx] = 0xffffd040u; }
            for (int yy = Y0; yy <= Y1; yy++) { mp[(size_t)yy * M + X0] = 0xffffd040u; mp[(size_t)yy * M + X1] = 0xffffd040u; }
            char lb[32];
            snprintf(lb, sizeof lb, "%d%c", fe[q], DIRN[fd[q]][0]);
            if (X1 - X0 > 14 && Y1 - Y0 > FONT_H + 2) draw_text(mp, M, M, X0 + 2, Y0 + 2, lb, 0xffffff);
        }
        if (png_write(map, mp, M, M, 0)) sappend(&r->data, "cannot write %s\n", map);
        else sappend(&r->data, "map %s (faces labelled element + d/u/n/s/w/e)\n", map);
        free(mp);
    }
    free(px); free(fe); free(fd); free(w); free(h); free(x); free(y); free(fwv); free(fhv);
    json_free(m);
    if (rc) ERR("%s", err);
    sappend(&r->line, "ok %s: %d faces packed into %s (%dx%d, 16 px per block); old looks kept", mid, nf, tkey, S, S);
}

/* model extrude ID SPRITE[:DEPTH] ... [--x0 X] [--sheet TEXTURE]: a 3D model from side-profile
   sprites (16 tall, 16/32/48 wide): opaque pixels become boxes DEPTH px thick centred on
   z 8, the south/north faces show the sprite itself, the edges go on a packed side sheet
   in the colour of the edge pixels. Later layers sit over earlier ones. */
static void model_extrude(Reply *r, char **a, int n) {
    char *x0s = take_opt(a, &n, "--x0"), *sheet = take_opt(a, &n, "--sheet");
    if (n < 4) ERR("usage: model extrude ID SPRITE[:DEPTH] [SPRITE2:DEPTH2 ...] [--x0 X] [--sheet TEXTURE]");
    RId mr;
    char mid[600], err[400];
    if (rid_parse(a[2], &mr, "item")) ERR("bad model id %s", a[2]);
    rid_str(&mr, mid, sizeof mid);
    int nl = n - 3;
    if (nl > 8) ERR("at most 8 layers");
    Tex *lt[8];
    float dep[8];
    char lid[8][600];
    int W = 0;
    for (int i = 0; i < nl; i++) {
        char b[700];
        snprintf(b, sizeof b, "%s", a[3 + i]);
        char *c = strrchr(b, ':');
        dep[i] = 2;
        if (c && strchr(c, '/') == NULL && c != strchr(b, ':')) { *c = 0; if (parse_f(c + 1, &dep[i]) || dep[i] <= 0 || dep[i] > 16) ERR("depth must be in 0..16 px"); }
        else if (c && !strchr(c, '/')) { /* ns:name:depth with only one colon is ambiguous; NAME:DEPTH */
            float d;
            if (!parse_f(c + 1, &d)) { *c = 0; dep[i] = d; }
        }
        RId tr;
        if (rid_parse(b, &tr, "item")) ERR("bad texture %s", b);
        rid_str(&tr, lid[i], sizeof lid[i]);
        lt[i] = tex_get(lid[i]);
        if (!lt[i]->src) ERR("texture %s not found", lid[i]);
        if (lt[i]->fh != 16 || lt[i]->fw % 16 || lt[i]->fw > 48) ERR("%s is %dx%d: profile sprites are 16 tall and 16, 32 or 48 wide", lid[i], lt[i]->fw, lt[i]->fh);
        if (i && lt[i]->fw != W) ERR("all layers must be the same width");
        W = lt[i]->fw;
    }
    float x0 = W == 16 ? 0 : W == 32 ? -8 : -16;
    if (x0s && parse_f(x0s, &x0)) ERR("--x0 takes a number");
    if (x0 < -16 || x0 + W > 32) ERR("the model must fit in -16..32 (x0 %g, width %d)", x0, W);
#define OP(L, c, r_) ((c) >= 0 && (c) < W && (r_) >= 0 && (r_) < 16 && (lt[L]->px[(size_t)(r_) * lt[L]->w + (c)] >> 24) >= 128)
    /* the depth range covering a cell from layers at or above L (the thickest wins) */
    J *els = jnew(J_ARR);
    enum { MAXB = 2048 };
    typedef struct { int L, c0, c1, r0, r1; } Bx;
    Bx *bx = malloc(sizeof(Bx) * MAXB);
    int nb = 0;
    for (int L = 0; L < nl; L++) {
        unsigned char used[16][48] = {{0}};
        for (int r0 = 0; r0 < 16; r0++)
            for (int c0 = 0; c0 < W; c0++) {
                if (!OP(L, c0, r0) || used[r0][c0]) continue;
                int c1 = c0 + 1;
                while (c1 < W && OP(L, c1, r0) && !used[r0][c1]) c1++;
                int r1 = r0 + 1;
                for (;; r1++) {
                    if (r1 >= 16) break;
                    int ok = 1;
                    for (int c = c0; c < c1 && ok; c++) ok = OP(L, c, r1) && !used[r1][c];
                    if (!ok) break;
                }
                for (int rr = r0; rr < r1; rr++) for (int c = c0; c < c1; c++) used[rr][c] = 1;
                if (nb < MAXB) bx[nb++] = (Bx){L, c0, c1, r0, r1};
            }
    }
    /* a side face is hidden where the neighbouring cell is solid in a layer at least as deep */
#define COVER(L, c, r_) ({ int cv_ = 0; for (int k_ = 0; k_ < nl && !cv_; k_++) cv_ = OP(k_, c, r_) && dep[k_] >= dep[L]; cv_; })
    int cap = nb * 4 + 1, nf = 0;
    int *fb = malloc(sizeof(int) * cap), *fd = malloc(sizeof(int) * cap), *w = malloc(sizeof(int) * cap), *h = malloc(sizeof(int) * cap);
    int *x = malloc(sizeof(int) * cap), *y = malloc(sizeof(int) * cap), *fa = malloc(sizeof(int) * cap), *fz = malloc(sizeof(int) * cap);
    for (int i = 0; i < nb; i++) {
        Bx *b = &bx[i];
        int D = (int)ceilf(dep[b->L] - 1e-4f);
        /* up/down: split into runs of exposed columns; east/west: runs of exposed rows */
        for (int side = 0; side < 4; side++) {
            int len = side < 2 ? b->c1 - b->c0 : b->r1 - b->r0;
            for (int k = 0; k < len;) {
                int exp_;
                #define EXPOSED(kk) (side == 0 ? !COVER(b->L, b->c0 + (kk), b->r0 - 1) : side == 1 ? !COVER(b->L, b->c0 + (kk), b->r1) : \
                                     side == 2 ? !COVER(b->L, b->c1, b->r0 + (kk)) : !COVER(b->L, b->c0 - 1, b->r0 + (kk)))
                exp_ = EXPOSED(k);
                if (!exp_) { k++; continue; }
                int k1 = k + 1;
                while (k1 < len && EXPOSED(k1)) k1++;
                #undef EXPOSED
                if (nf < cap) {
                    fb[nf] = i; fd[nf] = side == 0 ? D_UP : side == 1 ? D_DOWN : side == 2 ? D_EAST : D_WEST;
                    fa[nf] = k; fz[nf] = k1;
                    w[nf] = side < 2 ? k1 - k : D;
                    h[nf] = side < 2 ? D : k1 - k;
                    nf++;
                }
                k = k1;
            }
        }
    }
    int SZ = nf ? pack_rects(nf, w, h, x, y, 0) : 16;
    if (!SZ) { free(bx); free(fb); free(fd); free(w); free(h); free(x); free(y); free(fa); free(fz); json_free(els); ERR("too many edge faces to pack"); }
    uint32_t *px = calloc((size_t)SZ * SZ, sizeof(uint32_t));
    /* one element per box, plus one per exposed side run (boxes of the same size cannot
       carry partial faces, so side runs become their own thin elements' faces) */
    for (int i = 0; i < nb; i++) {
        Bx *b = &bx[i];
        float z0 = 8 - dep[b->L] / 2, z1 = 8 + dep[b->L] / 2;
        J *el = jnew(J_OBJ), *fr = jnew(J_ARR), *to = jnew(J_ARR), *fs = jnew(J_OBJ);
        jpush(fr, jnew_num(x0 + b->c0)); jpush(fr, jnew_num(16 - b->r1)); jpush(fr, jnew_num(z0));
        jpush(to, jnew_num(x0 + b->c1)); jpush(to, jnew_num(16 - b->r0)); jpush(to, jnew_num(z1));
        jset(el, "from", fr); jset(el, "to", to);
        float ku = 16.0f / W;
        char slot[16];
        snprintf(slot, sizeof slot, "#layer%d", b->L);
        J *s1 = jnew(J_OBJ), *u1 = jnew(J_ARR), *s2 = jnew(J_OBJ), *u2 = jnew(J_ARR);
        jpush(u1, jnew_num(b->c0 * ku)); jpush(u1, jnew_num(b->r0)); jpush(u1, jnew_num(b->c1 * ku)); jpush(u1, jnew_num(b->r1));
        jpush(u2, jnew_num(b->c1 * ku)); jpush(u2, jnew_num(b->r0)); jpush(u2, jnew_num(b->c0 * ku)); jpush(u2, jnew_num(b->r1));
        jset(s1, "uv", u1); jset(s1, "texture", jnew_str(slot));
        jset(s2, "uv", u2); jset(s2, "texture", jnew_str(slot));
        jset(fs, "south", s1); jset(fs, "north", s2);
        jset(el, "faces", fs);
        char nm[64];
        snprintf(nm, sizeof nm, "L%d x%d-%d y%d-%d", b->L, b->c0, b->c1, b->r0, b->r1);
        jset(el, "name", jnew_str(nm));
        jpush(els, el);
    }
    float k16 = 16.0f / SZ;
    for (int q = 0; q < nf; q++) {
        Bx *b = &bx[fb[q]];
        float z0 = 8 - dep[b->L] / 2, z1 = 8 + dep[b->L] / 2;
        int d = fd[q];
        /* the side run as a zero-thickness face element on the box's surface */
        float f3[3], t3[3];
        if (d == D_UP || d == D_DOWN) {
            float yy = d == D_UP ? 16 - b->r0 : 16 - b->r1;
            f3[0] = x0 + b->c0 + fa[q]; t3[0] = x0 + b->c0 + fz[q]; f3[1] = t3[1] = yy; f3[2] = z0; t3[2] = z1;
        } else {
            float xx = d == D_EAST ? x0 + b->c1 : x0 + b->c0;
            f3[0] = t3[0] = xx; f3[1] = 16 - (b->r0 + fz[q]); t3[1] = 16 - (b->r0 + fa[q]); f3[2] = z0; t3[2] = z1;
        }
        /* paint: the edge pixel's colour along the run */
        int D = (int)ceilf(dep[b->L] - 1e-4f);
        for (int j = 0; j < h[q]; j++)
            for (int i = 0; i < w[q]; i++) {
                int c, rr;
                if (d == D_UP) { c = b->c0 + fa[q] + i; rr = b->r0; }
                else if (d == D_DOWN) { c = b->c0 + fa[q] + i; rr = b->r1 - 1; }
                else if (d == D_EAST) { c = b->c1 - 1; rr = b->r0 + fa[q] + j; }
                else { c = b->c0; rr = b->r0 + fa[q] + j; }
                (void)D;
                px[(size_t)(y[q] + j) * SZ + x[q] + i] = lt[b->L]->px[(size_t)rr * lt[b->L]->w + c] | 0xff000000u;
            }
        J *el = jnew(J_OBJ), *fr = jnew(J_ARR), *to = jnew(J_ARR), *fs = jnew(J_OBJ), *fc = jnew(J_OBJ), *uv = jnew(J_ARR);
        for (int k = 0; k < 3; k++) { jpush(fr, jnew_num(f3[k])); jpush(to, jnew_num(t3[k])); }
        jset(el, "from", fr); jset(el, "to", to);
        float fw = (float)w[q], fh = (float)h[q];
        if (d == D_UP || d == D_DOWN) fh = dep[b->L]; else fw = dep[b->L];
        float v4[4] = {x[q] * k16, y[q] * k16, (x[q] + fw) * k16, (y[q] + fh) * k16};
        for (int k = 0; k < 4; k++) jpush(uv, jnew_num(roundf(v4[k] * 10000) / 10000));
        jset(fc, "uv", uv);
        jset(fc, "texture", jnew_str("#sides"));
        jset(fs, DIRN[d], fc);
        jset(el, "faces", fs);
        char nm[64];
        snprintf(nm, sizeof nm, "L%d %s edge", b->L, DIRN[d]);
        jset(el, "name", jnew_str(nm));
        jpush(els, el);
    }
#undef COVER
#undef OP
    char sid[700];
    if (sheet) snprintf(sid, sizeof sid, "%s", sheet);
    else snprintf(sid, sizeof sid, "%s:%s_sides", mr.ns, mr.path);
    RId sr;
    char skey[600];
    if (rid_parse(sid, &sr, "item")) { free(px); json_free(els); ERR("bad texture %s", sid); }
    rid_str(&sr, skey, sizeof skey);
    r->has_data = 1;
    J *m = jnew(J_OBJ), *tx = jnew(J_OBJ);
    for (int i = 0; i < nl; i++) { char k[16]; snprintf(k, sizeof k, "layer%d", i); jset(tx, k, jnew_str(lid[i])); }
    jset(tx, "sides", jnew_str(skey));
    jset(tx, "particle", jnew_str(lid[0]));
    jset(m, "textures", tx);
    jset(m, "elements", els);
    /* keep a display the model already had */
    char op[PATH_MAX], e[200];
    J *old = res_find("models", &mr, ".json", op, sizeof op, NULL) && !strncmp(op, S.project, strlen(S.project)) ? json_load(op, e, sizeof e) : NULL;
    if (jget(old, "display")) jset(m, "display", jclone(jget(old, "display")));
    json_free(old);
    int rc = write_sheet(skey, px, SZ, &r->data, err, sizeof err) || model_write(mid, m, err, sizeof err);
    int ne = jget(m, "elements")->n;
    json_free(m);
    free(px); free(bx); free(fb); free(fd); free(w); free(h); free(x); free(y); free(fa); free(fz);
    if (rc) ERR("%s", err);
    sappend(&r->data, "%d boxes, %d edge faces; south/north faces show the sprites, edges are on %s in the edge pixels' colours (paint it to add detail)\n", nb, nf, skey);
    sappend(&r->line, "ok %s: %d elements from %d layer%s, %g..%g x, 16 tall", mid, ne, nl, nl == 1 ? "" : "s", x0, x0 + W);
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

static int res_exists(const char *kind, const char *id, const char *defdir, const char *ext);
/* ------------------------------------------------------------ item authoring */

/* display presets: vanilla ones resolve their slots from a vanilla model; designed ones
   carry their own. Gun convention: modelled like the sprite, in side profile facing south
   (+Z), barrel pointing east (+X), sights up; flat sprites drawn the same way (barrel to
   the right). Trident convention: upright, tip up, y -15..16, centred on x 8 and z 8. */
typedef struct { const char *name, *forms, *src, *parent, *desc, *disp, *flatdisp; } IPreset;
#define GUN_SLOTS(FPT, FPS, TPT, TPS) \
    "{\"firstperson_righthand\":{\"rotation\":[0,100,0],\"translation\":" FPT ",\"scale\":[" FPS "," FPS "," FPS "]}," \
    "\"firstperson_lefthand\":{\"rotation\":[0,-80,0],\"translation\":" FPT ",\"scale\":[" FPS "," FPS "," FPS "]}," \
    "\"thirdperson_righthand\":{\"rotation\":[-18,90,90],\"translation\":" TPT ",\"scale\":[" TPS "," TPS "," TPS "]}," \
    "\"thirdperson_lefthand\":{\"rotation\":[-18,-90,-90],\"translation\":" TPT ",\"scale\":[" TPS "," TPS "," TPS "]},"
static const IPreset IPRESETS[] = {
    {"generated", "flat", "minecraft:item/generated", "minecraft:item/generated", "icons, food, materials, most items: held low and flat", NULL, NULL},
    {"handheld", "both", "minecraft:item/handheld", "minecraft:item/handheld", "tools and swords: sprite drawn diagonally, tip at the top right; held by the lower-left end, tip up and forward", NULL, NULL},
    {"rod", "both", "minecraft:item/handheld_rod", "minecraft:item/handheld_rod", "fishing rod, carrot on a stick: like handheld, held further out", NULL, NULL},
    {"mace", "both", "minecraft:item/handheld_mace", "minecraft:item/handheld_mace", "mace: like handheld, heavy head, held lower", NULL, NULL},
    {"bow", "both", "minecraft:item/bow", NULL, "bow: held upright at arm's length", NULL, NULL},
    {"crossbow", "both", "minecraft:item/crossbow", NULL, "crossbow: sprite pointing to the top right; held level, pointing forward", NULL, NULL},
    {"horn", "both", "minecraft:item/goat_horn", NULL, "goat horn: held up toward the mouth", NULL, NULL},
    {"brush", "both", "minecraft:item/brush", NULL, "brush", NULL, NULL},
    {"block", "model", "minecraft:block/block", NULL, "block-shaped 3D items: the 3/4 view in the inventory, small in the hand", NULL, NULL},
    {"spyglass", "model", "minecraft:item/spyglass_in_hand", NULL, "a small upright 3D tool held as modelled (vanilla spyglass); centre it on x 8, z 8", NULL, NULL},
    {"trident", "model", NULL, NULL, "a long upright 3D model held like the trident: tip up, y -15..16, centred on x 8 and z 8",
     "{\"thirdperson_righthand\":{\"rotation\":[0,60,0],\"translation\":[0.07,5,0.93]},"
     "\"thirdperson_lefthand\":{\"rotation\":[0,60,0],\"translation\":[0.07,5,1.07]},"
     "\"firstperson_righthand\":{\"rotation\":[0,-90,25],\"translation\":[5,2.74,-1.18]},"
     "\"firstperson_lefthand\":{\"rotation\":[0,90,-25],\"translation\":[5,2.74,-1.18]},"
     "\"gui\":{\"rotation\":[15,-25,-5],\"translation\":[-1.11,-2.21,-8.84],\"scale\":[0.65,0.65,0.65]},"
     "\"fixed\":{\"rotation\":[0,180,0],\"translation\":[2,-2,-1],\"scale\":[0.5,0.5,0.5]},"
     "\"ground\":{\"translation\":[2,1,0],\"scale\":[0.25,0.25,0.25]}}", NULL},
    {"pistol", "both", NULL, NULL, "handguns (16 px long): side profile facing south, barrel to +X, grip under the back half; aimed at the crosshair, grip running off the bottom edge",
     GUN_SLOTS("[-1.5,1.6,-4]", "0.7", "[0,2.6,1.5]", "0.75")
     "\"gui\":{},\"ground\":{\"translation\":[0,2,0],\"scale\":[0.5,0.5,0.5]},\"fixed\":{\"rotation\":[0,180,0]},"
     "\"head\":{\"rotation\":[0,180,0],\"translation\":[0,13,7]}}", NULL},
    {"rifle", "both", NULL, NULL, "long guns (3D: 32 px long, x -8..24; flat: a 16x16 sprite): side profile facing south, barrel to +X; shouldered, stock and grip off the bottom edge",
     GUN_SLOTS("[-2,0.5,-4]", "0.6", "[0,3.6,1.2]", "0.6")
     "\"gui\":{\"scale\":[0.5,0.5,0.5]},\"ground\":{\"translation\":[0,2,0],\"scale\":[0.35,0.35,0.35]},"
     "\"fixed\":{\"rotation\":[0,180,0],\"scale\":[0.5,0.5,0.5]},\"head\":{\"rotation\":[0,180,0],\"translation\":[0,13,7]}}",
     GUN_SLOTS("[-2,0.5,-4]", "0.8", "[0,2.6,1.5]", "0.75")
     "\"gui\":{},\"ground\":{\"translation\":[0,2,0],\"scale\":[0.5,0.5,0.5]},\"fixed\":{\"rotation\":[0,180,0]},"
     "\"head\":{\"rotation\":[0,180,0],\"translation\":[0,13,7]}}"},
};
#define NIPRESET (int)(sizeof IPRESETS / sizeof IPRESETS[0])
static const IPreset *ipreset(const char *n) {
    for (int i = 0; i < NIPRESET; i++) if (!strcmp(IPRESETS[i].name, n)) return &IPRESETS[i];
    return NULL;
}

/* the display slot a model resolves for a context, as JSON (NULL: none = identity) */
static J *dt_find_json(const char *mid, int cx) {
    char cur[600];
    snprintf(cur, sizeof cur, "%s", mid);
    for (int guard = 0; guard < 64; guard++) {
        RId r;
        char p[PATH_MAX], e[200];
        if (!strncmp(cur, "builtin/", 8) || !strncmp(cur, "minecraft:builtin/", 18)) return NULL;
        if (rid_parse(cur, &r, "block") || !res_find("models", &r, ".json", p, sizeof p, NULL)) return NULL;
        J *j = json_load(p, e, sizeof e);
        if (!j) return NULL;
        J *ds = jget(j, "display"), *d = jget(ds, CTXN[cx]);
        if (!d && cx_left(cx)) d = jget(ds, CTXN[cx == CX_FPL ? CX_FPR : CX_TPR]);
        if (d && d->t == J_OBJ) { J *c = jclone(d); json_free(j); return c; }
        const char *par = jstr(jget(j, "parent"));
        if (!par) { json_free(j); return NULL; }
        snprintf(cur, sizeof cur, "%s", par);
        json_free(j);
    }
    return NULL;
}
/* every slot written out, so the model's own parents cannot change the preset */
static J *preset_display(const IPreset *p, int flat) {
    if (p->disp) {
        const char *src = flat && p->flatdisp ? p->flatdisp : p->disp;
        J *d = json_parse(src, strlen(src), NULL, 0);
        return d ? d : jnew(J_OBJ);
    }
    J *d = jnew(J_OBJ);
    for (int cx = 0; cx < NCX; cx++) {
        J *s = dt_find_json(p->src, cx);
        jset(d, CTXN[cx], s ? s : jnew(J_OBJ));
    }
    return d;
}

static int write_json_res(const char *kind, const RId *rid, const J *j, char *path, size_t pn) {
    res_path(path, pn, S.project, kind, rid, ".json");
    Str s = {0};
    json_write(&s, j, 0);
    sputn(&s, "\n", 1);
    int rc = write_file(path, s.buf, s.len);
    sfree(&s);
    S.dirty = 1;
    return rc;
}
static J *item_node_model(const char *mid) {
    J *m = jnew(J_OBJ);
    jset(m, "type", jnew_str("minecraft:model"));
    jset(m, "model", jnew_str(mid));
    return m;
}
/* the inventory/ground/frame sprite with an in-hand model, like vanilla's spyglass and trident */
static J *item_node_split(const char *flat, const char *hand) {
    J *sel = jnew(J_OBJ), *cases = jnew(J_ARR), *c = jnew(J_OBJ), *when = jnew(J_ARR);
    jset(sel, "type", jnew_str("minecraft:select"));
    jset(sel, "property", jnew_str("minecraft:display_context"));
    static const char *W[] = {"gui", "ground", "fixed", "on_shelf"};
    for (int i = 0; i < 4; i++) jpush(when, jnew_str(W[i]));
    jset(c, "when", when);
    jset(c, "model", item_node_model(flat));
    jpush(cases, c);
    jset(sel, "cases", cases);
    jset(sel, "fallback", item_node_model(hand));
    return sel;
}
static int write_item_def(const RId *rid, J *node, Str *log, char *err, size_t errn) {
    J *it = jnew(J_OBJ);
    jset(it, "model", node);
    char p[PATH_MAX];
    int rc = write_json_res("items", rid, it, p, sizeof p);
    json_free(it);
    if (rc) { snprintf(err, errn, "cannot write %s", p); return -1; }
    sappend(log, "%s\n", p);
    return 0;
}

/* a sprite for a flat item: must be 16x16 per frame and in an atlas; a missing one under
   item/ is created blank so it can be painted */
static int item_sprite(const char *id, char *key, size_t kn, Str *log, char *err, size_t errn) {
    RId r;
    if (rid_parse(id, &r, "item")) { snprintf(err, errn, "bad texture id %s", id); return -1; }
    rid_str(&r, key, kn);
    if (strncmp(r.path, "item/", 5) && strncmp(r.path, "block/", 6)) {
        snprintf(err, errn, "%s: item sprites must live under textures/item/ (or block/): only those atlases bake", key);
        return -1;
    }
    Tex *t = tex_get(key);
    if (!t->src) {
        uint32_t px[256] = {0};
        if (tex_save(t, px, 16, 16, err, errn)) return -1;
        sappend(log, "created %s: a blank 16x16 sprite to paint (texture set / pixel / texture import)\n", key);
        return 0;
    }
    if (t->fw != 16 || t->fh != 16) {
        snprintf(err, errn, "%s is %dx%d per frame: textured items are 16x16 (texture resize %s 16 16, then fix it by hand)", key, t->fw, t->fh, key);
        return -1;
    }
    return 0;
}
static int flat_model(const char *mid, char **texs, int ntex, const IPreset *p, Str *log, char *err, size_t errn) {
    J *m = jnew(J_OBJ), *tx = jnew(J_OBJ);
    jset(m, "parent", jnew_str(p->parent ? p->parent : "minecraft:item/generated"));
    for (int i = 0; i < ntex; i++) {
        char key[600], slot[16];
        if (item_sprite(texs[i], key, sizeof key, log, err, errn)) { json_free(m); json_free(tx); return -1; }
        snprintf(slot, sizeof slot, "layer%d", i);
        jset(tx, slot, jnew_str(key));
    }
    jset(m, "textures", tx);
    if (!p->parent) jset(m, "display", preset_display(p, 1));
    int rc = model_write(mid, m, err, errn);
    json_free(m);
    if (!rc) sappend(log, "model %s (%s, display %s)\n", mid, ntex > 1 ? "sprite layers" : "sprite", p->name);
    return rc;
}
/* the in-hand 3D model: MODEL itself when it is the target, else a child that adds the display */
static int hand_model(const char *target, const char *model, const IPreset *p, Str *log, char *err, size_t errn) {
    RId a, b;
    char ka[600], kb[600];
    rid_parse(target, &a, "item"); rid_parse(model, &b, "item");
    rid_str(&a, ka, sizeof ka); rid_str(&b, kb, sizeof kb);
    J *m;
    if (!strcmp(ka, kb)) {
        char path[PATH_MAX], e[200];
        if (!res_find("models", &b, ".json", path, sizeof path, NULL) || !(m = json_load(path, e, sizeof e))) { snprintf(err, errn, "cannot read %s", kb); return -1; }
    } else {
        m = jnew(J_OBJ);
        jset(m, "parent", jnew_str(kb));
    }
    jset(m, "display", preset_display(p, 0));
    int rc = model_write(ka, m, err, errn);
    json_free(m);
    if (!rc) sappend(log, "model %s (%s, display %s)\n", ka, strcmp(ka, kb) ? "child of the 3D model" : "the 3D model", p->name);
    return rc;
}

/* a block's item: its block model (or --model) or a flat sprite */
static int block_item(const RId *b, const char *mode, const char *arg, Str *log, char *err, size_t errn) {
    char name[600];
    rid_str(b, name, sizeof name);
    if (!strcmp(mode, "flat")) {
        char mid[700], tdef[700];
        snprintf(mid, sizeof mid, "%s:item/%s", b->ns, b->path);
        snprintf(tdef, sizeof tdef, "%s:item/%s", b->ns, b->path);
        char *tx = (char *)(arg ? arg : tdef);
        if (flat_model(mid, &tx, 1, ipreset("generated"), log, err, errn)) return -1;
        return write_item_def(b, item_node_model(mid), log, err, errn);
    }
    if (strcmp(mode, "block")) { snprintf(err, errn, "the item is \"block\" (its block model) or \"flat\" (a 16x16 sprite)"); return -1; }
    char mid[700] = "";
    if (arg) {
        RId mr;
        if (rid_parse(arg, &mr, "block")) { snprintf(err, errn, "bad model %s", arg); return -1; }
        rid_str(&mr, mid, sizeof mid);
    } else {
        char p[PATH_MAX], e[200];
        J *bs = res_find("blockstates", b, ".json", p, sizeof p, NULL) ? json_load(p, e, sizeof e) : NULL;
        J *v = jget(bs, "variants");
        if (v && v->t == J_OBJ && v->n) {
            J *x = v->items[0];
            if (x->t == J_ARR && x->n) x = x->items[0];
            if (jstr(jget(x, "model"))) snprintf(mid, sizeof mid, "%s", jstr(jget(x, "model")));
        }
        J *mp = jget(bs, "multipart");
        if (!mid[0] && mp && mp->t == J_ARR && mp->n) {
            J *x = jget(mp->items[0], "apply");
            if (x && x->t == J_ARR && x->n) x = x->items[0];
            if (jstr(jget(x, "model"))) snprintf(mid, sizeof mid, "%s", jstr(jget(x, "model")));
            sappend(log, "note: a multipart block; vanilla gives fences and walls their own inventory model (block/oak_fence_inventory): pass --model\n");
        }
        json_free(bs);
        if (!mid[0]) { snprintf(err, errn, "no blockstate model for %s: pass --model MODEL", name); return -1; }
    }
    if (!res_exists("models", mid, "block", ".json")) { snprintf(err, errn, "model %s not found", mid); return -1; }
    return write_item_def(b, item_node_model(mid), log, err, errn);
}

static int parse3(const char *s, float v[3]) {
    char *e;
    for (int k = 0; k < 3; k++) {
        v[k] = strtof(s, &e);
        if (e == s) return -1;
        if (k < 2) { if (*e != ',') { if (*e == 0 && k == 0) { v[1] = v[2] = v[0]; return 0; } return -1; } s = e + 1; }
    }
    return *e ? -1 : 0;
}
static J *num3j(const float v[3]) {
    J *a = jnew(J_ARR);
    for (int k = 0; k < 3; k++) jpush(a, jnew_num(roundf(v[k] * 1000) / 1000));
    return a;
}

/* --like: every "model" naming the vanilla block is renamed after ours; missing ones are
   created (parent = the vanilla model or its template, with our textures) */
static void like_rename(J *bs, const char *lid, const char *ns, const char *name, J *ourtex, Str *log) {
    char err[400];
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
                    snprintf(np, sizeof np, "%s:%.*s%s%s", ns, (int)(hit - mr.path), mr.path, name, hit + strlen(lid));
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
}

static void cmd_export(Reply *r, char **a, int n) {
    /* export MODEL_ID [DIR] --item block|flat[:TEX]|none [--item-model M] [--like VANILLA_BLOCK] [--name BLOCK] */
    char *like = take_opt(a, &n, "--like"), *bname = take_opt(a, &n, "--name"), *itm = take_opt(a, &n, "--item"), *imodel = take_opt(a, &n, "--item-model");
    if (n < 2 || n > 3) ERR("usage: export MODEL_ID [DIR] --item block|flat[:TEXTURE]|none [--like VANILLA_BLOCK] [--name BLOCK]");
    if (!itm || (strcmp(itm, "block") && strcmp(itm, "none") && strncmp(itm, "flat", 4)) || (!strncmp(itm, "flat", 4) && itm[4] && itm[4] != ':'))
        ERR("choose how the block's item looks: --item block (its block model, like stone or stairs; --item-model M for another"
            " model, like a fence's inventory model), --item flat[:TEXTURE] (a 16x16 sprite, like doors, kelp or lanterns;"
            " default texture NS:item/NAME), or --item none (no item)");
    if (imodel && strcmp(itm, "block")) ERR("--item-model goes with --item block");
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
        like_rename(bs, lid, rid.ns, name, ourtex, log);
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
    if (!strcmp(itm, "none")) sappend(log, "(no item)\n");
    else {
        J *node = NULL;
        char fmid[700] = "";
        if (!strncmp(itm, "flat", 4)) {
            char tdef[700], *tx = tdef;
            snprintf(tdef, sizeof tdef, "%s:item/%s", brid.ns, name);
            if (itm[4] == ':') tx = itm + 5;
            snprintf(fmid, sizeof fmid, "%s:item/%s", brid.ns, name);
            if (flat_model(fmid, &tx, 1, ipreset("generated"), log, err, sizeof err)) ERR("%s", err);
            node = item_node_model(fmid);
        } else if (like && !imodel) {
            /* vanilla's own item definition for that block (fences use an inventory model) */
            RId lr;
            char lp[PATH_MAX];
            J *vi = NULL;
            if (!rid_parse(like, &lr, NULL) && res_find("items", &lr, ".json", lp, sizeof lp, NULL)) vi = json_load(lp, NULL, 0);
            if (vi && jget(vi, "model")) {
                RModel ours;
                resolve_model(id, &ours, NULL);
                J *ourtex = jclone(ours.textures);
                rmodel_free(&ours);
                like_rename(vi, lr.path, rid.ns, name, ourtex, log);
                json_free(ourtex);
                node = jclone(jget(vi, "model"));
            }
            json_free(vi);
        }
        if (!node) node = item_node_model(imodel ? imodel : id);
        J *it = jnew(J_OBJ);
        jset(it, "model", node);
        json_write(&s, it, 0);
        sputn(&s, "\n", 1);
        if (write_file(itp, s.buf, s.len)) { json_free(it); sfree(&s); ERR("cannot write %s", itp); }
        sappend(log, "%s\n", itp);
        sfree(&s);
        /* models the item uses, for a DIR export */
        J *stack[256];
        int sp = 0;
        stack[sp++] = it;
        while (sp) {
            J *j = stack[--sp];
            for (int i = 0; i < j->n; i++) {
                J *x = j->items[i];
                if (j->t == J_OBJ && !strcmp(j->keys[i], "model") && x->t == J_STR) export_deps(x->str, dir, log, 0);
                else if ((x->t == J_OBJ || x->t == J_ARR) && sp < 256) stack[sp++] = x;
            }
        }
        json_free(it);
    }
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

static void cmd_item(Reply *r, char **a, int n) {
    char err[600];
    if (n < 2) ERR("usage: item presets | new | block | display | get (cube -h)");
    const char *sub = a[1];
    r->has_data = 1;
    Str *log = &r->data;
    if (!strcmp(sub, "presets")) {
        for (int i = 0; i < NIPRESET; i++)
            sappend(log, "%-10s %-5s %s\n", IPRESETS[i].name, !strcmp(IPRESETS[i].forms, "both") ? "both" : IPRESETS[i].forms, IPRESETS[i].desc);
        sappend(log, "(flat = a 16x16 sprite, model = a 3D model; both work for either)\n");
        sappend(&r->line, "ok %d presets", NIPRESET);
        return;
    }
    if (!strcmp(sub, "new")) {
        char *disp = take_opt(a, &n, "--display"), *flat = take_opt(a, &n, "--flat");
        if (n < 3) ERR("usage: item new ID flat [TEXTURE ...] [--display PRESET] | item new ID model MODEL [--flat TEXTURE] [--display PRESET]");
        RId rid;
        if (rid_parse(a[2], &rid, NULL) || strchr(rid.path, '/')) ERR("bad item id %s (ns:name)", a[2]);
        char mid[700];
        snprintf(mid, sizeof mid, "%s:item/%s", rid.ns, rid.path);
        if (n >= 4 && !strcmp(a[3], "flat")) {
            const IPreset *p = ipreset(disp ? disp : "generated");
            if (!p) ERR("no preset %s (item presets)", disp);
            if (!strcmp(p->forms, "model")) ERR("preset %s is for 3D models", p->name);
            if (flat) ERR("--flat is for model items");
            char tdef[700], *td = tdef;
            snprintf(tdef, sizeof tdef, "%s:item/%s", rid.ns, rid.path);
            if (flat_model(mid, n > 4 ? a + 4 : &td, n > 4 ? n - 4 : 1, p, log, err, sizeof err)) ERR("%s", err);
            if (write_item_def(&rid, item_node_model(mid), log, err, sizeof err)) ERR("%s", err);
            sappend(&r->line, "ok item %s:%s, flat (%s)", rid.ns, rid.path, p->name);
            return;
        }
        if (n != 5 || strcmp(a[3], "model")) ERR("usage: item new ID flat [TEXTURE ...] [--display PRESET] | item new ID model MODEL [--flat TEXTURE] [--display PRESET]");
        RId mr;
        char model[700];
        if (rid_parse(a[4], &mr, "item")) ERR("bad model %s", a[4]);
        rid_str(&mr, model, sizeof model);
        if (!res_exists("models", model, "item", ".json")) ERR("model %s not found (write it first: model set ID < model.json)", model);
        const IPreset *p = disp ? ipreset(disp) : !strncmp(mr.path, "block/", 6) ? ipreset("block") : NULL;
        if (!p && disp) ERR("no preset %s (item presets)", disp);
        if (!p) ERR("%s: choose how it is held: --display PRESET (item presets lists them)", model);
        if (!strcmp(p->forms, "flat")) ERR("preset %s is for flat sprites", p->name);
        if (flat) {
            char hand[720];
            snprintf(hand, sizeof hand, "%s_in_hand", mid);
            if (!strcmp(model, mid)) ERR("%s is the path the flat sprite's model needs: name the 3D model %s (or anything else)", model, hand);
            char *tx = flat;
            if (flat_model(mid, &tx, 1, ipreset("generated"), log, err, sizeof err)) ERR("%s", err);
            if (hand_model(hand, model, p, log, err, sizeof err)) ERR("%s", err);
            if (write_item_def(&rid, item_node_split(mid, hand), log, err, sizeof err)) ERR("%s", err);
            sappend(&r->line, "ok item %s:%s, 3D in hand (%s), flat sprite in the inventory, on the ground and in frames", rid.ns, rid.path, p->name);
            return;
        }
        if (hand_model(mid, model, p, log, err, sizeof err)) ERR("%s", err);
        if (write_item_def(&rid, item_node_model(mid), log, err, sizeof err)) ERR("%s", err);
        sappend(&r->line, "ok item %s:%s, 3D (%s)", rid.ns, rid.path, p->name);
        return;
    }
    if (!strcmp(sub, "block")) {
        char *model = take_opt(a, &n, "--model");
        if (n < 4 || n > 5 || (strcmp(a[3], "block") && strcmp(a[3], "flat")) || (n == 5 && !strcmp(a[3], "block")))
            ERR("usage: item block NAME block [--model MODEL] | item block NAME flat [TEXTURE]");
        RId b;
        if (rid_parse(a[2], &b, NULL)) ERR("bad block %s", a[2]);
        if (!res_exists("blockstates", a[2], NULL, ".json")) ERR("no blockstate for %s", a[2]);
        if (block_item(&b, a[3], !strcmp(a[3], "flat") ? (n == 5 ? a[4] : NULL) : model, log, err, sizeof err)) ERR("%s", err);
        sappend(&r->line, "ok block item %s:%s as %s", b.ns, b.path, !strcmp(a[3], "flat") ? "a flat sprite" : "its block model");
        return;
    }
    if (!strcmp(sub, "display") || !strcmp(sub, "get")) {
        if (n < 3) ERR("usage: item display ID PRESET | item display ID CONTEXT [rotation=X,Y,Z] [translation=X,Y,Z] [scale=S|X,Y,Z] | item get ID");
        RId rid;
        if (rid_parse(a[2], &rid, NULL)) ERR("bad item id %s", a[2]);
        char name[600];
        rid_str(&rid, name, sizeof name);
        if (!strcmp(sub, "get")) {
            static const int ORD[] = {CX_GUI, CX_FPR, CX_FPL, CX_TPR, CX_TPL, CX_GROUND, CX_FIXED, CX_HEAD, CX_SHELF};
            for (int i = 0; i < NCX; i++) {
                int cx = ORD[i];
                List ids = {0};
                Str save = scene_note;
                memset(&scene_note, 0, sizeof scene_note);
                item_models(name, cx, &ids);
                sfree(&scene_note);
                scene_note = save;
                sappend(log, "%-22s ", CTXN[cx]);
                for (int k = 0; k < ids.n; k++) sappend(log, "%s%s", k ? " + " : "", ids.v[k]);
                if (!ids.n) sappend(log, "nothing");
                DT d;
                if (niparts && dt_find(iparts[0].id, cx, &d))
                    sappend(log, "\n%22s rotation %g,%g,%g translation %g,%g,%g scale %g,%g,%g  (from %s%s)", "", d.r[0], d.r[1], d.r[2], d.t[0] * 16, d.t[1] * 16,
                            d.t[2] * 16, d.s[0], d.s[1], d.s[2], d.from, cx_left(cx) ? "; the game mirrors it: translation x, rotation y, z negated" : "");
                else sappend(log, "\n%22s no display transform (identity)", "");
                if (cx == CX_GUI && niparts) sappend(log, "; gui_light %s", gui_light_front(iparts[0].id) ? "front" : "side");
                sappend(log, "\n");
                list_free(&ids);
            }
            sappend(&r->line, "ok %s", name);
            return;
        }
        int cx = n >= 4 ? cx_parse(a[3]) : -1;
        const IPreset *p = n == 4 && cx < 0 ? ipreset(a[3]) : NULL;
        if (cx < 0 && !p) ERR("%s is neither a context nor a preset (item presets)", n >= 4 ? a[3] : "?");
        List ids = {0};
        Str save = scene_note;
        memset(&scene_note, 0, sizeof scene_note);
        item_models(name, cx >= 0 ? cx : CX_FPR, &ids);
        sfree(&scene_note);
        scene_note = save;
        if (!niparts) { list_free(&ids); ERR("%s draws no model there", name); }
        char target[600];
        snprintf(target, sizeof target, "%s", iparts[0].id);
        list_free(&ids);
        RId tr;
        char tp[PATH_MAX], e[200];
        if (rid_parse(target, &tr, "item") || !res_find("models", &tr, ".json", tp, sizeof tp, NULL)) ERR("model %s not found", target);
        if (strncmp(tp, S.project, strlen(S.project))) ERR("%s is a vanilla model: give the item its own model first (item new)", target);
        J *m = json_load(tp, e, sizeof e);
        if (!m) ERR("%s: %s", tp, e);
        RModel rm;
        resolve_model(target, &rm, NULL);
        int isflat = rm.generated;
        rmodel_free(&rm);
        if (p) {
            if (!strcmp(p->forms, isflat ? "model" : "flat")) { json_free(m); ERR("preset %s is for %s", p->name, isflat ? "3D models" : "flat sprites"); }
            if (isflat && p->parent) { jset(m, "parent", jnew_str(p->parent)); jdel(m, "display"); }
            else {
                if (isflat) jset(m, "parent", jnew_str("minecraft:item/generated"));
                jset(m, "display", preset_display(p, isflat));
            }
        } else {
            J *slot = dt_find_json(target, cx);
            if (!slot) slot = jnew(J_OBJ);
            for (int i = 4; i < n; i++) {
                char *eq = strchr(a[i], '=');
                float v[3];
                if (!eq || parse3(eq + 1, v)) { json_free(slot); json_free(m); ERR("bad %s (rotation=X,Y,Z translation=X,Y,Z scale=S or X,Y,Z)", a[i]); }
                *eq = 0;
                if (strcmp(a[i], "rotation") && strcmp(a[i], "translation") && strcmp(a[i], "scale")) { json_free(slot); json_free(m); ERR("unknown %s", a[i]); }
                jset(slot, a[i], num3j(v));
            }
            J *ds = jget(m, "display");
            if (!ds || ds->t != J_OBJ) { jset(m, "display", jnew(J_OBJ)); ds = jget(m, "display"); }
            jset(ds, CTXN[cx], slot);
        }
        int rc = model_write(target, m, err, sizeof err);
        Str s = {0};
        json_write(&s, jget(m, "display") ? jget(m, "display") : jget(m, "parent"), 0);
        json_free(m);
        if (rc) { sfree(&s); ERR("%s", err); }
        sappend(log, "%s\n", s.buf);
        sfree(&s);
        sappend(&r->line, "ok %s: %s %s", target, p ? "preset" : CTXN[cx], p ? p->name : "set");
        return;
    }
    ERR("usage: item presets | new | block | display | get (cube -h)");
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
    scene_entities_list(o);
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
        scene_entity_op(r, (char *[]){"entity", "clear"}, 2);
    } else if (n >= 1 && !strcmp(a[0], "entity")) {
        return scene_entity_op(r, a, n);
    } else {
        sappend(&r->line, "err usage: scene add|fill|remove|clear|list|load|save (cube -h)");
        return -1;
    }
    return 0;
}

static void scene_report(Reply *r) {
    sappend(&r->line, "ok %d placement%s, %d entit%s, %d quads", nplaces, nplaces == 1 ? "" : "s", scene_entities_count(), scene_entities_count() == 1 ? "y" : "ies", nquad);
    if (nplaces) sappend(&r->line, ", centre %.3g %.3g %.3g", S.target.x, S.target.y, S.target.z);
    int zf = zf_count();
    if (zf) sappend(&r->line, "; %d flickering face pair%s (cube zfight)", zf, zf == 1 ? "" : "s");
    if (scene_note.len) sappend(&r->line, "; note: %s", scene_note.buf);
}

static void cmd_scene(Reply *r, char **a, int n, const char *payload, size_t plen) {
    if (n == 1 || (n == 2 && !strcmp(a[1], "list"))) {
        r->has_data = 1;
        scene_list(&r->data);
        sappend(&r->line, "ok %d placement%s, %d entit%s", nplaces, nplaces == 1 ? "" : "s", scene_entities_count(), scene_entities_count() == 1 ? "y" : "ies");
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
    int nsaved = nplaces, nesaved = 0;
    void *esaved = scene_entities_save(&nesaved);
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
        scene_entity_op(r, (char *[]){"entity", "clear"}, 2);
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
        scene_entities_restore(esaved, nesaved);
        return;
    }
    free(saved);
    free(esaved);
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
    else if (n >= 2 && !strcmp(a[1], "fog")) {
        uint32_t col;
        float st, en;
        if (n == 3 && on_off(a[2]) >= 0) FOG.on = on_off(a[2]);
        else if (n == 5 && !parse_color(a[2], &col) && !parse_f(a[3], &st) && !parse_f(a[4], &en) && en > st) { FOG.col = col & 0xffffff; FOG.start = st; FOG.end = en; FOG.on = 1; }
        else ERR("usage: light fog on|off | light fog COLOR START END (blocks)");
    }
    else if (n != 1) ERR("usage: light [on|off | sky 0..15 | gamma 0..1 | ao on|off | fog on|off | fog COLOR START END]");
    if (n > 1) { relight(); S.dirty = 1; }
    sappend(&r->line, "ok light %s sky %d gamma %g ao %s", L.on ? "on" : "off", L.sky, L.gamma, L.ao ? "on" : "off");
    if (FOG.on) sappend(&r->line, " fog #%06x %g..%g", FOG.col, FOG.start, FOG.end);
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

static int item_style_line(Str *o, Tex *t, int verbose);
/* how project models use a texture: 1 = a layerN of a flat item (a sprite), 0 = on model
   elements, -1 = not named by any project model */
static int texture_use(const char *texid) {
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/assets", S.project);
    DIR *d = opendir(dir);
    if (!d) return -1;
    struct dirent *de;
    int use = -1;
    while ((de = readdir(d)) && use != 1) {
        if (de->d_name[0] == '.') continue;
        char md[PATH_MAX];
        snprintf(md, sizeof md, "%s/%s/models", dir, de->d_name);
        List l = {0};
        walk_sorted(md, ".json", &l);
        for (int i = 0; i < l.n && use != 1; i++) {
            char p[PATH_MAX];
            snprintf(p, sizeof p, "%s/%s.json", md, l.v[i]);
            J *j = json_load(p, NULL, 0), *tx = jget(j, "textures");
            for (int k = 0; tx && tx->t == J_OBJ && k < tx->n; k++) {
                const char *v = jstr(tx->items[k]) ? jstr(tx->items[k]) : jstr(jget(tx->items[k], "sprite"));
                RId r;
                char key[600];
                if (!v || v[0] == '#' || rid_parse(v, &r, "block")) continue;
                rid_str(&r, key, sizeof key);
                if (strcmp(key, texid)) continue;
                if (!strncmp(tx->keys[k], "layer", 5)) use = 1;
                else if (use < 0) use = 0;
            }
            json_free(j);
        }
        list_free(&l);
    }
    closedir(d);
    return use;
}
static int is_item_sprite(Tex *t) {
    if (!strstr(t->id, ":item/")) return 0;
    int u = t->src == 1 ? texture_use(t->id) : -1;
    if (u >= 0) return u;
    for (int i = 0; i < t->fw * t->fh; i++) if (!(t->px[(size_t)(i / t->fw) * t->w + i % t->fw] >> 24)) return 1; /* sprites have a transparent background */
    return 0;
}
static int entity_style_line(Str *o, Tex *t, int verbose);
static int style_line(Str *o, Tex *t, int verbose) {
    if (strstr(t->id, ":entity/")) return entity_style_line(o, t, verbose);
    if (is_item_sprite(t)) return item_style_line(o, t, verbose);
    vanilla_baseline();
    Style s = tex_style(t);
    if (!s.ok) { sappend(o, "%-36s  (mostly transparent, skipped)\n", t->id); return 0; }
    int hl[NMET];
    int f = style_flags(&s, hl);
    /* a 3D item model may pack its small faces into a larger sheet (texel size is checked
       per face by the density lint); blocks keep 16x16 */
    int sheet = strstr(t->id, ":item/") != NULL;
    int res_off = sheet ? (t->fw % 16 || t->fh % 16) : (t->fw != 16 || t->fh != 16);
    sappend(o, "%-36s %s  %dpx  colours %d  steps %.2f  same %.2f  speckle %.2f  contrast %.1f%s\n", t->id,
            f + res_off == 0 ? "ok       " : f + res_off == 1 ? "check    " : "off-style", t->fw, (int)s.m[M_COLOURS], s.m[M_STEPS],
            s.m[M_SAME], s.m[M_SPECKLE], s.m[M_CONTRAST], t->src == 2 ? "  (vanilla)" : "");
    if (res_off) sappend(o, sheet ? "    resolution %dx%d: item model sheets are multiples of 16\n" : "    resolution %dx%d: block textures are 16x16 (texture resize ID 16 16)\n", t->fw, t->fh);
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

/* item sprites (textures/item, drawn as extruded 16x16 sprites): vanilla's own numbers.
   outline   share of silhouette edge pixels darker than the pixels just inside them
   light     mean brightness of the top-left neighbour minus the bottom-right one (> 0 =
             lit from the top left, like every vanilla item)
   plus colours and contrast as for blocks, and partial alpha (vanilla: never) */
enum { IM_COLOURS, IM_CONTRAST, IM_OUTLINE, IM_LIGHT, NIM };
static const char *IM_NAME[NIM] = {"colours", "contrast", "outline", "light"};
typedef struct { int ok, partial, n; double m[NIM], luma; } IStyle;

static IStyle istyle_of(const uint32_t *px, int stride, int w, int h) {
    IStyle s = {0};
#define A(x, y) (px[(size_t)(y) * stride + (x)] >> 24)
#define OPQ(x, y) ((x) >= 0 && (y) >= 0 && (x) < w && (y) < h && A(x, y) >= 128)
#define LUM(x, y) luma_of(px[(size_t)(y) * stride + (x)] & 0xffffff)
    uint32_t *cols = malloc(sizeof(uint32_t) * (size_t)w * h);
    int n = 0, edges = 0, darker = 0, nl = 0;
    double sum = 0, sum2 = 0, lsum = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            unsigned a = A(x, y);
            if (a > 0 && a < 255) s.partial++;
            if (!OPQ(x, y)) continue;
            cols[n++] = px[(size_t)y * stride + x] & 0xffffff;
            double l = LUM(x, y);
            sum += l; sum2 += l * l;
            int edge = !OPQ(x + 1, y) || !OPQ(x - 1, y) || !OPQ(x, y + 1) || !OPQ(x, y - 1);
            if (edge) {
                static const int d[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
                double mn = 1e9;
                for (int k = 0; k < 4; k++) {
                    int X = x + d[k][0], Y = y + d[k][1];
                    if (!OPQ(X, Y) || !OPQ(X + 1, Y) || !OPQ(X - 1, Y) || !OPQ(X, Y + 1) || !OPQ(X, Y - 1)) continue;
                    if (LUM(X, Y) < mn) mn = LUM(X, Y);
                }
                if (mn < 1e8) { edges++; if (l < mn - 2) darker++; }
            }
            if (OPQ(x - 1, y - 1) && OPQ(x + 1, y + 1)) { lsum += LUM(x - 1, y - 1) - LUM(x + 1, y + 1); nl++; }
        }
#undef A
#undef OPQ
#undef LUM
    if (n >= 8) {
        qsort(cols, (size_t)n, sizeof *cols, u32cmp);
        int distinct = 0;
        for (int i = 0; i < n; i++) if (!i || cols[i] != cols[i - 1]) distinct++;
        s.ok = 1;
        s.n = n;
        s.m[IM_COLOURS] = distinct;
        double mean = sum / n;
        s.luma = mean;
        s.m[IM_CONTRAST] = sqrt(fmax(0, sum2 / n - mean * mean));
        s.m[IM_OUTLINE] = edges ? (double)darker / edges : 0;
        s.m[IM_LIGHT] = nl ? lsum / nl : 0;
    }
    free(cols);
    return s;
}

static struct { int n; char **name; IStyle *st; double p5[NIM], p50[NIM], p95[NIM]; int done; } IB;
static void item_baseline(void) {
    if (IB.done) return;
    IB.done = 1;
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/assets/minecraft/textures/item", S.vanilla);
    List l = {0};
    walk_sorted(dir, ".png", &l);
    IB.name = calloc((size_t)l.n + 1, sizeof(char *));
    IB.st = calloc((size_t)l.n + 1, sizeof(IStyle));
    for (int i = 0; i < l.n; i++) {
        char p[PATH_MAX], e[200];
        snprintf(p, sizeof p, "%s/%s.png", dir, l.v[i]);
        int w, h;
        uint32_t *px;
        if (png_read(p, &w, &h, &px, e, sizeof e)) continue;
        if (w == 16 && h >= 16) {
            IStyle s = istyle_of(px, w, 16, 16);
            if (s.ok) { IB.name[IB.n] = strdup(l.v[i]); IB.st[IB.n++] = s; }
        }
        free(px);
    }
    list_free(&l);
    if (!IB.n) return;
    double *v = malloc(sizeof(double) * IB.n);
    for (int m = 0; m < NIM; m++) {
        for (int i = 0; i < IB.n; i++) v[i] = IB.st[i].m[m];
        qsort(v, (size_t)IB.n, sizeof *v, dcmp);
        IB.p5[m] = v[(int)(0.05 * (IB.n - 1) + 0.5)];
        IB.p50[m] = v[(int)(0.50 * (IB.n - 1) + 0.5)];
        IB.p95[m] = v[(int)(0.95 * (IB.n - 1) + 0.5)];
    }
    free(v);
}
static const char *im_hint(int m, int high) {
    switch (m) {
    case IM_COLOURS: return high ? "too many colours: vanilla items use one short ramp per material (texture palette ITEM shows them; texture quantize ID N --palette-from ITEM)" : "";
    case IM_CONTRAST: return high ? "very high contrast" : "low contrast: reads as a flat blob in the hotbar";
    case IM_OUTLINE: return high ? "" : "no dark outline: vanilla items edge their silhouette with a darker shade of the same hue (about 0.6x the lightness inside; almost never black)";
    case IM_LIGHT: return high ? "" : "lit from the wrong side: vanilla items are lit from the top left (lighter top-left edges, darker bottom-right)";
    }
    return "";
}
static int item_style_line(Str *o, Tex *t, int verbose) {
    item_baseline();
    int ox, oy;
    frame_xy(t, 0, &ox, &oy);
    IStyle s = istyle_of(t->px + (size_t)oy * t->w + ox, t->w, t->fw, t->fh);
    int res_off = t->fw != 16 || t->fh != 16;
    if (!s.ok) { sappend(o, "%-36s  (item sprite, nearly empty: skipped)\n", t->id); return res_off ? 2 : 0; }
    int hl[NIM], f = 0;
    for (int m = 0; m < NIM; m++) {
        hl[m] = 0;
        if (!IB.n) continue;
        if (s.m[m] > IB.p95[m] + 1e-9 && (m == IM_COLOURS || m == IM_CONTRAST)) hl[m] = 1;
        else if (s.m[m] < IB.p5[m] - 1e-9 && m != IM_COLOURS) hl[m] = -1;
        if (hl[m]) f++;
    }
    int bad = f + (res_off ? 2 : 0) + (s.partial ? 1 : 0);
    sappend(o, "%-36s %s  %dx%d item  colours %d  contrast %.1f  outline %.2f  light %+.1f%s\n", t->id,
            bad == 0 ? "ok       " : bad == 1 ? "check    " : "off-style", t->fw, t->fh, (int)s.m[IM_COLOURS], s.m[IM_CONTRAST], s.m[IM_OUTLINE],
            s.m[IM_LIGHT], t->src == 2 ? "  (vanilla)" : "");
    if (res_off) sappend(o, "    item sprites are 16x16 (texture resize ID 16 16, then fix it by hand)\n");
    if (s.partial) sappend(o, "    %d half-transparent pixels: vanilla item sprites use only alpha 0 and 255\n", s.partial);
    for (int m = 0; m < NIM; m++)
        if (hl[m])
            sappend(o, "    %s %s (vanilla items p5..p95 %.3g..%.3g, median %.3g): %s\n", IM_NAME[m], hl[m] > 0 ? "high" : "low", IB.p5[m],
                    IB.p95[m], IB.p50[m], im_hint(m, hl[m] > 0));
    if (verbose || f) {
        int best[5];
        double bd[5];
        int nb = 0;
        for (int i = 0; i < IB.n; i++) {
            double d = pow(log2(1 + s.m[IM_COLOURS]) / 2 - log2(1 + IB.st[i].m[IM_COLOURS]) / 2, 2) + pow((s.m[IM_CONTRAST] - IB.st[i].m[IM_CONTRAST]) / 20, 2) +
                       pow((s.luma - IB.st[i].luma) / 60, 2) + pow((s.n - IB.st[i].n) / 80.0, 2);
            if (nb == 5 && d >= bd[4]) continue;
            int j = nb < 5 ? nb++ : 4;
            while (j > 0 && bd[j - 1] > d) { bd[j] = bd[j - 1]; best[j] = best[j - 1]; j--; }
            bd[j] = d; best[j] = i;
        }
        sappend(o, "    nearest vanilla items by these numbers: ");
        for (int i = 0; i < nb; i++) sappend(o, "%s%s", i ? ", " : "", IB.name[best[i]]);
        sappend(o, "\n");
    }
    return bad;
}

/* texture palette: the colours of a texture as ramps (hue families, dark to light), with
   the ones that mostly sit on the silhouette edge marked (o) */
static void palette_of(Str *o, Tex *t) {
    int ox, oy;
    frame_xy(t, 0, &ox, &oy);
    int w = t->fw, h = t->fh, stride = t->w;
    const uint32_t *px = t->px + (size_t)oy * t->w + ox;
    enum { MAXC = 512 };
    uint32_t col[MAXC];
    int cnt[MAXC], edge[MAXC], nc = 0, opaque = 0;
#define OPQ(x, y) ((x) >= 0 && (y) >= 0 && (x) < w && (y) < h && (px[(size_t)(y) * stride + (x)] >> 24) >= 128)
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            if (!OPQ(x, y)) continue;
            opaque++;
            uint32_t c = px[(size_t)y * stride + x] & 0xffffff;
            int k = 0;
            while (k < nc && col[k] != c) k++;
            if (k == nc) { if (nc == MAXC) continue; col[nc] = c; cnt[nc] = 0; edge[nc] = 0; nc++; }
            cnt[k]++;
            if (!OPQ(x + 1, y) || !OPQ(x - 1, y) || !OPQ(x, y + 1) || !OPQ(x, y - 1)) edge[k]++;
        }
#undef OPQ
    int transparent = opaque < w * h;
    sappend(o, "%s  %dx%d, %d colours\n", t->id, w, h, nc);
    /* hue families: greys (low saturation) and 12 hue buckets */
    double hue[MAXC], sat[MAXC], lum[MAXC];
    for (int i = 0; i < nc; i++) {
        double r = (col[i] >> 16 & 255) / 255.0, g = (col[i] >> 8 & 255) / 255.0, b = (col[i] & 255) / 255.0;
        double mx = fmax(r, fmax(g, b)), mn = fmin(r, fmin(g, b)), d = mx - mn, hh = 0;
        if (d > 1e-9) hh = mx == r ? fmod((g - b) / d + 6, 6) : mx == g ? (b - r) / d + 2 : (r - g) / d + 4;
        hue[i] = hh * 60;
        sat[i] = mx > 1e-9 ? d / mx : 0;
        lum[i] = luma_of(col[i]);
    }
    static const char *HN[13] = {"red", "orange", "yellow", "lime", "green", "teal", "cyan", "azure", "blue", "violet", "magenta", "pink", "grey"};
    for (int fam = 0; fam < 13; fam++) {
        int idx[MAXC], m = 0;
        for (int i = 0; i < nc; i++) {
            int f = sat[i] < 0.15 || lum[i] < 18 ? 12 : (int)fmod(hue[i] + 15, 360) / 30;
            if (f == fam) idx[m++] = i;
        }
        if (!m) continue;
        for (int i = 1; i < m; i++) for (int j = i; j > 0 && lum[idx[j]] < lum[idx[j - 1]]; j--) { int x = idx[j]; idx[j] = idx[j - 1]; idx[j - 1] = x; }
        sappend(o, "  %-8s", HN[fam]);
        for (int i = 0; i < m; i++) {
            int k = idx[i];
            sappend(o, " #%06x x%d%s", col[k], cnt[k], transparent && edge[k] * 2 > cnt[k] ? "(o)" : "");
        }
        sappend(o, "\n");
    }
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
                if (strncmp(l.v[i], "block/", 6) && strncmp(l.v[i], "item/", 5) && strncmp(l.v[i], "entity/", 7)) continue;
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
    vanilla_baseline();
    item_baseline();
    if (textures.n) {
        sappend(&r->data, "texture style vs %d vanilla 16px block textures; item/ sprites vs %d vanilla item sprites; entity/ sheets vs vanilla mob sheets\n  (flag = outside vanilla p5..p95)\n", VB.n, IB.n);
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
    if (!strcmp(sub, "palette")) {
        if (n < 3) ERR("usage: texture palette ID ...");
        r->has_data = 1;
        for (int i = 2; i < n; i++) {
            Tex *t = tex_arg(r, a[i]);
            if (!t) return;
            if (!t->src) ERR("texture %s not found", a[i]);
            palette_of(&r->data, t);
        }
        sappend(&r->line, "ok %d texture%s", n - 2, n == 3 ? "" : "s");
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

/* does a multipart condition name property k anywhere (OR/AND included)? */
static int when_names(const J *w, const char *k) {
    if (!w || w->t != J_OBJ) return 0;
    J *l = jget(w, "OR") ? jget(w, "OR") : jget(w, "AND");
    if (l) {
        for (int i = 0; l->t == J_ARR && i < l->n; i++) if (when_names(l->items[i], k)) return 1;
        return 0;
    }
    return jget(w, k) != NULL;
}

/* an integer property's values beyond those its conditions name: the gaps between them, and one
   below the lowest when a part draws without naming it (the state where only those parts show:
   notices=0 under a board drawn for any count, composter level=0, pink_petals flower_amount=1).
   Leaf litter names every count in every part, so no segment_amount=0 is made up. */
static void pdom_int_fill(PDom *d, const J *mp) {
    if (!d->nv) return;
    int lo = 1 << 30, hi = -1;
    for (int j = 0; j < d->nv; j++) {
        const char *s = d->v[j];
        if (!*s || strspn(s, "0123456789") != strlen(s) || strlen(s) > 4) return;
        int v = atoi(s);
        lo = v < lo ? v : lo;
        hi = v > hi ? v : hi;
    }
    int unnamed = 0;
    for (int i = 0; i < mp->n && !unnamed; i++) unnamed = !when_names(jget(mp->items[i], "when"), d->k);
    if (unnamed && lo > 0) lo--;
    if (hi - lo >= 32) return;
    PDom t = *d;
    t.nv = 0;
    for (int v = lo; v <= hi; v++) snprintf(t.v[t.nv++], 64, "%d", v);
    *d = t;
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
            pdom_int_fill(&dom[i], mp);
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
            if (num3(jget(d, "translation"), -1e9, 1e9) && !num3(jget(d, "translation"), -80, 80)) ck(c, 1, file, "display %s: translation beyond +-80 is clamped to 80 (5 blocks)", ds->keys[i]);
            if (num3(jget(d, "scale"), -1e9, 1e9) && !num3(jget(d, "scale"), -4, 4)) ck(c, 1, file, "display %s: scale beyond +-4 is clamped to 4", ds->keys[i]);
        }
}

/* a model the game bakes (used by a blockstate or item): every face texture must resolve */
static int chk_vanilla;
static void check_baked_model(Chk *c, const char *from, const char *mid, int code_drawn) {
    RModel m;
    if (resolve_model(mid, &m, NULL)) { ck(c, 2, from, "model %s: %s", mid, m.err); rmodel_free(&m); return; }
    if (m.generated) {
        if (!jget(m.textures, "layer0")) ck(c, 2, from, "model %s: item/generated without layer0", mid);
        /* textured items are 16x16 sprites (vanilla's only exceptions: the 32x32 spear in-hand sprites) */
        for (int k = 0; k < m.textures->n && !chk_vanilla; k++) {
            if (strncmp(m.textures->keys[k], "layer", 5) || m.textures->items[k]->t != J_STR) continue;
            const char *tid = m.textures->items[k]->str;
            RId tr;
            char key[600];
            if (tid[0] == '#' || rid_parse(tid, &tr, "block")) continue;
            rid_str(&tr, key, sizeof key);
            Tex *t = tex_get(key);
            if (!t->src) continue;
            if (t->fw != 16 || t->fh != 16) ck(c, 2, from, "model %s: %s = %s is %dx%d per frame; textured items are 16x16", mid, m.textures->keys[k], key, t->fw, t->fh);
            int partial = 0;
            for (int q = 0; q < t->w * t->h; q++) { unsigned al = t->px[q] >> 24; if (al && al < 255) partial++; }
            if (partial) ck(c, 1, from, "model %s: %s has %d half-transparent pixels; vanilla item sprites use only alpha 0 and 255 (half alpha draws the whole item translucent)", mid, key, partial);
        }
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
            ck(c, 1, file, "no items/%s.json: choose how its item looks (cube item block %s:%s block|flat), or say it has no item", name, ns, name);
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

#include "entity.c"

/* ------------------------------------------------- z-fighting (block models) */

/* Faces that lie in one plane, face the same way and overlap flicker in game: the depth
   buffer cannot order them, so pixels swap between the two as the camera moves. A spot
   only fights where both faces paint an opaque texel and the two texels differ, and where
   no solid element hides it (fence arms inside the post, wall sides under the post's top
   paint the same world-locked texels, redstone overlays agree pixel for pixel). The same
   rectangle twice draws in order (grass's tinted side overlay) and never fights. */
#define ZF_PLANE (0.02f / 16) /* closer than this is one plane to the depth buffer */
#define ZF_SLIVER (0.05f / 16)

typedef struct { int a, b, n; float lo[3], hi[3]; } ZPair;
typedef struct { int i, dir; float d; V3 n; } ZKey;
typedef struct { V3 lo, hi; } ZBox;

static int zkey_cmp(const void *x, const void *y) {
    const ZKey *a = x, *b = y;
    if (a->dir != b->dir) return a->dir - b->dir;
    return a->d < b->d ? -1 : a->d > b->d;
}

/* a quad corner in pixels of its own block (scene placements subtract their position) */
static V3 zf_local(const Quad *q, V3 p) {
    V3 o = v3(0, 0, 0);
    if (show.kind == SHOW_SCENE && q->place >= 0 && q->place < nplaces) o = v3((float)places[q->place].x, (float)places[q->place].y, (float)places[q->place].z);
    return vscale(vadd(vsub(p, o), v3(0.5f, 0.5f, 0.5f)), 16);
}

/* the texel colour a quad paints at a point of its plane (0 alpha: none); s,t: its own params */
static uint32_t zf_texel(const Quad *q, V3 p, int wd) {
    float uv[2];
    if (q->uvlock && wd >= 0) { /* world-aligned like the game's uvlock (the default uv of the face where it now is) */
        V3 l = zf_local(q, p);
        switch (wd) {
        case D_DOWN:  uv[0] = l.x; uv[1] = 16 - l.z; break;
        case D_UP:    uv[0] = l.x; uv[1] = l.z; break;
        case D_NORTH: uv[0] = 16 - l.x; uv[1] = 16 - l.y; break;
        case D_SOUTH: uv[0] = l.x; uv[1] = 16 - l.y; break;
        case D_WEST:  uv[0] = l.z; uv[1] = 16 - l.y; break;
        default:      uv[0] = 16 - l.z; uv[1] = 16 - l.y; break;
        }
        uv[0] = fmodf(fmodf(uv[0], 16) + 16, 16); uv[1] = fmodf(fmodf(uv[1], 16) + 16, 16);
    } else {
        V3 e1 = vsub(q->p[1], q->p[0]), e3 = vsub(q->p[3], q->p[0]);
        float l1 = dot(e1, e1), l3 = dot(e3, e3);
        float s = l1 > 1e-12f ? dot(vsub(p, q->p[0]), e1) / l1 : 0, t = l3 > 1e-12f ? dot(vsub(p, q->p[0]), e3) / l3 : 0;
        for (int k = 0; k < 2; k++) uv[k] = 16 * (q->uv[0][k] + s * (q->uv[1][k] - q->uv[0][k]) + t * (q->uv[3][k] - q->uv[0][k]));
    }
    return tex_at_uv(q->tex, uv[0], uv[1]);
}

static int zf_inside(const Quad *q, V3 p) {
    V3 e1 = vsub(q->p[1], q->p[0]), e3 = vsub(q->p[3], q->p[0]);
    float l1 = dot(e1, e1), l3 = dot(e3, e3);
    if (l1 < 1e-12f || l3 < 1e-12f) return 0;
    float s = dot(vsub(p, q->p[0]), e1) / l1, t = dot(vsub(p, q->p[0]), e3) / l3;
    return s > -1e-4f && s < 1 + 1e-4f && t > -1e-4f && t < 1 + 1e-4f;
}

static int zf_same_rect(const Quad *a, const Quad *b) {
    for (int i = 0; i < 4; i++) {
        int f = 0;
        for (int k = 0; k < 4 && !f; k++) f = vlen(vsub(a->p[i], b->p[k])) < 1e-5f;
        if (!f) return 0;
    }
    return 1;
}

static int zf_owner_cmp(const void *x, const void *y) {
    const Quad *a = &quads[*(const int *)x], *b = &quads[*(const int *)y];
    if (a->place != b->place) return a->place - b->place;
    if (a->part != b->part) return a->part - b->part;
    if (a->model != b->model) return a->model - b->model;
    return a->elem - b->elem;
}

/* every texel the face shows is opaque (sheets like bamboo_fence have empty corners) */
static int zf_face_opaque(const Quad *q) {
    Tex *t = q->tex;
    if (!t || !t->src || !t->px) return 0;
    if (tex_opaque(t)) return 1;
    float u0 = 1e9f, u1 = -1e9f, v0 = 1e9f, v1 = -1e9f;
    for (int c = 0; c < 4; c++) { u0 = fminf(u0, q->uv[c][0]); u1 = fmaxf(u1, q->uv[c][0]); v0 = fminf(v0, q->uv[c][1]); v1 = fmaxf(v1, q->uv[c][1]); }
    int x0 = (int)floorf(u0 * t->fw + 1e-3f), x1 = (int)ceilf(u1 * t->fw - 1e-3f), y0 = (int)floorf(v0 * t->fh + 1e-3f), y1 = (int)ceilf(v1 * t->fh - 1e-3f);
    if (x1 <= x0) x1 = x0 + 1;
    if (y1 <= y0) y1 = y0 + 1;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            if ((tex_at_uv(t, (x + 0.5f) * 16.0f / t->fw, (y + 0.5f) * 16.0f / t->fh) >> 24) < 255) return 0;
    return 1;
}

/* elements that are closed opaque boxes: what lies strictly inside one is never seen */
static int zf_solids(int q0, int q1, ZBox **out) {
    int n = q1 - q0, ns = 0;
    int *ix = malloc(sizeof(int) * (size_t)(n ? n : 1));
    ZBox *bx = malloc(sizeof(ZBox) * (size_t)(n ? n : 1));
    for (int i = 0; i < n; i++) ix[i] = q0 + i;
    qsort(ix, (size_t)n, sizeof *ix, zf_owner_cmp);
    for (int i = 0; i < n;) {
        int j = i;
        while (j < n && !zf_owner_cmp(&ix[i], &ix[j])) j++;
        int dirs = 0, ok = 1;
        V3 lo = v3(1e9f, 1e9f, 1e9f), hi = v3(-1e9f, -1e9f, -1e9f);
        for (int k = i; k < j && ok; k++) {
            const Quad *q = &quads[ix[k]];
            if (q->ent || !zf_face_opaque(q)) { ok = 0; break; }
            V3 nm = vnorm(vcross(vsub(q->p[3], q->p[0]), vsub(q->p[1], q->p[0])));
            int d = -1;
            for (int e = 0; e < 6; e++) if (dot(nm, DIRV[e]) > 0.9995f) d = e;
            if (d < 0) { ok = 0; break; }
            dirs |= 1 << d;
            for (int c = 0; c < 4; c++) {
                V3 p = q->p[c];
                lo = v3(fminf(lo.x, p.x), fminf(lo.y, p.y), fminf(lo.z, p.z));
                hi = v3(fmaxf(hi.x, p.x), fmaxf(hi.y, p.y), fmaxf(hi.z, p.z));
            }
        }
        if (ok && dirs == 63 && hi.x - lo.x > 2 * ZF_PLANE && hi.y - lo.y > 2 * ZF_PLANE && hi.z - lo.z > 2 * ZF_PLANE) {
            bx[ns].lo = vadd(lo, v3(ZF_PLANE, ZF_PLANE, ZF_PLANE));
            bx[ns].hi = vsub(hi, v3(ZF_PLANE, ZF_PLANE, ZF_PLANE));
            ns++;
        }
        i = j;
    }
    free(ix);
    *out = bx;
    return ns;
}

/* sample the overlap: count spots where both paint different opaque texels and nothing hides them */
static int zf_fight(const Quad *a, const Quad *b, int wd, const ZBox *sol, int nsol, ZPair *pr) {
    V3 e1 = vsub(a->p[1], a->p[0]), e3 = vsub(a->p[3], a->p[0]), nrm = vnorm(vcross(e3, e1));
    int nu = (int)ceilf(vlen(e1) * 16 / 0.25f), nv = (int)ceilf(vlen(e3) * 16 / 0.25f);
    nu = nu < 1 ? 1 : nu > 128 ? 128 : nu;
    nv = nv < 1 ? 1 : nv > 128 ? 128 : nv;
    /* only the solids near the overlap */
    V3 lo = v3(1e9f, 1e9f, 1e9f), hi = v3(-1e9f, -1e9f, -1e9f);
    for (int c = 0; c < 4; c++) {
        lo = v3(fminf(lo.x, a->p[c].x), fminf(lo.y, a->p[c].y), fminf(lo.z, a->p[c].z));
        hi = v3(fmaxf(hi.x, a->p[c].x), fmaxf(hi.y, a->p[c].y), fmaxf(hi.z, a->p[c].z));
    }
    int *near = malloc(sizeof(int) * (size_t)(nsol ? nsol : 1)), nn = 0;
    lo = vsub(lo, v3(0.1f / 16, 0.1f / 16, 0.1f / 16));
    hi = vadd(hi, v3(0.1f / 16, 0.1f / 16, 0.1f / 16));
    for (int k = 0; k < nsol; k++)
        if (sol[k].lo.x < hi.x && sol[k].hi.x > lo.x && sol[k].lo.y < hi.y && sol[k].hi.y > lo.y && sol[k].lo.z < hi.z && sol[k].hi.z > lo.z) near[nn++] = k;
    int cnt = 0;
    for (int c = 0; c < 3; c++) { pr->lo[c] = 1e9f; pr->hi[c] = -1e9f; }
    for (int iu = 0; iu < nu; iu++)
        for (int iv = 0; iv < nv; iv++) {
            V3 p = vadd(a->p[0], vadd(vscale(e1, (iu + 0.5f) / nu), vscale(e3, (iv + 0.5f) / nv)));
            if (!zf_inside(b, p)) continue;
            /* hidden when just in front of the spot is inside a solid element (it is buried, or faces into one) */
            V3 f = vadd(p, vscale(nrm, 0.05f / 16));
            int hid = 0;
            for (int k = 0; k < nn && !hid; k++) {
                const ZBox *s = &sol[near[k]];
                hid = f.x > s->lo.x && f.x < s->hi.x && f.y > s->lo.y && f.y < s->hi.y && f.z > s->lo.z && f.z < s->hi.z;
            }
            if (hid) continue;
            uint32_t ca = zf_texel(a, p, wd), cb = zf_texel(b, p, wd);
            if ((ca >> 24) < 26 || (cb >> 24) < 26) continue; /* cutout: only one draws here */
            int same = a->tint == b->tint && a->tcol == b->tcol;
            for (int sh = 0; sh < 24 && same; sh += 8) same = abs((int)((ca >> sh) & 255) - (int)((cb >> sh) & 255)) <= 2;
            if (same) continue;
            cnt++;
            V3 l = zf_local(a, p);
            float v[3] = {l.x, l.y, l.z};
            for (int c = 0; c < 3; c++) { pr->lo[c] = fminf(pr->lo[c], v[c]); pr->hi[c] = fmaxf(pr->hi[c], v[c]); }
        }
    free(near);
    /* widen the sample centres back to the sampled cells */
    float hu = vlen(e1) * 16 / nu / 2, hv = vlen(e3) * 16 / nv / 2, hw = fmaxf(hu, hv);
    int pax = fabsf(nrm.x) > 0.9995f ? 0 : fabsf(nrm.y) > 0.9995f ? 1 : fabsf(nrm.z) > 0.9995f ? 2 : -1;
    for (int c = 0; c < 3; c++) if (cnt && c != pax) { pr->lo[c] -= hw; pr->hi[c] += hw; }
    pr->n = cnt;
    return cnt >= 4; /* a quarter of a pixel or more (rounding at rotated edges makes stray single spots) */
}

/* flickering pairs among quads[q0, q1); cross_only: only pairs from different placements */
static int zf_scan(int q0, int q1, int cross_only, ZPair **out) {
    int n = q1 - q0, nk = 0, np = 0, cap = 0;
    ZKey *k = malloc(sizeof(ZKey) * (size_t)(n ? n : 1));
    ZPair *ps = NULL;
    ZBox *sol = NULL;
    int nsol = -1;
    for (int i = 0; i < n; i++) {
        const Quad *q = &quads[q0 + i];
        if (q->ent) continue;
        V3 nm = vcross(vsub(q->p[3], q->p[0]), vsub(q->p[1], q->p[0])); /* outward, as the renderer culls */
        float l = vlen(nm);
        if (l < 1e-9f) continue;
        nm = vscale(nm, 1 / l);
        int dir = 6;
        for (int d = 0; d < 6; d++) if (dot(nm, DIRV[d]) > 0.9995f) dir = d;
        k[nk].i = q0 + i; k[nk].dir = dir; k[nk].d = dot(nm, q->p[0]); k[nk].n = nm;
        nk++;
    }
    qsort(k, (size_t)nk, sizeof *k, zkey_cmp);
    for (int i = 0; i < nk; i++)
        for (int j = i + 1; j < nk && k[j].dir == k[i].dir; j++) {
            if (k[i].dir < 6 && k[j].d - k[i].d > ZF_PLANE) break;
            int ia = k[i].i < k[j].i ? k[i].i : k[j].i, ib = k[i].i < k[j].i ? k[j].i : k[i].i;
            const Quad *a = &quads[ia], *b = &quads[ib];
            if (k[i].dir == 6 && (dot(k[i].n, k[j].n) < 0.9995f || fabsf(dot(k[i].n, vsub(b->p[0], a->p[0]))) > ZF_PLANE)) continue;
            if (a->place == b->place && a->part == b->part && a->model == b->model && a->elem == b->elem) continue;
            if (cross_only && a->place == b->place) continue;
            if (zf_same_rect(a, b) || !quads_overlap(a->p, b->p, k[i].n, ZF_SLIVER)) continue;
            if (nsol < 0) nsol = zf_solids(q0, q1, &sol);
            ZPair pr = {ia, ib, 0, {0}, {0}};
            if (!zf_fight(a, b, k[i].dir < 6 ? k[i].dir : -1, sol, nsol, &pr)) continue;
            if (np == cap) { cap = cap ? cap * 2 : 16; ps = realloc(ps, sizeof(ZPair) * (size_t)cap); }
            ps[np++] = pr;
        }
    free(k);
    free(sol);
    if (out) *out = ps; else free(ps);
    return np;
}

static void zf_describe(Str *o, const ZPair *pr, int with_place) {
    List *bm = built_models_p();
    const Quad *a = &quads[pr->a], *b = &quads[pr->b];
    const Quad *qs[2] = {a, b};
    for (int s = 0; s < 2; s++) {
        const Quad *q = qs[s];
        if (s) sappend(o, " and ");
        if (with_place && q->place >= 0 && q->place < nplaces)
            sappend(o, "%s at %d %d %d: ", places[q->place].id, places[q->place].x, places[q->place].y, places[q->place].z);
        sappend(o, "%s element %d %s face", q->model >= 0 && q->model < bm->n ? bm->v[q->model] : "?", q->elem, DIRN[q->dir]);
    }
    V3 n = vnorm(vcross(vsub(a->p[3], a->p[0]), vsub(a->p[1], a->p[0])));
    int ax = fabsf(n.x) > 0.9995f ? 0 : fabsf(n.y) > 0.9995f ? 1 : fabsf(n.z) > 0.9995f ? 2 : -1;
    float gap = fabsf(dot(n, vsub(b->p[0], a->p[0]))) * 16;
    int wd = -1;
    for (int d = 0; d < 6; d++) if (dot(n, DIRV[d]) > 0.9995f) wd = d;
    if (ax < 0) sappend(o, ": both lie in one slanted plane and fight around x %g..%g, y %g..%g, z %g..%g",
                        roundf(pr->lo[0] * 10) / 10, roundf(pr->hi[0] * 10) / 10, roundf(pr->lo[1] * 10) / 10, roundf(pr->hi[1] * 10) / 10, roundf(pr->lo[2] * 10) / 10, roundf(pr->hi[2] * 10) / 10);
    else {
        static const char AX[3] = {'x', 'y', 'z'};
        V3 pl = zf_local(a, a->p[0]);
        float pv[3] = {pl.x, pl.y, pl.z};
        sappend(o, ": both face %s in the plane %c=%g and fight over", DIRN[wd], AX[ax], roundf(pv[ax] * 100) / 100);
        int first = 1;
        for (int c = 0; c < 3; c++) {
            if (c == ax) continue;
            sappend(o, "%s %c %g..%g", first ? "" : ",", AX[c], roundf(pr->lo[c] * 100) / 100, roundf(pr->hi[c] * 100) / 100);
            first = 0;
        }
    }
    /* a 24-bit depth buffer with the game's 0.05 near plane separates planes g blocks apart out to about sqrt(g * 0.05 * 2^24) */
    if (gap > 1e-3f) sappend(o, " (%.3g px apart: the depth buffer loses them past about %.0f blocks)", gap, sqrtf(gap / 16 * 0.05f * 16777216.0f));
}

static const char *ZF_FIX = "trim one so they only meet at an edge, drop a face the other hides, or set one back at least 0.1 px";

/* a pair's identity, independent of the state it was found in */
static void zf_key(Str *o, const Quad *a, const Quad *b) {
    List *bm = built_models_p();
    char x[700], y[700];
    snprintf(x, sizeof x, "%s#%d%s", a->model >= 0 && a->model < bm->n ? bm->v[a->model] : "?", a->elem, DIRN[a->dir]);
    snprintf(y, sizeof y, "%s#%d%s", b->model >= 0 && b->model < bm->n ? bm->v[b->model] : "?", b->elem, DIRN[b->dir]);
    sappend(o, "%s|%s", strcmp(x, y) < 0 ? x : y, strcmp(x, y) < 0 ? y : x);
}

static int zf_shown_in_file; /* pairs listed for the current blockstate; past ZF_PER_FILE they are only counted */
#define ZF_PER_FILE 8
/* stretched texels: a face whose uv span doesn't keep the texture's pixels square (the game
   draws them as long bars). Uniform off-scale faces (miniatures) are left to `lint`. */
static int zf_stretch_shown;
static void stretch_report(Chk *c, const char *file, const char *state, int q0, List *seen) {
    List *bm = built_models_p();
    for (int i = q0; i < nquad; i++) {
        const Quad *q = &quads[i];
        if (!q->lint || q->uvlock || !q->tex || !q->tex->src || q->model < 0 || q->model >= bm->n) continue;
        /* the face as drawn (rotation "rescale" widens it), in pixels */
        float ew = vlen(vsub(q->p[1], q->p[0])) * 16, eh = vlen(vsub(q->p[3], q->p[0])) * 16;
        if (ew < 3 || eh < 3) continue; /* thin bars and tiny bits: vanilla squeezes these (bell, sea pickle, tripwire hook) */
        float du = q->span[0] * q->tex->fw / ew, dv = q->span[1] * q->tex->fh / eh;
        if (du <= 0 || dv <= 0) continue;
        if (q->span[0] * q->tex->fw / 16 <= 1.01f || q->span[1] * q->tex->fh / 16 <= 1.01f) continue; /* one texel row/column painted across: a flat colour on purpose */
        float r = fmaxf(du, dv) / fminf(du, dv);
        if (r < 1.55f) continue; /* vanilla's own stretches stay under this (fire's flames 1.5, dripleaf stems 1.3) */
        char key[800];
        snprintf(key, sizeof key, "stretch|%s#%d%s", bm->v[q->model], q->elem, DIRN[q->dir]);
        int dup = 0;
        for (int k = 0; k < seen->n && !dup; k++) dup = !strcmp(seen->v[k], key);
        if (dup) continue;
        list_add(seen, key);
        if (zf_stretch_shown++ < ZF_PER_FILE)
            ck(c, 1, file, "stretched texels%s%s: %s element %d %s face (%s, %gx%g px): %.1f x %.1f px/block, each texel drawn %.2gx %s than wide; give the uv the face's own proportions (16 texture px per block both ways)",
               state && *state ? " in " : "", state && *state ? state : "", bm->v[q->model], q->elem, DIRN[q->dir], q->tex->id, roundf(ew * 10) / 10, roundf(eh * 10) / 10, du, dv, r,
               du > dv ? "taller" : "shorter");
    }
}

static int zf_report(Chk *c, const char *file, const char *state, int q0, List *seen) {
    stretch_report(c, file, state, q0, seen);
    ZPair *ps;
    int np = zf_scan(q0, nquad, 0, &ps), shown = 0;
    for (int i = 0; i < np; i++) {
        Str key = {0}, msg = {0};
        sputn(&key, "", 0);
        sputn(&msg, "", 0);
        zf_key(&key, &quads[ps[i].a], &quads[ps[i].b]);
        int dup = 0;
        for (int k = 0; k < seen->n && !dup; k++) dup = !strcmp(seen->v[k], key.buf);
        if (!dup) {
            list_add(seen, key.buf);
            zf_describe(&msg, &ps[i], 0);
            if (zf_shown_in_file++ < ZF_PER_FILE) ck(c, 1, file, "z-fighting%s%s: %s: they flicker in game", state && *state ? " in " : "", state && *state ? state : "", msg.buf);
            shown++;
        }
        sfree(&key);
        sfree(&msg);
    }
    free(ps);
    return shown;
}

/* every model a blockstate can show, and every multipart combination of parts */
static int zf_blockstate(Chk *c, const char *file, J *bs, List *seen);
static int check_zfight_blockstate(Chk *c, const char *file, J *bs, List *seen) {
    zf_shown_in_file = 0;
    zf_stretch_shown = 0;
    int found = zf_blockstate(c, file, bs, seen);
    if (zf_stretch_shown > ZF_PER_FILE) ck(c, 1, file, "stretched texels: ... %d more faces (cube lint block ... lists them)", zf_stretch_shown - ZF_PER_FILE);
    if (found > ZF_PER_FILE) ck(c, 1, file, "z-fighting: ... %d more flickering face pairs (cube show block ... then cube zfight lists a state's pairs)", found - ZF_PER_FILE);
    return found;
}
static int zf_blockstate(Chk *c, const char *file, J *bs, List *seen) {
    int found = 0;
    memset(&B, 0, sizeof B);
    B.cull = -1;
    vpick_seed = -1;
    J *vars = jget(bs, "variants"), *mp = jget(bs, "multipart");
    if (vars && vars->t == J_OBJ) {
        for (int i = 0; i < vars->n; i++) {
            J *v = vars->items[i];
            int na = v->t == J_ARR ? v->n : 1;
            for (int k = 0; k < na; k++) {
                J *one = v->t == J_ARR ? v->items[k] : v;
                const char *model = jstr(jget(one, "model"));
                if (!model) continue;
                int q0 = nquad;
                B.part = 0;
                B.uvlock = jbool(jget(one, "uvlock"), 0);
                build_model(model, (float)jnum(jget(one, "x"), 0), (float)jnum(jget(one, "y"), 0));
                B.uvlock = 0;
                found += zf_report(c, file, vars->keys[i], q0, seen);
                nquad = q0;
            }
        }
        return found;
    }
    if (!mp || mp->t != J_ARR || !mp->n) return found;
    static PDom dom[32];
    int nd = 0;
    for (int i = 0; i < mp->n; i++) collect_when(jget(mp->items[i], "when"), dom, &nd);
    for (int i = 0; i < nd; i++) { /* the values no condition names exist too */
        int has_t = 0, has_f = 0, has_none = 0;
        for (int j = 0; j < dom[i].nv; j++) {
            has_t |= !strcmp(dom[i].v[j], "true");
            has_f |= !strcmp(dom[i].v[j], "false");
            has_none |= !strcmp(dom[i].v[j], "none");
        }
        if (has_t && !has_f) pdom_add(dom, &nd, dom[i].k, "false");
        else if (has_f && !has_t) pdom_add(dom, &nd, dom[i].k, "true");
        else if (!has_t && !has_f && !has_none) pdom_add(dom, &nd, dom[i].k, "(other)");
    }
    long long total = 1;
    for (int i = 0; i < nd && total <= 20000; i++) total *= dom[i].nv ? dom[i].nv : 1;
    if (total > 20000) {
        ck(c, 0, file, "z-fighting: %lld multipart states, too many to try each; checked each part alone", total);
        for (int i = 0; i < mp->n; i++) {
            int q0 = nquad;
            B.part = 0;
            apply_variant(jget(mp->items[i], "apply"));
            char where[40];
            snprintf(where, sizeof where, "multipart %d", i);
            found += zf_report(c, file, where, q0, seen);
            nquad = q0;
        }
        return found;
    }
    List masks = {0};
    char *mask = malloc((size_t)mp->n + 1);
    int odo[32] = {0};
    for (long long it = 0; it < total; it++) {
        Prop p[32];
        int np = 0;
        for (int q = 0; q < nd; q++) {
            if (!dom[q].nv) continue;
            snprintf(p[np].k, 64, "%s", dom[q].k);
            snprintf(p[np].v, 64, "%s", dom[q].v[odo[q]]);
            np++;
        }
        for (int q = nd - 1; q >= 0; q--) { if (++odo[q] < dom[q].nv) break; odo[q] = 0; }
        int on = 0;
        for (int i = 0; i < mp->n; i++) { mask[i] = when_match(jget(mp->items[i], "when"), p, np) ? '1' : '0'; on += mask[i] == '1'; }
        mask[mp->n] = 0;
        if (on < 1) continue;
        int dup = 0;
        for (int k = 0; k < masks.n && !dup; k++) dup = !strcmp(masks.v[k], mask);
        if (dup) continue;
        list_add(&masks, mask);
        int q0 = nquad;
        B.part = 0;
        for (int i = 0; i < mp->n; i++) if (mask[i] == '1') apply_variant(jget(mp->items[i], "apply"));
        Str st = {0};
        sputn(&st, "", 0);
        for (int q = 0; q < np; q++) if (strcmp(p[q].v, "(other)")) sappend(&st, "%s%s=%s", st.len ? "," : "", p[q].k, p[q].v);
        found += zf_report(c, file, st.buf, q0, seen);
        sfree(&st);
        nquad = q0;
    }
    free(mask);
    list_free(&masks);
    return found;
}

/* zfight: list the flickering face pairs of what is shown */
static int zf_count(void) { return show.kind == SHOW_ENTITY || show.kind == SHOW_ITEM ? 0 : zf_scan(0, nquad, 0, NULL); }

static void cmd_zfight(Reply *r, char **a, int n) {
    int cross = take_flag(a, &n, "--between");
    if (n != 1) ERR("usage: zfight [--between]");
    if (show.kind == SHOW_ENTITY || show.kind == SHOW_ITEM) ERR("zfight looks at blocks, models and scenes (cube check covers entities)");
    ZPair *ps;
    int np = zf_scan(0, nquad, cross, &ps);
    r->has_data = 1;
    sputn(&r->data, "", 0);
    for (int i = 0; i < np; i++) {
        zf_describe(&r->data, &ps[i], show.kind == SHOW_SCENE);
        sappend(&r->data, "\n");
    }
    free(ps);
    sappend(&r->line, "ok %d flickering face pair%s%s%s", np, np == 1 ? "" : "s", cross ? " between placements" : "", np ? "; " : "");
    if (np) sappend(&r->line, "%s", ZF_FIX);
}

/* ------------------------------------------ hitboxes vs models (check --shapes, shapes) */

/* The game knows the shapes, cube knows the models. A mod dumps every block state's collision
   shape (what a player bumps into) and outline shape (the selection box) as boxes in pixels, one
   JSON line per state: {"block":"ns:id","state":"k=v,...","collision":[[x0,y0,z0,x1,y1,z1],...],
   "outline":[...],"render":"model|invisible","walk_through":false}; an optional line
   {"walk_through_tag":"ns:tag"} names the tag that marks blocks meant to be passable. cube builds
   each state's model and compares the two on a 1 px voxel grid (px -16..32 on each axis). */
typedef struct { char *block, *state; float *col, *out; int ncol, nout, walk, solid, invisible, idx; } HbState;
static HbState *hb;
static int nhb;
static char hb_file[PATH_MAX], hb_tag[200], hb_stag[200];
static long long hb_mt;
static int hb_k = 4; /* walk into: parts at least this many px thick (shapes --thick N) */

static int hb_cmp(const void *x, const void *y) {
    const HbState *a = x, *b = y;
    int c = strcmp(a->block, b->block);
    return c ? c : a->idx - b->idx;
}

static float *hb_boxes(const J *a, int *n) {
    *n = 0;
    if (!a || a->t != J_ARR || !a->n) return NULL;
    float *v = malloc(sizeof(float) * 6 * (size_t)a->n);
    for (int i = 0; i < a->n; i++) {
        J *b = a->items[i];
        if (!b || b->t != J_ARR || b->n != 6) continue;
        for (int k = 0; k < 6; k++) v[*n * 6 + k] = (float)jnum(jat(b, k), 0);
        (*n)++;
    }
    return v;
}

static void hb_free(void) {
    for (int i = 0; i < nhb; i++) { free(hb[i].block); free(hb[i].state); free(hb[i].col); free(hb[i].out); }
    free(hb);
    hb = NULL;
    nhb = 0;
    hb_file[0] = hb_tag[0] = hb_stag[0] = 0;
}

static int hb_load(const char *path, char *err, size_t errn) {
    struct stat st;
    if (stat(path, &st)) { snprintf(err, errn, "cannot read %s", path); return -1; }
    if (!strcmp(path, hb_file) && (long long)st.st_mtime == hb_mt && nhb) return 0;
    size_t len;
    char *d = read_file(path, &len);
    if (!d) { snprintf(err, errn, "cannot read %s", path); return -1; }
    hb_free();
    int cap = 0, line = 0;
    for (char *s = d, *e; s < d + len; s = e + 1) {
        e = memchr(s, '\n', (size_t)(d + len - s));
        if (!e) e = d + len;
        line++;
        if (e == s) continue;
        char je[200];
        J *j = json_parse(s, (size_t)(e - s), je, sizeof je);
        if (!j) { snprintf(err, errn, "%s line %d: %s", path, line, je); free(d); hb_free(); return -1; }
        if (jstr(jget(j, "walk_through_tag")) || jstr(jget(j, "solid_by_design_tag"))) {
            if (jstr(jget(j, "walk_through_tag"))) snprintf(hb_tag, sizeof hb_tag, "%s", jstr(jget(j, "walk_through_tag")));
            if (jstr(jget(j, "solid_by_design_tag"))) snprintf(hb_stag, sizeof hb_stag, "%s", jstr(jget(j, "solid_by_design_tag")));
        } else if (jstr(jget(j, "block"))) {
            if (nhb == cap) { cap = cap ? cap * 2 : 4096; hb = realloc(hb, sizeof(HbState) * (size_t)cap); }
            HbState *h = &hb[nhb];
            memset(h, 0, sizeof *h);
            const char *b = jstr(jget(j, "block"));
            h->block = strdup(strchr(b, ':') ? b : "minecraft:");
            if (!strchr(b, ':')) { free(h->block); h->block = malloc(strlen(b) + 11); sprintf(h->block, "minecraft:%s", b); }
            h->state = strdup(jstr(jget(j, "state")) ? jstr(jget(j, "state")) : "");
            h->col = hb_boxes(jget(j, "collision"), &h->ncol);
            h->out = hb_boxes(jget(j, "outline"), &h->nout);
            h->walk = jbool(jget(j, "walk_through"), 0);
            h->solid = jbool(jget(j, "solid_by_design"), 0);
            h->invisible = jstr(jget(j, "render")) && !strcmp(jstr(jget(j, "render")), "invisible");
            h->idx = nhb++;
        }
        json_free(j);
    }
    free(d);
    if (!nhb) { snprintf(err, errn, "%s has no block states", path); return -1; }
    qsort(hb, (size_t)nhb, sizeof *hb, hb_cmp);
    snprintf(hb_file, sizeof hb_file, "%s", path);
    hb_mt = (long long)st.st_mtime;
    return 0;
}

/* first state of a block in the sorted table, or -1 */
static int hb_find(const char *block) {
    int lo = 0, hi = nhb;
    while (lo < hi) { int m = (lo + hi) / 2; if (strcmp(hb[m].block, block) < 0) lo = m + 1; else hi = m; }
    return lo < nhb && !strcmp(hb[lo].block, block) ? lo : -1;
}

#define HG 48 /* grid cells per axis */
#define HO 16 /* cell i covers px i-HO .. i-HO+1 */
#define HN (HG * HG * HG)
#define HI(x, y, z) (((x) * HG + (y)) * HG + (z))
static unsigned char hg_solid[HN], hg_drawn[HN], hg_bounds[HN], hg_col[HN], hg_out[HN], hg_t1[HN], hg_t2[HN];
static int hg_sum[(HG + 1) * (HG + 1) * (HG + 1)];

static void hg_box(unsigned char *g, const float *b, float grow) {
    int lo[3], hi[3];
    for (int k = 0; k < 3; k++) {
        lo[k] = (int)floorf(b[k] - grow + HO - 1); hi[k] = (int)ceilf(b[k + 3] + grow + HO);
        if (lo[k] < 0) lo[k] = 0;
        if (hi[k] > HG - 1) hi[k] = HG - 1;
    }
    for (int x = lo[0]; x <= hi[0]; x++) {
        float cx = x - HO + 0.5f;
        if (cx <= b[0] - grow + 1e-3f || cx >= b[3] + grow - 1e-3f) continue;
        for (int y = lo[1]; y <= hi[1]; y++) {
            float cy = y - HO + 0.5f;
            if (cy <= b[1] - grow + 1e-3f || cy >= b[4] + grow - 1e-3f) continue;
            for (int z = lo[2]; z <= hi[2]; z++) {
                float cz = z - HO + 0.5f;
                if (cz > b[2] - grow + 1e-3f && cz < b[5] + grow - 1e-3f) g[HI(x, y, z)] = 1;
            }
        }
    }
}

static void hg_dilate(const unsigned char *src, unsigned char *dst) {
    memset(dst, 0, HN);
    for (int x = 0; x < HG; x++)
        for (int y = 0; y < HG; y++)
            for (int z = 0; z < HG; z++) {
                if (!src[HI(x, y, z)]) continue;
                for (int i = x > 0 ? x - 1 : 0; i <= x + 1 && i < HG; i++)
                    for (int j = y > 0 ? y - 1 : 0; j <= y + 1 && j < HG; j++)
                        for (int k = z > 0 ? z - 1 : 0; k <= z + 1 && k < HG; k++) dst[HI(i, j, k)] = 1;
            }
}

/* clear mask under the highest drawn cell of each column */
static void hg_unshadow(unsigned char *m) {
    for (int x = 0; x < HG; x++)
        for (int z = 0; z < HG; z++) {
            int top = -1;
            for (int y = HG - 1; y >= 0 && top < 0; y--) if (hg_drawn[HI(x, y, z)]) top = y;
            for (int y = 0; y < top; y++) m[HI(x, y, z)] = 0;
        }
}

/* the part of mask thick enough to hold a k x k x k cube: its volume and bounds (px), and the mask's volume */
typedef struct { int vol, all; float lo[3], hi[3]; } HbPart;
static HbPart hg_thick(const unsigned char *m, int k, int ylo, int yhi) {
    HbPart r = {0, 0, {0}, {0}};
    int lo[3] = {HG, HG, HG}, hi[3] = {-1, -1, -1};
    for (int x = 0; x < HG; x++)
        for (int y = ylo; y < yhi; y++)
            for (int z = 0; z < HG; z++)
                if (m[HI(x, y, z)]) {
                    r.all++;
                    int v[3] = {x, y, z};
                    for (int c = 0; c < 3; c++) { if (v[c] < lo[c]) lo[c] = v[c]; if (v[c] > hi[c]) hi[c] = v[c]; }
                }
    if (r.all < k * k * k) return r;
#define HS(x, y, z) hg_sum[((x) * (HG + 1) + (y)) * (HG + 1) + (z)]
    for (int x = lo[0]; x <= hi[0] + 1; x++)
        for (int y = lo[1]; y <= hi[1] + 1; y++)
            for (int z = lo[2]; z <= hi[2] + 1; z++) {
                if (x == lo[0] || y == lo[1] || z == lo[2]) { HS(x, y, z) = 0; continue; }
                int in = y - 1 >= ylo && y - 1 < yhi && m[HI(x - 1, y - 1, z - 1)];
                HS(x, y, z) = in + HS(x - 1, y, z) + HS(x, y - 1, z) + HS(x, y, z - 1) - HS(x - 1, y - 1, z) - HS(x - 1, y, z - 1) - HS(x, y - 1, z - 1) + HS(x - 1, y - 1, z - 1);
            }
    static unsigned char mark[HN];
    memset(mark, 0, sizeof mark);
    int tlo[3] = {HG, HG, HG}, thi[3] = {-1, -1, -1};
    for (int x = lo[0]; x + k - 1 <= hi[0]; x++)
        for (int y = lo[1]; y + k - 1 <= hi[1]; y++)
            for (int z = lo[2]; z + k - 1 <= hi[2]; z++) {
                int X = x + k, Y = y + k, Z = z + k;
                int s = HS(X, Y, Z) - HS(x, Y, Z) - HS(X, y, Z) - HS(X, Y, z) + HS(x, y, Z) + HS(x, Y, z) + HS(X, y, z) - HS(x, y, z);
                if (s != k * k * k) continue;
                for (int i = x; i < X; i++)
                    for (int j = y; j < Y; j++)
                        for (int q = z; q < Z; q++)
                            if (!mark[HI(i, j, q)]) { mark[HI(i, j, q)] = 1; r.vol++; }
                int v[3] = {x, y, z};
                for (int c = 0; c < 3; c++) { if (v[c] < tlo[c]) tlo[c] = v[c]; if (v[c] + k - 1 > thi[c]) thi[c] = v[c] + k - 1; }
            }
#undef HS
    for (int c = 0; c < 3; c++) if (r.vol) { r.lo[c] = (float)(tlo[c] - HO); r.hi[c] = (float)(thi[c] + 1 - HO); }
    return r;
}

/* the state's model, built into the grids: solid (inside an element), drawn (within half a pixel
   of an element: planes count), bounds (inside an element's axis-aligned bounds) */
static int hg_model(int q0, int q1) {
    memset(hg_solid, 0, HN);
    memset(hg_drawn, 0, HN);
    memset(hg_bounds, 0, HN);
    int nel = 0;
    float mlo[3] = {1e9f, 1e9f, 1e9f}, mhi[3] = {-1e9f, -1e9f, -1e9f};
    for (int i = q0; i < q1;) {
        int j = i;
        while (j < q1 && quads[j].part == quads[i].part && quads[j].model == quads[i].model && quads[j].elem == quads[i].elem) j++;
        /* the element's own frame from its first face; every face of it shares that frame */
        V3 o = vscale(vadd(quads[i].p[0], v3(0.5f, 0.5f, 0.5f)), 16);
        V3 a = vsub(quads[i].p[1], quads[i].p[0]), b = vsub(quads[i].p[3], quads[i].p[0]);
        if (vlen(a) < 1e-6f || vlen(b) < 1e-6f) { i = j; continue; }
        V3 ax[3] = {vnorm(a), vnorm(b), vnorm(vcross(a, b))};
        float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f}, wlo[3] = {1e9f, 1e9f, 1e9f}, whi[3] = {-1e9f, -1e9f, -1e9f};
        for (int q = i; q < j; q++)
            for (int c = 0; c < 4; c++) {
                V3 p = vscale(vadd(quads[q].p[c], v3(0.5f, 0.5f, 0.5f)), 16);
                float w[3] = {p.x, p.y, p.z};
                for (int k = 0; k < 3; k++) {
                    float s = dot(vsub(p, o), ax[k]);
                    if (s < lo[k]) lo[k] = s;
                    if (s > hi[k]) hi[k] = s;
                    if (w[k] < wlo[k]) wlo[k] = w[k];
                    if (w[k] > whi[k]) whi[k] = w[k];
                }
            }
        for (int k = 0; k < 3; k++) { if (wlo[k] < mlo[k]) mlo[k] = wlo[k]; if (whi[k] > mhi[k]) mhi[k] = whi[k]; }
        int glo[3], ghi[3];
        for (int k = 0; k < 3; k++) {
            glo[k] = (int)floorf(wlo[k] + HO - 1); ghi[k] = (int)ceilf(whi[k] + HO);
            if (glo[k] < 0) glo[k] = 0;
            if (ghi[k] > HG - 1) ghi[k] = HG - 1;
        }
        for (int x = glo[0]; x <= ghi[0]; x++)
            for (int y = glo[1]; y <= ghi[1]; y++)
                for (int z = glo[2]; z <= ghi[2]; z++) {
                    V3 d = vsub(v3(x - HO + 0.5f, y - HO + 0.5f, z - HO + 0.5f), o);
                    int in = 1, near = 1;
                    for (int k = 0; k < 3; k++) {
                        float s = dot(d, ax[k]);
                        if (s <= lo[k] + 1e-3f || s >= hi[k] - 1e-3f) in = 0;
                        if (s < lo[k] - 0.5f - 1e-3f || s > hi[k] + 0.5f + 1e-3f) near = 0;
                    }
                    if (in) hg_solid[HI(x, y, z)] = 1;
                    if (near) hg_drawn[HI(x, y, z)] = 1;
                }
        nel++;
        i = j;
    }
    if (!nel) return 0;
    float wb[6] = {mlo[0], mlo[1], mlo[2], mhi[0], mhi[1], mhi[2]};
    hg_box(hg_bounds, wb, 0.5f);
    /* what drawn faces close in is inside too: a block drawn as six planes (powder snow, mushroom
       blocks) or a box missing faces the game culls */
    static int stack[HN];
    static unsigned char out[HN];
    memset(out, 0, HN);
    int sp = 0;
    for (int x = 0; x < HG; x++)
        for (int y = 0; y < HG; y++)
            for (int z = 0; z < HG; z++)
                if ((x == 0 || y == 0 || z == 0 || x == HG - 1 || y == HG - 1 || z == HG - 1) && !hg_drawn[HI(x, y, z)] && !out[HI(x, y, z)]) {
                    out[HI(x, y, z)] = 1;
                    stack[sp++] = HI(x, y, z);
                }
    while (sp) {
        int c = stack[--sp], x = c / (HG * HG), y = c / HG % HG, z = c % HG;
        static const int D[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
        for (int d = 0; d < 6; d++) {
            int X = x + D[d][0], Y = y + D[d][1], Z = z + D[d][2];
            if (X < 0 || Y < 0 || Z < 0 || X >= HG || Y >= HG || Z >= HG) continue;
            int k = HI(X, Y, Z);
            if (out[k] || hg_drawn[k]) continue;
            out[k] = 1;
            stack[sp++] = k;
        }
    }
    for (int k = 0; k < HN; k++) if (!out[k] && !hg_drawn[k]) hg_solid[k] = hg_drawn[k] = 1;
    return nel;
}

/* What each finding is, per block: the worst state stands for the rest */
enum { HB_WALK, HB_WALL, HB_OMISS, HB_OEXTRA, HB_KINDS };
typedef struct { int n, vol, all, total; char state[400]; HbPart p; } HbFind;

/* Vanilla's deliberate mismatches (the calibration: `cube shapes FILE minecraft` stays clean).
   Collision above the block's top (fences, walls, fence gates: 24 px to stop jumping) is
   never counted, nor is anything only code draws (chests, signs, beds: their models are empty). */
typedef struct { const char *block; int kinds; } HbPass; /* block id; ns:prefix* or ns:*suffix */
#define HBK(k) (1 << (k))
static const HbPass HB_VANILLA_PASS[] = {
    /* walked into on purpose */
    {"minecraft:powder_snow", HBK(HB_WALK)},         /* players sink in unless they wear leather boots */
    {"minecraft:nether_portal", HBK(HB_WALK)},
    {"minecraft:sculk_shrieker", HBK(HB_WALK)},      /* only its bottom half collides: you stand in its mouth */
    {"minecraft:potted_*", HBK(HB_WALK) | HBK(HB_OMISS)}, /* the pot collides, the plant in it doesn't */
    /* one box round a clump of small things */
    {"minecraft:sea_pickle", HBK(HB_WALL) | HBK(HB_OEXTRA)},
    {"minecraft:turtle_egg", HBK(HB_WALL) | HBK(HB_OEXTRA)},
    {"minecraft:bell", HBK(HB_WALL) | HBK(HB_OEXTRA)}, /* the bell itself is drawn by code */
    /* contents you sink into: the liquid's surface closes the vessel */
    {"minecraft:*_cauldron", HBK(HB_WALK) | HBK(HB_OMISS)},
    {"minecraft:composter", HBK(HB_WALK) | HBK(HB_OMISS)},
    /* decals on each face of an air cell: on all six they close a hollow box */
    {"minecraft:glow_lichen", HBK(HB_WALK) | HBK(HB_OMISS)},
    {"minecraft:resin_clump", HBK(HB_WALK) | HBK(HB_OMISS)},
    {"minecraft:sculk_vein", HBK(HB_WALK) | HBK(HB_OMISS)},
    {"minecraft:tripwire", HBK(HB_OEXTRA)},          /* unhooked string selects as a half slab */
    {"minecraft:*_fence_gate", HBK(HB_OEXTRA)},      /* an open gate keeps the closed gate's selection box */
    {NULL, 0}};
static int hb_passed(const char *block, int kind) {
    for (int k = 0; HB_VANILLA_PASS[k].block; k++) {
        const char *p = HB_VANILLA_PASS[k].block;
        size_t l = strlen(p);
        const char *star = strchr(p, '*');
        size_t bl = strlen(block);
        int m = !star ? !strcmp(p, block)
              : star[1] ? bl >= l - 1 && !strncmp(p, block, (size_t)(star - p)) && !strcmp(block + bl - strlen(star + 1), star + 1)
              : !strncmp(p, block, l - 1);
        if (m && (HB_VANILLA_PASS[k].kinds & HBK(kind))) return 1;
    }
    return 0;
}

static void hb_audit(Chk *c, const char *file, const char *block, int *nstates) {
    int s0 = hb_find(block);
    if (s0 < 0) return;
    int s1 = s0;
    while (s1 < nhb && !strcmp(hb[s1].block, block)) s1++;
    int walk = 0, solid = 0;
    for (int i = s0; i < s1; i++) { walk |= hb[i].walk; solid |= hb[i].solid; }
    HbFind f[HB_KINDS];
    memset(f, 0, sizeof f);
    /* states that build the same model with the same shapes give the same answer */
    typedef struct { unsigned long long h; int r[HB_KINDS][2]; HbPart p[HB_KINDS]; } Memo;
    Memo *memo = NULL;
    int nmemo = 0, cap = 0, drawn_any = 0, walk_seen = 0, wall_seen = 0;
    size_t note_len = scene_note.len;
    for (int si = s0; si < s1; si++) {
        HbState *h = &hb[si];
        Prop p[32];
        int np = 0;
        char st[400];
        snprintf(st, sizeof st, "%s", h->state);
        for (char *t = strtok(st, ","); t && np < 32; t = strtok(NULL, ",")) {
            char *eq = strchr(t, '=');
            if (!eq) continue;
            *eq = 0;
            snprintf(p[np].k, 64, "%s", t);
            snprintf(p[np].v, 64, "%s", eq + 1);
            np++;
        }
        memset(&B, 0, sizeof B);
        B.cull = -1;
        vpick_seed = -1;
        int q0 = nquad;
        Str chosen = {0};
        sputn(&chosen, "", 0);
        build_block(block, p, np, &chosen);
        sfree(&chosen);
        int q1 = nquad;
        unsigned long long hh = 1469598103934665603ULL;
#define HH(ptr, len) do { const unsigned char *u_ = (const unsigned char *)(ptr); for (size_t z_ = 0; z_ < (len); z_++) { hh ^= u_[z_]; hh *= 1099511628211ULL; } } while (0)
        for (int q = q0; q < q1; q++) { HH(quads[q].p, sizeof quads[q].p); HH(&quads[q].elem, sizeof(int)); HH(&quads[q].part, sizeof(int)); }
        HH(&h->ncol, sizeof(int)); HH(h->col, sizeof(float) * 6 * (size_t)h->ncol);
        HH(&h->nout, sizeof(int)); HH(h->out, sizeof(float) * 6 * (size_t)h->nout);
        HH(&h->invisible, sizeof(int));
#undef HH
        int m;
        for (m = 0; m < nmemo && memo[m].h != hh; m++) {}
        if (m == nmemo) {
            if (nmemo == cap) { cap = cap ? cap * 2 : 16; memo = realloc(memo, sizeof(Memo) * (size_t)cap); }
            Memo *me = &memo[nmemo++];
            memset(me, 0, sizeof *me);
            me->h = hh;
            int nel = hg_model(q0, q1);
            memset(hg_col, 0, HN);
            memset(hg_out, 0, HN);
            for (int k = 0; k < h->ncol; k++) hg_box(hg_col, h->col + 6 * k, 0);
            for (int k = 0; k < h->nout; k++) hg_box(hg_out, h->out + 6 * k, 0);
            if (nel) {
                /* walk into: a part of the model 4 px thick or more with no collision in it (thinner
                   strips are a sunk-in top like soul sand's, cactus spines, a lever's base) */
                for (int k = 0; k < HN; k++) hg_t1[k] = hg_solid[k] && !hg_col[k];
                me->p[HB_WALK] = hg_thick(hg_t1, hb_k, 0, HG);
                /* invisible wall: collision 2 px or more from anything drawn, inside the block's own
                   height (collision above it is a jump blocker) */
                hg_dilate(hg_drawn, hg_t2);
                for (int k = 0; k < HN; k++) hg_t1[k] = hg_col[k] && !hg_t2[k];
                /* ...but not under a drawn part of the block: no one fits under a fence's rail or a
                   table's top, and they meet the edge above it anyway */
                hg_unshadow(hg_t1);
                if (!h->invisible) me->p[HB_WALL] = hg_thick(hg_t1, 3, HO, HO + 16);
                /* outline vs model: model the selection box misses; selection box over nothing */
                hg_dilate(hg_out, hg_t2);
                for (int k = 0; k < HN; k++) hg_t1[k] = hg_solid[k] && !hg_t2[k];
                me->p[HB_OMISS] = hg_thick(hg_t1, 4, 0, HG);
                hg_dilate(hg_bounds, hg_t2);
                for (int k = 0; k < HN; k++) hg_t1[k] = hg_out[k] && !hg_t2[k];
                hg_unshadow(hg_t1); /* the gap under a gate or a rail selects what is over it */
                me->p[HB_OEXTRA] = hg_thick(hg_t1, 4, 0, HG);
                int sv = 0, ov = 0;
                for (int k = 0; k < HN; k++) { sv += hg_solid[k]; ov += hg_out[k]; }
                me->r[HB_WALK][1] = me->r[HB_OMISS][1] = sv;
                me->r[HB_OEXTRA][1] = ov;
                me->r[HB_WALL][1] = 0;
                for (int k = 0; k < HN; k++) me->r[HB_WALL][1] += hg_col[k];
                me->r[0][0] = 1;
            }
        }
        nquad = q0;
        Memo *me = &memo[m];
        if (!me->r[0][0]) continue; /* draws nothing: code draws it, or it is invisible */
        drawn_any = 1;
        for (int k = 0; k < HB_KINDS; k++) {
            if (!me->p[k].vol) continue;
            if (k == HB_WALK) walk_seen = 1;
            if (k == HB_WALL) wall_seen = 1;
            f[k].n++;
            if (me->p[k].vol > f[k].vol) {
                f[k].vol = me->p[k].vol;
                f[k].all = me->p[k].all;
                f[k].total = me->r[k][1];
                f[k].p = me->p[k];
                snprintf(f[k].state, sizeof f[k].state, "%s", h->state);
            }
        }
        if (nstates) (*nstates)++;
    }
    free(memo);
    if (scene_note.buf && scene_note.len > note_len) { scene_note.len = note_len; scene_note.buf[note_len] = 0; }
    int nst = s1 - s0;
    char tag[260], stag[260];
    snprintf(tag, sizeof tag, "%s%s", hb_tag[0] ? "#" : "", hb_tag[0] ? hb_tag : "walk_through");
    snprintf(stag, sizeof stag, "%s%s", hb_stag[0] ? "#" : "", hb_stag[0] ? hb_stag : "solid_by_design");
    for (int k = 0; k < HB_KINDS; k++) {
        HbFind *x = &f[k];
        if (!x->n || hb_passed(block, k)) continue;
        char where[200], in[600];
        snprintf(where, sizeof where, "x %g..%g, y %g..%g, z %g..%g", x->p.lo[0], x->p.hi[0], x->p.lo[1], x->p.hi[1], x->p.lo[2], x->p.hi[2]);
        if (nst == 1) snprintf(in, sizeof in, "%s", "");
        else snprintf(in, sizeof in, " in %d of %d states (worst: %s)", x->n, nst, x->state[0] ? x->state : "-");
        if (k == HB_WALK) {
            if (walk) continue;
            ck(c, 1, file, "walk into%s: the model is solid at %s (%d px3, %d+ px thick) but has no collision there: players walk into it. "
               "Give it a collision shape matching its model's boxes (getShape/getCollisionShape), or tag it %s if it is meant to be passable",
               in, where, x->vol, hb_k, tag);
        } else if (k == HB_WALL) {
            if (solid) continue;
            ck(c, 1, file, "invisible wall%s: collision at %s (%d px3) is 2+ px from anything drawn: players bump into air. "
               "Fit the collision shape (getCollisionShape) to the model's boxes, or tag it %s if it must stay solid",
               in, where, x->vol, stag);
        } else if (k == HB_OMISS) {
            int bad = x->vol * 2 > x->total;
            ck(c, bad, file, "outline misses the model%s: the selection box leaves out %s (%d of the model's %d px3): players can't aim at it. "
               "Make the outline (getShape) cover the model's boxes", in, where, x->vol, x->total);
        } else {
            int bad = x->vol * 2 > x->total;
            ck(c, bad, file, "outline over nothing%s: the selection box covers %s (%d of its %d px3) away from the model. "
               "Fit the outline (getShape) to the model's boxes", in, where, x->vol, x->total);
        }
    }
    if (walk && drawn_any && !walk_seen)
        ck(c, 0, file, "tagged %s but has nothing to walk into (its collision covers every part %d+ px thick): the tag can go", tag, hb_k);
    if (solid && drawn_any && !wall_seen) ck(c, 0, file, "tagged %s but its collision stays with its model: the tag can go", stag);
}

/* every block of the shapes file in the given namespaces (none: all) */
static void hb_audit_all(Chk *c, char **ns, int nns, int *nblocks, int *nstates) {
    for (int i = 0; i < nhb;) {
        int j = i;
        while (j < nhb && !strcmp(hb[j].block, hb[i].block)) j++;
        const char *colon = strchr(hb[i].block, ':');
        int want = !nns;
        for (int k = 0; k < nns && !want; k++) want = colon && (size_t)(colon - hb[i].block) == strlen(ns[k]) && !strncmp(hb[i].block, ns[k], strlen(ns[k]));
        if (want && colon) {
            char file[PATH_MAX];
            snprintf(file, sizeof file, "%.*s/blockstates/%s.json", (int)(colon - hb[i].block), hb[i].block, colon + 1);
            hb_audit(c, file, hb[i].block, nstates);
            (*nblocks)++;
        }
        i = j;
    }
}

/* shapes FILE [NS ...]: only the hitbox audit */
static void cmd_shapes(Reply *r, char **a, int n) {
    char *th = take_opt(a, &n, "--thick");
    if (n < 2) ERR("usage: shapes FILE [NS ...] [--thick N]   (FILE: one JSON line per block state; see cube -h)");
    int k = th ? atoi(th) : 4;
    if (k < 1 || k > 16) ERR("--thick takes 1..16 px");
    char e[400];
    if (hb_load(a[1], e, sizeof e)) ERR("%s", e);
    hb_k = k;
    __typeof__(show) saved_show = show;
    Chk c = {{0}, 0, 0, 0, 0};
    sputn(&c.out, "", 0);
    int nb = 0, ns = 0;
    hb_audit_all(&c, a + 2, n - 2, &nb, &ns);
    r->has_data = 1;
    sappend(&r->data, "%s", c.out.buf);
    hb_k = 4;
    sappend(&r->line, "ok shapes: %d blocks (%d drawn states), %d warning%s, %d note%s", nb, ns, c.warn, c.warn == 1 ? "" : "s", c.info, c.info == 1 ? "" : "s");
    sfree(&c.out);
    show = saved_show;
    scene_rebuild();
    S.dirty = 1;
}

static void cmd_check(Reply *r, char **a, int n) {
    int vanilla = take_flag(a, &n, "--vanilla");
    char *shapes = take_opt(a, &n, "--shapes");
    if (shapes) {
        char e[400];
        if (hb_load(shapes, e, sizeof e)) ERR("%s", e);
    }
    int hb_states = 0, hb_blocks = 0;
    chk_vanilla = vanilla;
    atlas_load();
    const char *root = vanilla ? S.vanilla : S.project;
    Chk c = {{0}, 0, 0, 0, 0};
    int rebuilt = 0; /* the first-person test builds each item; the view is put back after */
    __typeof__(show) saved_show = show;
    List baked = {0}, texrefs = {0}, projtex = {0}, models = {0}, zseen = {0};
    int zfound = 0;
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
            if (check_zfight_blockstate(&c, rel, j, &zseen)) zfound = 1;
            if (shapes) {
                char bid[PATH_MAX];
                snprintf(bid, sizeof bid, "%s:%s", ns, l.v[i]);
                if (hb_find(bid) >= 0) { hb_audit(&c, rel, bid, &hb_states); hb_blocks++; }
            }
            rebuilt = 1;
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
            /* first person, both hands: every vanilla item runs off the bottom edge */
            float worst = -1e9f;
            int wl = 0;
            for (int h = 0; h < 2; h++) {
                show.kind = SHOW_ITEM;
                snprintf(show.id, sizeof show.id, "%s:%s", ns, l.v[i]);
                show.nprops = 0;
                show.ictx = h ? CX_FPL : CX_FPR;
                item_fp_low = 1e9f;
                scene_rebuild();
                if (item_fp_low < 0.5e9f && item_fp_low > worst) { worst = item_fp_low; wl = h; }
            }
            rebuilt = 1;
            if (worst >= 0)
                ck(&c, 1, rel, "first person (%s hand) floats: its lowest point is %.0f%% of the screen height above the bottom edge. "
                   "Every vanilla item runs off the bottom (the hand holding it is off screen); lower or enlarge it "
                   "(cube item display %s:%s firstperson translation=... scale=...)", wl ? "left" : "right", worst * 100, ns, l.v[i]);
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
    if (zfound) ck(&c, 0, "z-fighting", "fix: %s (cube zfight lists them for what is shown)", ZF_FIX);
    if (shapes) ck(&c, 0, "hitboxes", "compared %d blocks (%d drawn states) with %s%s", hb_blocks, hb_states, shapes,
                   hb_blocks ? "" : ": none of its blocks has a blockstate here");
    int nents = vanilla ? 0 : check_entities(&c);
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
    sappend(&r->line, "ok %s: %d files (%d entit%s), %d error%s, %d warning%s, %d note%s", vanilla ? "vanilla" : "project", c.files, nents, nents == 1 ? "y" : "ies",
            c.err, c.err == 1 ? "" : "s", c.warn, c.warn == 1 ? "" : "s", c.info, c.info == 1 ? "" : "s");
    sfree(&c.out);
    list_free(&baked); list_free(&texrefs); list_free(&projtex); list_free(&models); list_free(&nss); list_free(&zseen);
    if (rebuilt) { show = saved_show; scene_rebuild(); S.dirty = 1; }
}

/* --------------------------------------------------------- item renders */

static void blit_tex(uint32_t *px, int w, int h, Tex *t, int dx, int dy, int scale, int invert) {
    if (!t || !t->src) return;
    TexFrame fr = tex_frame(t, 0);
    for (int y = 0; y < t->fh * scale; y++)
        for (int x = 0; x < t->fw * scale; x++) {
            int X = dx + x, Y = dy + y;
            if (X < 0 || Y < 0 || X >= w || Y >= h) continue;
            uint32_t c = fr.a[(size_t)(y / scale) * fr.stride + x / scale];
            float a = (c >> 24) / 255.0f;
            if (a <= 0) continue;
            uint32_t *d = &px[(size_t)Y * w + X];
            if (invert) { /* the crosshair's blend: src * (1 - dst) + dst * (1 - src) */
                uint32_t o = 0xff000000u;
                for (int s = 0; s < 24; s += 8) {
                    float sc = ((c >> s) & 255) / 255.0f * a, dc = ((*d >> s) & 255) / 255.0f;
                    float v = sc * (1 - dc) + dc * (1 - sc);
                    o |= (uint32_t)(v * 255 + 0.5f) << s;
                }
                *d = o;
            } else *d = blend(*d, c, a);
        }
}

static int gui_scale_for(int w, int h) {
    int s = 1;
    while ((s + 1) * 320 <= w && (s + 1) * 240 <= h) s++;
    return s;
}

/* the item's GUI icon at 16*scale px, composited where something was drawn */
static void draw_icon(uint32_t *px, int w, int h, int dx, int dy, int scale) {
    __typeof__(show) keep = show;
    show.ictx = CX_GUI;
    scene_rebuild();
    Camera pc = S.cam;
    S.cam = item_cam;
    Target t;
    if (target_alloc(&t, 16 * scale, 16 * scale)) {
        render(&t, cur_tick());
        for (int y = 0; y < t.h; y++)
            for (int x = 0; x < t.w; x++) {
                int X = dx + x, Y = dy + y;
                if (t.zb[(size_t)y * t.w + x] > 0 && X >= 0 && Y >= 0 && X < w && Y < h) px[(size_t)Y * w + X] = t.px[(size_t)y * t.w + x];
            }
    }
    target_free(&t);
    S.cam = pc;
    show = keep;
}

static void draw_slot(uint32_t *px, int w, int h, int x0, int y0, int s) {
    /* an inventory slot: 18x18, dark top-left edge, light bottom-right */
    for (int y = 0; y < 18 * s; y++)
        for (int x = 0; x < 18 * s; x++) {
            int X = x0 + x, Y = y0 + y, gx = x / s, gy = y / s;
            if (X < 0 || Y < 0 || X >= w || Y >= h) continue;
            uint32_t c = 0xff8b8b8bu;
            if ((gx == 0 && gy < 17) || (gy == 0 && gx < 17)) c = 0xff373737u;
            else if ((gx == 17 && gy > 0) || (gy == 17 && gx > 0)) c = 0xffffffffu;
            px[(size_t)Y * w + X] = c;
        }
}

/* one context at w x h into px (fully drawn: scene, item, HUD) */
static int item_orbit;            /* render item --angle: look from another side */
static float item_oyaw, item_oelev;
static void render_item_ctx(uint32_t *px, int w, int h, int cx, int hud) {
    show.ictx = cx;
    if (cx == CX_GUI) {
        for (size_t i = 0; i < (size_t)w * h; i++) px[i] = 0xffc6c6c6u;
        int big = h * 2 / 3 / 18;
        if (big > 10) big = 10;
        if (big < 2) big = 2;
        int x = 10, yb = h - 10;
        static const int sc[3] = {1, 2, 4};
        for (int i = 0; i < 3; i++) {
            int s = sc[i];
            draw_slot(px, w, h, x, yb - 18 * s, s);
            draw_icon(px, w, h, x + s, yb - 17 * s, s);
            char lb[16];
            snprintf(lb, sizeof lb, "x%d", s);
            draw_text(px, w, h, x, yb - 18 * s - FONT_H - 2, lb, 0x404040);
            x += 18 * s + 12;
        }
        draw_slot(px, w, h, x, yb - 18 * big, big);
        draw_icon(px, w, h, x + big, yb - 17 * big, big);
        char lb[16];
        snprintf(lb, sizeof lb, "x%d", big);
        draw_text(px, w, h, x, yb - 18 * big - FONT_H - 2, lb, 0x404040);
        return;
    }
    scene_rebuild();
    Camera pc = S.cam;
    uint32_t pbg = S.bg;
    S.cam = item_cam;
    if (item_orbit && cx != CX_FPR && cx != CX_FPL) {
        float d = vlen(vsub(item_cam.pos, S.target));
        V3 dir = v3(-sinf(rad(item_oyaw)) * cosf(rad(item_oelev)), sinf(rad(item_oelev)), cosf(rad(item_oyaw)) * cosf(rad(item_oelev)));
        S.cam.pos = vadd(S.target, vscale(dir, d));
        cam_lookat(&S.cam, S.target);
    }
    S.bg = 0xb3cfff;
    uint32_t ptint = S.tint;
    S.tint = 0x91bd59; /* plains grass, like a superflat world */
    Target t;
    if (target_alloc(&t, w, h)) {
        render(&t, cur_tick());
        /* daytime sky: fog colour at the horizon, sky colour above (sampled from the game) */
        View vw;
        cam_basis(&S.cam, &vw.right, &vw.up, &vw.back);
        float f = (h * 0.5f) / tanf(rad(S.cam.fov) * 0.5f);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                size_t k = (size_t)y * w + x;
                if (t.zb[k] > 0) continue;
                V3 d = vnorm(vadd(vadd(vscale(vw.right, x + 0.5f - w * 0.5f), vscale(vw.up, h * 0.5f - y - 0.5f)), vscale(vw.back, -f)));
                float el = asinf(d.y < -1 ? -1 : d.y > 1 ? 1 : d.y) * 180 / (float)M_PI;
                float m = (el - 6) / 30;
                m = m < 0 ? 0 : m > 1 ? 1 : powf(m, 0.7f);
                t.px[k] = lerp_px(0xffb3cfffu, 0xff88b2ffu, m);
            }
        memcpy(px, t.px, sizeof(uint32_t) * (size_t)w * h);
    }
    S.tint = ptint;
    target_free(&t);
    S.cam = pc;
    S.bg = pbg;
    if (hud && (cx == CX_FPR || cx == CX_FPL)) {
        int s = gui_scale_for(w, h);
        int x0 = w / 2 - 91 * s, y0 = h - 22 * s;
        blit_tex(px, w, h, tex_get("minecraft:gui/sprites/hud/hotbar"), x0, y0, s, 0);
        int slot = cx == CX_FPL ? -1 : 0;
        if (slot == 0) {
            draw_icon(px, w, h, x0 + 3 * s, y0 + 3 * s, s);
            blit_tex(px, w, h, tex_get("minecraft:gui/sprites/hud/hotbar_selection"), x0 - s, y0 - s, s, 0);
        } else { /* offhand slot left of the hotbar */
            Tex *oh = tex_get("minecraft:gui/sprites/hud/hotbar_offhand_left");
            int ox = x0 - 29 * s, oy = h - 23 * s;
            blit_tex(px, w, h, oh, ox, oy, s, 0);
            draw_icon(px, w, h, ox + 3 * s, oy + 4 * s, s);
            blit_tex(px, w, h, tex_get("minecraft:gui/sprites/hud/hotbar_selection"), x0 - s, y0 - s, s, 0);
        }
        Tex *ch = tex_get("minecraft:gui/sprites/hud/crosshair");
        blit_tex(px, w, h, ch, (w - 15 * s) / 2, (h - 15 * s) / 2, s, 1);
    }
}

static void render_item(Reply *r, char **a, int n) {
    /* render item PATH NAME[,NAME...] [--contexts a,b|all] [--size WxH] [--no-hud] [--angle YAW,ELEV] */
    char *cs = take_opt(a, &n, "--contexts"), *sz = take_opt(a, &n, "--size"), *ang = take_opt(a, &n, "--angle");
    int nohud = take_flag(a, &n, "--no-hud");
    if (!cs) cs = take_opt(a, &n, "--context");
    if (n != 4 || a[2][0] != '/') ERR("usage: render item PATH NAME[,NAME...] [--contexts all|C1,C2,...] [--size WxH] [--no-hud] [--angle YAW,ELEV]");
    item_orbit = 0;
    if (ang) {
        if (sscanf(ang, "%f,%f", &item_oyaw, &item_oelev) != 2) ERR("--angle YAW,ELEV (degrees; YAW 0 = from the south, as camera orbit)");
        item_orbit = 1;
    }
    int list[NCX], nl = 0;
    if (!cs || !strcmp(cs, "all")) {
        static const int ALL[] = {CX_FPR, CX_FPL, CX_TPR, CX_TPL, CX_GUI, CX_GROUND, CX_FIXED, CX_HEAD};
        for (int i = 0; i < 8; i++) list[nl++] = ALL[i];
    } else {
        char b[512];
        snprintf(b, sizeof b, "%s", cs);
        for (char *t = strtok(b, ","); t; t = strtok(NULL, ",")) {
            int c = cx_parse(t);
            if (c < 0) ERR("unknown context %s (gui firstperson firstperson_lefthand thirdperson thirdperson_lefthand ground fixed head)", t);
            if (nl < NCX) list[nl++] = c;
        }
    }
    char names[32][600];
    int nn = 0;
    {
        char b[4096];
        snprintf(b, sizeof b, "%s", a[3]);
        for (char *t = strtok(b, ","); t && nn < 32; t = strtok(NULL, ",")) {
            RId rid;
            if (rid_parse(t, &rid, NULL)) ERR("bad item id %s", t);
            rid_str(&rid, names[nn++], sizeof names[0]);
        }
    }
    if (!nn) ERR("no item");
    int cells = nl * nn;
    int w = cells == 1 ? 854 : 640, h = cells == 1 ? 480 : 360;
    if (sz && (sscanf(sz, "%dx%d", &w, &h) != 2 || w < 64 || h < 64 || w > 4096 || h > 4096)) ERR("--size WxH (64..4096)");
    __typeof__(show) prev = show;
    Camera pcam = S.cam;
    show.kind = SHOW_ITEM;
    show.nprops = 0;
    /* one item: up to 4 contexts per row; several: a row per item, a column per context */
    int cols = nn == 1 ? (nl < 4 ? nl : 4) : nl, rows = nn == 1 ? (nl + cols - 1) / cols : nn, lab = cells == 1 ? 0 : FONT_H + 6;
    if ((long long)cols * w * rows * (h + lab) > 64LL * 1024 * 1024) { show = prev; ERR("sheet too large: fewer items/contexts or a smaller --size"); }
    Sheet sh;
    if (sheet_new(&sh, cols * w, rows * (h + lab))) { show = prev; ERR("out of memory"); }
    uint32_t *cell = malloc(sizeof(uint32_t) * (size_t)w * h);
    r->has_data = 1;
    for (int k = 0; k < nn; k++) {
        snprintf(show.id, sizeof show.id, "%s", names[k]);
        for (int i = 0; i < nl; i++) {
            render_item_ctx(cell, w, h, list[i], !nohud);
            int idx = k * nl + i, x = (idx % cols) * w, y = (idx / cols) * (h + lab);
            sheet_blit(&sh, cell, w, h, x, y);
            char lb[700];
            snprintf(lb, sizeof lb, nn > 1 ? "%s  %s" : "%.0s%s", names[k], CTXN[list[i]]);
            if (lab) draw_text(sh.px, sh.w, sh.h, x + 4, y + h + 3, lb, 0xd8d8d8);
            show.ictx = list[i];
            scene_rebuild();
            sappend(&r->data, "%s: %s%s%s\n", CTXN[list[i]], scene_desc, scene_note.len ? "; note: " : "", scene_note.len ? scene_note.buf : "");
        }
    }
    free(cell);
    item_orbit = 0;
    show = prev;
    S.cam = pcam;
    scene_rebuild();
    int rc = png_write(a[2], sh.px, sh.w, sh.h, 0);
    free(sh.px);
    if (rc) ERR("cannot write %s", a[2]);
    sappend(&r->line, "ok %s: %d view%s of %s (%dx%d)", a[2], cells, cells == 1 ? "" : "s", nn == 1 ? names[0] : "several items", sh.w, sh.h);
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
    if (!nquad) sappend(&r->line, "; nothing drawn%s%s", scene_note.len ? ": " : "", scene_note.len ? scene_note.buf : "");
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

/* split a command line in place the way a shell would: blanks separate words, '...' is literal,
   "..." and a backslash escape (\" \\ inside double quotes, any character outside), so batch
   lines and scripts can quote --vary 'P=a|b'. -1 unterminated quote, -2 too many words. */
static int shell_split(char *line, char **a, int max) {
    char *rd = line, *w = line;
    int n = 0;
    for (;;) {
        while (*rd == ' ' || *rd == '\t' || *rd == '\r') rd++;
        if (!*rd) return n;
        if (n == max) return -2;
        a[n++] = w;
        char q = 0;
        for (; *rd; rd++) {
            char c = *rd;
            if (q == '\'') { if (c == '\'') q = 0; else *w++ = c; }
            else if (q == '"') {
                if (c == '"') q = 0;
                else if (c == '\\' && (rd[1] == '"' || rd[1] == '\\')) *w++ = *++rd;
                else *w++ = c;
            } else if (c == ' ' || c == '\t' || c == '\r') break;
            else if (c == '\'' || c == '"') q = c;
            else if (c == '\\' && rd[1]) *w++ = *++rd;
            else *w++ = c;
        }
        if (q) return -1;
        int end = !*rd;
        *w++ = 0;
        if (end) return n;
        rd++;
    }
}

/* one argv word as shell_split reads it back: quoted when it holds a quote or a backslash */
static void sappend_word(Str *s, const char *w) {
    if (!strpbrk(w, "'\"\\")) { sappend(s, "%s", w); return; }
    sappend(s, "'");
    for (const char *p = w; *p; p++) {
        if (*p == '\'') sappend(s, "'\\''");
        else sappend(s, "%c", *p);
    }
    sappend(s, "'");
}

static void dispatch(Reply *r, char *line, const char *payload, size_t plen) {
    char *a[512];
    int n = shell_split(line, a, 512);
    if (n == -1) ERR("unterminated quote");
    if (n == -2) ERR("too many arguments");
    if (!n) ERR("empty command");
    watch_poll();
    const char *c = a[0];
    if (!strcmp(c, "ping")) sappend(&r->line, "ok pong");
    else if (!strcmp(c, "camera")) cmd_camera(r, a, n);
    else if (!strcmp(c, "show")) cmd_show(r, a, n);
    else if (!strcmp(c, "texture") && n >= 2 && !strcmp(a[1], "timeline")) texture_timeline(r, a, n);
    else if (!strcmp(c, "texture") && n >= 2 && (!strcmp(a[1], "stats") || !strcmp(a[1], "resize") || !strcmp(a[1], "quantize") || !strcmp(a[1], "palette")))
        cmd_texture_v3(r, a, n);
    else if (!strcmp(c, "texture")) cmd_texture(r, a, n, payload, plen);
    else if (!strcmp(c, "pixel")) cmd_pixel(r, a, n);
    else if (!strcmp(c, "model") && n >= 2 && !strcmp(a[1], "uvpack")) model_uvpack(r, a, n);
    else if (!strcmp(c, "model") && n >= 2 && !strcmp(a[1], "extrude")) model_extrude(r, a, n);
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
    else if (!strcmp(c, "item")) cmd_item(r, a, n);
    else if (!strcmp(c, "render") && n >= 2 && !strcmp(a[1], "states")) render_states(r, a, n);
    else if (!strcmp(c, "render") && n >= 2 && !strcmp(a[1], "ticks")) render_ticks(r, a, n);
    else if (!strcmp(c, "render") && n >= 2 && !strcmp(a[1], "gif")) render_gif(r, a, n);
    else if (!strcmp(c, "render") && n >= 2 && !strcmp(a[1], "item")) render_item(r, a, n);
    else if (!strcmp(c, "render") && n >= 2 && !strcmp(a[1], "entity")) render_entity(r, a, n);
    else if (!strcmp(c, "entity")) cmd_entity(r, a, n, payload, plen);
    else if (!strcmp(c, "render")) cmd_render(r, a, n);
    else if (!strcmp(c, "check")) cmd_check(r, a, n);
    else if (!strcmp(c, "zfight")) cmd_zfight(r, a, n);
    else if (!strcmp(c, "shapes")) cmd_shapes(r, a, n);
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

/* state setup shared by serve and run: options, camera, defaults, the start view */
static int state_init(int argc, char **argv, int *headless, int one_shot, int *first_cmd) {
    S.w = 960; S.h = 720;
    if (first_cmd) *first_cmd = argc;
    for (int i = 0; i < argc; i++) {
        if (!one_shot && !strcmp(argv[i], "--headless")) *headless = 1;
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) {
            if (sscanf(argv[++i], "%dx%d", &S.w, &S.h) != 2 || S.w < 1 || S.h < 1 || S.w > 8192 || S.h > 8192) {
                fprintf(stderr, "cube: --size WxH\n");
                return 2;
            }
        } else if (!strcmp(argv[i], "--project") && i + 1 < argc) set_root(S.project, argv[++i]);
        else if (!strcmp(argv[i], "--assets") && i + 1 < argc) set_root(S.vanilla, argv[++i]);
        else if (one_shot && strncmp(argv[i], "--", 2)) { *first_cmd = i; break; }
        else { fprintf(stderr, "cube: %s: unknown option %s\n", one_shot ? "run" : "serve", argv[i]); return 2; }
    }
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
    return 0;
}

static int serve(int argc, char **argv) {
    int headless = 0;
    int rc0 = state_init(argc, argv, &headless, 0, NULL);
    if (rc0) return rc0;
#ifdef CUBE_NO_SDL
    headless = 1;
#endif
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
    static const char *v[] = {"--light", "--palette-from", "--drop", "--vary", "--cell", "--cols", "--angle", "--from", "--to", "--step", "--ticks", "--context", "--contexts", "--size", "--like", "--name", "--frame", "--frames", "--scale", "--tick", "--x", "--y", "--size", "--project", "--assets", "--display", "--flat", "--model", "--item", "--item-model", "--x0", "--sheet", "--map", "--anim", "--time", "--yaw", "--texture", "--views", "--package", "--dir", "--class", "--part", "--noise", "--seed", "--edge", "--shapes", "--thick", NULL};
    for (int k = 0; v[k]; k++) if (!strcmp(o, v[k])) return 1;
    return 0;
}

/* which positional arguments are local file paths, per command */
static int is_path_arg(int argc, char **argv, int i) {
    const char *c = argv[0], *s = argc > 1 ? argv[1] : "";
    /* map argv index to its positional index, skipping --options and their values */
    int pos = 0;
    for (int k = 0; k <= i; k++) {
        if (!strncmp(argv[k], "--", 2)) { if (k == i) return 0; if (opt_has_value(argv[k])) { k++; if (k == i) return !strcmp(argv[k - 1], "--shapes"); } continue; }
        if (k == i) break;
        pos++;
    }
    i = pos;
    if (!strcmp(c, "render")) return (!strcmp(s, "states") || !strcmp(s, "ticks") || !strcmp(s, "gif") || !strcmp(s, "item") || !strcmp(s, "entity")) ? i == 2 : i == 1;
    if (!strcmp(c, "entity") && !strcmp(s, "map")) return i == 3;
    if (!strcmp(c, "texture") && !strcmp(s, "timeline")) return i == 3;
    if (!strcmp(c, "project") || !strcmp(c, "assets")) return i == 1;
    if (!strcmp(c, "shapes")) return i == 1;
    if (!strcmp(c, "export")) return i == 2 && strncmp(argv[i - 1], "--", 2);
    if (!strcmp(c, "texture") && !strcmp(s, "view")) return i == 3;
    if (!strcmp(c, "scene") && (!strcmp(s, "load") || !strcmp(s, "save"))) return i == 2 && strcmp(argv[2], "-");
    if (!strcmp(c, "texture") && !strcmp(s, "import")) return i == 3 || i == 4;
    return 0;
}

static int needs_stdin(int argc, char **argv) {
    if (argc < 3) return 0;
    if (!strcmp(argv[0], "model") && !strcmp(argv[1], "set")) return 1;
    if (!strcmp(argv[0], "entity") && !strcmp(argv[1], "set")) return 1;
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
        if (i) sappend(&line, " ");
        sappend_word(&line, arg);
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

/* one dispatch in this process: the reply line to stdout (data after it), like batch */
static int run_line(char *line, const char *payload, size_t plen, int quiet_ok) {
    Reply r = {0};
    sputn(&r.line, "", 0);
    sputn(&r.data, "", 0);
    dispatch(&r, line, payload, plen);
    int bad = !strncmp(r.line.buf, "err", 3);
    if (quiet_ok) { Str d = r.data; print_reply(&r.line, &d); }
    else {
        puts(r.line.buf);
        if (r.data.len) fwrite(r.data.buf, 1, r.data.len, stdout);
    }
    fflush(stdout);
    sfree(&r.line); sfree(&r.data);
    return bad;
}

/* cube run [--project DIR] [--assets DIR] [--size WxH] [COMMAND ...]: no server, no socket. With a
   command, runs it (stdin is its payload where it takes one) and prints like the client; without,
   runs stdin lines like batch. For sandboxes and scripts that can't keep a server running. */
static int run_local(int argc, char **argv) {
    int headless = 1, first = argc;
    int rc0 = state_init(argc, argv, &headless, 1, &first);
    if (rc0) return rc0;
    signal(SIGPIPE, SIG_IGN);
    argc -= first; argv += first;
    if (argc > 0) {
        Str line = {0};
        sputn(&line, "", 0);
        int pay = needs_stdin(argc, argv);
        if (pay && !strcmp(argv[argc - 1], "-")) argc--;
        for (int i = 0; i < argc; i++) {
            if (strpbrk(argv[i], " \t\r\n") || !*argv[i]) { fprintf(stderr, "cube: arguments may not be empty or contain whitespace\n"); return 2; }
            if (i) sappend(&line, " ");
            sappend_word(&line, argv[i]);
        }
        Str payload = {0};
        sputn(&payload, "", 0);
        if (pay) {
            char buf[65536];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, stdin)) > 0) sputn(&payload, buf, n);
        }
        return run_line(line.buf, pay ? payload.buf : NULL, payload.len, 1);
    }
    char *ln = NULL;
    size_t cap = 0;
    ssize_t n;
    int rc = 0;
    while (!S.quit && (n = getline(&ln, &cap, stdin)) > 0) {
        while (n && (ln[n - 1] == '\n' || ln[n - 1] == '\r')) ln[--n] = 0;
        char *p = ln;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') continue;
        if (run_line(p, NULL, 0, 0)) rc = 1;
    }
    free(ln);
    return rc;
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

/* vanilla entity models live in code: run EntityDump (compiled in) on the client jar with java */
static int entity_dump(const char *ver, const char *jar, const char *out, const char *tmp) {
    const char *home = getenv("HOME");
    /* a java that runs: $CUBE_JAVA, $JAVA_HOME, PATH, then the launchers' bundled runtimes (newest name first) */
    List cand = {0};
    char b[PATH_MAX];
    if (getenv("CUBE_JAVA")) list_add(&cand, getenv("CUBE_JAVA"));
    if (getenv("JAVA_HOME")) { snprintf(b, sizeof b, "%s/bin/java", getenv("JAVA_HOME")); list_add(&cand, b); }
    list_add(&cand, "java");
    const char *rts[] = {"%s/Library/Application Support/PrismLauncher/java", "%s/.local/share/PrismLauncher/java",
                         "%s/Library/Application Support/minecraft/runtime", "%s/.minecraft/runtime"};
    for (size_t k = 0; k < sizeof rts / sizeof *rts; k++) {
        char base[PATH_MAX];
        snprintf(base, sizeof base, rts[k], home);
        List found = {0};
        walk(base, "", "", &found);
        qsort(found.v, (size_t)found.n, sizeof(char *), strp_cmp);
        for (int i = found.n - 1; i >= 0; i--) {
            size_t l = strlen(found.v[i]);
            if (l >= 9 && !strcmp(found.v[i] + l - 9, "/bin/java")) { snprintf(b, sizeof b, "%s/%s", base, found.v[i]); list_add(&cand, b); }
        }
        list_free(&found);
    }
    /* the newest that runs (the game's classes need the Java it was built for) */
    char java[PATH_MAX] = "";
    int best = 0;
    for (int i = 0; i < cand.n; i++) {
        char cmd[PATH_MAX + 64], line[512];
        snprintf(cmd, sizeof cmd, "'%s' -version 2>&1", cand.v[i]);
        FILE *pf = popen(cmd, "r");
        int major = 0;
        while (pf && fgets(line, sizeof line, pf)) {
            char *v = strstr(line, "version \"");
            if (v && !major) { major = atoi(v + 9); if (major == 1) major = atoi(v + 11); }
        }
        if (pf && pclose(pf) != 0) major = 0;
        if (major > best) { best = major; snprintf(java, sizeof java, "%s", cand.v[i]); }
    }
    list_free(&cand);
    if (!java[0]) { fprintf(stderr, "cube: no working java (PATH, $JAVA_HOME, $CUBE_JAVA, Prism runtimes): vanilla entity models skipped\n"); return 1; }
    fprintf(stderr, "cube: java %d: %s\n", best, java);
    char vj[PATH_MAX], dir[PATH_MAX], src[PATH_MAX], ents[PATH_MAX], texs_[PATH_MAX];
    snprintf(vj, sizeof vj, "%s/.gradle/caches/fabric-loom/%s/mojang_minecraft_info.json", home, ver);
    if (access(vj, R_OK)) {
        J *man, *v;
        char mp[PATH_MAX];
        snprintf(mp, sizeof mp, "%s.manifest.json", tmp);
        snprintf(vj, sizeof vj, "%s.version.json", tmp);
        if (fetch_json("https://piston-meta.mojang.com/mc/game/version_manifest_v2.json", mp, &man)) return 1;
        const char *vurl = NULL;
        J *vs = jget(man, "versions");
        for (int i = 0; vs && i < vs->n; i++)
            if (jstr(jget(vs->items[i], "id")) && !strcmp(jstr(jget(vs->items[i], "id")), ver)) vurl = jstr(jget(vs->items[i], "url"));
        int rc = !vurl || fetch_json(vurl, vj, &v);
        unlink(mp);
        json_free(man);
        if (rc) { fprintf(stderr, "cube: no version file for %s: vanilla entity models skipped\n", ver); return 1; }
        json_free(v);
    }
    snprintf(dir, sizeof dir, "%s.dump", tmp);
    snprintf(src, sizeof src, "%s/EntityDump.java", dir);
    snprintf(ents, sizeof ents, "%s/assets/minecraft/cube/entity", out);
    snprintf(texs_, sizeof texs_, "%s/assets/minecraft/textures", out);
    if (mkdirs_for(src) || write_file(src, ENTITYDUMP_JAVA, strlen(ENTITYDUMP_JAVA))) { fprintf(stderr, "cube: cannot write %s\n", src); return 1; }
    fprintf(stderr, "cube: dumping vanilla entity models with java\n");
    char *cv[] = {java, src, (char *)jar, vj, ents, texs_, NULL};
    char cwd[PATH_MAX];
    int back = getcwd(cwd, sizeof cwd) != NULL;
    if (chdir(dir)) back = 0; /* the game's logging writes logs/ into the working directory */
    int rc = run(cv);
    if (back && chdir(cwd)) perror("cube: chdir");
    char lg[PATH_MAX];
    snprintf(lg, sizeof lg, "%s/logs/latest.log", dir); unlink(lg);
    snprintf(lg, sizeof lg, "%s/logs", dir);
    DIR *ld = opendir(lg);
    struct dirent *le;
    while (ld && (le = readdir(ld))) if (le->d_name[0] != '.') { char f[PATH_MAX]; snprintf(f, sizeof f, "%s/%s", lg, le->d_name); unlink(f); }
    if (ld) closedir(ld);
    rmdir(lg);
    unlink(src); rmdir(dir);
    if (strstr(vj, ".version.json")) unlink(vj);
    if (rc) fprintf(stderr, "cube: entity dump failed (%d)\n", rc);
    return rc;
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
    if (rc) { unlink(dl); fprintf(stderr, "cube: unzip failed (%d)\n", rc); return 1; }
    entity_dump(ver, jar, out, tmp);
    unlink(dl);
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
        "  run [--project DIR] [--assets DIR] [--size WxH] [COMMAND ...]   no server: runs one command\n"
        "      (stdin is its payload) or, without one, stdin lines like batch, in this process. For\n"
        "      sandboxes and scripts: printf 'show block ns:x\\nrender v.png 800 600\\n' | cube run --project DIR\n"
        "\n"
        "View:\n"
        "  show                              what is shown (+ notes on missing things)\n"
        "  show block NAME [PROP=VAL ...]    via its blockstate: show block oak_stairs facing=east,shape=outer_left\n"
        "  show model ID [--x DEG --y DEG]   one model, optionally rotated like a variant\n"
        "  show item NAME [--context C] [--left]   via items/NAME.json; C (gui, firstperson|fp,\n"
        "                                    thirdperson|tp, ground, fixed|frame, head, on_shelf)\n"
        "                                    shows it where players see it; without C, the bare model\n"
        "  show entity ID [--anim A,B] [--yaw DEG] [--time S] [--texture TEX] [--player]\n"
        "                                    an entity standing on the grid (--player: Steve beside it)\n"
        "  render PATH [W H] [--tick T]      write the view as PNG (T = game ticks, 20/s)\n"
        "  anim [play|pause|tick T|speed X]  animation clock\n"
        "  render states PATH NAME [PROP=VAL ...] [--vary P1,P2 | --vary P=a|b,...] [--cell PX]\n"
        "         [--cols N] [--angle YAW,ELEV]   every blockstate configuration in one labelled\n"
        "      grid; the reply maps cell numbers to states and flags states that draw nothing.\n"
        "      Varies every property not fixed (max 256 states); --vary picks which, P=a|b sets\n"
        "      the values (quote the |); multipart domains come from the conditions (plus\n"
        "      the other boolean, \"none\" sides, integer gaps, and one below the lowest\n"
        "      integer when a part draws without naming it, like notices=0)\n"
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
        "  light fog COLOR START END | light fog on|off   distance fog like a dimension's\n"
        "      fog_color / fog_start_distance / fog_end_distance (blocks from the eye)\n"
        "\n"
        "Scenes (several blocks; your block next to vanilla ones, rooms, tiling checks):\n"
        "  scene add X Y Z block NAME [PROP=VAL ...] [--light N]   block coordinates; replaces\n"
        "  scene add X Y Z model ID [--x DEG --y DEG] [--light N]\n"
        "  scene fill X1 Y1 Z1 X2 Y2 Z2 block NAME ... | model ID ...\n"
        "  scene remove X Y Z [X2 Y2 Z2] | scene clear | scene list | show scene\n"
        "  scene save PATH | scene load PATH | scene load - < lines (\"add ...\", \"fill ...\")\n"
        "  scene entity X Y Z ID [--yaw DEG] [--anim A,B] [--time S] [--texture TEX]   an entity standing\n"
        "      in block cell X Y Z (decimals move it); --yaw like the game's: 0 faces south (+z), 90 west,\n"
        "      180 north, -90 east; lit by the block light at its eyes (entity info: eyes)\n"
        "  scene entity remove N | scene entity clear\n"
        "  scene commands [--drop PROP,...]  in-game /setblock lines (relative ~X ~Y ~Z); --drop leaves out\n"
        "                                    properties the game computes itself (connections)\n"
        "      Faces with a cullface touching an opaque full block are dropped, like the game.\n"
        "      Weighted random variants are mixed by position (a single show block shows the first).\n"
        "      --light N: block light the placement emits (Java luminance; not in model files)\n"
        "\n"
        "Entities (assets/NS/cube/entity/NAME.json: box models rigged like the game's Java models;\n"
        "  vanilla mobs come from `cube assets fetch` (needs java), e.g. minecraft:zombie, warden):\n"
        "  entity list [FILTER] | entity get ID | entity info ID   parts tree, size in blocks, animations\n"
        "  entity new ID [--texture TEX]     a placeholder to edit | entity set ID < entity.json | entity delete ID\n"
        "      { \"texture\": \"ns:entity/x\", \"texture_size\": [64, 64], \"glow\": \"ns:entity/x_eyes\" (full-bright\n"
        "        layer, like spider eyes), \"hitbox\": [w, h], \"shadow\": r, \"scale\": s, \"translucent\": false,\n"
        "        \"parts\": {NAME: {\"pivot\": [x,y,z], \"rotation\": [deg], \"scale\": [1,1,1],\n"
        "          \"cubes\": [{\"uv\": [u,v], \"from\": [x,y,z], \"size\": [w,h,d], \"inflate\": g, \"mirror\": true}],\n"
        "          \"children\": {...}}},\n"
        "        \"animations\": {NAME: {\"length\": s, \"loop\": true, \"bones\": {PART: {\"rotation\"|\"position\"|\"scale\":\n"
        "          [[t, [x,y,z]], [t, [x,y,z], \"catmullrom\"], ...]}}}} }\n"
        "      The game's model space: pixels, y DOWN, ground at y 24, front -z, +x = the creature's left.\n"
        "      A part's cubes are relative to its pivot; children to the parent's. Keyframes are what\n"
        "      the Java writes: rotation degrees, position pixels with +y UP (posVec), scale factors.\n"
        "      A bone named \"root\" moves the whole model\n"
        "  entity size ID [--anim A[,B]] [--from S] [--to S] [--step S]   extent at each time of an animation:\n"
        "      wide/tall/long, footprint, reach (fits a circle 2x reach across at any yaw), lowest point\n"
        "  entity seam ID FROM TO            does TO start on the pose FROM ends on (rest = no animation);\n"
        "      a looping FROM also reports the worst jump when left mid-cycle\n"
        "  entity mirror ID SRC DST [--force]   DST = SRC with left and right swapped (bones, x, yaw, roll)\n"
        "  entity uvpack ID [--size WxH] [--map PATH] [--no-share]   box-UV layout for every cube\n"
        "      (keeps painted pixels; mirrored left/right twins share), sets texture_size, makes the PNG\n"
        "  entity faces ID [--part NAME]     each face's rectangle on the sheet, named for the creature\n"
        "      (top bottom front back left right), to paint by script\n"
        "  entity map ID PATH                the sheet enlarged with every face outlined and named\n"
        "  entity paint ID PART[/CUBE][:FACES] COLOR [COLOR2] [--noise F] [--edge COLOR] [--seed N]\n"
        "      fill faces (PART * = all; FACES top+front, sides, ...); COLOR2 speckles a share F\n"
        "  render entity PATH ID[@ANIM[+ANIM]][,ID...] [--anim A,B] [--time S] [--views scale,front,three,side,back,\n"
        "         top,below] [--cell PX] [--lit]   a turnaround sheet, a row per entity; scale = beside\n"
        "      the player with the 1-block grid; the reply gives the size in blocks (posed, when animated);\n"
        "      --lit keeps the scene's background and fog and lights the mob as under a light (level 15)\n"
        "  entity export ID --package PKG --dir JAVA_SRC [--class NAME]   the Java model (LayerDefinition,\n"
        "      parts, setupAnim with head look), an AnimationDefinition class (26.x API) and a render state\n"
        "      with an AnimationState per animation: setupAnim plays each while its state runs; walk follows\n"
        "      the walk cycle\n"
        "  render ticks / render gif animate shown entities, framed on every pose the animation reaches;\n"
        "      anim tick T poses them. camera lookat X Y Z also re-centres later camera orbit/frame\n"
        "\n"
        "Items (items/NAME.json + models/item/; `cube style` has the sprite rules):\n"
        "  item presets                      how items are held: generated, handheld, rod, mace, bow,\n"
        "                                    crossbow, horn, brush, block, spyglass, trident, pistol, rifle\n"
        "  item new ID flat [TEXTURE ...] [--display PRESET]   a textured item: 16x16 sprites\n"
        "      (layer0, layer1, ...; default NS:item/NAME) extruded 1 px like vanilla; a missing\n"
        "      sprite is created blank to paint. Default preset generated\n"
        "  item new ID model MODEL [--flat TEXTURE] [--display PRESET]   a 3D item (write MODEL\n"
        "      first with model set); --flat: the sprite in the inventory, on the ground and in\n"
        "      frames, the 3D model only when held or worn (like the spyglass and trident)\n"
        "  item block NAME block [--model MODEL] | item block NAME flat [TEXTURE]\n"
        "      a block's item: its block model (fences: their inventory model) or a sprite (doors)\n"
        "  item display ID PRESET            switch how it is held\n"
        "  item display ID CONTEXT [rotation=X,Y,Z] [translation=X,Y,Z] [scale=S|X,Y,Z]\n"
        "      edit one context in the model that context draws (translation in pixels, clamped\n"
        "      to 80; scale to 4). The game mirrors lefthand slots (translation x, rotation y, z\n"
        "      negated), so an item that must point forward in both hands needs its own values\n"
        "  item get ID                       per context: models drawn, display values, gui_light\n"
        "  render item PATH NAME[,NAME...] [--contexts all|C,...] [--size WxH] [--no-hud] [--angle YAW,ELEV]\n"
        "      the item where\n"
        "      players see it: first person with the hotbar, third person on a player, inventory\n"
        "      slots (x1 x2 x4 x10), on the ground, in a frame, on the head. Checked against the\n"
        "      26.3 game: first person, inventory, frame, ground and third person match it\n"
        "      (first person uses the hand fov 70 whatever the player's fov setting). Several items:\n"
        "      a row each (compare yours with vanilla ones). --angle views the non-first-person\n"
        "      contexts from another side (90,10: third person from the player's right)\n"
        "\n"
        "Style (cube style: how vanilla textures look, as rules and numbers):\n"
        "  lint [--all]                      texel density of every face + texture style, for\n"
        "                                    what is shown (project parts; --all adds vanilla)\n"
        "  lint model ID | lint block NAME [PROPS] | lint texture ID ... | lint project [NS]\n"
        "  texture stats ID                  style numbers vs vanilla + nearest vanilla textures\n"
        "  texture resize ID W H             per frame (box filter down, nearest up)\n"
        "  texture quantize ID N [--palette-from TEX]   N colours (median cut), or N picked\n"
        "                                    from another texture's colours\n"
        "  texture palette ID ...            colours as ramps by hue, dark to light, with counts;\n"
        "                                    (o) = mostly on the outline. Borrow a vanilla item's ramp\n"
        "\n"
        "Check (the strict pass before handing over):\n"
        "  check [NS ...] [--vanilla] [--shapes FILE]   every project model, blockstate, item, texture and\n"
        "      .mcmeta the way the game reads them: parse errors, missing parents/models/textures,\n"
        "      textures outside the block/item atlases, undefined #slots, bad ranges/rotations/\n"
        "      directions, unknown or ignored keys (\"shade\"), uvs past the texture edge, blockstate\n"
        "      combinations without a variant, missing items/ files and lang names, bad animation\n"
        "      frames, stretched texels (a face's uv out of its proportions by 1.55x or more),\n"
        "      z-fighting (faces in one plane, facing the same way, that paint different\n"
        "      texels where both show: every variant and multipart combination); notes unused\n"
        "      textures and models. Vanilla checks clean (--vanilla). --shapes adds the hitbox audit.\n"
        "  shapes FILE [NS ...] [--thick N]  hitboxes vs models: FILE has one JSON line per block state,\n"
        "      dumped by the game (the mod's job: cube can't know code shapes), boxes in px:\n"
        "        {\"block\":\"ns:id\",\"state\":\"k=v,...\",\"collision\":[[x0,y0,z0,x1,y1,z1],...],\n"
        "         \"outline\":[...],\"render\":\"model|invisible\",\"walk_through\":false,\"solid_by_design\":false}\n"
        "      walk_through / solid_by_design: the opt-outs for walk into / invisible wall, from tags the\n"
        "      optional first line names: {\"walk_through_tag\":\"ns:tag\",\"solid_by_design_tag\":\"ns:tag\"}.\n"
        "      Each state's model is built and compared on a 1 px grid: walk into (a part N px thick,\n"
        "      default 4, with no collision), invisible wall (collision 2+ px from anything drawn,\n"
        "      below the block's top, not under a drawn part),\n"
        "      outline missing the model or covering nothing (notes; warnings past half).\n"
        "      Vanilla 26.3 is clean (its deliberate cases, powder snow to potted plants, are listed in\n"
        "      cube.c HB_VANILLA_PASS); --thick 3 or 2 lists thinner parts for a closer look\n"
        "  zfight [--between]                the flickering face pairs of what is shown (block, model or\n"
        "      scene), where they fight in block pixels; --between: only pairs from different\n"
        "      placements (seams between blocks). show/scene reports count them.\n"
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
        "  model uvpack ID [TEXTURE] [--size N] [--map PATH]   give every face of the model its\n"
        "      own region of one sheet (default NS:PATH_sheet) at 16 px per block, keeping how each\n"
        "      face looked; lists each face's region (x y w h) to paint by script; --map writes the\n"
        "      layout enlarged, faces labelled element number + d/u/n/s/w/e\n"
        "  model extrude ID SPRITE[:DEPTH] [SPRITE2:DEPTH2 ...] [--x0 X] [--sheet TEXTURE]   a 3D\n"
        "      model from side-profile sprites (16 tall; 16, 32 or 48 wide, x0 0/-8/-16): opaque\n"
        "      pixels become boxes DEPTH px thick (default 2) centred on z 8, facing south; the\n"
        "      south/north faces show the sprite, edges go on a packed sheet (NS:PATH_sides) in the\n"
        "      edge pixels' colours, ready to paint. Thicker layers (a cylinder, a magazine) go on\n"
        "      their own sprite. Matches the item's icon exactly; the gun presets expect this pose\n"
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
        "  export MODEL_ID [DIR] --item block|flat[:TEXTURE]|none [--item-model M] [--like VANILLA_BLOCK]\n"
        "         [--name BLOCK]\n"
        "      writes assets/NS/blockstates/BLOCK.json and assets/NS/items/BLOCK.json (DIR\n"
        "      defaults to the project; with a DIR the model, project parents and textures\n"
        "      are copied too). --like oak_stairs copies that blockstate and creates our\n"
        "      inner/outer/... models from the vanilla ones with our textures (and its item, so\n"
        "      --like oak_fence gets the fence's inventory model). --item is required: the\n"
        "      block model, a flat 16x16 sprite (default NS:item/BLOCK), or no item.\n"
        "  batch                             stdin lines are commands; one reply each (quoted\n"
        "                                    like a shell: 'P=a|b' or \"P=a|b\")\n"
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
        "Items (textures/item sprites; numbers from vanilla's 823 16x16 item sprites):\n"
        "\n"
        "1. 16x16, always; alpha only 0 or 255 (vanilla has no half-transparent item pixel).\n"
        "   The game extrudes the sprite 1 px deep; every opaque edge becomes a side face.\n"
        "2. A dark outline: 93% (median) of silhouette pixels are darker than the pixel just\n"
        "   inside. It is the same hue as the fill (94%), about 0.6x its lightness, almost\n"
        "   never black (1%). Inner outlines separate parts (blade from guard, wood from metal).\n"
        "3. Lit from the top left: lighter pixels on top-left edges, darker bottom-right\n"
        "   (sword blades, ingots, gems). Highlights are 1-3 single pixels, often white-ish.\n"
        "4. Few colours: median 10 (p5..p95: 5..18), one short ramp per material.\n"
        "   Reuse vanilla's ramps: `texture palette minecraft:item/iron_ingot` and then\n"
        "   `texture quantize ID N --palette-from minecraft:item/iron_ingot`. Ramps worth\n"
        "   borrowing: iron_ingot (steel, guns), netherite_ingot (dark metal), gold_ingot,\n"
        "   copper_ingot, stick and wooden_sword (wood handles, stocks), leather, string,\n"
        "   flint, coal, diamond, emerald, redstone, amethyst_shard, blaze_rod.\n"
        "5. The silhouette fills about half the sheet (median 132 of 256 pixels opaque) and\n"
        "   reads at 16 px: one clear shape, details of 1-2 px, no text.\n"
        "6. Long things lie diagonally (tip to the top right) for tools and weapons that the\n"
        "   handheld preset holds; guns for the pistol/rifle presets point right, horizontal.\n"
        "7. In first person every vanilla item runs off the bottom edge of the screen (no arm\n"
        "   is drawn; the edge hides where the hand would be). Keep the held part (grip,\n"
        "   handle, stock) off screen; render item reports it and check warns.\n"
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
    if (!strcmp(argv[i], "run")) return run_local(argc - i - 1, argv + i + 1);
    if (!strcmp(argv[i], "help")) { usage(stdout); return 0; }
    if (!strcmp(argv[i], "style")) { style_guide(); return 0; }
    if (!strcmp(argv[i], "brief")) { fputs(BRIEF_TEXT, stdout); return 0; }
    if (!strcmp(argv[i], "assets") && i + 1 < argc && !strcmp(argv[i + 1], "fetch")) return assets_fetch(argc - i - 2, argv + i + 2);
    return client(argc - i, argv + i);
}
