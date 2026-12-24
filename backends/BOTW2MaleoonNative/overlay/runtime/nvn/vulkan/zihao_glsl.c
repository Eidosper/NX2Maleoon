// zihao_glsl.c - Zihao's input-attachment shader rewrite. See zihao_glsl.h for the contract.

#include "zihao_glsl.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *p;
    size_t n, cap;
} ZihaoBuf;

static bool zihao_buf_put(ZihaoBuf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap : 4096;
        while (c < b->n + n + 1) c *= 2;
        char *q = realloc(b->p, c);
        if (!q) return false;
        b->p = q;
        b->cap = c;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
    return true;
}

static bool zihao_buf_str(ZihaoBuf *b, const char *s) { return zihao_buf_put(b, s, strlen(s)); }

static bool zihao_ident(char c) { return isalnum((unsigned char)c) || c == '_'; }

static const char *zihao_tok_end(const char *s) {
    while (zihao_ident(*s)) s++;
    return s;
}

// a // or /* */ comment at s: the text after it; NULL when s is not a comment
static const char *zihao_skip_comment(const char *s) {
    if (s[0] == '/' && s[1] == '/') {
        while (*s && *s != '\n') s++;
        return s;
    }
    if (s[0] == '/' && s[1] == '*') {
        s += 2;
        while (*s && !(s[0] == '*' && s[1] == '/')) s++;
        return *s ? s + 2 : s;
    }
    return NULL;
}

// whitespace and comments
static const char *zihao_ws(const char *s) {
    for (;;) {
        while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
        const char *sk = zihao_skip_comment(s);
        if (!sk) return s;
        s = sk;
    }
}

static bool zihao_eq(const char *s, const char *e, const char *w) {
    size_t n = strlen(w);
    return (size_t)(e - s) == n && memcmp(s, w, n) == 0;
}

static bool zihao_slice_eq(const char *s, size_t a, size_t b, const char *w) {
    size_t n = strlen(w);
    return b - a == n && memcmp(s + a, w, n) == 0;
}

// the next identifier token at or after s (comments skipped), *e its end; NULL at the end of the text
static const char *zihao_next_tok(const char *s, const char **e) {
    for (;;) {
        s = zihao_ws(s);
        if (!*s) return NULL;
        if (zihao_ident(*s)) {
            *e = zihao_tok_end(s);
            return s;
        }
        s++;
    }
}

static int zihao_count_tok(const char *src, const char *word, const char **first) {
    int n = 0;
    for (const char *s = src;;) {
        const char *e;
        const char *t = zihao_next_tok(s, &e);
        if (!t) break;
        if (zihao_eq(t, e, word)) {
            if (!n && first) *first = t;
            n++;
        }
        s = e;
    }
    return n;
}

// the match of the bracket at s ('(' -> ')', '{' -> '}'), or NULL; comments are skipped
static const char *zihao_match(const char *s) {
    char open = *s, close = open == '(' ? ')' : '}';
    int depth = 0;
    for (; *s;) {
        const char *sk = zihao_skip_comment(s);
        if (sk) {
            s = sk;
            continue;
        }
        if (*s == open) depth++;
        else if (*s == close && --depth == 0) return s;
        s++;
    }
    return NULL;
}

// top-level commas between a and b (inside ( [ { nesting), comments skipped
static int zihao_count_commas(const char *a, const char *b) {
    int commas = 0, d = 0;
    for (const char *x = a; x < b;) {
        const char *sk = zihao_skip_comment(x);
        if (sk) {
            x = sk;
            continue;
        }
        if (*x == '(' || *x == '[' || *x == '{') d++;
        else if (*x == ')' || *x == ']' || *x == '}') d--;
        else if (*x == ',' && d == 0) commas++;
        x++;
    }
    return commas;
}

