#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "util.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

/* ------------------------------------------------------------------ Str */

void sappend(Str *s, const char *fmt, ...) {
    va_list ap;
    for (;;) {
        size_t room = s->cap - s->len;
        va_start(ap, fmt);
        int n = s->buf ? vsnprintf(s->buf + s->len, room, fmt, ap) : -2;
        va_end(ap);
        if (n == -1) return;
        if (n >= 0 && (size_t)n < room) { s->len += (size_t)n; return; }
        size_t need = s->len + (n > 0 ? (size_t)n : 64) + 1;
        s->cap = need * 2;
        s->buf = realloc(s->buf, s->cap);
    }
}

void sputn(Str *s, const char *p, size_t n) {
    if (s->len + n + 1 > s->cap) { s->cap = (s->len + n + 1) * 2; s->buf = realloc(s->buf, s->cap); }
    memcpy(s->buf + s->len, p, n);
    s->len += n;
    s->buf[s->len] = 0;
}

void sfree(Str *s) { free(s->buf); s->buf = NULL; s->len = s->cap = 0; }

/* ----------------------------------------------------------------- JSON */

typedef struct { const char *p, *end; char *err; size_t errn; int depth; } JP;

static void jerr(JP *jp, const char *msg) {
    if (jp->err && !jp->err[0]) snprintf(jp->err, jp->errn, "%s", msg);
}

static void ws(JP *jp) {
    for (;;) {
        while (jp->p < jp->end && (*jp->p == ' ' || *jp->p == '\t' || *jp->p == '\n' || *jp->p == '\r')) jp->p++;
        /* tolerate // and block comments (some packs carry them) */
        if (jp->p + 1 < jp->end && jp->p[0] == '/' && jp->p[1] == '/') {
            while (jp->p < jp->end && *jp->p != '\n') jp->p++;
        } else if (jp->p + 1 < jp->end && jp->p[0] == '/' && jp->p[1] == '*') {
            jp->p += 2;
            while (jp->p + 1 < jp->end && !(jp->p[0] == '*' && jp->p[1] == '/')) jp->p++;
            jp->p += 2;
        } else return;
    }
}

J *jnew(JType t) { J *j = calloc(1, sizeof *j); j->t = t; return j; }
J *jnew_str(const char *s) { J *j = jnew(J_STR); j->str = strdup(s); return j; }
J *jnew_num(double v) { J *j = jnew(J_NUM); j->num = v; return j; }

static void jgrow(J *j) {
    if (j->n < j->cap) return;
    j->cap = j->cap ? j->cap * 2 : 4;
    j->items = realloc(j->items, sizeof(J *) * j->cap);
    if (j->t == J_OBJ) j->keys = realloc(j->keys, sizeof(char *) * j->cap);
}

void jpush(J *a, J *v) { jgrow(a); a->items[a->n++] = v; }

void jset(J *o, const char *k, J *v) {
    for (int i = 0; i < o->n; i++)
        if (!strcmp(o->keys[i], k)) { json_free(o->items[i]); o->items[i] = v; return; }
    jgrow(o);
    o->keys[o->n] = strdup(k);
    o->items[o->n++] = v;
}

void jdel(J *o, const char *k) {
    for (int i = 0; i < o->n; i++)
        if (!strcmp(o->keys[i], k)) {
            json_free(o->items[i]); free(o->keys[i]);
            memmove(o->items + i, o->items + i + 1, sizeof(J *) * (o->n - i - 1));
            memmove(o->keys + i, o->keys + i + 1, sizeof(char *) * (o->n - i - 1));
            o->n--;
            return;
        }
}

