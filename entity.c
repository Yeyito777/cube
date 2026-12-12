/* Entities: box models rigged the way the game builds them in code
   (LayerDefinition / PartDefinition / CubeListBuilder / PartPose), posed and
   animated like ModelPart + KeyframeAnimation, drawn like LivingEntityRenderer.
   Included by cube.c (shares its statics).

   File: ROOT/assets/NS/cube/entity/NAME.json (cube's own format; `entity export`
   turns it into the Java the game needs). Coordinates are the game's model space:
   pixels, y DOWN, the ground at y 24, the front facing -z, +x = the creature's left. */

#define EK_BODY 1
#define EK_GLOW 2
#define EK_SHADOW 3

typedef struct { float from[3], size[3], grow[3]; float u, v, us, vs; int mirror, faces; int part; } ECube;
typedef struct { char name[64]; int parent, depth; float pivot[3], rot[3], scale[3]; int c0, nc; } EPart;
typedef struct { float t, post[3], pre[3]; int cat; } EKey;
typedef struct { int part, target; int k0, nk; } EChan; /* target 0 position, 1 rotation, 2 scale */
typedef struct { char name[64]; float len; int loop; int ch0, nch; } EAnim;
typedef struct {
    char id[300], file[PATH_MAX];
    int src;
    char tex[300], glow[300];
    int tw, th, translucent;
    float scale, shadow, hit_w, hit_h, eye;
    int has_hit;
    EPart *p; int np;
    ECube *c; int nc;
    EKey *k; int nk;
    EChan *ch; int nch;
    EAnim *a; int na;
    Str warn;
    char err[400];
} EModel;

static void emodel_free(EModel *m) {
    free(m->p); free(m->c); free(m->k); free(m->ch); free(m->a); sfree(&m->warn);
    memset(m, 0, sizeof *m);
}

#define EGROW(arr, n) do { if (((n) & ((n) - 1)) == 0) arr = realloc(arr, sizeof(*arr) * (size_t)((n) ? (n) * 2 : 1)); } while (0)

static void ewarn(EModel *m, const char *fmt, ...) {
    va_list ap;
    char b[600];
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    sappend(&m->warn, "%s\n", b);
}

static int jvec(const J *j, float *out, int n, float def) {
    for (int i = 0; i < n; i++) out[i] = def;
    if (!j) return 0;
    if (j->t == J_NUM) { for (int i = 0; i < n; i++) out[i] = (float)j->num; return 0; }
    if (j->t != J_ARR || j->n != n) return -1;
    for (int i = 0; i < n; i++) {
        if (!j->items[i] || j->items[i]->t != J_NUM) return -1;
        out[i] = (float)j->items[i]->num;
    }
    return 0;
}

static const char *const EPART_KEYS[] = {"pivot", "rotation", "scale", "cubes", "children", NULL};
static const char *const ECUBE_KEYS[] = {"uv", "from", "size", "inflate", "mirror", "uv_scale", "faces", "name", NULL};
static const char *const EMODEL_KEYS[] = {"texture", "texture_size", "glow", "translucent", "scale", "shadow", "hitbox", "eye_height", "parts", "animations", "layer", NULL};

static int ent_find_part(const EModel *m, const char *name) {
    for (int i = 0; i < m->np; i++) if (!strcmp(m->p[i].name, name)) return i;
    return -1;
}

static int ent_parse_part(EModel *m, const char *name, const J *pj, int parent, int depth) {
    if (!pj || pj->t != J_OBJ) { snprintf(m->err, sizeof m->err, "part %s: not an object", name); return -1; }
    if (strlen(name) >= 64) { snprintf(m->err, sizeof m->err, "part name too long: %s", name); return -1; }
    if (ent_find_part(m, name) >= 0 && strcmp(name, "root")) ewarn(m, "part name %s used twice: animations reach only one of them", name);
    for (int i = 0; i < pj->n; i++) if (!key_in(pj->keys[i], EPART_KEYS)) ewarn(m, "part %s: unknown key \"%s\" (ignored)", name, pj->keys[i]);
    EGROW(m->p, m->np);
    int pi = m->np++;
    EPart *p = &m->p[pi];
    memset(p, 0, sizeof *p);
    snprintf(p->name, sizeof p->name, "%s", name);
    p->parent = parent;
    p->depth = depth;
    if (jvec(jget(pj, "pivot"), p->pivot, 3, 0) || jvec(jget(pj, "rotation"), p->rot, 3, 0) || jvec(jget(pj, "scale"), p->scale, 3, 1)) {
        snprintf(m->err, sizeof m->err, "part %s: pivot/rotation/scale must be [x, y, z]", name);
        return -1;
    }
    J *cs = jget(pj, "cubes");
    p->c0 = m->nc;
    if (cs && cs->t != J_ARR) { snprintf(m->err, sizeof m->err, "part %s: cubes must be a list", name); return -1; }
    for (int i = 0; cs && i < cs->n; i++) {
        J *cj = cs->items[i];
        if (!cj || cj->t != J_OBJ) { snprintf(m->err, sizeof m->err, "part %s cube %d: not an object", name, i); return -1; }
        for (int k = 0; k < cj->n; k++) if (!key_in(cj->keys[k], ECUBE_KEYS)) ewarn(m, "part %s cube %d: unknown key \"%s\" (ignored)", name, i, cj->keys[k]);
        EGROW(m->c, m->nc);
        ECube *c = &m->c[m->nc++];
        memset(c, 0, sizeof *c);
        c->part = pi;
        float uv[2], us[2];
        if (jvec(jget(cj, "from"), c->from, 3, 0) || jvec(jget(cj, "size"), c->size, 3, 0) || !jget(cj, "from") || !jget(cj, "size")) {
            snprintf(m->err, sizeof m->err, "part %s cube %d: needs \"from\": [x, y, z] and \"size\": [w, h, d]", name, i);
            return -1;
        }
        if (jvec(jget(cj, "uv"), uv, 2, 0) || jvec(jget(cj, "uv_scale"), us, 2, 1)) { snprintf(m->err, sizeof m->err, "part %s cube %d: uv is [u, v]", name, i); return -1; }
        if (jvec(jget(cj, "inflate"), c->grow, 3, 0)) { snprintf(m->err, sizeof m->err, "part %s cube %d: inflate is a number or [x, y, z]", name, i); return -1; }
        c->u = uv[0]; c->v = uv[1]; c->us = us[0]; c->vs = us[1];
        c->mirror = jbool(jget(cj, "mirror"), 0);
        for (int k = 0; k < 3; k++) if (c->size[k] < 0) { snprintf(m->err, sizeof m->err, "part %s cube %d: negative size", name, i); return -1; }
        J *fs = jget(cj, "faces");
        if (!fs) c->faces = 63;
        else {
            if (fs->t != J_ARR) { snprintf(m->err, sizeof m->err, "part %s cube %d: faces is a list of directions", name, i); return -1; }
            for (int k = 0; k < fs->n; k++) {
                const char *s = jstr(fs->items[k]);
                int d = -1;
                for (int q = 0; q < 6 && s; q++) if (!strcmp(s, DIRN[q])) d = q;
                if (d < 0) { snprintf(m->err, sizeof m->err, "part %s cube %d: faces are down up north south west east (the game's model directions)", name, i); return -1; }
                c->faces |= 1 << d;
            }
        }
    }
    m->p[pi].nc = m->nc - m->p[pi].c0;
    J *ch = jget(pj, "children");
    if (ch && ch->t != J_OBJ) { snprintf(m->err, sizeof m->err, "part %s: children is an object of NAME: part", name); return -1; }
    for (int i = 0; ch && i < ch->n; i++)
        if (ent_parse_part(m, ch->keys[i], ch->items[i], pi, depth + 1)) return -1;
    return 0;
}

static int ent_parse_key(EModel *m, const J *kj, EKey *k, const char *where) {
    memset(k, 0, sizeof *k);
    if (kj && kj->t == J_ARR && kj->n >= 2) {
        J *t = kj->items[0];
        if (!t || t->t != J_NUM || jvec(kj->items[1], k->post, 3, 0)) goto bad;
        k->t = (float)t->num;
        memcpy(k->pre, k->post, sizeof k->pre);
        for (int i = 2; i < kj->n; i++) {
            const char *s = jstr(kj->items[i]);
            if (s && !strcmp(s, "catmullrom")) k->cat = 1;
            else if (s && !strcmp(s, "linear")) k->cat = 0;
            else if (kj->items[i]->t == J_ARR && !jvec(kj->items[i], k->pre, 3, 0)) ;
            else goto bad;
        }
        return 0;
    }
    if (kj && kj->t == J_OBJ) {
        J *t = jget(kj, "t");
        if (!t || t->t != J_NUM || jvec(jget(kj, "v"), k->post, 3, 0) || !jget(kj, "v")) goto bad;
        k->t = (float)t->num;
        memcpy(k->pre, k->post, sizeof k->pre);
        if (jget(kj, "pre") && jvec(jget(kj, "pre"), k->pre, 3, 0)) goto bad;
        const char *s = jstr(jget(kj, "interp"));
        k->cat = s && !strcmp(s, "catmullrom");
        return 0;
    }
bad:
    snprintf(m->err, sizeof m->err, "%s: a keyframe is [seconds, [x, y, z]] with optional \"linear\"|\"catmullrom\" and a [x, y, z] value arriving from before", where);
    return -1;
}

static int ent_parse(EModel *m, const J *j) {
    for (int i = 0; i < j->n; i++) if (!key_in(j->keys[i], EMODEL_KEYS)) ewarn(m, "unknown key \"%s\" (ignored)", j->keys[i]);
    const char *t = jstr(jget(j, "texture")), *g = jstr(jget(j, "glow"));
    if (t) snprintf(m->tex, sizeof m->tex, "%s", t);
    if (g) snprintf(m->glow, sizeof m->glow, "%s", g);
    float ts[2] = {64, 32};
    if (jvec(jget(j, "texture_size"), ts, 2, 64) || ts[0] < 0 || ts[1] < 0) { snprintf(m->err, sizeof m->err, "texture_size is [width, height]"); return -1; }
    if (ts[0] < 1 || ts[1] < 1) { ts[0] = ts[0] < 1 ? 1 : ts[0]; ts[1] = ts[1] < 1 ? 1 : ts[1]; ewarn(m, "texture_size 0: an untextured layer (like the boat's water patch)"); }
    if (!jget(j, "texture_size")) { ts[0] = 64; ts[1] = 32; ewarn(m, "no texture_size: the game's default is 64x32"); }
    m->tw = (int)ts[0]; m->th = (int)ts[1];
    m->translucent = jbool(jget(j, "translucent"), 0);
    m->scale = (float)jnum(jget(j, "scale"), 1);
    m->shadow = (float)jnum(jget(j, "shadow"), 0);
    float hb[2];
    if (jget(j, "hitbox")) {
        if (jvec(jget(j, "hitbox"), hb, 2, 0)) { snprintf(m->err, sizeof m->err, "hitbox is [width, height] in blocks"); return -1; }
        m->hit_w = hb[0]; m->hit_h = hb[1]; m->has_hit = 1;
    }
    /* where the game samples its light (getLightProbePosition = the eyes); LivingEntity default 0.85 x height */
    m->eye = (float)jnum(jget(j, "eye_height"), m->has_hit ? m->hit_h * 0.85f : 1.62f);
    J *ps = jget(j, "parts");
    if (!ps || ps->t != J_OBJ) { snprintf(m->err, sizeof m->err, "needs \"parts\": {NAME: {pivot, rotation, cubes, children}}"); return -1; }
    /* part 0 is the model root itself: animations may target it as "root" (ModelPart.createPartLookup) */
    EGROW(m->p, m->np);
    memset(&m->p[0], 0, sizeof m->p[0]);
    snprintf(m->p[0].name, sizeof m->p[0].name, "root");
    m->p[0].parent = -1; m->p[0].depth = -1;
    m->p[0].scale[0] = m->p[0].scale[1] = m->p[0].scale[2] = 1;
    m->np = 1;
    for (int i = 0; i < ps->n; i++) if (ent_parse_part(m, ps->keys[i], ps->items[i], 0, 0)) return -1;
    J *as = jget(j, "animations");
    if (as && as->t != J_OBJ) { snprintf(m->err, sizeof m->err, "animations is an object of NAME: {length, loop, bones}"); return -1; }
    for (int i = 0; as && i < as->n; i++) {
        J *aj = as->items[i];
        if (!aj || aj->t != J_OBJ) { snprintf(m->err, sizeof m->err, "animation %s: not an object", as->keys[i]); return -1; }
        EGROW(m->a, m->na);
        EAnim *a = &m->a[m->na++];
        memset(a, 0, sizeof *a);
        snprintf(a->name, sizeof a->name, "%s", as->keys[i]);
        a->len = (float)jnum(jget(aj, "length"), 0);
        a->loop = jbool(jget(aj, "loop"), 0);
        if (a->len < 0 || !jget(aj, "length")) { snprintf(m->err, sizeof m->err, "animation %s: \"length\" (seconds) is required, >= 0", a->name); return -1; }
        if (a->len == 0) a->loop = 0;
        for (int k = 0; k < aj->n; k++)
            if (strcmp(aj->keys[k], "length") && strcmp(aj->keys[k], "loop") && strcmp(aj->keys[k], "bones"))
                ewarn(m, "animation %s: unknown key \"%s\" (ignored)", a->name, aj->keys[k]);
        J *bs = jget(aj, "bones");
        a->ch0 = m->nch;
        for (int b = 0; bs && bs->t == J_OBJ && b < bs->n; b++) {
            int part = ent_find_part(m, bs->keys[b]);
            if (part == 0)
                for (int q = 1; q < m->np; q++)
                    if (!strcmp(m->p[q].name, "root")) { ewarn(m, "animation %s: bone root moves the whole model (the game's lookup), not your part named root", a->name); break; }
            if (part < 0) { snprintf(m->err, sizeof m->err, "animation %s: no part named %s (the game throws on this)", a->name, bs->keys[b]); return -1; }
            J *bj = bs->items[b];
            for (int c = 0; bj && bj->t == J_OBJ && c < bj->n; c++) {
                int tg = !strcmp(bj->keys[c], "position") ? 0 : !strcmp(bj->keys[c], "rotation") ? 1 : !strcmp(bj->keys[c], "scale") ? 2 : -1;
                if (tg < 0) { snprintf(m->err, sizeof m->err, "animation %s bone %s: channels are position, rotation, scale", a->name, bs->keys[b]); return -1; }
                J *ks = bj->items[c];
                if (!ks || ks->t != J_ARR || !ks->n) { snprintf(m->err, sizeof m->err, "animation %s bone %s %s: a non-empty list of keyframes", a->name, bs->keys[b], bj->keys[c]); return -1; }
                EGROW(m->ch, m->nch);
                EChan *ch = &m->ch[m->nch++];
                ch->part = part; ch->target = tg; ch->k0 = m->nk; ch->nk = ks->n;
                char where[200];
                snprintf(where, sizeof where, "animation %s bone %s %s", a->name, bs->keys[b], bj->keys[c]);
                for (int q = 0; q < ks->n; q++) {
                    EGROW(m->k, m->nk);
                    if (ent_parse_key(m, ks->items[q], &m->k[m->nk], where)) return -1;
                    EKey *kk = &m->k[m->nk++];
                    if (q && kk->t < m->k[m->nk - 2].t) ewarn(m, "%s: keyframe times go backwards at %g", where, kk->t);
                    if (kk->t > a->len + 1e-4f) ewarn(m, "%s: keyframe at %gs is past the length %gs", where, kk->t, a->len);
                }
            }
        }
        a->nch = m->nch - a->ch0;
        if (!bs) ewarn(m, "animation %s has no bones", a->name);
    }
    return 0;
}

/* a vanilla dump with no texture (older dumps only guessed entity/NAME/...): the texture named
   like the model one or two folders down, e.g. husk -> entity/zombie/husk, stray ->
   entity/skeleton/stray; equipment/ is left out (trader_llama there is the decor layer) */