char *zihao_glsl_input_att(const char *src, const ZihaoFetch *map, int n, uint32_t att_w, uint32_t att_h, char *why,
                        size_t whylen) {
#define ZIHAO_FAIL(...)                          \
    do {                                      \
        snprintf(why, whylen, __VA_ARGS__);   \
        free(cur);                            \
        return NULL;                          \
    } while (0)
    if (!src || !why || !whylen) return NULL;
    why[0] = 0;
    if (n <= 0 || !map) {
        snprintf(why, whylen, "no slots to rewrite");
        return NULL;
    }
    char *cur = strdup(src);
    if (!cur) {
        snprintf(why, whylen, "out of memory");
        return NULL;
    }

    for (int i = 0; i < n; i++) {
        char name[16], tsize[24];
        snprintf(name, sizeof name, "t%u", (unsigned)map[i].slot);
        snprintf(tsize, sizeof tsize, "tsize%u", (unsigned)map[i].slot);

        // ---- tsizeN(int l) { return ivec3(textureSize(tN, l), 1); } -> a constant of the attachment's size
        const char *ts = NULL;
        int nts = zihao_count_tok(cur, tsize, &ts);
        if (nts > 1) ZIHAO_FAIL("%s: used outside its helper (%d times)", tsize, nts);
        if (nts == 1) {
            if (!att_w || !att_h) ZIHAO_FAIL("%s: the shader uses %s and no attachment size was given", name, tsize);
            const char *lp = zihao_ws(zihao_tok_end(ts));
            if (*lp != '(') ZIHAO_FAIL("%s is not a function definition", tsize);
            const char *rp = zihao_match(lp);
            const char *lb = rp ? zihao_ws(rp + 1) : NULL;
            if (!lb || *lb != '{') ZIHAO_FAIL("%s is not a function definition", tsize);
            const char *rb = zihao_match(lb);
            if (!rb) ZIHAO_FAIL("%s: unbalanced {", tsize);
            char body[80];
            snprintf(body, sizeof body, "{ return ivec3(%u, %u, 1); }", (unsigned)att_w, (unsigned)att_h);
            ZihaoBuf o = {0};
            if (!zihao_buf_put(&o, cur, (size_t)(lb - cur)) || !zihao_buf_str(&o, body) || !zihao_buf_str(&o, rb + 1)) {
                free(o.p);
                ZIHAO_FAIL("out of memory");
            }
            free(cur);
            cur = o.p;
        }

        // ---- declaration: layout(...) uniform sampler2D tN;  ->  layout(input_attachment_index = K, ...) uniform subpassInput tN;
        const char *decl = NULL;
        for (const char *s = cur;;) {
            const char *e;
            const char *t = zihao_next_tok(s, &e);
            if (!t) break;
            if (zihao_eq(t, e, name) && *zihao_ws(e) == ';') {
                decl = t;
                break;
            }
            s = e;
        }
        if (!decl) ZIHAO_FAIL("no declaration of %s", name);
        size_t q = (size_t)(decl - cur);
        while (q && isspace((unsigned char)cur[q - 1])) q--;
        size_t te = q;
        while (q && zihao_ident(cur[q - 1])) q--;
        size_t ty = q;
        const char *rep = NULL;
        if (zihao_slice_eq(cur, ty, te, "sampler2D")) rep = "subpassInput";
        else if (zihao_slice_eq(cur, ty, te, "isampler2D")) rep = "isubpassInput";
        else if (zihao_slice_eq(cur, ty, te, "usampler2D")) rep = "usubpassInput";
        else ZIHAO_FAIL("%s: sampler type '%.*s' is not 2D", name, (int)(te - ty), cur + ty);
        if (q == 0) ZIHAO_FAIL("%s declaration has no 'uniform'", name);
        for (;;) {
            while (q && isspace((unsigned char)cur[q - 1])) q--;
            size_t ue = q;
            while (q && zihao_ident(cur[q - 1])) q--;
            if (zihao_slice_eq(cur, q, ue, "uniform")) break;
            if (zihao_slice_eq(cur, q, ue, "highp") || zihao_slice_eq(cur, q, ue, "mediump") ||
                zihao_slice_eq(cur, q, ue, "lowp"))
                continue;  // precision qualifier before the sampler type
            ZIHAO_FAIL("%s declaration has no 'uniform'", name);
        }
        while (q && isspace((unsigned char)cur[q - 1])) q--;
        if (q == 0 || cur[q - 1] != ')') ZIHAO_FAIL("%s declaration has no layout(...)", name);
        long rpar = (long)q - 1, lpar = rpar;
        int depth = 0;
        for (; lpar >= 0; lpar--) {
            if (cur[lpar] == ')') depth++;
            else if (cur[lpar] == '(' && --depth == 0) break;
        }
        if (lpar < 0) ZIHAO_FAIL("%s declaration: unbalanced layout(", name);
        size_t lw = (size_t)lpar;
        while (lw && isspace((unsigned char)cur[lw - 1])) lw--;
        if (lw < 6 || memcmp(cur + lw - 6, "layout", 6) != 0) ZIHAO_FAIL("%s declaration has no layout(...)", name);
        char ins[48];
        snprintf(ins, sizeof ins, "input_attachment_index = %u, ", (unsigned)map[i].att);
        ZihaoBuf o = {0};
        if (!zihao_buf_put(&o, cur, (size_t)lpar + 1) || !zihao_buf_str(&o, ins) ||
            !zihao_buf_put(&o, cur + lpar + 1, ty - (size_t)lpar - 1) || !zihao_buf_str(&o, rep) || !zihao_buf_str(&o, cur + te)) {
            free(o.p);
            ZIHAO_FAIL("out of memory");
        }
        free(cur);
        cur = o.p;

        // ---- every texture(tN, uv) -> subpassLoad(tN); any other use of tN is refused
        char call[40];
        snprintf(call, sizeof call, "subpassLoad(%s)", name);
        ZihaoBuf o2 = {0};
        const char *copied = cur;
        int ncalls = 0;
        const char *s = cur;
        for (;;) {
            const char *e;
            const char *t = zihao_next_tok(s, &e);
            if (!t) break;
            if (zihao_eq(t, e, "texture")) {
                const char *lp = zihao_ws(e);
                if (*lp == '(') {
                    const char *a = zihao_ws(lp + 1), *ae = zihao_tok_end(a);
                    if (zihao_eq(a, ae, name) && *zihao_ws(ae) == ',') {
                        const char *rp = zihao_match(lp);
                        if (!rp) {
                            free(o2.p);
                            ZIHAO_FAIL("%s: unbalanced texture(", name);
                        }
                        int commas = zihao_count_commas(lp + 1, rp);
                        if (commas != 1) {
                            free(o2.p);
                            ZIHAO_FAIL("%s: texture(%s, ...) has %d argument(s): only a plain texture(%s, uv) becomes subpassLoad",
                                    name, name, commas + 1, name);
                        }
                        if (!zihao_buf_put(&o2, copied, (size_t)(t - copied)) || !zihao_buf_str(&o2, call)) {
                            free(o2.p);
                            ZIHAO_FAIL("out of memory");
                        }
                        copied = s = rp + 1;
                        ncalls++;
                        continue;
                    }
                }
            } else if (zihao_eq(t, e, name)) {
                // only the declaration may be left, and its type token is a subpass input now
                const char *b = t;
                while (b > cur && isspace((unsigned char)b[-1])) b--;
                const char *bs = b;
                while (bs > cur && zihao_ident(bs[-1])) bs--;
                if (!(zihao_eq(bs, b, "subpassInput") || zihao_eq(bs, b, "isubpassInput") || zihao_eq(bs, b, "usubpassInput"))) {
                    free(o2.p);
                    ZIHAO_FAIL("%s is used other than as texture(%s, ...)", name, name);
                }
            }
            s = e;
        }
        if (!zihao_buf_str(&o2, copied)) {
            free(o2.p);
            ZIHAO_FAIL("out of memory");
        }
        if (!ncalls) {
            free(o2.p);
            ZIHAO_FAIL("%s is never read with texture()", name);
        }
        free(cur);
        cur = o2.p;
    }
    return cur;
#undef ZIHAO_FAIL
}