static int hexv(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static void utf8(Str *s, unsigned cp) {
    char b[4];
    if (cp < 0x80) { b[0] = (char)cp; sputn(s, b, 1); }
    else if (cp < 0x800) { b[0] = (char)(0xc0 | cp >> 6); b[1] = (char)(0x80 | (cp & 63)); sputn(s, b, 2); }
    else if (cp < 0x10000) { b[0] = (char)(0xe0 | cp >> 12); b[1] = (char)(0x80 | ((cp >> 6) & 63)); b[2] = (char)(0x80 | (cp & 63)); sputn(s, b, 3); }
    else { b[0] = (char)(0xf0 | cp >> 18); b[1] = (char)(0x80 | ((cp >> 12) & 63)); b[2] = (char)(0x80 | ((cp >> 6) & 63)); b[3] = (char)(0x80 | (cp & 63)); sputn(s, b, 4); }
}

static char *pstring(JP *jp) {
    if (jp->p >= jp->end || *jp->p != '"') { jerr(jp, "expected string"); return NULL; }
    jp->p++;
    Str s = {0};
    sputn(&s, "", 0);
    while (jp->p < jp->end && *jp->p != '"') {
        char c = *jp->p++;
        if (c != '\\') { sputn(&s, &c, 1); continue; }
        if (jp->p >= jp->end) break;
        c = *jp->p++;
        switch (c) {
        case 'n': sputn(&s, "\n", 1); break;
        case 't': sputn(&s, "\t", 1); break;
        case 'r': sputn(&s, "\r", 1); break;
        case 'b': sputn(&s, "\b", 1); break;
        case 'f': sputn(&s, "\f", 1); break;
        case 'u': {
            unsigned cp = 0;
            for (int i = 0; i < 4; i++) {
                int h = jp->p < jp->end ? hexv(*jp->p++) : -1;
                if (h < 0) { jerr(jp, "bad \\u escape"); sfree(&s); return NULL; }
                cp = cp << 4 | (unsigned)h;
            }
            utf8(&s, cp);
            break;
        }
        default: sputn(&s, &c, 1);
        }
    }
    if (jp->p >= jp->end) { jerr(jp, "unterminated string"); sfree(&s); return NULL; }
    jp->p++;
    return s.buf;
}

static J *pvalue(JP *jp) {
    ws(jp);
    if (jp->p >= jp->end) { jerr(jp, "unexpected end of input"); return NULL; }
    if (++jp->depth > 200) { jerr(jp, "nesting too deep"); return NULL; }
    J *r = NULL;
    char c = *jp->p;
    if (c == '{' || c == '[') {
        int obj = c == '{';
        r = jnew(obj ? J_OBJ : J_ARR);
        jp->p++;
        ws(jp);
        if (jp->p < jp->end && *jp->p == (obj ? '}' : ']')) { jp->p++; goto done; }
        for (;;) {
            char *key = NULL;
            ws(jp);
            if (obj) {
                if (!(key = pstring(jp))) goto fail;
                ws(jp);
                if (jp->p >= jp->end || *jp->p != ':') { free(key); jerr(jp, "expected ':'"); goto fail; }
                jp->p++;
            }
            J *v = pvalue(jp);
            if (!v) { free(key); goto fail; }
            if (obj) { jgrow(r); r->keys[r->n] = key; r->items[r->n++] = v; }
            else jpush(r, v);
            ws(jp);
            if (jp->p < jp->end && *jp->p == ',') {
                jp->p++;
                ws(jp); /* trailing comma tolerated */
                if (jp->p < jp->end && *jp->p == (obj ? '}' : ']')) { jp->p++; break; }
                continue;
            }
            if (jp->p < jp->end && *jp->p == (obj ? '}' : ']')) { jp->p++; break; }
            jerr(jp, obj ? "expected ',' or '}'" : "expected ',' or ']'");
            goto fail;
        }
    } else if (c == '"') {
        char *s = pstring(jp);
        if (!s) goto fail;
        r = jnew(J_STR);
        r->str = s;
    } else if (c == 't' && jp->end - jp->p >= 4 && !memcmp(jp->p, "true", 4)) {
        r = jnew(J_BOOL); r->num = 1; jp->p += 4;
    } else if (c == 'f' && jp->end - jp->p >= 5 && !memcmp(jp->p, "false", 5)) {
        r = jnew(J_BOOL); jp->p += 5;
    } else if (c == 'n' && jp->end - jp->p >= 4 && !memcmp(jp->p, "null", 4)) {
        r = jnew(J_NULL); jp->p += 4;
    } else {
        char buf[64];
        size_t n = 0;
        while (jp->p + n < jp->end && n < sizeof buf - 1 && strchr("+-0123456789.eE", jp->p[n])) n++;
        memcpy(buf, jp->p, n);
        buf[n] = 0;
        char *e;
        double v = strtod(buf, &e);
        if (!n || *e) { jerr(jp, "bad value"); return NULL; }
        jp->p += n;
        r = jnew_num(v);
    }
done:
    jp->depth--;
    return r;
fail:
    json_free(r);
    return NULL;
}

J *json_parse(const char *s, size_t len, char *err, size_t errn) {
    if (err && errn) err[0] = 0;
    JP jp = {s, s + len, err, errn, 0};
    J *r = pvalue(&jp);
    if (!r) {
        if (err && errn) {
            int line = 1;
            for (const char *q = s; q < jp.p; q++) line += *q == '\n';
            size_t l = strlen(err);
            snprintf(err + l, errn - l, " (line %d)", line);
        }
        return NULL;
    }
    ws(&jp);
    if (jp.p != jp.end) {
        if (err) snprintf(err, errn, "trailing data after JSON value");
        json_free(r);
        return NULL;
    }
    return r;
}

J *json_load(const char *path, char *err, size_t errn) {
    size_t n;
    char *d = read_file(path, &n);
    if (!d) { if (err) snprintf(err, errn, "%s: %s", path, strerror(errno)); return NULL; }
    J *j = json_parse(d, n, err, errn);
    free(d);
    return j;
}

void json_free(J *j) {
    if (!j) return;
    for (int i = 0; i < j->n; i++) {
        json_free(j->items[i]);
        if (j->keys) free(j->keys[i]);
    }
    free(j->items); free(j->keys); free(j->str); free(j);
}

J *jget(const J *o, const char *k) {
    if (!o || o->t != J_OBJ) return NULL;
    for (int i = 0; i < o->n; i++) if (!strcmp(o->keys[i], k)) return o->items[i];
    return NULL;
}
J *jat(const J *a, int i) { return a && a->t == J_ARR && i >= 0 && i < a->n ? a->items[i] : NULL; }
const char *jstr(const J *j) { return j && j->t == J_STR ? j->str : NULL; }
double jnum(const J *j, double def) { return j && (j->t == J_NUM || j->t == J_BOOL) ? j->num : def; }
int jbool(const J *j, int def) {
    if (!j) return def;
    if (j->t == J_BOOL || j->t == J_NUM) return j->num != 0;
    if (j->t == J_STR) return !strcmp(j->str, "true");
    return def;
}

J *jclone(const J *j) {
    if (!j) return NULL;
    J *r = jnew(j->t);
    r->num = j->num;
    if (j->str) r->str = strdup(j->str);
    for (int i = 0; i < j->n; i++) {
        if (j->t == J_OBJ) jset(r, j->keys[i], jclone(j->items[i]));
        else jpush(r, jclone(j->items[i]));
    }
    return r;
}

static void wstr(Str *o, const char *s) {
    sputn(o, "\"", 1);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { char b[2] = {'\\', (char)c}; sputn(o, b, 2); }
        else if (c == '\n') sputn(o, "\\n", 2);
        else if (c == '\t') sputn(o, "\\t", 2);
        else if (c < 0x20) sappend(o, "\\u%04x", c);
        else sputn(o, (const char *)&c, 1);
    }
    sputn(o, "\"", 1);
}