static int ent_tex_scan(const char *dir, const char *rel, const char *file, int depth, char *best, size_t n) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || (!depth && !strcmp(e->d_name, "equipment"))) continue;
        char sub[PATH_MAX], srel[PATH_MAX], f[PATH_MAX];
        snprintf(sub, sizeof sub, "%s/%s", dir, e->d_name);
        snprintf(srel, sizeof srel, "%s/%s", rel, e->d_name);
        struct stat st;
        if (stat(sub, &st) || !S_ISDIR(st.st_mode)) continue;
        snprintf(f, sizeof f, "%s/%s.png", sub, file);
        if (!access(f, R_OK)) { if (!best[0] || strcmp(srel, best) < 0) snprintf(best, n, "%s", srel); }
        else if (depth < 1) ent_tex_scan(sub, srel, file, depth + 1, best, n);
    }
    closedir(d);
    return best[0] != 0;
}

static void ent_vanilla_tex(const char *name, char *tex, size_t n) {
    if (strchr(name, '/')) return;
    char dir[PATH_MAX], best[PATH_MAX] = "";
    snprintf(dir, sizeof dir, "%s/assets/minecraft/textures/entity", S.vanilla);
    if (ent_tex_scan(dir, "entity", name, 0, best, sizeof best)) snprintf(tex, n, "minecraft:%s/%s", best, name);
}

static int ent_load(const char *id, EModel *m, Stamps *watch) {
    memset(m, 0, sizeof *m);
    RId r;
    if (rid_parse(id, &r, NULL)) { snprintf(m->err, sizeof m->err, "bad id %s", id); return -1; }
    rid_str(&r, m->id, sizeof m->id);
    m->src = res_find("cube/entity", &r, ".json", m->file, sizeof m->file, watch);
    if (!m->src) {
        snprintf(m->err, sizeof m->err, "entity %s not found (assets/%s/cube/entity/%s.json; vanilla ones need `cube assets fetch`)", m->id, r.ns, r.path);
        return -1;
    }
    char e[300];
    J *j = json_load(m->file, e, sizeof e);
    if (!j) { snprintf(m->err, sizeof m->err, "%s: %s", m->file, e); return -1; }
    if (j->t != J_OBJ) { json_free(j); snprintf(m->err, sizeof m->err, "%s: not an object", m->file); return -1; }
    int rc = ent_parse(m, j);
    json_free(j);
    if (!rc && m->src == 2 && !m->tex[0] && !strcmp(r.ns, "minecraft")) ent_vanilla_tex(r.path, m->tex, sizeof m->tex);
    return rc;
}

/* ------------------------------------------------------------ posing */

static void ent_chan_eval(const EModel *m, const EChan *c, float secs, float out[3]) {
    const EKey *k = m->k + c->k0;
    int n = c->nk, idx = n;
    for (int i = 0; i < n; i++) if (secs <= k[i].t) { idx = i; break; } /* Mth.binarySearch */
    int prev = idx - 1 < 0 ? 0 : idx - 1, next = prev + 1 > n - 1 ? n - 1 : prev + 1;
    float a = 0;
    if (next != prev) {
        a = (secs - k[prev].t) / (k[next].t - k[prev].t);
        a = a < 0 ? 0 : a > 1 ? 1 : a;
    }
    if (k[next].cat) {
        const EKey *p0 = &k[prev - 1 < 0 ? 0 : prev - 1], *p1 = &k[prev], *p2 = &k[next], *p3 = &k[next + 1 > n - 1 ? n - 1 : next + 1];
        for (int i = 0; i < 3; i++) {
            float q0 = p0->post[i], q1 = p1->post[i], q2 = p2->post[i], q3 = p3->post[i];
            out[i] = 0.5f * (2 * q1 + (q2 - q0) * a + (2 * q0 - 5 * q1 + 4 * q2 - q3) * a * a + (3 * q1 - q0 - 3 * q2 + q3) * a * a * a);
        }
    } else
        for (int i = 0; i < 3; i++) out[i] = k[prev].post[i] + (k[next].pre[i] - k[prev].post[i]) * a;
}

/* what an entity in view is doing */
typedef struct {
    char id[300];
    float x, y, z, yaw, toff;
    char anims[256]; /* comma list */
    char tex[300];   /* texture override */
} EPlace;

static EPlace *eplaces;
static int neplaces, capeplaces;
static EPlace eshow;        /* SHOW_ENTITY */
static int eshow_player;    /* a player beside the shown entity, for scale */
static int ent_from = -1;   /* quads [ent_from, nquad) are entities */
static double ent_built_tick = -1;
static int ent_anim_any;

/* the loaded models of the current view (reloaded on scene_rebuild) */
static EModel **ecache;
static int necache;
static EModel *ent_get(const char *id) {
    RId rid;
    char key[300];
    if (!rid_parse(id, &rid, NULL)) { rid_str(&rid, key, sizeof key); id = key; }
    for (int i = 0; i < necache; i++) if (!strcmp(ecache[i]->id, id)) return ecache[i];
    ecache = realloc(ecache, sizeof(EModel *) * (size_t)(necache + 1));
    EModel *m = ecache[necache++] = calloc(1, sizeof(EModel));
    if (ent_load(id, m, &scene_watch)) {
        char e[400];
        snprintf(e, sizeof e, "%s", m->err);
        emodel_free(m);
        snprintf(m->id, sizeof m->id, "%s", id);
        snprintf(m->err, sizeof m->err, "%s", e);
    }
    return m;
}
static void ecache_clear(void) {
    for (int i = 0; i < necache; i++) { emodel_free(ecache[i]); free(ecache[i]); }
    necache = 0;
}

/* per-part matrices for a pose: root (world placement) x part chain */
/* per part offsets the named animations add at SECS: pos xyz (px), rot xyz (rad), scale deltas */
static void ent_offsets(const EModel *m, const char *anims, float secs, float (*off)[9]) {
    memset(off, 0, sizeof *off * (size_t)(m->np ? m->np : 1));
    if (anims && *anims) {
        char b[256];
        snprintf(b, sizeof b, "%s", anims);
        for (char *s = strtok(b, ","); s; s = strtok(NULL, ",")) {
            for (int ai = 0; ai < m->na; ai++) {
                const EAnim *a = &m->a[ai];
                if (strcmp(a->name, s)) continue;
                float t = a->loop ? fmodf(secs, a->len) : secs;
                for (int c = 0; c < a->nch; c++) {
                    const EChan *ch = &m->ch[a->ch0 + c];
                    float v[3];
                    ent_chan_eval(m, ch, t, v);
                    float *o = off[ch->part];
                    if (ch->target == 0) { o[0] += v[0]; o[1] -= v[1]; o[2] += v[2]; }       /* posVec */
                    else if (ch->target == 1) { o[3] += rad(v[0]); o[4] += rad(v[1]); o[5] += rad(v[2]); } /* degreeVec */
                    else { o[6] += v[0] - 1; o[7] += v[1] - 1; o[8] += v[2] - 1; }            /* scaleVec */
                }
            }
        }
    }
}

static void ent_pose(const EModel *m, const char *anims, float secs, M4 root, M4 *out) {
    float (*off)[9] = calloc((size_t)(m->np ? m->np : 1), sizeof *off);
    ent_offsets(m, anims, secs, off);
    for (int i = 0; i < m->np; i++) {
        const EPart *p = &m->p[i];
        M4 b = p->parent >= 0 ? out[p->parent] : root;
        float *o = off[i];
        pose_t(&b, (p->pivot[0] + o[0]) / 16, (p->pivot[1] + o[1]) / 16, (p->pivot[2] + o[2]) / 16);
        float rx = rad(p->rot[0]) + o[3], ry = rad(p->rot[1]) + o[4], rz = rad(p->rot[2]) + o[5];
        if (rx != 0 || ry != 0 || rz != 0) { pose_r(&b, 2, rz); pose_r(&b, 1, ry); pose_r(&b, 0, rx); } /* rotationZYX */
        float sx = p->scale[0] + o[6], sy = p->scale[1] + o[7], sz = p->scale[2] + o[8];
        if (sx != 1 || sy != 1 || sz != 1) pose_s(&b, sx, sy, sz);
        out[i] = b;
    }
    free(off);
}

static M4 ent_root(const EModel *m, V3 feet, float yaw) {
    M4 p = m4_id();
    pose_t(&p, feet.x, feet.y, feet.z);
    pose_rd(&p, 1, 180 - yaw); /* setupRotations: bodyRot, yaw 0 faces south (+z) */
    pose_s(&p, -1, -1, 1);
    if (m->scale != 1) pose_s(&p, m->scale, m->scale, m->scale);
    pose_t(&p, 0, -1.501f, 0);
    return p;
}

/* ModelPart.Cube + Polygon, vertex for vertex */
static void ent_cube_quads(const M4 *pose, const EModel *m, const ECube *c, Tex *t, int kind, int ent) {
    float minX = c->from[0], minY = c->from[1], minZ = c->from[2];
    float maxX = minX + c->size[0], maxY = minY + c->size[1], maxZ = minZ + c->size[2];
    minX -= c->grow[0]; minY -= c->grow[1]; minZ -= c->grow[2];
    maxX += c->grow[0]; maxY += c->grow[1]; maxZ += c->grow[2];
    if (c->mirror) { float tmp = maxX; maxX = minX; minX = tmp; }
    V3 t0 = v3(minX, minY, minZ), t1 = v3(maxX, minY, minZ), t2 = v3(maxX, maxY, minZ), t3 = v3(minX, maxY, minZ);
    V3 l0 = v3(minX, minY, maxZ), l1 = v3(maxX, minY, maxZ), l2 = v3(maxX, maxY, maxZ), l3 = v3(minX, maxY, maxZ);
    float u = (float)(int)c->u, v = (float)(int)c->v, w = c->size[0], h = c->size[1], d = c->size[2];
    float u0 = u, u1 = u + d, u2 = u + d + w, u22 = u + d + w + w, u3 = u + d + w + d, u4 = u + d + w + d + w;
    float v0 = v, v1 = v + d, v2 = v + d + h;
    float tw = m->tw * c->us, th = m->th * c->vs;
    struct { int dir; V3 p[4]; float a, b, cc, e; V3 n; } F[6] = {
        {D_DOWN, {l1, l0, t0, t1}, u1, v0, u2, v1, {0, -1, 0}}, {D_UP, {t2, t3, l3, l2}, u2, v1, u22, v0, {0, 1, 0}},
        {D_WEST, {t0, l0, l3, t3}, u0, v1, u1, v2, {-1, 0, 0}}, {D_NORTH, {t1, t0, t3, t2}, u1, v1, u2, v2, {0, 0, -1}},
        {D_EAST, {l1, t1, t2, l2}, u2, v1, u3, v2, {1, 0, 0}}, {D_SOUTH, {l0, l1, l2, l3}, u3, v1, u4, v2, {0, 0, 1}}};
    for (int f = 0; f < 6; f++) {
        if (!(c->faces & (1 << F[f].dir))) continue;
        V3 p[4];
        float uv[4][2] = {{F[f].cc / tw, F[f].b / th}, {F[f].a / tw, F[f].b / th}, {F[f].a / tw, F[f].e / th}, {F[f].cc / tw, F[f].e / th}};
        for (int k = 0; k < 4; k++) p[k] = m4_pt(pose, vscale(F[f].p[k], 1.0f / 16));
        V3 n = F[f].n;
        if (c->mirror && n.x != 0) n.x = -n.x;
        if (c->mirror) { /* the game reverses the vertices to keep the winding */
            V3 tp; float tu[2];
            for (int k = 0; k < 2; k++) {
                tp = p[k]; p[k] = p[3 - k]; p[3 - k] = tp;
                memcpy(tu, uv[k], sizeof tu); memcpy(uv[k], uv[3 - k], sizeof tu); memcpy(uv[3 - k], tu, sizeof tu);
            }
        }
        push_quad_ccw(p, (const float(*)[2])uv, t, item_light(m4_nrm(pose, n), LV0, LV1));
        Quad *q = &quads[nquad - 1];
        q->ent = ent + 1;
        q->ekind = kind;
        q->elem = (int)(c - m->c);
        q->dir = F[f].dir;
        q->cutout = !m->translucent;
        if (kind == EK_GLOW) { q->shade = 1; q->shaded = 0; q->cutout = 0; }
    }
}

static void ent_emit(const EModel *m, const EPlace *pl, int ent, double tick) {
    if (m->err[0]) return;
    Tex *t = tex_get(pl->tex[0] ? pl->tex : m->tex[0] ? m->tex : "minecraft:missingno");
    Tex *g = m->glow[0] ? tex_get(m->glow) : NULL;
    M4 *mx = malloc(sizeof(M4) * (size_t)(m->np ? m->np : 1));
    ent_pose(m, pl->anims, (float)(tick / 20.0) + pl->toff, ent_root(m, v3(pl->x, pl->y, pl->z), pl->yaw), mx);
    for (int i = 0; i < m->nc; i++) {
        ent_cube_quads(&mx[m->c[i].part], m, &m->c[i], t, EK_BODY, ent);
        if (g) ent_cube_quads(&mx[m->c[i].part], m, &m->c[i], g, EK_GLOW, ent);
    }
    free(mx);
    float sh_a = 0.5f, ground = pl->y;
    if (show.kind == SHOW_SCENE) { /* the game draws the shadow on the blocks below, fading with height; none in mid-air */
        int cx = (int)floorf(pl->x + 0.5f), cz = (int)floorf(pl->z + 0.5f), top = (int)floorf(pl->y - 0.01f + 0.5f), found = 0;
        for (int by = top; by >= top - 1 && !found; by--) {
            int pi = hget(pkey(cx, by, cz));
            if (pi >= 0 && places[pi].opaque) { found = 1; ground = by + 0.5f; }
        }
        float dy = pl->y - ground;
        sh_a = found ? 0.5f * (1 - dy) : 0;
    }
    if (m->shadow > 0 && sh_a > 0.01f) {
        float r = m->shadow * (m->scale > 0 ? m->scale : 1), y = ground + 0.002f;
        V3 p[4] = {v3(pl->x - r, y, pl->z - r), v3(pl->x - r, y, pl->z + r), v3(pl->x + r, y, pl->z + r), v3(pl->x + r, y, pl->z - r)};
        float uv[4][2] = {{0, 0}, {0, 1}, {1, 1}, {1, 0}};
        push_quad_ccw(p, (const float(*)[2])uv, tex_get("minecraft:misc/shadow"), 1);
        Quad *q = &quads[nquad - 1];
        q->ent = ent + 1; q->ekind = EK_SHADOW; q->shaded = 0; q->alpha = sh_a; q->shade = sh_a; /* shade carries the base alpha */
    }
}

static int ent_has_anims(const EPlace *pl) {
    if (!pl->anims[0]) return 0;
    EModel *m = ent_get(pl->id);
    return !m->err[0] && m->na > 0;
}

static void ent_bbox_at(const EModel *m, const char *anims, float secs, V3 *lo, V3 *hi);
static float ent_anims_len(const EModel *m, const char *anims, char *err, size_t el);
/* entity quads for the current view at a tick; frame: set the view target (SHOW_ENTITY) */
static void ent_build_all(double tick, int frame) {
    ent_from = nquad;
    ent_built_tick = tick;
    ent_anim_any = 0;
    if (show.kind == SHOW_SCENE) {
        for (int i = 0; i < neplaces; i++) {
            EModel *m = ent_get(eplaces[i].id);
            if (m->err[0]) { note("%s", m->err); continue; }
            ent_emit(m, &eplaces[i], i, tick);
            ent_anim_any |= ent_has_anims(&eplaces[i]);
        }
    } else if (show.kind == SHOW_ENTITY) {
        EModel *m = ent_get(eshow.id);
        if (m->err[0]) { note("%s", m->err); return; }
        if (m->warn.len && frame) note("%.*s", (int)(m->warn.len - 1), m->warn.buf);
        ent_emit(m, &eshow, 0, tick);
        ent_anim_any = ent_has_anims(&eshow);
        int body_end = nquad;
        if (eshow_player) {
            item_lights_init();
            float px = eshow.x - 0.5f - 0.3f;
            /* beside the entity's widest extent, to its right as seen from the front */
            float lo = 1e9f;
            for (int i = ent_from; i < body_end; i++) for (int k = 0; k < 4; k++) lo = fminf(lo, quads[i].p[k].x);
            if (lo < 1e8f) px = lo - 0.55f;
            int from = nquad;
            push_player(player_root(v3(px, eshow.y, eshow.z), 0), (ArmPose){0, 0}, (ArmPose){0, 0});
            for (int i = from; i < nquad; i++) { quads[i].ent = 1; quads[i].ekind = EK_BODY; quads[i].cutout = 1; }
        }
        if (frame && nquad > ent_from) {
            V3 lo = v3(1e9f, 1e9f, 1e9f), hi = v3(-1e9f, -1e9f, -1e9f);
            for (int i = ent_from; i < nquad; i++) {
                if (quads[i].ekind != EK_BODY) continue;
                for (int k = 0; k < 4; k++) {
                    V3 q = quads[i].p[k];
                    lo = v3(fminf(lo.x, q.x), fminf(lo.y, q.y), fminf(lo.z, q.z));
                    hi = v3(fmaxf(hi.x, q.x), fmaxf(hi.y, q.y), fmaxf(hi.z, q.z));
                }
            }
            if (ent_anim_any) { /* frame every pose the animation reaches, not just this tick's */
                char err[256];
                float len = ent_anims_len(m, eshow.anims, err, sizeof err);
                for (int k = 0; len > 0 && k <= 32; k++) {
                    V3 l2, h2;
                    ent_bbox_at(m, eshow.anims, eshow.toff + len * k / 32.0f, &l2, &h2);
                    if (l2.x > 1e8f) continue;
                    l2 = vadd(l2, v3(eshow.x, eshow.y, eshow.z)); h2 = vadd(h2, v3(eshow.x, eshow.y, eshow.z));
                    lo = v3(fminf(lo.x, l2.x), fminf(lo.y, l2.y), fminf(lo.z, l2.z));
                    hi = v3(fmaxf(hi.x, h2.x), fmaxf(hi.y, h2.y), fmaxf(hi.z, h2.z));
                }
            }
            S.target = vscale(vadd(lo, hi), 0.5f);
            S.extent = fmaxf(0.3f, fmaxf(hi.x - lo.x, fmaxf(hi.y - lo.y, hi.z - lo.z)));
        }
    }
}

