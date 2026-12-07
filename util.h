/* Small shared helpers: growable strings, JSON, PNG. */
#ifndef CUBE_UTIL_H
#define CUBE_UTIL_H
#include <stddef.h>
#include <stdint.h>

typedef struct { char *buf; size_t len, cap; } Str;
void sappend(Str *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sputn(Str *s, const char *p, size_t n);
void sfree(Str *s);

/* ---- JSON (order-preserving DOM) */
typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } JType;
typedef struct J J;
struct J {
    JType t;
    double num;  /* J_NUM; J_BOOL uses num != 0 */
    char *str;   /* J_STR */
    int n, cap;  /* J_ARR / J_OBJ */
    J **items;
    char **keys; /* J_OBJ */
};
J *json_parse(const char *s, size_t len, char *err, size_t errn);
J *json_load(const char *path, char *err, size_t errn);
void json_free(J *j);
J *jget(const J *o, const char *k);                 /* object member or NULL */
J *jat(const J *a, int i);                          /* array item or NULL */
const char *jstr(const J *j);                       /* string value or NULL */
double jnum(const J *j, double def);
int jbool(const J *j, int def);
J *jnew(JType t);
J *jnew_str(const char *s);
J *jnew_num(double v);
void jset(J *o, const char *k, J *v);               /* replace or append */
void jdel(J *o, const char *k);
void jpush(J *a, J *v);
J *jclone(const J *j);
void json_write(Str *o, const J *j, int indent);    /* pretty, 2-space */

/* ---- PNG */
int png_read(const char *path, int *w, int *h, uint32_t **argb, char *err, size_t errn);
int png_write(const char *path, const uint32_t *argb, int w, int h, int alpha);

/* ---- files */
int mkdirs_for(const char *path);                   /* mkdir -p dirname(path) */
int write_file(const char *path, const char *data, size_t n); /* atomic */
char *read_file(const char *path, size_t *n);
#endif