static int scalar_only(const J *j) {
    for (int i = 0; i < j->n; i++) if (j->items[i]->t == J_ARR || j->items[i]->t == J_OBJ) return 0;
    return 1;
}

static void wval(Str *o, const J *j, int ind) {
    switch (j->t) {
    case J_NULL: sputn(o, "null", 4); break;
    case J_BOOL: sappend(o, "%s", j->num ? "true" : "false"); break;
    case J_NUM:
        if (j->num == floor(j->num) && fabs(j->num) < 1e15) sappend(o, "%.0f", j->num);
        else sappend(o, "%.10g", j->num);
        break;
    case J_STR: wstr(o, j->str); break;
    case J_ARR:
        if (!j->n) { sputn(o, "[]", 2); break; }
        if (scalar_only(j)) { /* [0, 0, 16, 16] on one line */
            sputn(o, "[", 1);
            for (int i = 0; i < j->n; i++) { if (i) sputn(o, ", ", 2); wval(o, j->items[i], ind); }
            sputn(o, "]", 1);
            break;
        }
        sputn(o, "[\n", 2);
        for (int i = 0; i < j->n; i++) {
            sappend(o, "%*s", (ind + 1) * 2, "");
            wval(o, j->items[i], ind + 1);
            sappend(o, "%s\n", i + 1 < j->n ? "," : "");
        }
        sappend(o, "%*s]", ind * 2, "");
        break;
    case J_OBJ:
        if (!j->n) { sputn(o, "{}", 2); break; }
        sputn(o, "{\n", 2);
        for (int i = 0; i < j->n; i++) {
            sappend(o, "%*s", (ind + 1) * 2, "");
            wstr(o, j->keys[i]);
            sputn(o, ": ", 2);
            wval(o, j->items[i], ind + 1);
            sappend(o, "%s\n", i + 1 < j->n ? "," : "");
        }
        sappend(o, "%*s}", ind * 2, "");
        break;
    }
}