static int ent_animated(void) { return ent_anim_any; }

/* light: the cell at the entity's eyes (getLightProbePosition), like the game's packed light */
static void ent_light(void) {
    if (ent_from < 0) return;
    for (int i = ent_from; i < nquad; i++) {
        Quad *q = &quads[i];
        if (!q->ent) continue;
        const EPlace *pl = show.kind == SHOW_SCENE && q->ent - 1 < neplaces ? &eplaces[q->ent - 1] : &eshow;
        float b = 1;
        if (L.on && show.kind != SHOW_ITEM) {
            EModel *m = ent_get(pl->id);
            float eye = m->eye;
            int cx = (int)floorf(pl->x + 0.5f), cz = (int)floorf(pl->z + 0.5f);
            int cy = q->ekind == EK_SHADOW ? (int)floorf(pl->y + 0.5f) : (int)floorf(pl->y + eye + 0.5f);
            b = light_curve(show.kind == SHOW_SCENE ? (float)cell_light(cx, cy, cz) : 15.0f); /* no blocks around: a lit room */
        }
        if (q->ekind == EK_GLOW) b = 1;
        if (q->ekind == EK_SHADOW) { q->alpha = q->shade * b; b = 1; }
        for (int k = 0; k < 4; k++) q->light[k] = b;
    }
}

/* re-pose animated entities for a render at another tick */
static void ent_tick(double tick) {
    if (!ent_anim_any || ent_from < 0 || fabs(tick - ent_built_tick) < 1e-6) return;
    nquad = ent_from;
    ent_build_all(tick, 0);
    ent_light();
}

/* ------------------------------------------------------------ JSON helpers */

/* the cube nodes of a model JSON in parse order */
static void ent_json_cubes(J *parts, J ***out, int *n) {
    for (int i = 0; parts && parts->t == J_OBJ && i < parts->n; i++) {
        J *pj = parts->items[i], *cs = jget(pj, "cubes");
        for (int k = 0; cs && cs->t == J_ARR && k < cs->n; k++) {
            *out = realloc(*out, sizeof(J *) * (size_t)(*n + 1));
            (*out)[(*n)++] = cs->items[k];
        }
        ent_json_cubes(jget(pj, "children"), out, n);
    }
}

static int ent_write(const char *id, const J *j, char *path, size_t pn, char *err, size_t errn) {
    RId r;
    if (rid_parse(id, &r, NULL)) { snprintf(err, errn, "bad id %s", id); return -1; }
    res_path(path, pn, S.project, "cube/entity", &r, ".json");
    Str s = {0};
    json_write(&s, j, 0);
    sputn(&s, "\n", 1);
    int rc = mkdirs_for(path) || write_file(path, s.buf, s.len);
    sfree(&s);
    if (rc) snprintf(err, errn, "cannot write %s", path);
    S.dirty = 1;
    return rc;
}

static J *ent_json(const char *id, char *err, size_t errn) {
    RId r;
    char p[PATH_MAX];
    if (rid_parse(id, &r, NULL) || !res_find("cube/entity", &r, ".json", p, sizeof p, NULL)) { snprintf(err, errn, "entity %s not found", id); return NULL; }
    return json_load(p, err, errn);
}

/* box-UV footprint of a cube: [d][w][w] over [d][w][d][w] */
static void ent_footprint(const ECube *c, int *fw, int *fh) {
    *fw = (int)ceilf(2 * (c->size[2] + c->size[0]) - 1e-4f);
    *fh = (int)ceilf(c->size[2] + c->size[1] - 1e-4f);
}

/* face rectangles of a cube on the sheet, in texture pixels; creature-relative names */
typedef struct { const char *name; int dir; float x, y, w, h; } EFace;
static int ent_faces(const ECube *c, EFace f[6]) {
    float u = (float)(int)c->u, v = (float)(int)c->v, w = c->size[0], h = c->size[1], d = c->size[2];
    /* model DOWN (-y) is the top in the world; WEST (-x) is the creature's right; a mirrored cube swaps sides */
    EFace all[6] = {{"top", D_DOWN, u + d, v, w, d}, {"bottom", D_UP, u + d + w, v, w, d},
                    {c->mirror ? "left" : "right", D_WEST, u, v + d, d, h}, {"front", D_NORTH, u + d, v + d, w, h},
                    {c->mirror ? "right" : "left", D_EAST, u + d + w, v + d, d, h}, {"back", D_SOUTH, u + d + w + d, v + d, w, h}};
    int n = 0;
    for (int i = 0; i < 6; i++) if (c->faces & (1 << all[i].dir)) f[n++] = all[i];
    return n;
}

static const char *const FACE_ORDER[6] = {"top", "bottom", "right", "front", "left", "back"};

/* ------------------------------------------------------------ uvpack */

static int ent_counterpart(const EModel *m, int pi) {
    const char *n = m->p[pi].name;
    char b[80];
    const char *l = strstr(n, "left"), *r = strstr(n, "right");
    if (l) snprintf(b, sizeof b, "%.*sright%s", (int)(l - n), n, l + 4);
    else if (r) snprintf(b, sizeof b, "%.*sleft%s", (int)(r - n), n, r + 5);
    else return -1;
    return ent_find_part(m, b);
}

static int ent_shelf(int n, const int *w, const int *h, const int *ord, int W, int *x, int *y) {
    int cx = 0, cy = 0, rowh = 0;
    for (int k = 0; k < n; k++) {
        int i = ord[k];
        if (w[i] > W) return -1;
        if (cx + w[i] > W) { cx = 0; cy += rowh; rowh = 0; }
        x[i] = cx; y[i] = cy;
        cx += w[i];
        if (h[i] > rowh) rowh = h[i];
    }
    return cy + rowh;
}

static void blit_rect(uint32_t *dst, int dw, int dh, const uint32_t *src, int sw, int sh, int sx, int sy, int w, int h, int dx, int dy) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int X = sx + x, Y = sy + y, DX = dx + x, DY = dy + y;
            if (X < 0 || Y < 0 || X >= sw || Y >= sh || DX < 0 || DY < 0 || DX >= dw || DY >= dh) continue;
            dst[(size_t)DY * dw + DX] = src[(size_t)Y * sw + X];
        }
}

static void ent_default_tex(const char *id, char *out, size_t n) {
    RId r;
    rid_parse(id, &r, NULL);
    snprintf(out, n, "%s:entity/%s", r.ns, r.path);
}

static void ent_map(Reply *r, const EModel *m, Tex *t, const char *path);

static void ent_uvpack(Reply *r, char **a, int n) {
    char *sz = take_opt(a, &n, "--size"), *map = take_opt(a, &n, "--map");
    int noshare = take_flag(a, &n, "--no-share");
    if (n != 3) ERR("usage: entity uvpack ID [--size WxH] [--map PATH] [--no-share]");
    if (map && map[0] != '/') ERR("--map PATH must be absolute");
    EModel m;
    if (ent_load(a[2], &m, NULL)) { sappend(&r->line, "err %s", m.err); emodel_free(&m); return; }
    char err[400];
    J *j = ent_json(m.id, err, sizeof err);
    if (!j) { emodel_free(&m); ERR("%s", err); }
    J **cj = NULL;
    int ncj = 0;
    ent_json_cubes(jget(j, "parts"), &cj, &ncj);
    if (ncj != m.nc) { free(cj); json_free(j); emodel_free(&m); ERR("internal: cube count mismatch"); }
    int N = m.nc, *w = calloc((size_t)N + 1, sizeof(int)), *h = calloc((size_t)N + 1, sizeof(int)), *x = calloc((size_t)N + 1, sizeof(int)),
        *y = calloc((size_t)N + 1, sizeof(int)), *share = malloc(sizeof(int) * ((size_t)N + 1)), *ord = malloc(sizeof(int) * ((size_t)N + 1));
    int np = 0, nshared = 0;
    for (int i = 0; i < N; i++) {
        share[i] = -1;
        ent_footprint(&m.c[i], &w[i], &h[i]);
        if (!noshare && m.c[i].mirror) { /* a mirrored left/right twin reuses its counterpart's region, like vanilla legs */
            const EPart *p = &m.p[m.c[i].part];
            int cp = ent_counterpart(&m, m.c[i].part);
            int k = (int)(&m.c[i] - &m.c[p->c0]);
            if (cp >= 0 && k < m.p[cp].nc) {
                int o = m.p[cp].c0 + k;
                if (!m.c[o].mirror && !memcmp(m.c[o].size, m.c[i].size, sizeof m.c[i].size)) { share[i] = o; nshared++; continue; }
            }
        }
        ord[np++] = i;
    }
    for (int i = 1; i < np; i++)
        for (int k = i; k > 0 && (h[ord[k]] > h[ord[k - 1]] || (h[ord[k]] == h[ord[k - 1]] && w[ord[k]] > w[ord[k - 1]])); k--) { int t = ord[k]; ord[k] = ord[k - 1]; ord[k - 1] = t; }
    int W = 0, H = 0;
    if (sz) {
        if (sscanf(sz, "%dx%d", &W, &H) != 2 || W < 8 || H < 8 || W > 4096 || H > 4096) { W = 0; }
        if (!W || ent_shelf(np, w, h, ord, W, x, y) > H) { free(cj); json_free(j); emodel_free(&m); free(w); free(h); free(x); free(y); free(share); free(ord); ERR("does not fit in %s", sz); }
    } else {
        long best = 0;
        static const int SZ[] = {32, 64, 128, 256, 512, 1024};
        for (int wi = 0; wi < 6; wi++) {
            int need = ent_shelf(np, w, h, ord, SZ[wi], x, y);
            if (need < 0) continue;
            int hh = 16;
            while (hh < need) hh *= 2;
            if (hh > SZ[wi]) continue; /* vanilla sheets are never taller than wide */
            long area = (long)SZ[wi] * hh;
            if (!best || area < best) { best = area; W = SZ[wi]; H = hh; }
        }
        if (!W) { free(cj); json_free(j); emodel_free(&m); free(w); free(h); free(x); free(y); free(share); free(ord); ERR("too big for a 1024 sheet"); }
        ent_shelf(np, w, h, ord, W, x, y);
    }
    /* keep the painted pixels: each cube's old region moves with it */
    char texid[300];
    if (m.tex[0]) snprintf(texid, sizeof texid, "%s", m.tex);
    else ent_default_tex(m.id, texid, sizeof texid);
    Tex *t = tex_get(texid);
    uint32_t *px = calloc((size_t)W * H, 4);
    for (int i = 0; i < N; i++) {
        if (share[i] >= 0) { x[i] = x[share[i]]; y[i] = y[share[i]]; continue; }
        if (t->src && t->px) {
            float sx = (float)t->fw / m.tw, sy = (float)t->fh / m.th; /* old sheet in texture_size units */
            if (fabsf(sx - 1) < 1e-4f && fabsf(sy - 1) < 1e-4f) blit_rect(px, W, H, t->px, t->w, t->h, (int)m.c[i].u, (int)m.c[i].v, w[i], h[i], x[i], y[i]);
        }
    }
    for (int i = 0; i < N; i++) {
        J *uv = jnew(J_ARR);
        jpush(uv, jnew_num(x[i]));
        jpush(uv, jnew_num(y[i]));
        jset(cj[i], "uv", uv);
        m.c[i].u = (float)x[i]; m.c[i].v = (float)y[i];
    }
    J *ts = jnew(J_ARR);
    jpush(ts, jnew_num(W));
    jpush(ts, jnew_num(H));
    jset(j, "texture_size", ts);
    if (!m.tex[0]) jset(j, "texture", jnew_str(texid));
    m.tw = W; m.th = H;
    char path[PATH_MAX];
    int rc = ent_write(m.id, j, path, sizeof path, err, sizeof err);
    if (!rc) rc = tex_save(t, px, W, H, err, sizeof err);
    r->has_data = 1;
    if (!rc) {
        for (int i = 0; i < N; i++)
            sappend(&r->data, "%s cube %d: uv %d %d (%dx%d)%s\n", m.p[m.c[i].part].name, (int)(&m.c[i] - &m.c[m.p[m.c[i].part].c0]), x[i], y[i], w[i], h[i],
                    share[i] >= 0 ? "  (mirror of its counterpart)" : "");
        if (map) ent_map(r, &m, tex_get(texid), map);
    }
    free(cj); json_free(j); free(w); free(h); free(x); free(y); free(share); free(ord); free(px);
    if (rc) { emodel_free(&m); ERR("%s", err); }
    sappend(&r->line, "ok %s: %d cubes on %s %dx%d (%d sharing a mirrored region)%s", m.id, N, texid, W, H, nshared,
            map ? "; map written" : "");
    emodel_free(&m);
    scene_rebuild();
}

/* the sheet enlarged with every face outlined and named */
static void ent_map(Reply *r, const EModel *m, Tex *t, const char *path) {
    int sc = 1;
    while ((m->tw * (sc + 1)) <= 1600 && (m->th * (sc + 1)) <= 1600) sc++;
    if (sc < 4) sc = 4;
    int W = m->tw * sc, H = m->th * sc;
    uint32_t *px = malloc((size_t)W * H * 4);
    for (int yy = 0; yy < H; yy++)
        for (int xx = 0; xx < W; xx++) {
            int ck = ((xx / sc) + (yy / sc)) & 1;
            uint32_t bg = ck ? 0xff2a2a2a : 0xff222222;
            uint32_t c = 0;
            if (t && t->src && t->px) {
                int tx = (int)((float)xx / W * t->fw), ty = (int)((float)yy / H * t->fh);
                c = t->px[(size_t)ty * t->w + tx];
            }
            px[(size_t)yy * W + xx] = (c >> 24) ? blend(bg, c, (c >> 24) / 255.0f) : bg;
        }
    static const uint32_t FC[6] = {0xffe8e070, 0xff8a8040, 0xff60b0f0, 0xffff6060, 0xff60f080, 0xffc080ff};
    for (int i = 0; i < m->nc; i++) {
        EFace f[6];
        int nf = ent_faces(&m->c[i], f);
        for (int k = 0; k < nf; k++) {
            int ci = 0;
            for (int q = 0; q < 6; q++) if (!strcmp(f[k].name, FACE_ORDER[q])) ci = q;
            int x0 = (int)(f[k].x * sc), y0 = (int)(f[k].y * sc), x1 = (int)((f[k].x + f[k].w) * sc) - 1, y1 = (int)((f[k].y + f[k].h) * sc) - 1;
            if (x1 < x0 || y1 < y0) continue;
            for (int xx = x0; xx <= x1; xx++) {
                if (xx < 0 || xx >= W) continue;
                if (y0 >= 0 && y0 < H) px[(size_t)y0 * W + xx] = FC[ci];
                if (y1 >= 0 && y1 < H) px[(size_t)y1 * W + xx] = FC[ci];
            }
            for (int yy = y0; yy <= y1; yy++) {
                if (yy < 0 || yy >= H) continue;
                if (x0 >= 0 && x0 < W) px[(size_t)yy * W + x0] = FC[ci];
                if (x1 >= 0 && x1 < W) px[(size_t)yy * W + x1] = FC[ci];
            }
            char lb[8];
            snprintf(lb, sizeof lb, "%c", f[k].name[0] == 'b' && f[k].name[1] == 'o' ? 'B' : f[k].name[0]);
            if ((x1 - x0) > 8 && (y1 - y0) > FONT_H) draw_text(px, W, H, x0 + 3, y0 + 3, lb, FC[ci]);
        }
        /* the part name over the front face (once per region) */
        int twin = 0;
        for (int q = 0; q < i; q++) if ((int)m->c[q].u == (int)m->c[i].u && (int)m->c[q].v == (int)m->c[i].v) twin = 1;
        if (nf && !twin) {
            EFace fr = f[0];
            for (int k = 0; k < nf; k++) if (!strcmp(f[k].name, "front")) fr = f[k];
            int x0 = (int)(fr.x * sc), y0 = (int)((fr.y + fr.h * 0.5f) * sc) - FONT_H / 2;
            char lb[80];
            snprintf(lb, sizeof lb, "%s%s", m->p[m->c[i].part].name, m->p[m->c[i].part].nc > 1 ? "" : "");
            int maxw = (int)(fmaxf(fr.w, 1) * sc) + (int)(m->c[i].size[2] * sc * 2);
            draw_label(px, W, H, x0 + 2, y0, maxw, lb, 0xffffff);
        }
    }
    if (png_write(path, px, W, H, 0)) sappend(&r->data, "cannot write %s\n", path);
    else sappend(&r->data, "map %s (%dx%d, %d px per texel; t top, B bottom, f front, b back, l left, r right of the creature)\n", path, W, H, sc);
    free(px);
}

/* ------------------------------------------------------------ paint */

static int face_match(const char *want, const char *name) {
    if (!want || !strcmp(want, "all") || !strcmp(want, "*")) return 1;
    char b[128];
    snprintf(b, sizeof b, "%s", want);
    for (char *s = strtok(b, "+"); s; s = strtok(NULL, "+")) {
        if (!strcmp(s, name)) return 1;
        if (!strcmp(s, "sides") && (!strcmp(name, "front") || !strcmp(name, "back") || !strcmp(name, "left") || !strcmp(name, "right"))) return 1;
    }
    return 0;
}

static void ent_paint(Reply *r, char **a, int n) {
    /* entity paint ID TARGET COLOR [COLOR2 [--noise N] [--seed S]] ; TARGET = PART[/CUBE][:FACES] */
    char *noise_s = take_opt(a, &n, "--noise"), *seed_s = take_opt(a, &n, "--seed"), *edge_s = take_opt(a, &n, "--edge");
    if (n != 5 && n != 6) ERR("usage: entity paint ID PART[/CUBE][:FACES] COLOR [COLOR2] [--noise 0..1] [--edge COLOR] [--seed N]  (PART * = all; FACES top bottom front back left right sides, joined with +)");
    EModel m;
    if (ent_load(a[2], &m, NULL)) { sappend(&r->line, "err %s", m.err); emodel_free(&m); return; }
    char tgt[200], *faces = NULL;
    snprintf(tgt, sizeof tgt, "%s", a[3]);
    char *colon = strchr(tgt, ':');
    if (colon) { *colon = 0; faces = colon + 1; }
    int cube = -1;
    char *sl = strchr(tgt, '/');
    if (sl) { *sl = 0; if (parse_i(sl + 1, &cube) || cube < 0) { emodel_free(&m); ERR("cube index after / is a number"); } }
    uint32_t c1, c2 = 0, ce = 0;
    if (parse_color(a[4], &c1) || (n == 6 && parse_color(a[5], &c2)) || (edge_s && parse_color(edge_s, &ce))) { emodel_free(&m); ERR("colours are #rrggbb or #rrggbbaa"); }
    if (n == 5) c2 = c1;
    float noise = 0.5f;
    int seed = 1;
    if (noise_s && (parse_f(noise_s, &noise) || noise < 0 || noise > 1)) { emodel_free(&m); ERR("--noise 0..1 (share of COLOR2 pixels)"); }
    if (seed_s && parse_i(seed_s, &seed)) { emodel_free(&m); ERR("--seed N"); }
    char texid[300];
    if (m.tex[0]) snprintf(texid, sizeof texid, "%s", m.tex);
    else { emodel_free(&m); ERR("the entity has no texture yet: entity uvpack ID makes one"); }
    Tex *t = tex_get(texid);
    int W = m.tw, H = m.th;
    uint32_t *px = calloc((size_t)W * H, 4);
    if (t->src && t->px && t->fw == W && t->fh == H) for (int yy = 0; yy < H; yy++) memcpy(px + (size_t)yy * W, t->px + (size_t)yy * t->w, (size_t)W * 4);
    int hit = 0, faces_n = 0;
    unsigned st = (unsigned)seed * 2654435761u + 7;
    for (int i = 0; i < m.nc; i++) {
        const EPart *p = &m.p[m.c[i].part];
        if (strcmp(tgt, "*") && strcmp(tgt, p->name)) continue;
        if (cube >= 0 && i - p->c0 != cube) continue;
        hit++;
        EFace f[6];
        int nf = ent_faces(&m.c[i], f);
        for (int k = 0; k < nf; k++) {
            if (!face_match(faces, f[k].name)) continue;
            faces_n++;
            int x0 = (int)floorf(f[k].x), y0 = (int)floorf(f[k].y), x1 = (int)ceilf(f[k].x + f[k].w), y1 = (int)ceilf(f[k].y + f[k].h);
            for (int yy = y0; yy < y1; yy++)
                for (int xx = x0; xx < x1; xx++) {
                    if (xx < 0 || yy < 0 || xx >= W || yy >= H) continue;
                    st = st * 1103515245u + 12345u;
                    uint32_t c = ((st >> 16) & 1023) < (unsigned)(noise * 1024) ? c2 : c1;
                    if (edge_s && (xx == x0 || yy == y0 || xx == x1 - 1 || yy == y1 - 1)) c = ce;
                    px[(size_t)yy * W + xx] = c;
                }
        }
    }
    char err[300];
    int rc = hit ? tex_save(t, px, W, H, err, sizeof err) : 0;
    free(px);
    emodel_free(&m);
    if (!hit) ERR("no part %s%s", tgt, cube >= 0 ? " with that cube" : "");
    if (rc) ERR("%s", err);
    sappend(&r->line, "ok %s: %d face%s of %d cube%s painted", texid, faces_n, faces_n == 1 ? "" : "s", hit, hit == 1 ? "" : "s");
    scene_rebuild();
}

/* ------------------------------------------------------------ info / faces */

/* the model's extent (blocks, feet at the origin, yaw 0) posed by ANIMS at SECS */
static float ent_reach_last; /* set by ent_bbox_at: farthest vertex from the feet axis (blocks) */
static void ent_bbox_at(const EModel *m, const char *anims, float secs, V3 *lo, V3 *hi) {
    int from = nquad;
    ent_reach_last = 0;
    EPlace pl;
    memset(&pl, 0, sizeof pl);
    snprintf(pl.id, sizeof pl.id, "%s", m->id);
    if (anims) snprintf(pl.anims, sizeof pl.anims, "%s", anims);
    pl.toff = secs;
    __typeof__(show.kind) pk = show.kind;
    show.kind = SHOW_ENTITY; /* no scene lookups for the shadow */
    ent_emit(m, &pl, 0, 0);
    show.kind = pk;
    *lo = v3(1e9f, 1e9f, 1e9f); *hi = v3(-1e9f, -1e9f, -1e9f);
    for (int i = from; i < nquad; i++) {
        if (quads[i].ekind != EK_BODY) continue;
        for (int k = 0; k < 4; k++) {
            V3 q = quads[i].p[k];
            *lo = v3(fminf(lo->x, q.x), fminf(lo->y, q.y), fminf(lo->z, q.z));
            *hi = v3(fmaxf(hi->x, q.x), fmaxf(hi->y, q.y), fmaxf(hi->z, q.z));
            ent_reach_last = fmaxf(ent_reach_last, sqrtf(q.x * q.x + q.z * q.z));
        }
    }
    nquad = from;
}
static void ent_bbox_rest(const EModel *m, V3 *lo, V3 *hi) { ent_bbox_at(m, NULL, 0, lo, hi); }

/* the longest of the named animations (seconds); -1 and a message if one is unknown */
static float ent_anims_len(const EModel *m, const char *anims, char *err, size_t el) {
    float len = 0;
    char b[256];
    snprintf(b, sizeof b, "%s", anims ? anims : "");
    for (char *t = strtok(b, ","); t; t = strtok(NULL, ",")) {
        int f = -1;
        for (int i = 0; i < m->na; i++) if (!strcmp(m->a[i].name, t)) f = i;
        if (f < 0) {
            int o = snprintf(err, el, "%s has no animation %s (has:", m->id, t);
            for (int i = 0; i < m->na && o < (int)el; i++) o += snprintf(err + o, el - (size_t)o, " %s", m->a[i].name);
            if (o < (int)el) snprintf(err + o, el - (size_t)o, ")");
            return -1;
        }
        if (m->a[f].len > len) len = m->a[f].len;
    }
    return len;
}

/* entity size ID [--anim A[,B]] [--from S] [--to S] [--step S]: extent at each time */
static void ent_size_cmd(Reply *r, char **a, int n) {
    char *an = take_opt(a, &n, "--anim"), *fs = take_opt(a, &n, "--from"), *ts = take_opt(a, &n, "--to"), *ss = take_opt(a, &n, "--step");
    if (n != 3) ERR("usage: entity size ID [--anim A[,B]] [--from S] [--to S] [--step S]   (seconds; default the whole animation, one game tick apart)");
    EModel m;
    if (ent_load(a[2], &m, NULL)) { sappend(&r->line, "err %s", m.err); emodel_free(&m); return; }
    char err[512];
    float len = an ? ent_anims_len(&m, an, err, sizeof err) : 0, from = 0, to, step = 0.05f;
    if (len < 0) { emodel_free(&m); ERR("%s", err); }
    to = len;
    if ((fs && parse_f(fs, &from)) || (ts && parse_f(ts, &to)) || (ss && (parse_f(ss, &step) || step <= 0))) { emodel_free(&m); ERR("--from/--to/--step SECONDS"); }
    int nf = (int)floorf((to - from) / step + 1e-4f) + 1;
    if (nf < 1) nf = 1;
    if (nf > 2000) { emodel_free(&m); ERR("%d samples; max 2000 (raise --step)", nf); }
    item_lights_init();
    r->has_data = 1;
    sappend(&r->data, "# t(s)  wide(x) tall long(z)  footprint  reach  low   blocks at yaw 0 (feet at 0,0,0, facing +z). footprint = max(wide, long);\n"
                      "# tall = top above the feet; low = lowest point (below 0 = into the floor); reach = farthest vertex from the feet axis,\n"
                      "# so at any yaw the model fits in a circle 2*reach across\n");
    float mw = 0, mh = 0, ml = 0, mf = 0, mr = 0, tw = 0, th = 0, tl = 0, tf = 0, tr = 0, mlo = 1e9f, tlo = 0;
    for (int i = 0; i < nf; i++) {
        float t = from + step * i;
        V3 lo, hi;
        ent_bbox_at(&m, an, t, &lo, &hi);
        if (lo.x > 1e8f) continue;
        float w = hi.x - lo.x, h = hi.y, l = hi.z - lo.z, f = fmaxf(w, l);
        float rr = ent_reach_last;
        sappend(&r->data, "%6.2f  %6.2f %5.2f %6.2f  %8.2f  %5.2f %5.2f   x %.2f..%.2f y %.2f..%.2f z %.2f..%.2f\n", t, w, h, l, f, rr, lo.y, lo.x, hi.x, lo.y, hi.y, lo.z, hi.z);
        if (w > mw) { mw = w; tw = t; }
        if (h > mh) { mh = h; th = t; }
        if (l > ml) { ml = l; tl = t; }
        if (f > mf) { mf = f; tf = t; }
        if (rr > mr) { mr = rr; tr = t; }
        if (lo.y < mlo) { mlo = lo.y; tlo = t; }
    }
    sappend(&r->line, "ok %s%s%s: max wide %.2f (t=%gs), tall %.2f (t=%gs), long %.2f (t=%gs), footprint %.2f (t=%gs), reach %.2f (t=%gs), lowest %.3f (t=%gs); %d samples",
            m.id, an ? " " : "", an ? an : "", mw, tw, mh, th, ml, tl, mf, tf, mr, tr, mlo, tlo, nf);
    emodel_free(&m);
}

/* entity seam ID FROM TO: does TO start on the pose FROM ends on? ("rest" = no animation) */
static void ent_seam_cmd(Reply *r, char **a, int n) {
    if (n != 5) ERR("usage: entity seam ID FROM TO   (animation names, or rest)");
    EModel m;
    if (ent_load(a[2], &m, NULL)) { sappend(&r->line, "err %s", m.err); emodel_free(&m); return; }
    const char *fa = strcmp(a[3], "rest") ? a[3] : NULL, *ta = strcmp(a[4], "rest") ? a[4] : NULL;
    char err[512];
    float fl = fa ? ent_anims_len(&m, fa, err, sizeof err) : 0;
    if (fl < 0 || (ta && ent_anims_len(&m, ta, err, sizeof err) < 0)) { emodel_free(&m); ERR("%s", err); }
    int loop = 0;
    for (int i = 0; fa && i < m.na; i++) if (!strcmp(m.a[i].name, fa)) loop = m.a[i].loop;
    size_t np = (size_t)(m.np ? m.np : 1);
    float (*e)[9] = calloc(np, sizeof *e), (*s0)[9] = calloc(np, sizeof *s0), (*mid)[9] = calloc(np, sizeof *mid);
    ent_offsets(&m, fa, fl, e);
    ent_offsets(&m, ta, 0, s0);
    r->has_data = 1;
    sappend(&r->data, "# part  pos jump (px)  rot jump (deg)  scale jump   from %s's %s to %s's start\n", a[3], fa ? (loop ? "cycle end" : "end") : "pose", a[4]);
    float wp = 0, wr = 0, ws = 0;
    int bad = 0;
    for (int i = 0; i < m.np; i++) {
        float dp = 0, dr = 0, ds = 0;
        for (int k = 0; k < 3; k++) {
            dp = fmaxf(dp, fabsf(e[i][k] - s0[i][k]));
            dr = fmaxf(dr, fabsf(e[i][3 + k] - s0[i][3 + k]) * 57.29578f);
            ds = fmaxf(ds, fabsf(e[i][6 + k] - s0[i][6 + k]));
        }
        wp = fmaxf(wp, dp); wr = fmaxf(wr, dr); ws = fmaxf(ws, ds);
        if (dp > 0.05f || dr > 0.5f || ds > 0.005f) { bad++; sappend(&r->data, "%-24s %8.2f %10.2f %10.3f\n", m.p[i].name, dp, dr, ds); }
    }
    /* a loop can be left anywhere in its cycle: the worst jump over it */
    float lp = 0, lr = 0, lt = 0;
    if (loop && fl > 0)
        for (int q = 0; q < 40; q++) {
            float t = fl * q / 40.0f, cp = 0, cr = 0;
            ent_offsets(&m, fa, t, mid);
            for (int i = 0; i < m.np; i++)
                for (int k = 0; k < 3; k++) { cp = fmaxf(cp, fabsf(mid[i][k] - s0[i][k])); cr = fmaxf(cr, fabsf(mid[i][3 + k] - s0[i][3 + k]) * 57.29578f); }
            if (cr > lr || (cr == lr && cp > lp)) { lp = cp; lr = cr; lt = t; }
        }
    free(e); free(s0); free(mid);
    if (!bad) sappend(&r->data, "(every part within 0.05 px, 0.5 deg)\n");
    sappend(&r->line, "ok %s %s -> %s: %s (largest jump %.2f px, %.2f deg, scale %.3f)", m.id, a[3], a[4], bad ? "jumps" : "joins", wp, wr, ws);
    if (loop) sappend(&r->line, "; left mid-cycle the worst is %.2f px, %.2f deg (at %gs)", lp, lr, lt);
    emodel_free(&m);
}