void json_write(Str *o, const J *j, int indent) { wval(o, j, indent); }

/* ------------------------------------------------------------------ PNG */

static uint32_t be32(const unsigned char *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

int png_read(const char *path, int *pw, int *ph, uint32_t **out, char *err, size_t errn) {
    size_t n;
    unsigned char *d = (unsigned char *)read_file(path, &n);
    *out = NULL;
#define PFAIL(...) do { snprintf(err, errn, __VA_ARGS__); free(d); free(idat); free(raw); return -1; } while (0)
    unsigned char *idat = NULL, *raw = NULL;
    size_t idn = 0;
    if (!d) PFAIL("%s: %s", path, strerror(errno));
    static const unsigned char sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (n < 8 || memcmp(d, sig, 8)) PFAIL("%s: not a PNG", path);
    uint32_t w = 0, h = 0;
    int bd = 0, ct = 0, inter = 0, npal = 0, ntrns = 0;
    unsigned char pal[256][3], trns[256];
    int trns_g = -1, trns_r = -1, trns_gg = -1, trns_b = -1;
    memset(trns, 255, sizeof trns);
    size_t p = 8;
    while (p + 12 <= n) {
        uint32_t len = be32(d + p);
        const unsigned char *type = d + p + 4, *c = d + p + 8;
        if (len > n - p - 12) PFAIL("%s: truncated chunk", path);
        if (!memcmp(type, "IHDR", 4) && len >= 13) {
            w = be32(c); h = be32(c + 4); bd = c[8]; ct = c[9]; inter = c[12];
        } else if (!memcmp(type, "PLTE", 4)) {
            npal = (int)(len / 3);
            if (npal > 256) npal = 256;
            for (int i = 0; i < npal; i++) memcpy(pal[i], c + i * 3, 3);
        } else if (!memcmp(type, "tRNS", 4)) {
            if (ct == 3) { ntrns = len > 256 ? 256 : (int)len; memcpy(trns, c, (size_t)ntrns); }
            else if (ct == 0 && len >= 2) trns_g = c[0] << 8 | c[1];
            else if (ct == 2 && len >= 6) { trns_r = c[0] << 8 | c[1]; trns_gg = c[2] << 8 | c[3]; trns_b = c[4] << 8 | c[5]; }
        } else if (!memcmp(type, "IDAT", 4)) {
            idat = realloc(idat, idn + len + 1);
            memcpy(idat + idn, c, len);
            idn += len;
        } else if (!memcmp(type, "IEND", 4)) break;
        p += 12 + len;
    }
    if (!w || !h || w > 16384 || h > 16384) PFAIL("%s: bad size", path);
    if (inter) PFAIL("%s: interlaced PNGs are not supported", path);
    int ch = ct == 0 ? 1 : ct == 2 ? 3 : ct == 3 ? 1 : ct == 4 ? 2 : ct == 6 ? 4 : 0;
    if (!ch || (bd != 1 && bd != 2 && bd != 4 && bd != 8 && bd != 16)) PFAIL("%s: unsupported PNG format", path);
    size_t bits = (size_t)ch * bd, stride = (w * bits + 7) / 8, bpp = bits < 8 ? 1 : bits / 8;
    size_t rawn = (stride + 1) * h;
    raw = malloc(rawn);
    uLongf got = rawn;
    if (!raw || uncompress(raw, &got, idat, idn) != Z_OK || got != rawn) PFAIL("%s: corrupt image data", path);
    unsigned char *zero = calloc(stride, 1), *prev = zero, *cur;
    for (uint32_t y = 0; y < h; y++) {
        unsigned char f = raw[y * (stride + 1)];
        cur = raw + y * (stride + 1) + 1;
        for (size_t i = 0; i < stride; i++) {
            int a = i >= bpp ? cur[i - bpp] : 0, b = prev[i], cc = i >= bpp ? prev[i - bpp] : 0, v = cur[i];
            switch (f) {
            case 1: v += a; break;
            case 2: v += b; break;
            case 3: v += (a + b) / 2; break;
            case 4: {
                int pp = a + b - cc, pa = abs(pp - a), pb = abs(pp - b), pc = abs(pp - cc);
                v += pa <= pb && pa <= pc ? a : pb <= pc ? b : cc;
                break;
            }
            }
            cur[i] = (unsigned char)v;
        }
        prev = cur;
    }
    free(zero);
    uint32_t *px = malloc(sizeof(uint32_t) * w * h);
    for (uint32_t y = 0; y < h; y++) {
        const unsigned char *r = raw + y * (stride + 1) + 1;
        for (uint32_t x = 0; x < w; x++) {
            int s[4] = {0, 0, 0, 255};
            if (bd < 8) {
                size_t bit = x * (size_t)bd;
                int v = (r[bit / 8] >> (8 - bd - bit % 8)) & ((1 << bd) - 1);
                if (ct == 3) {
                    if (v < npal) { s[0] = pal[v][0]; s[1] = pal[v][1]; s[2] = pal[v][2]; }
                    s[3] = v < ntrns ? trns[v] : 255;
                } else {
                    int g = v * 255 / ((1 << bd) - 1);
                    s[0] = s[1] = s[2] = g;
                    if (v == trns_g) s[3] = 0;
                }
            } else {
                int raw16[4];
                for (int k = 0; k < ch; k++) {
                    if (bd == 8) raw16[k] = r[x * ch + k];
                    else raw16[k] = r[(x * ch + k) * 2] << 8 | r[(x * ch + k) * 2 + 1];
                }
                int sh = bd == 16 ? 8 : 0;
                switch (ct) {
                case 0: s[0] = s[1] = s[2] = raw16[0] >> sh; if (raw16[0] == trns_g) s[3] = 0; break;
                case 2:
                    s[0] = raw16[0] >> sh; s[1] = raw16[1] >> sh; s[2] = raw16[2] >> sh;
                    if (raw16[0] == trns_r && raw16[1] == trns_gg && raw16[2] == trns_b) s[3] = 0;
                    break;
                case 3:
                    if (raw16[0] < npal) { s[0] = pal[raw16[0]][0]; s[1] = pal[raw16[0]][1]; s[2] = pal[raw16[0]][2]; }
                    s[3] = raw16[0] < ntrns ? trns[raw16[0]] : 255;
                    break;
                case 4: s[0] = s[1] = s[2] = raw16[0] >> sh; s[3] = raw16[1] >> sh; break;
                case 6: s[0] = raw16[0] >> sh; s[1] = raw16[1] >> sh; s[2] = raw16[2] >> sh; s[3] = raw16[3] >> sh; break;
                }
            }
            px[y * w + x] = (uint32_t)s[3] << 24 | (uint32_t)s[0] << 16 | (uint32_t)s[1] << 8 | (uint32_t)s[2];
        }
    }
    free(d); free(idat); free(raw);
    *pw = (int)w; *ph = (int)h; *out = px;
    return 0;
#undef PFAIL
}

static void put32(unsigned char *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static int png_chunk(FILE *fp, const char *type, const unsigned char *data, uint32_t len) {
    unsigned char hdr[8], c[4];
    put32(hdr, len); memcpy(hdr + 4, type, 4);
    uLong crc = crc32(0, (const Bytef *)type, 4);
    if (len) crc = crc32(crc, data, len);
    put32(c, (uint32_t)crc);
    return fwrite(hdr, 1, 8, fp) == 8 && (!len || fwrite(data, 1, len, fp) == len) && fwrite(c, 1, 4, fp) == 4;
}

int png_write(const char *path, const uint32_t *px, int w, int h, int alpha) {
    int ch = alpha ? 4 : 3;
    size_t rawn = (size_t)h * (1 + (size_t)w * ch);
    unsigned char *raw = malloc(rawn), *q = raw;
    if (!raw) return -1;
    for (int y = 0; y < h; y++) {
        *q++ = 0;
        for (int x = 0; x < w; x++) {
            uint32_t c = px[(size_t)y * w + x];
            *q++ = c >> 16; *q++ = c >> 8; *q++ = c;
            if (alpha) *q++ = c >> 24;
        }
    }
    uLongf zn = compressBound(rawn);
    unsigned char *z = malloc(zn);
    if (!z || compress2(z, &zn, raw, rawn, 9) != Z_OK) { free(raw); free(z); return -1; }
    free(raw);
    if (mkdirs_for(path)) { free(z); return -1; }
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s.tmp%d", path, (int)getpid());
    FILE *fp = fopen(tmp, "wb");
    if (!fp) { free(z); return -1; }
    static const unsigned char sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    unsigned char ihdr[13];
    put32(ihdr, (uint32_t)w); put32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8; ihdr[9] = alpha ? 6 : 2; ihdr[10] = ihdr[11] = ihdr[12] = 0;
    int ok = fwrite(sig, 1, 8, fp) == 8 && png_chunk(fp, "IHDR", ihdr, 13) &&
             png_chunk(fp, "IDAT", z, (uint32_t)zn) && png_chunk(fp, "IEND", NULL, 0);
    ok = (fclose(fp) == 0) && ok;
    free(z);
    if (!ok || rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
}

/* ---------------------------------------------------------------- files */

int mkdirs_for(const char *path) {
    char b[PATH_MAX];
    snprintf(b, sizeof b, "%s", path);
    char *slash = strrchr(b, '/');
    if (!slash || slash == b) return 0;
    *slash = 0;
    for (char *p = b + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(b, 0755) && errno != EEXIST) return -1;
        *p = '/';
    }
    if (mkdir(b, 0755) && errno != EEXIST) return -1;
    return 0;
}

int write_file(const char *path, const char *data, size_t n) {
    if (mkdirs_for(path)) return -1;
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s.tmp%d", path, (int)getpid());
    FILE *fp = fopen(tmp, "wb");
    if (!fp) return -1;
    int ok = fwrite(data, 1, n, fp) == n;
    ok = (fclose(fp) == 0) && ok;
    if (!ok || rename(tmp, path)) { unlink(tmp); return -1; }
    return 0;
}

char *read_file(const char *path, size_t *n) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    Str s = {0};
    char buf[65536];
    size_t r;
    sputn(&s, "", 0);
    while ((r = fread(buf, 1, sizeof buf, fp)) > 0) sputn(&s, buf, r);
    int bad = ferror(fp);
    fclose(fp);
    if (bad) { sfree(&s); errno = EIO; return NULL; }
    if (n) *n = s.len;
    return s.buf;
}