/* a bone name with left and right swapped (left_arm <-> right_arm, leftArm <-> rightArm) */
static void lr_swap(const char *in, char *out, size_t on) {
    size_t o = 0;
    for (const char *p = in; *p && o + 6 < on;) {
        if (!strncmp(p, "left", 4)) { memcpy(out + o, "right", 5); o += 5; p += 4; }
        else if (!strncmp(p, "right", 5)) { memcpy(out + o, "left", 4); o += 4; p += 5; }
        else if (!strncmp(p, "Left", 4)) { memcpy(out + o, "Right", 5); o += 5; p += 4; }
        else if (!strncmp(p, "Right", 5)) { memcpy(out + o, "Left", 4); o += 4; p += 5; }
        else out[o++] = *p++;
    }
    out[o] = 0;
}
static void mirror_vec(J *v, int target) {
    if (!v || v->t != J_ARR || v->n < 3) return;
    for (int i = 0; i < 3; i++) {
        J *x = v->items[i];
        if (!x || x->t != J_NUM) continue;
        if ((target == 0 && i == 0) || (target == 1 && i > 0)) x->num = x->num == 0 ? 0 : -x->num;
    }
}

/* entity mirror ID SRC DST [--force]: DST = SRC across the model's x axis (left <-> right) */
static void ent_mirror_cmd(Reply *r, char **a, int n) {
    int force = take_flag(a, &n, "--force");
    if (n != 5) ERR("usage: entity mirror ID SRC DST [--force]   (DST = SRC with left and right swapped)");
    RId rid;
    char p[PATH_MAX];
    if (rid_parse(a[2], &rid, NULL) || !res_find("cube/entity", &rid, ".json", p, sizeof p, NULL)) ERR("entity %s not found", a[2]);
    EModel m;
    if (ent_load(a[2], &m, NULL)) { sappend(&r->line, "err %s", m.err); emodel_free(&m); return; }
    if (m.src == 2) { emodel_free(&m); ERR("%s is vanilla, not in the project", a[2]); }
    char e[300];
    J *j = json_load(p, e, sizeof e), *as = jget(j, "animations"), *sa = jget(as, a[3]);
    if (!sa) { json_free(j); emodel_free(&m); ERR("%s has no animation %s", a[2], a[3]); }
    if (jget(as, a[4]) && !force) { json_free(j); emodel_free(&m); ERR("%s already has %s (--force replaces it)", a[2], a[4]); }
    Str w = {0};
    json_write(&w, sa, 0);
    J *c = json_parse(w.buf, w.len, e, sizeof e);
    sfree(&w);
    J *bs = jget(c, "bones");
    int renamed = 0, kept = 0;
    for (int b = 0; bs && bs->t == J_OBJ && b < bs->n; b++) {
        char nn[200];
        lr_swap(bs->keys[b], nn, sizeof nn);
        if (strcmp(nn, bs->keys[b])) {
            if (ent_find_part(&m, nn) < 0) { kept++; snprintf(nn, sizeof nn, "%s", bs->keys[b]); }
            else { free(bs->keys[b]); bs->keys[b] = strdup(nn); renamed++; }
        }
        J *bj = bs->items[b];
        for (int ch = 0; bj && bj->t == J_OBJ && ch < bj->n; ch++) {
            int tg = !strcmp(bj->keys[ch], "position") ? 0 : !strcmp(bj->keys[ch], "rotation") ? 1 : 2;
            J *ks = bj->items[ch];
            for (int q = 0; ks && ks->t == J_ARR && q < ks->n; q++) {
                J *k = ks->items[q];
                if (k->t == J_ARR) for (int i = 1; i < k->n; i++) mirror_vec(k->items[i], tg);
                else if (k->t == J_OBJ) { mirror_vec(jget(k, "v"), tg); mirror_vec(jget(k, "pre"), tg); }
            }
        }
    }
    jset(as, a[4], c);
    char out[PATH_MAX];
    int rc = write_json_res("cube/entity", &rid, j, out, sizeof out);
    json_free(j);
    emodel_free(&m);
    if (rc) ERR("cannot write %s", out);
    scene_rebuild();
    sappend(&r->line, "ok %s: %s = %s mirrored (%d bone%s swapped left/right%s)", a[2], a[4], a[3], renamed, renamed == 1 ? "" : "s",
            kept ? ", some left/right names had no counterpart and were kept" : "");
}

static void ent_info(Reply *r, const char *id) {
    EModel m;
    if (ent_load(id, &m, NULL)) { sappend(&r->line, "err %s", m.err); emodel_free(&m); return; }
    item_lights_init();
    V3 lo, hi;
    ent_bbox_rest(&m, &lo, &hi);
    Tex *t = m.tex[0] ? tex_get(m.tex) : NULL;
    r->has_data = 1;
    Str *o = &r->data;
    sappend(o, "file\t%s%s\n", m.file, m.src == 2 ? "  (vanilla)" : "");
    sappend(o, "texture\t%s %s (texture_size %dx%d", m.tex[0] ? m.tex : "(none)", t && t->src ? "" : "MISSING", m.tw, m.th);
    if (t && t->src) sappend(o, ", file %dx%d", t->w, t->h);
    sappend(o, ")%s%s\n", m.glow[0] ? "  glow " : "", m.glow);
    if (lo.x < 1e8f)
        sappend(o, "size\t%.2f wide x %.2f tall x %.2f long blocks at rest (world x %.2f..%.2f, y %.2f..%.2f above the feet, z %.2f..%.2f standing at yaw 0, facing south +z; the model's front is its -z)\n",
                hi.x - lo.x, hi.y, hi.z - lo.z, lo.x, hi.x, lo.y, hi.y, lo.z, hi.z);
    if (m.has_hit) sappend(o, "hitbox\t%.2f x %.2f blocks\n", m.hit_w, m.hit_h);
    sappend(o, "eyes\t%.2f blocks up: the game lights the whole model by the block there (\"eye_height\"; default 0.85 x hitbox height)\n", m.eye);
    if (m.scale != 1 || m.shadow) sappend(o, "render\tscale %g shadow %g\n", m.scale, m.shadow);
    /* texture coverage */
    int used = 0;
    unsigned char *cov = calloc((size_t)m.tw * m.th, 1);
    for (int i = 0; i < m.nc; i++) {
        EFace f[6];
        int nf = ent_faces(&m.c[i], f);
        for (int k = 0; k < nf; k++)
            for (int yy = (int)f[k].y; yy < (int)ceilf(f[k].y + f[k].h); yy++)
                for (int xx = (int)f[k].x; xx < (int)ceilf(f[k].x + f[k].w); xx++)
                    if (xx >= 0 && yy >= 0 && xx < m.tw && yy < m.th && !cov[yy * m.tw + xx]) { cov[yy * m.tw + xx] = 1; used++; }
    }
    free(cov);
    sappend(o, "parts\t%d parts, %d cubes, %d%% of the sheet used\n", m.np - 1, m.nc, (m.tw > 0 && m.th > 0) ? used * 100 / (m.tw * m.th) : 0);
    for (int i = 1; i < m.np; i++) {
        const EPart *p = &m.p[i];
        sappend(o, "  %*s%s  pivot %g %g %g", p->depth * 2, "", p->name, p->pivot[0], p->pivot[1], p->pivot[2]);
        if (p->rot[0] || p->rot[1] || p->rot[2]) sappend(o, "  rot %g %g %g", p->rot[0], p->rot[1], p->rot[2]);
        if (p->scale[0] != 1 || p->scale[1] != 1 || p->scale[2] != 1) sappend(o, "  scale %g %g %g", p->scale[0], p->scale[1], p->scale[2]);
        for (int c = 0; c < p->nc; c++) {
            const ECube *q = &m.c[p->c0 + c];
            sappend(o, "%s %gx%gx%g", c ? "," : "  cubes", q->size[0], q->size[1], q->size[2]);
        }
        sappend(o, "\n");
    }
    for (int i = 0; i < m.na; i++) {
        const EAnim *a = &m.a[i];
        sappend(o, "anim\t%s %gs%s, %d channel%s:", a->name, a->len, a->loop ? " loop" : "", a->nch, a->nch == 1 ? "" : "s");
        for (int c = 0; c < a->nch; c++) {
            const EChan *ch = &m.ch[a->ch0 + c];
            sappend(o, " %s.%s", m.p[ch->part].name, ch->target == 0 ? "pos" : ch->target == 1 ? "rot" : "scale");
        }
        sappend(o, "\n");
    }
    if (m.warn.len) sappend(o, "warnings\n%s", m.warn.buf);
    sappend(&r->line, "ok %s: %d parts, %d cubes, %d animation%s", m.id, m.np - 1, m.nc, m.na, m.na == 1 ? "" : "s");
    emodel_free(&m);
}

static void ent_faces_cmd(Reply *r, char **a, int n) {
    char *part = take_opt(a, &n, "--part");
    if (n != 3) ERR("usage: entity faces ID [--part NAME]");
    EModel m;
    if (ent_load(a[2], &m, NULL)) { sappend(&r->line, "err %s", m.err); emodel_free(&m); return; }
    r->has_data = 1;
    sappend(&r->data, "# PART CUBE FACE X Y W H (texture pixels on the %dx%d sheet). Faces are named for the creature: front = its face (-z).\n"
                      "# Sides read as seen from outside, upright; top as seen from above with the front edge at the bottom of the rect;\n"
                      "# bottom as seen from above through the body (front edge at the bottom). left/right are the creature's own.\n", m.tw, m.th);
    int cnt = 0;
    for (int i = 0; i < m.nc; i++) {
        const EPart *p = &m.p[m.c[i].part];
        if (part && strcmp(part, p->name)) continue;
        EFace f[6];
        int nf = ent_faces(&m.c[i], f);
        for (int k = 0; k < nf; k++, cnt++)
            sappend(&r->data, "%s %d %s %g %g %g %g%s\n", p->name, i - p->c0, f[k].name, f[k].x, f[k].y, f[k].w, f[k].h, m.c[i].mirror ? " mirrored" : "");
    }
    sappend(&r->line, "ok %d faces", cnt);
    emodel_free(&m);
}

/* ------------------------------------------------------------ export to Java */

static void jf(Str *o, float v) {
    char b[64];
    if (fabsf(v - rintf(v)) < 1e-6f) snprintf(b, sizeof b, "%.1fF", rintf(v) == 0 ? 0.0f : rintf(v));
    else {
        snprintf(b, sizeof b, "%.5f", v);
        size_t l = strlen(b);
        while (l > 1 && b[l - 1] == '0') b[--l] = 0;
        strcat(b, "F");
    }
    sappend(o, "%s", b);
}
static void jf3(Str *o, const float v[3]) { jf(o, v[0]); sappend(o, ", "); jf(o, v[1]); sappend(o, ", "); jf(o, v[2]); }

static void camel(const char *s, char *out, size_t n, int upper) {
    size_t k = 0;
    int up = upper;
    for (; *s && k + 1 < n; s++) {
        if (*s == '_' || *s == '-' || *s == '/' || *s == '.') { up = 1; continue; }
        out[k++] = up ? (char)toupper((unsigned char)*s) : *s;
        up = 0;
    }
    out[k] = 0;
    if (k && isdigit((unsigned char)out[0]) && k + 2 < n) { memmove(out + 1, out, k + 1); out[0] = '_'; }
}

static void ent_export(Reply *r, char **a, int n) {
    char *pkg = take_opt(a, &n, "--package"), *dir = take_opt(a, &n, "--dir"), *cls = take_opt(a, &n, "--class");
    if (n != 3 || !pkg || !dir) ERR("usage: entity export ID --package PKG --dir JAVA_SOURCE_ROOT [--class NAME]");
    if (dir[0] != '/') ERR("--dir must be absolute");
    EModel m;
    if (ent_load(a[2], &m, NULL)) { sappend(&r->line, "err %s", m.err); emodel_free(&m); return; }
    RId rid;
    rid_parse(m.id, &rid, NULL);
    const char *base = strrchr(rid.path, '/') ? strrchr(rid.path, '/') + 1 : rid.path;
    char cn[128], an[160];
    if (cls) snprintf(cn, sizeof cn, "%s", cls);
    else { char b[120]; camel(base, b, sizeof b, 1); snprintf(cn, sizeof cn, "%sModel", b); }
    char sn[160];
    { char b[120]; snprintf(b, sizeof b, "%s", cn); size_t l = strlen(b); if (l > 5 && !strcmp(b + l - 5, "Model")) b[l - 5] = 0; snprintf(an, sizeof an, "%sAnimation", b); snprintf(sn, sizeof sn, "%sRenderState", b); }
    int nst = 0; /* animations other than walk play from AnimationStates in a render state of their own */
    for (int i = 0; i < m.na; i++) if (strcmp(m.a[i].name, "walk")) nst++;
    const char *stype = nst ? sn : "LivingEntityRenderState";
    char pdir[PATH_MAX];
    snprintf(pdir, sizeof pdir, "%s/%s", dir, pkg);
    for (char *p = pdir + strlen(dir) + 1; *p; p++) if (*p == '.') *p = '/';
    Str o = {0};
    sappend(&o, "package %s;\n\n", pkg);
    if (m.na) sappend(&o, "import net.minecraft.client.animation.KeyframeAnimation;\n");
    sappend(&o, "import net.minecraft.client.model.EntityModel;\nimport net.minecraft.client.model.geom.ModelLayerLocation;\n"
                "import net.minecraft.client.model.geom.ModelPart;\nimport net.minecraft.client.model.geom.PartPose;\n"
                "import net.minecraft.client.model.geom.builders.CubeDeformation;\nimport net.minecraft.client.model.geom.builders.CubeListBuilder;\n"
                "import net.minecraft.client.model.geom.builders.LayerDefinition;\nimport net.minecraft.client.model.geom.builders.MeshDefinition;\n"
                "import net.minecraft.client.model.geom.builders.PartDefinition;\n"
                "import net.minecraft.client.renderer.entity.state.LivingEntityRenderState;\n");
    int faces_used = 0;
    for (int i = 0; i < m.nc; i++) if (m.c[i].faces != 63) faces_used = 1;
    if (faces_used) sappend(&o, "import java.util.EnumSet;\nimport net.minecraft.core.Direction;\n");
    sappend(&o, "import net.minecraft.resources.Identifier;\n\n");
    sappend(&o, "/**\n * Generated by cube from %s (assets/%s/cube/entity/%s.json): edit that file and export again.\n"
                " * Register the layer on the client: EntityModelLayerRegistry.registerModelLayer(%s.LAYER, %s::createBodyLayer);\n"
                " * Render with TEXTURE.%s\n */\n",
            m.id, rid.ns, rid.path, cn, cn,
            nst ? "\n * Animations: walk (if any) follows the walk cycle; each other one plays while its AnimationState in the render\n"
                  " * state runs: keep matching AnimationStates on the entity, start/stop them there (e.g. idleAnimationState.startIfStopped(tickCount)),\n"
                  " * and copy them in the renderer's extractRenderState (state.idleAnimationState.copyFrom(entity.idleAnimationState))."
                : "");
    sappend(&o, "public class %s extends EntityModel<%s> {\n", cn, stype);
    sappend(&o, "\tpublic static final ModelLayerLocation LAYER = new ModelLayerLocation(Identifier.fromNamespaceAndPath(\"%s\", \"%s\"), \"main\");\n", rid.ns, rid.path);
    if (m.tex[0]) {
        RId tr;
        rid_parse(m.tex, &tr, NULL);
        sappend(&o, "\tpublic static final Identifier TEXTURE = Identifier.fromNamespaceAndPath(\"%s\", \"textures/%s.png\");\n", tr.ns, tr.path);
    }
    if (m.glow[0]) {
        RId tr;
        rid_parse(m.glow, &tr, NULL);
        sappend(&o, "\t/** full-bright layer: RenderTypes.eyes(GLOW_TEXTURE), like spider and enderman eyes */\n");
        sappend(&o, "\tpublic static final Identifier GLOW_TEXTURE = Identifier.fromNamespaceAndPath(\"%s\", \"textures/%s.png\");\n", tr.ns, tr.path);
    }
    char (*fn)[80] = calloc((size_t)(m.np ? m.np : 1), sizeof *fn);
    snprintf(fn[0], sizeof fn[0], "root");
    static const char *const RESERVED[] = {"root", "mesh", "state", "abstract", "assert", "boolean", "break", "byte", "case", "catch", "char",
        "class", "const", "continue", "default", "do", "double", "else", "enum", "extends", "final", "finally", "float", "for", "goto", "if",
        "implements", "import", "instanceof", "int", "interface", "long", "native", "new", "package", "private", "protected", "public",
        "return", "short", "static", "strictfp", "super", "switch", "synchronized", "this", "throw", "throws", "transient", "try", "void",
        "volatile", "while", "var", "record", "yield", "LAYER", "TEXTURE", "GLOW_TEXTURE", NULL};
    for (int i = 1; i < m.np; i++) {
        camel(m.p[i].name, fn[i], sizeof fn[i] - 8, 0);
        int clash = key_in(fn[i], RESERVED);
        for (int k = 1; k < i && !clash; k++) clash = !strcmp(fn[k], fn[i]);
        if (clash) { char b[80]; snprintf(b, sizeof b, "%.60sPart%d", fn[i], i); snprintf(fn[i], sizeof fn[i], "%s", b); }
    }
    for (int i = 1; i < m.np; i++) sappend(&o, "\tpublic final ModelPart %s;\n", fn[i]);
    for (int i = 0; i < m.na; i++) { char b[80]; camel(m.a[i].name, b, sizeof b, 0); sappend(&o, "\tpublic final KeyframeAnimation %sAnimation;\n", b); }
    sappend(&o, "\n\tpublic %s(ModelPart root) {\n\t\tsuper(root);\n", cn);
    for (int i = 1; i < m.np; i++)
        sappend(&o, "\t\tthis.%s = %s%s.getChild(\"%s\");\n", fn[i], m.p[i].parent > 0 ? "this." : "", fn[m.p[i].parent], m.p[i].name);
    for (int i = 0; i < m.na; i++) {
        char b[80], c[80];
        camel(m.a[i].name, b, sizeof b, 0);
        snprintf(c, sizeof c, "%s", m.a[i].name);
        for (char *p = c; *p; p++) *p = (char)toupper((unsigned char)*p);
        for (char *p = c; *p; p++) if (!isalnum((unsigned char)*p)) *p = '_';
        sappend(&o, "\t\tthis.%sAnimation = %s.%s.bake(root);\n", b, an, c);
    }
    sappend(&o, "\t}\n\n\tpublic static LayerDefinition createBodyLayer() {\n\t\tMeshDefinition mesh = new MeshDefinition();\n\t\tPartDefinition root = mesh.getRoot();\n");
    for (int i = 1; i < m.np; i++) {
        const EPart *p = &m.p[i];
        int has_kids = 0;
        for (int k = i + 1; k < m.np; k++) if (m.p[k].parent == i) has_kids = 1;
        sappend(&o, "\t\t");
        if (has_kids) sappend(&o, "PartDefinition %s = ", fn[i]);
        sappend(&o, "%s.addOrReplaceChild(\"%s\", CubeListBuilder.create()", fn[p->parent], p->name);
        int mir = 0;
        for (int c = 0; c < p->nc; c++) {
            const ECube *q = &m.c[p->c0 + c];
            sappend(&o, "\n\t\t\t.texOffs(%d, %d)", (int)q->u, (int)q->v);
            if (q->mirror != mir) { sappend(&o, q->mirror ? ".mirror()" : ".mirror(false)"); mir = q->mirror; }
            sappend(&o, ".addBox(");
            jf3(&o, q->from);
            sappend(&o, ", ");
            jf3(&o, q->size);
            int grow = q->grow[0] || q->grow[1] || q->grow[2];
            if (q->faces != 63) {
                sappend(&o, ", EnumSet.of(");
                int first = 1;
                for (int d = 0; d < 6; d++) if (q->faces & (1 << d)) { sappend(&o, "%sDirection.%s", first ? "" : ", ", d == 0 ? "DOWN" : d == 1 ? "UP" : d == 2 ? "NORTH" : d == 3 ? "SOUTH" : d == 4 ? "WEST" : "EAST"); first = 0; }
                sappend(&o, ")");
                if (grow) ewarn(&m, "part %s cube %d: the game has no addBox with both faces and inflate; inflate dropped", p->name, c);
            } else if (q->us != 1 || q->vs != 1) {
                sappend(&o, ", new CubeDeformation(");
                jf3(&o, q->grow);
                sappend(&o, "), ");
                jf(&o, q->us);
                sappend(&o, ", ");
                jf(&o, q->vs);
            } else if (grow) {
                sappend(&o, ", new CubeDeformation(");
                if (q->grow[0] == q->grow[1] && q->grow[1] == q->grow[2]) jf(&o, q->grow[0]);
                else jf3(&o, q->grow);
                sappend(&o, ")");
            }
            sappend(&o, ")");
        }
        if (mir) sappend(&o, ".mirror(false)");
        sappend(&o, ",\n\t\t\t");
        int rot = p->rot[0] || p->rot[1] || p->rot[2], scl = p->scale[0] != 1 || p->scale[1] != 1 || p->scale[2] != 1;
        if (scl) {
            sappend(&o, "new PartPose(");
            jf3(&o, p->pivot);
            float rr[3] = {rad(p->rot[0]), rad(p->rot[1]), rad(p->rot[2])};
            sappend(&o, ", ");
            jf3(&o, rr);
            sappend(&o, ", ");
            jf3(&o, p->scale);
            sappend(&o, "));\n");
        } else if (rot) {
            float rr[3] = {rad(p->rot[0]), rad(p->rot[1]), rad(p->rot[2])};
            sappend(&o, "PartPose.offsetAndRotation(");
            jf3(&o, p->pivot);
            sappend(&o, ", ");
            jf3(&o, rr);
            sappend(&o, "));\n");
        } else {
            sappend(&o, "PartPose.offset(");
            jf3(&o, p->pivot);
            sappend(&o, "));\n");
        }
    }
    sappend(&o, "\t\treturn LayerDefinition.create(mesh, %d, %d);\n\t}\n\n", m.tw, m.th);
    sappend(&o, "\t@Override\n\tpublic void setupAnim(%s state) {\n\t\tsuper.setupAnim(state);\n", stype);
    int head = ent_find_part(&m, "head");
    if (head >= 0) sappend(&o, "\t\tthis.head.yRot += state.yRot * ((float) Math.PI / 180.0F);\n\t\tthis.head.xRot += state.xRot * ((float) Math.PI / 180.0F);\n");
    for (int i = 0; i < m.na; i++) {
        char b[80];
        camel(m.a[i].name, b, sizeof b, 0);
        if (!strcmp(m.a[i].name, "walk")) sappend(&o, "\t\tthis.walkAnimation.applyWalk(state.walkAnimationPos, state.walkAnimationSpeed, 1.0F, 1.0F);\n");
        else sappend(&o, "\t\tthis.%sAnimation.apply(state.%sAnimationState, state.ageInTicks);\n", b, b);
    }
    sappend(&o, "\t}\n}\n");
    char mpath[PATH_MAX], apath[PATH_MAX];
    snprintf(mpath, sizeof mpath, "%s/%s.java", pdir, cn);
    snprintf(apath, sizeof apath, "%s/%s.java", pdir, an);
    int rc = mkdirs_for(mpath) || write_file(mpath, o.buf, o.len);
    sfree(&o);
    if (!rc && m.na) {
        sappend(&o, "package %s;\n\nimport net.minecraft.client.animation.AnimationChannel;\nimport net.minecraft.client.animation.AnimationDefinition;\n"
                    "import net.minecraft.client.animation.Keyframe;\nimport net.minecraft.client.animation.KeyframeAnimations;\n\n"
                    "/** Generated by cube from %s: edit the JSON and export again. */\npublic final class %s {\n", pkg, m.id, an);
        for (int i = 0; i < m.na; i++) {
            const EAnim *ad = &m.a[i];
            char c[80];
            snprintf(c, sizeof c, "%s", ad->name);
            for (char *p = c; *p; p++) *p = isalnum((unsigned char)*p) ? (char)toupper((unsigned char)*p) : '_';
            sappend(&o, "\tpublic static final AnimationDefinition %s = AnimationDefinition.Builder.withLength(", c);
            jf(&o, ad->len);
            sappend(&o, ")%s", ad->loop ? ".looping()" : "");
            for (int k = 0; k < ad->nch; k++) {
                const EChan *ch = &m.ch[ad->ch0 + k];
                static const char *TG[3] = {"POSITION", "ROTATION", "SCALE"}, *VF[3] = {"posVec", "degreeVec", "scaleVec"};
                sappend(&o, "\n\t\t.addAnimation(\"%s\", new AnimationChannel(AnimationChannel.Targets.%s", m.p[ch->part].name, TG[ch->target]);
                for (int q = 0; q < ch->nk; q++) {
                    const EKey *kk = &m.k[ch->k0 + q];
                    int split = memcmp(kk->pre, kk->post, sizeof kk->pre) != 0;
                    sappend(&o, ",\n\t\t\tnew Keyframe(");
                    jf(&o, kk->t);
                    sappend(&o, ", KeyframeAnimations.%s(", VF[ch->target]);
                    jf3(&o, split ? kk->pre : kk->post);
                    sappend(&o, ")");
                    if (split) { sappend(&o, ", KeyframeAnimations.%s(", VF[ch->target]); jf3(&o, kk->post); sappend(&o, ")"); }
                    sappend(&o, ", AnimationChannel.Interpolations.%s)", kk->cat ? "CATMULLROM" : "LINEAR");
                }
                sappend(&o, "))");
            }
            sappend(&o, "\n\t\t.build();\n\n");
        }
        sappend(&o, "\tprivate %s() {\n\t}\n}\n", an);
        rc = write_file(apath, o.buf, o.len);
        sfree(&o);
    }
    char spath[PATH_MAX];
    snprintf(spath, sizeof spath, "%s/%s.java", pdir, sn);
    if (!rc && nst) {
        sappend(&o, "package %s;\n\nimport net.minecraft.client.renderer.entity.state.LivingEntityRenderState;\nimport net.minecraft.world.entity.AnimationState;\n\n"
                    "/** Generated by cube from %s: one AnimationState per animation of %s (walk follows the walk cycle instead). */\n"
                    "public class %s extends LivingEntityRenderState {\n", pkg, m.id, cn, sn);
        for (int i = 0; i < m.na; i++) {
            if (!strcmp(m.a[i].name, "walk")) continue;
            char b[80];
            camel(m.a[i].name, b, sizeof b, 0);
            sappend(&o, "\tpublic final AnimationState %sAnimationState = new AnimationState();\n", b);
        }
        sappend(&o, "}\n");
        rc = write_file(spath, o.buf, o.len);
        sfree(&o);
    }
    free(fn);
    if (rc) { emodel_free(&m); ERR("cannot write under %s", pdir); }
    r->has_data = 1;
    sappend(&r->data, "%s\n", mpath);
    if (m.na) sappend(&r->data, "%s\n", apath);
    if (nst) sappend(&r->data, "%s\n", spath);
    if (m.warn.len) sappend(&r->data, "warnings\n%s", m.warn.buf);
    sappend(&r->line, "ok %s%s%s", cn, m.na ? " + animations" : "", nst ? " + render state" : "");
    emodel_free(&m);
}

/* ------------------------------------------------------------ commands */

static int eplace_parse(Reply *r, char **a, int n, EPlace *pl) {
    /* a: ID [--yaw D] [--anim A,B] [--time S] [--texture TEX] (options already taken by caller) */
    (void)n;
    RId rid;
    if (rid_parse(a[0], &rid, NULL)) { sappend(&r->line, "err bad entity id %s", a[0]); return -1; }
    rid_str(&rid, pl->id, sizeof pl->id);
    char p[PATH_MAX];
    if (!res_find("cube/entity", &rid, ".json", p, sizeof p, NULL)) { sappend(&r->line, "err entity %s not found (entity list)", pl->id); return -1; }
    return 0;
}

static int eplace_opts(Reply *r, char **a, int *n, EPlace *pl) {
    char *yaw = take_opt(a, n, "--yaw"), *an = take_opt(a, n, "--anim"), *tm = take_opt(a, n, "--time"), *tx = take_opt(a, n, "--texture");
    if ((yaw && parse_f(yaw, &pl->yaw)) || (tm && parse_f(tm, &pl->toff))) { sappend(&r->line, "err --yaw DEG (0 faces south), --time SECONDS"); return -1; }
    if (an) snprintf(pl->anims, sizeof pl->anims, "%s", an);
    if (tx) {
        RId t;
        if (rid_parse(tx, &t, NULL)) { sappend(&r->line, "err bad texture id %s", tx); return -1; }
        rid_str(&t, pl->tex, sizeof pl->tex);
    }
    return 0;
}

static void eplace_line(Str *o, const EPlace *e) {
    sappend(o, "entity %g %g %g %s", e->x, e->y + 0.5f, e->z, e->id); /* the cell, as typed */
    if (e->yaw) sappend(o, " --yaw %g", e->yaw);
    if (e->anims[0]) sappend(o, " --anim %s", e->anims);
    if (e->toff) sappend(o, " --time %g", e->toff);
    if (e->tex[0]) sappend(o, " --texture %s", e->tex);
    sappend(o, "\n");
}

/* scene entity X Y Z ID [...] | scene entity remove N | scene entity clear ; 0 ok */
static int scene_entity_op(Reply *r, char **a, int n) {
    if (n == 2 && !strcmp(a[1], "clear")) { neplaces = 0; return 0; }
    if (n == 3 && !strcmp(a[1], "remove")) {
        int k;
        if (parse_i(a[2], &k) || k < 0 || k >= neplaces) { sappend(&r->line, "err scene entity remove N (0..%d, the order of scene list)", neplaces - 1); return -1; }
        memmove(&eplaces[k], &eplaces[k + 1], sizeof(EPlace) * (size_t)(neplaces - k - 1));
        neplaces--;
        return 0;
    }
    EPlace pl;
    memset(&pl, 0, sizeof pl);
    if (eplace_opts(r, a, &n, &pl)) return -1;
    float v[3];
    if (n != 5 || parse_f(a[1], &v[0]) || parse_f(a[2], &v[1]) || parse_f(a[3], &v[2])) {
        sappend(&r->line, "err usage: scene entity X Y Z ID [--yaw DEG] [--anim A,B] [--time S] [--texture TEX] (X Y Z: the block cell it stands in; decimals move it within)");
        return -1;
    }
    if (eplace_parse(r, a + 4, 1, &pl)) return -1;
    pl.x = v[0]; pl.y = v[1] - 0.5f; pl.z = v[2];
    if (neplaces == capeplaces) { capeplaces = capeplaces ? capeplaces * 2 : 16; eplaces = realloc(eplaces, sizeof(EPlace) * (size_t)capeplaces); }
    eplaces[neplaces++] = pl;
    return 0;
}

static void ent_list(Str *o, int *count, const char *filter) { list_resources("cube/entity", ".json", filter, o, count); }

static const char ENT_TEMPLATE[] =
    "{\n"
    "  \"texture\": \"%s\",\n"
    "  \"texture_size\": [64, 64],\n"
    "  \"hitbox\": [0.6, 1.8],\n"
    "  \"shadow\": 0.5,\n"
    "  \"parts\": {\n"
    "    \"body\": {\n"
    "      \"pivot\": [0, 24, 0],\n"
    "      \"cubes\": [{\"uv\": [0, 0], \"from\": [-4, -24, -2], \"size\": [8, 12, 4]}],\n"
    "      \"children\": {\n"
    "        \"head\": {\"pivot\": [0, -24, 0], \"cubes\": [{\"uv\": [0, 16], \"from\": [-4, -8, -4], \"size\": [8, 8, 8]}]}\n"
    "      }\n"
    "    },\n"
    "    \"right_leg\": {\"pivot\": [-2, 12, 0], \"cubes\": [{\"uv\": [32, 0], \"from\": [-2, 0, -2], \"size\": [4, 12, 4]}]},\n"
    "    \"left_leg\": {\"pivot\": [2, 12, 0], \"cubes\": [{\"uv\": [32, 0], \"from\": [-2, 0, -2], \"size\": [4, 12, 4], \"mirror\": true}]}\n"
    "  },\n"
    "  \"animations\": {\n"
    "    \"walk\": {\"length\": 1, \"loop\": true, \"bones\": {\n"
    "      \"right_leg\": {\"rotation\": [[0, [30, 0, 0]], [0.5, [-30, 0, 0]], [1, [30, 0, 0]]]},\n"
    "      \"left_leg\": {\"rotation\": [[0, [-30, 0, 0]], [0.5, [30, 0, 0]], [1, [-30, 0, 0]]]}\n"
    "    }}\n"
    "  }\n"
    "}\n";

static void cmd_entity(Reply *r, char **a, int n, const char *payload, size_t plen) {
    if (n >= 2 && !strcmp(a[1], "list")) {
        int count;
        r->has_data = 1;
        ent_list(&r->data, &count, n > 2 ? a[2] : NULL);
        sappend(&r->line, "ok %d", count);
        return;
    }
    if (n == 3 && !strcmp(a[1], "get")) {
        RId rid;
        char p[PATH_MAX];
        if (rid_parse(a[2], &rid, NULL) || !res_find("cube/entity", &rid, ".json", p, sizeof p, NULL)) ERR("entity %s not found", a[2]);
        size_t l;
        char *d = read_file(p, &l);
        r->has_data = 1;
        if (d) { sputn(&r->data, d, l); free(d); }
        sappend(&r->line, "ok %s", p);
        return;
    }
    if (n == 3 && !strcmp(a[1], "info")) { ent_info(r, a[2]); return; }
    if (n >= 2 && !strcmp(a[1], "size")) { ent_size_cmd(r, a, n); return; }
    if (n >= 2 && !strcmp(a[1], "seam")) { ent_seam_cmd(r, a, n); return; }
    if (n >= 2 && !strcmp(a[1], "mirror")) { ent_mirror_cmd(r, a, n); return; }
    if (n >= 2 && !strcmp(a[1], "faces")) { ent_faces_cmd(r, a, n); return; }
    if (n >= 2 && !strcmp(a[1], "uvpack")) { ent_uvpack(r, a, n); return; }
    if (n >= 2 && !strcmp(a[1], "paint")) { ent_paint(r, a, n); return; }
    if (n >= 2 && !strcmp(a[1], "export")) { ent_export(r, a, n); return; }
    if (n >= 2 && !strcmp(a[1], "map")) {
        if (n != 4 || a[3][0] != '/') ERR("usage: entity map ID PATH");
        EModel m;
        if (ent_load(a[2], &m, NULL)) { sappend(&r->line, "err %s", m.err); emodel_free(&m); return; }
        r->has_data = 1;
        ent_map(r, &m, m.tex[0] ? tex_get(m.tex) : NULL, a[3]);
        sappend(&r->line, "ok %s", a[3]);
        emodel_free(&m);
        return;
    }
    if (n >= 3 && !strcmp(a[1], "set")) {
        if (n != 3 || !payload) ERR("usage: entity set ID < entity.json");
        char e[300];
        J *j = json_parse(payload, plen, e, sizeof e);
        if (!j) ERR("json: %s", e);
        EModel m;
        memset(&m, 0, sizeof m);
        if (j->t != J_OBJ || ent_parse(&m, j)) { json_free(j); sappend(&r->line, "err %s", m.err[0] ? m.err : "not an object"); emodel_free(&m); return; }
        /* cubes without "uv" keep the uv of the same part's same cube in the file being replaced,
           so a regenerated model keeps its painted layout */
        int kept = 0;
        {
            char e2[300];
            J *old = ent_json(a[2], e2, sizeof e2);
            if (old) {
                J *np_ = jget(j, "parts"), *op = jget(old, "parts");
                /* walk both trees by part name */
                J *stack_n[256], *stack_o[256];
                int sp = 0;
                if (np_ && op) { stack_n[sp] = np_; stack_o[sp++] = op; }
                while (sp) {
                    J *nn = stack_n[--sp], *oo = stack_o[sp];
                    for (int i = 0; nn->t == J_OBJ && i < nn->n; i++) {
                        J *npart = nn->items[i], *opart = jget(oo, nn->keys[i]);
                        if (!opart) continue;
                        J *nc = jget(npart, "cubes"), *oc = jget(opart, "cubes");
                        for (int k = 0; nc && oc && nc->t == J_ARR && oc->t == J_ARR && k < nc->n && k < oc->n; k++)
                            if (!jget(nc->items[k], "uv") && jget(oc->items[k], "uv")) { jset(nc->items[k], "uv", jclone(jget(oc->items[k], "uv"))); kept++; }
                        J *nch = jget(npart, "children"), *och = jget(opart, "children");
                        if (nch && och && nch->t == J_OBJ && och->t == J_OBJ && sp < 256) { stack_n[sp] = nch; stack_o[sp++] = och; }
                    }
                }
                if (!jget(j, "texture_size") && jget(old, "texture_size")) jset(j, "texture_size", jclone(jget(old, "texture_size")));
                if (!jget(j, "texture") && jget(old, "texture")) jset(j, "texture", jclone(jget(old, "texture")));
                json_free(old);
            }
        }
        char path[PATH_MAX], err[300];
        int rc = ent_write(a[2], j, path, sizeof path, err, sizeof err);
        json_free(j);
        if (rc) { emodel_free(&m); ERR("%s", err); }
        r->has_data = m.warn.len > 0;
        if (m.warn.len) sappend(&r->data, "%s", m.warn.buf);
        sappend(&r->line, "ok %s: %d parts, %d cubes, %d animation%s%s%s", path, m.np - 1, m.nc, m.na, m.na == 1 ? "" : "s",
                kept ? " (uvs kept from the old file for cubes without one)" : "", m.warn.len ? " (warnings below)" : "");
        emodel_free(&m);
        scene_rebuild();
        return;
    }
    if (n >= 3 && !strcmp(a[1], "new")) {
        char *tx = take_opt(a, &n, "--texture");
        if (n != 3) ERR("usage: entity new ID [--texture TEX]");
        RId rid;
        char p[PATH_MAX];
        if (rid_parse(a[2], &rid, NULL)) ERR("bad id %s", a[2]);
        res_path(p, sizeof p, S.project, "cube/entity", &rid, ".json");
        if (access(p, F_OK) == 0) ERR("%s exists (entity get / set)", p);
        char tid[300], id[300];
        rid_str(&rid, id, sizeof id);
        if (tx) snprintf(tid, sizeof tid, "%s", tx);
        else ent_default_tex(id, tid, sizeof tid);
        Str s = {0};
        sappend(&s, ENT_TEMPLATE, tid);
        int rc = mkdirs_for(p) || write_file(p, s.buf, s.len);
        sfree(&s);
        if (rc) ERR("cannot write %s", p);
        sappend(&r->line, "ok %s (a 2-legged placeholder with a walk; entity uvpack ID makes its texture)", p);
        return;
    }
    if (n == 3 && !strcmp(a[1], "delete")) {
        RId rid;
        char p[PATH_MAX];
        if (rid_parse(a[2], &rid, NULL)) ERR("bad id");
        res_path(p, sizeof p, S.project, "cube/entity", &rid, ".json");
        if (unlink(p)) ERR("%s: %s", p, strerror(errno));
        scene_rebuild();
        sappend(&r->line, "ok removed %s", p);
        return;
    }
    ERR("usage: entity list|get|set|new|delete|info|size|seam|mirror|faces|uvpack|map|paint|export (cube -h)");
}

/* show entity ID [--anim A,B] [--yaw D] [--time S] [--texture TEX] [--player] */
static int show_entity(Reply *r, char **a, int n) {
    EPlace pl;
    memset(&pl, 0, sizeof pl);
    int player = take_flag(a, &n, "--player");
    if (eplace_opts(r, a, &n, &pl)) return -1;
    if (n != 3) { sappend(&r->line, "err usage: show entity ID [--anim A,B] [--yaw DEG] [--time S] [--texture TEX] [--player]"); return -1; }
    if (eplace_parse(r, a + 2, 1, &pl)) return -1;
    pl.y = -0.5f;
    eshow = pl;
    eshow_player = player;
    show.kind = SHOW_ENTITY;
    snprintf(show.id, sizeof show.id, "%s", pl.id);
    return 0;
}

/* render entity PATH ID[,ID...] : turnaround sheet, a row per entity */
static void render_entity(Reply *r, char **a, int n) {
    char *an = take_opt(a, &n, "--anim"), *tm = take_opt(a, &n, "--time"), *vs = take_opt(a, &n, "--views"), *cs = take_opt(a, &n, "--cell");
    int lit = take_flag(a, &n, "--lit");
    if (n != 4 || a[2][0] != '/') ERR("usage: render entity PATH ID[@ANIM[+ANIM]][,ID...] [--anim A,B] [--time S] [--views scale,front,three,side,back,top,below] [--cell PX] [--lit]");
    int cell = 380;
    if (cs && (parse_i(cs, &cell) || cell < 96 || cell > 2048)) ERR("--cell PX (96..2048)");
    float toff = 0;
    if (tm && parse_f(tm, &toff)) ERR("--time SECONDS");
    static const struct { const char *name; float yaw, elev; } VIEWS[] = {
        {"scale", 25, 8}, {"front", 0, 4}, {"three", 35, 18}, {"side", 90, 4}, {"back", 180, 4}, {"top", 20, 62}, {"below", 25, -35}};
    int vl[8], nv = 0;
    {
        char b[256];
        snprintf(b, sizeof b, "%s", vs ? vs : "scale,front,three,side,back,top");
        for (char *t = strtok(b, ","); t; t = strtok(NULL, ",")) {
            int f = -1;
            for (int i = 0; i < 7; i++) if (!strcmp(t, VIEWS[i].name)) f = i;
            if (f < 0) ERR("views: scale front three side back top below");
            if (nv < 8) vl[nv++] = f;
        }
    }
    char ids[16][300], ianim[16][128];
    int ni = 0;
    {
        char b[4096];
        snprintf(b, sizeof b, "%s", a[3]);
        for (char *t = strtok(b, ","); t && ni < 16; t = strtok(NULL, ",")) {
            RId rid;
            char p[PATH_MAX], *at = strchr(t, '@');
            ianim[ni][0] = 0;
            if (at) { *at = 0; snprintf(ianim[ni], sizeof ianim[0], "%s", at + 1); for (char *c = ianim[ni]; *c; c++) if (*c == '+') *c = ','; }
            if (rid_parse(t, &rid, NULL) || !res_find("cube/entity", &rid, ".json", p, sizeof p, NULL)) ERR("entity %s not found", t);
            rid_str(&rid, ids[ni++], sizeof ids[0]);
        }
    }
    __typeof__(show) prev = show;
    EPlace peshow = eshow;
    int pplayer = eshow_player, plon = L.on, pfog = FOG.on, pgrid = S.grid;
    uint32_t pbg = S.bg;
    Camera pcam = S.cam;
    if (!lit) { L.on = 0; FOG.on = 0; S.bg = 0x3a3a3a; S.grid = 1; } /* a neutral studio, whatever the scene set */
    int lab = FONT_H + 8;
    Sheet sh;
    if (sheet_new(&sh, nv * cell, ni * (cell + lab))) { L.on = plon; ERR("out of memory"); }
    Target t;
    if (!target_alloc(&t, cell, cell)) { free(sh.px); L.on = plon; ERR("out of memory"); }
    r->has_data = 1;
    for (int e = 0; e < ni; e++) {
        for (int v = 0; v < nv; v++) {
            memset(&eshow, 0, sizeof eshow);
            snprintf(eshow.id, sizeof eshow.id, "%s", ids[e]);
            if (ianim[e][0]) snprintf(eshow.anims, sizeof eshow.anims, "%s", ianim[e]);
            else if (an) snprintf(eshow.anims, sizeof eshow.anims, "%s", an);
            eshow.toff = toff;
            eshow.y = -0.5f;
            eshow_player = !strcmp(VIEWS[vl[v]].name, "scale");
            show.kind = SHOW_ENTITY;
            snprintf(show.id, sizeof show.id, "%s", ids[e]);
            scene_rebuild();
            S.cam.fov = 40;
            cam_frame(VIEWS[vl[v]].yaw, VIEWS[vl[v]].elev);
            if (!strcmp(VIEWS[vl[v]].name, "scale")) { /* a little further: the player and the grid around them */
                float rad_ = S.extent * 0.87f, d = rad_ / sinf(rad(S.cam.fov) * 0.5f) * 1.05f;
                cam_orbit(VIEWS[vl[v]].yaw, VIEWS[vl[v]].elev, d);
            }
            render(&t, 0);
            int x = v * cell, y = e * (cell + lab);
            sheet_blit(&sh, t.px, cell, cell, x, y);
            char lb[400];
            if (!strcmp(VIEWS[vl[v]].name, "scale")) {
                EModel *m = ent_get(ids[e]);
                V3 lo = v3(0, 0, 0), hi = lo;
                const char *pa = eshow.anims[0] ? eshow.anims : NULL;
                if (!m->err[0]) ent_bbox_at(m, pa, toff, &lo, &hi);
                char when[200] = "at rest";
                if (pa) snprintf(when, sizeof when, "as %s at %gs", pa, toff);
                snprintf(lb, sizeof lb, "%s  %.2f tall%s%s", ids[e], hi.y, pa ? " " : "", pa ? when : "");
                sappend(&r->data, "%s: %.2f wide x %.2f tall x %.2f long blocks %s%s%s\n", ids[e], hi.x - lo.x, hi.y, hi.z - lo.z, when,
                        scene_note.len ? "; note: " : "", scene_note.len ? scene_note.buf : "");
            } else snprintf(lb, sizeof lb, "%s", VIEWS[vl[v]].name);
            draw_label(sh.px, sh.w, sh.h, x + 4, y + cell + 4, cell - 8, lb, 0xd8d8d8);
        }
    }
    target_free(&t);
    show = prev;
    eshow = peshow;
    eshow_player = pplayer;
    L.on = plon; FOG.on = pfog; S.bg = pbg; S.grid = pgrid;
    S.cam = pcam;
    scene_rebuild();
    int rc = png_write(a[2], sh.px, sh.w, sh.h, 0);
    free(sh.px);
    if (rc) ERR("cannot write %s", a[2]);
    sappend(&r->line, "ok %s: %d entit%s x %d views (%dx%d)", a[2], ni, ni == 1 ? "y" : "ies", nv, sh.w, sh.h);
}

/* ------------------------------------------------------------ check */

/* ------------------------------------------------------------ mob texture style */

/* the texels a model's faces use, scaled to the texture file */
static void ent_tex_mask(const EModel *m, const Tex *t, unsigned char *mask) {
    float sx = m->tw > 0 ? (float)t->w / m->tw : 1, sy = m->th > 0 ? (float)t->h / m->th : 1;
    for (int i = 0; i < m->nc; i++) {
        EFace f[6];
        int nf = ent_faces(&m->c[i], f);
        for (int k = 0; k < nf; k++) {
            float x0 = f[k].x, y0 = f[k].y, x1 = f[k].x + f[k].w, y1 = f[k].y + f[k].h;
            if (x1 < x0) { float q = x0; x0 = x1; x1 = q; }
            if (y1 < y0) { float q = y0; y0 = y1; y1 = q; }
            for (int y = (int)floorf(y0 * sy); y < (int)ceilf(y1 * sy); y++)
                for (int x = (int)floorf(x0 * sx); x < (int)ceilf(x1 * sx); x++)
                    if (x >= 0 && y >= 0 && x < t->w && y < t->h) mask[(size_t)y * t->w + x] = 1;
        }
    }
}

/* style of only the texels the faces use (frame 0): unused sheet area doesn't count */
static Style ent_masked_style(const Tex *t, const unsigned char *mask) {
    uint32_t *c = malloc(sizeof(uint32_t) * (size_t)t->w * t->h);
    for (size_t i = 0; i < (size_t)t->w * t->h; i++) c[i] = mask[i] ? t->px[i] : 0;
    Style st = style_of(c, t->w, t->w, t->h);
    free(c);
    return st;
}

/* every model of NS (project, or the vanilla dir) whose texture is T: their face masks */
static int ent_mask_for(const char *root, Tex *t, unsigned char *mask) {
    char ad[PATH_MAX];
    snprintf(ad, sizeof ad, "%s/assets", root);
    DIR *d = opendir(ad);
    struct dirent *de;
    int used = 0;
    while (d && (de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        char kd[PATH_MAX];
        snprintf(kd, sizeof kd, "%s/%s/cube/entity", ad, de->d_name);
        List l = {0};
        walk(kd, "", ".json", &l);
        for (int i = 0; i < l.n; i++) {
            char id[600];
            snprintf(id, sizeof id, "%s:%s", de->d_name, l.v[i]);
            EModel *m = ent_get(id);
            if (m->err[0] || !m->tex[0] || tex_get(m->tex) != t) continue;
            ent_tex_mask(m, t, mask);
            used++;
        }
        list_free(&l);
    }
    if (d) closedir(d);
    return used;
}

/* vanilla baseline: every vanilla mob sheet, masked to the faces that use it */
static struct { int n; char **name; Style *st; double p5[NMET], p50[NMET], p95[NMET]; int done; } EB;
static void entity_baseline(void) {
    if (EB.done) return;
    EB.done = 1;
    char kd[PATH_MAX];
    snprintf(kd, sizeof kd, "%s/assets/minecraft/cube/entity", S.vanilla);
    List l = {0};
    walk(kd, "", ".json", &l);
    EB.name = calloc((size_t)l.n + 1, sizeof(char *));
    EB.st = calloc((size_t)l.n + 1, sizeof(Style));
    Tex **seen = calloc((size_t)l.n + 1, sizeof(Tex *));
    int nseen = 0;
    for (int i = 0; i < l.n; i++) {
        char id[600];
        snprintf(id, sizeof id, "minecraft:%s", l.v[i]);
        EModel *m = ent_get(id);
        if (m->err[0] || !m->tex[0] || m->translucent) continue;
        Tex *t = tex_get(m->tex);
        if (!t->src || t->w * m->th != t->h * m->tw) continue;
        int dup = 0;
        for (int k = 0; k < nseen; k++) if (seen[k] == t) dup = 1;
        if (dup) continue;
        seen[nseen++] = t;
        unsigned char *mask = calloc((size_t)t->w * t->h, 1);
        ent_tex_mask(m, t, mask);
        Style st = ent_masked_style(t, mask);
        free(mask);
        if (!st.ok) continue;
        const char *nm = strchr(t->id, ':') ? strchr(t->id, ':') + 1 : t->id;
        EB.name[EB.n] = strdup(!strncmp(nm, "entity/", 7) ? nm + 7 : nm);
        EB.st[EB.n++] = st;
    }
    free(seen);
    list_free(&l);
    if (!EB.n) return;
    double *v = malloc(sizeof(double) * EB.n);
    for (int k = 0; k < NMET; k++) {
        for (int i = 0; i < EB.n; i++) v[i] = EB.st[i].m[k];
        qsort(v, (size_t)EB.n, sizeof *v, dcmp);
        EB.p5[k] = v[(int)(0.05 * (EB.n - 1) + 0.5)];
        EB.p50[k] = v[(int)(0.50 * (EB.n - 1) + 0.5)];
        EB.p95[k] = v[(int)(0.95 * (EB.n - 1) + 0.5)];
    }
    free(v);
}

static int entity_style_line(Str *o, Tex *t, int verbose) {
    entity_baseline();
    unsigned char *mask = calloc((size_t)t->w * t->h, 1);
    int used = ent_mask_for(S.project, t, mask);
    if (!used && t->src == 2) used = ent_mask_for(S.vanilla, t, mask);
    if (!used) memset(mask, 1, (size_t)t->w * t->h); /* no model names it: the whole sheet */
    Style s = ent_masked_style(t, mask);
    free(mask);
    if (!s.ok) { sappend(o, "%-36s  (mostly transparent: a glow or overlay layer, skipped)\n", t->id); return 0; }
    int hl[NMET], f = 0;
    for (int k = 0; k < NMET; k++) {
        hl[k] = 0;
        if (!EB.n) continue;
        if (s.m[k] > EB.p95[k] + 1e-9) hl[k] = 1;
        else if (s.m[k] < EB.p5[k] - 1e-9) hl[k] = -1;
        if (hl[k] && !(hl[k] < 0 && (k == M_STEPS || k == M_SPECKLE || k == M_COLOURS))) f++;
        else hl[k] = 0;
    }
    sappend(o, "%-36s %s  %dx%d mob sheet%s  colours %d  steps %.2f  same %.2f  speckle %.2f  contrast %.1f%s\n", t->id,
            f == 0 ? "ok       " : f == 1 ? "check    " : "off-style", t->w, t->h, used ? "" : " (no model uses it)", (int)s.m[M_COLOURS], s.m[M_STEPS],
            s.m[M_SAME], s.m[M_SPECKLE], s.m[M_CONTRAST], t->src == 2 ? "  (vanilla)" : "");
    for (int k = 0; k < NMET; k++)
        if (hl[k])
            sappend(o, "    %s %s (vanilla mobs p5..p95 %.3g..%.3g, median %.3g): %s\n", MET_NAME[k], hl[k] > 0 ? "high" : "low", EB.p5[k], EB.p95[k],
                    EB.p50[k], met_hint(k, hl[k] > 0));
    if (verbose || f) {
        int best[5], nb = 0;
        double bd[5];
        for (int i = 0; i < EB.n; i++) {
            double d = 0;
            for (int k = 0; k < NMET; k++) { double x = met_norm(k, s.m[k]) - met_norm(k, EB.st[i].m[k]); d += x * x; }
            d += pow((s.luma - EB.st[i].luma) / 60.0, 2);
            if (nb == 5 && d >= bd[4]) continue;
            int j = nb < 5 ? nb++ : 4;
            while (j > 0 && bd[j - 1] > d) { bd[j] = bd[j - 1]; best[j] = best[j - 1]; j--; }
            bd[j] = d; best[j] = i;
        }
        sappend(o, "    nearest vanilla mob sheets by these numbers: ");
        for (int i = 0; i < nb; i++) sappend(o, "%s%s", i ? ", " : "", EB.name[best[i]]);
        sappend(o, "\n");
    }
    return f;
}

/* two convex quads in one plane overlap by more than minov (block units) on every separating axis */
static int quads_overlap(const V3 *a, const V3 *b, V3 n, float minov) {
    V3 u = vsub(a[1], a[0]);
    float ul = vlen(u);
    if (ul < 1e-7f) return 0;
    u = vscale(u, 1 / ul);
    V3 v = vcross(n, u);
    float pa[4][2], pb[4][2];
    for (int i = 0; i < 4; i++) { pa[i][0] = dot(a[i], u); pa[i][1] = dot(a[i], v); pb[i][0] = dot(b[i], u); pb[i][1] = dot(b[i], v); }
    for (int s2 = 0; s2 < 2; s2++)
        for (int e = 0; e < 4; e++) {
            const float (*P)[2] = s2 ? (const float(*)[2])pb : (const float(*)[2])pa;
            float ax = -(P[(e + 1) % 4][1] - P[e][1]), ay = P[(e + 1) % 4][0] - P[e][0], al = sqrtf(ax * ax + ay * ay);
            if (al < 1e-9f) continue;
            ax /= al; ay /= al;
            float amin = 1e9f, amax = -1e9f, bmin = 1e9f, bmax = -1e9f;
            for (int i = 0; i < 4; i++) {
                float x = pa[i][0] * ax + pa[i][1] * ay, y = pb[i][0] * ax + pb[i][1] * ay;
                amin = fminf(amin, x); amax = fmaxf(amax, x); bmin = fminf(bmin, y); bmax = fmaxf(bmax, y);
            }
            if (fminf(amax, bmax) - fmaxf(amin, bmin) < minov) return 0;
        }
    return 1;
}

/* faces of different cubes in the same plane, facing the same way, overlapping: they flicker in game */
static void check_zfight(Chk *c, const char *file, const EModel *m) {
    M4 *mx = malloc(sizeof(M4) * (size_t)(m->np ? m->np : 1));
    ent_pose(m, NULL, 0, ent_root(m, v3(0, 0, 0), 0), mx);
    int q0 = nquad, *cq = malloc(sizeof(int) * (size_t)(m->nc + 1));
    Tex *tt = tex_get(m->tex[0] ? m->tex : "minecraft:missingno");
    for (int k = 0; k < m->nc; k++) { cq[k] = nquad; ent_cube_quads(&mx[m->c[k].part], m, &m->c[k], tt, EK_BODY, 0); }
    cq[m->nc] = nquad;
    int found = 0;
    for (int ca = 0; ca < m->nc; ca++)
        for (int cb = ca + 1; cb < m->nc; cb++) {
            int hit = 0;
            V3 hn = v3(0, 0, 0);
            for (int qa = cq[ca]; qa < cq[ca + 1] && !hit; qa++) {
                const V3 *A = quads[qa].p;
                V3 na = vcross(vsub(A[3], A[0]), vsub(A[1], A[0])); /* outward, as the renderer culls */
                if (vlen(na) < 1e-9f) continue;
                na = vscale(na, 1 / vlen(na));
                for (int qb = cq[cb]; qb < cq[cb + 1] && !hit; qb++) {
                    const V3 *B = quads[qb].p;
                    V3 nb = vcross(vsub(B[3], B[0]), vsub(B[1], B[0]));
                    if (vlen(nb) < 1e-9f) continue;
                    nb = vscale(nb, 1 / vlen(nb));
                    if (dot(na, nb) < 0.9995f || fabsf(dot(na, vsub(B[0], A[0]))) > 0.01f / 16) continue;
                    hit = quads_overlap(A, B, na, 0.5f / 16); /* slivers under half a pixel (vanilla legs overlap 0.2) go unseen */
                    if (hit) hn = na;
                }
            }
            if (hit && found++ < 6) {
                /* the creature's own face names (yaw 0 faces +z: its front is +z, its left is +x) */
                const char *fw = fabsf(hn.y) > 0.7f ? (hn.y > 0 ? "top" : "bottom") : fabsf(hn.z) > 0.7f ? (hn.z > 0 ? "front" : "back")
                               : fabsf(hn.x) > 0.7f ? (hn.x > 0 ? "left" : "right") : "slanted";
                ck(c, 0, file, "part %s cube %d and part %s cube %d: %s faces in the same plane overlap at rest: they flicker (z-fighting) unless code poses them apart; move one by a pixel or give it \"inflate\"",
                   m->p[m->c[ca].part].name, ca - m->p[m->c[ca].part].c0, m->p[m->c[cb].part].name, cb - m->p[m->c[cb].part].c0, fw);
            }
        }
    if (found > 6) ck(c, 0, file, "... %d more flickering face pairs", found - 6);
    nquad = q0;
    free(cq);
    free(mx);
}

static int check_entities(Chk *c) {
    int count = 0;
    char ad[PATH_MAX];
    snprintf(ad, sizeof ad, "%s/assets", S.project);
    DIR *d = opendir(ad);
    struct dirent *de;
    while (d && (de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        char kd[PATH_MAX];
        snprintf(kd, sizeof kd, "%s/%s/cube/entity", ad, de->d_name);
        List l = {0};
        walk(kd, "", ".json", &l);
        for (int i = 0; i < l.n; i++) {
            char id[600], file[PATH_MAX];
            snprintf(id, sizeof id, "%s:%s", de->d_name, l.v[i]);
            snprintf(file, sizeof file, "assets/%s/cube/entity/%s.json", de->d_name, l.v[i]);
            c->files++;
            count++;
            EModel m;
            if (ent_load(id, &m, NULL)) { ck(c, 2, file, "%s", m.err); emodel_free(&m); continue; }
            for (char *s = m.warn.buf, *e; s && *s; s = e) {
                e = strchr(s, '\n');
                if (e) *e++ = 0;
                ck(c, 1, file, "%s", s);
            }
            Tex *t = m.tex[0] ? tex_get(m.tex) : NULL;
            if (!m.tex[0]) ck(c, 2, file, "no \"texture\"");
            else if (!t->src) ck(c, 2, file, "texture %s not found", m.tex);
            else if (t->w != m.tw || t->h != m.th) {
                if (t->w * m.th == t->h * m.tw && t->w > m.tw) ck(c, 0, file, "texture %s is %dx%d, texture_size %dx%d: an HD sheet (vanilla never is)", m.tex, t->w, t->h, m.tw, m.th);
                else ck(c, 2, file, "texture %s is %dx%d but texture_size says %dx%d: uvs land in the wrong place", m.tex, t->w, t->h, m.tw, m.th);
            }
            if (m.glow[0] && !tex_get(m.glow)->src) ck(c, 2, file, "glow texture %s not found", m.glow);
            /* uv bounds, overlaps, see-through faces */
            unsigned short *own = calloc((size_t)m.tw * m.th, sizeof(unsigned short));
            int overl = 0, holes = 0;
            for (int k = 0; k < m.nc; k++) {
                const ECube *q = &m.c[k];
                const char *pn = m.p[q->part].name;
                int ci = k - m.p[q->part].c0;
                if (q->size[0] != floorf(q->size[0]) || q->size[1] != floorf(q->size[1]) || q->size[2] != floorf(q->size[2]))
                    ck(c, 0, file, "part %s cube %d: size %g %g %g is not whole pixels: its texels stretch", pn, ci, q->size[0], q->size[1], q->size[2]);
                EFace f[6];
                int nf = ent_faces(q, f);
                for (int fi = 0; fi < nf; fi++) {
                    int x0 = (int)floorf(f[fi].x), y0 = (int)floorf(f[fi].y), x1 = (int)ceilf(f[fi].x + f[fi].w), y1 = (int)ceilf(f[fi].y + f[fi].h);
                    if (x0 < 0 || y0 < 0 || x1 > m.tw || y1 > m.th) { ck(c, 2, file, "part %s cube %d: %s face %d,%d..%d,%d runs off the %dx%d sheet", pn, ci, f[fi].name, x0, y0, x1, y1, m.tw, m.th); continue; }
                    int opaque = 0, total = 0;
                    for (int yy = y0; yy < y1; yy++)
                        for (int xx = x0; xx < x1; xx++) {
                            unsigned short *o = &own[yy * m.tw + xx];
                            int me = k + 1;
                            if (*o && *o != me) {
                                const ECube *other = &m.c[*o - 1];
                                int twin = other->mirror != q->mirror && !memcmp(other->size, q->size, sizeof q->size) && (int)other->u == (int)q->u && (int)other->v == (int)q->v;
                                if (!twin && !overl++) ck(c, 1, file, "part %s cube %d shares texels with part %s (not a mirrored twin): painting one paints both", pn, ci, m.p[other->part].name);
                            } else *o = (unsigned short)me;
                            if (t && t->src && t->w == m.tw && t->h == m.th) {
                                total++;
                                if (t->px[(size_t)yy * t->w + xx] >> 24) opaque++;
                            }
                        }
                    if (total && !opaque && f[fi].w > 0 && f[fi].h > 0 && !m.translucent) {
                        if (holes++ < 8) ck(c, 1, file, "part %s cube %d: %s face is fully transparent (invisible in game; unpainted?)", pn, ci, f[fi].name);
                    }
                }
            }
            if (holes > 8) ck(c, 1, file, "... %d more fully transparent faces", holes - 8);
            if (overl > 1) ck(c, 1, file, "... %d more shared texels", overl - 1);
            free(own);
            if (!m.has_hit) ck(c, 0, file, "no \"hitbox\" [width, height]: the size the EntityType will need");
            if (!m.translucent) check_zfight(c, file, &m); /* overlays (armor, slime shells) sit on purpose */
            emodel_free(&m);
        }
        list_free(&l);
    }
    if (d) closedir(d);
    return count;
}

static void scene_entities_list(Str *o) { for (int i = 0; i < neplaces; i++) eplace_line(o, &eplaces[i]); }
static int scene_entities_count(void) { return neplaces; }
static void *scene_entities_save(int *n) {
    *n = neplaces;
    if (!neplaces) return NULL;
    void *p = malloc(sizeof(EPlace) * (size_t)neplaces);
    memcpy(p, eplaces, sizeof(EPlace) * (size_t)neplaces);
    return p;
}
static void scene_entities_restore(void *saved, int n) {
    if (n > capeplaces) { capeplaces = n; eplaces = realloc(eplaces, sizeof(EPlace) * (size_t)capeplaces); }
    if (n) memcpy(eplaces, saved, sizeof(EPlace) * (size_t)n);
    neplaces = n;
    free(saved);
}
