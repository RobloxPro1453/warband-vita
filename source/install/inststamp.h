#ifndef INSTSTAMP_H
#define INSTSTAMP_H
/* inststamp.h - install.ok ("WBINST") text format and its matching rules.
 *
 * WBINST 1 (older installs) recorded only the sizes of the two libraries:
 *   WBINST 1
 *   so <libMBExpMobile.so size> <libfmodex.so size>
 *   music <0|1>
 *   via <who wrote it>
 *
 * WBINST 2 also binds the stamp to the shipped expect.txt and to the actual bytes of both
 * libraries:
 *   WBINST 2
 *   expect <expected SHA-1 of app0:install/expect.txt, 40 hex characters>
 *   so <libMBExpMobile.so size> <libfmodex.so size> <its SHA-1> <libfmodex.so SHA-1>
 *   music <0|1>
 *   via <who wrote it>
 *
 * The installer hashes the current files and calls inst_stamp_check(): a WBINST 2 stamp
 * matches only when expect.txt and both libraries are identical to what was stamped. A
 * WBINST 1 stamp can only prove that the library sizes are unchanged; inst_stamp_check()
 * reports it as INST_STAMP_LEGACY so the caller can verify the libraries and outputs before
 * migrating the stamp.
 *
 * No platform headers here: extras/scripts/inst_stamp_test.c builds and tests this file on
 * the host. */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define INST_STAMP_V1 "WBINST 1"
#define INST_STAMP_V2 "WBINST 2"

typedef struct {
    int version;            /* 1 or 2 (0: not parsed) */
    int music;              /* 0 or 1 */
    long long so_size[2];   /* libMBExpMobile.so, libfmodex.so */
    char so_sha1[2][41];    /* lowercase hex, WBINST 2 only */
    char expect_sha1[41];   /* lowercase hex of expect.txt, WBINST 2 only */
    char via[32];           /* informational */
} inst_stamp;

/* inst_stamp_parse() results */
enum { INST_STAMP_PARSE_BAD = 0, INST_STAMP_PARSE_V1 = 1, INST_STAMP_PARSE_V2 = 2 };
/* inst_stamp_check() results */
enum { INST_STAMP_MISMATCH = 0, INST_STAMP_LEGACY = 1, INST_STAMP_MATCH = 2 };

static inline int inst_stamp_is_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static inline int inst_stamp_hex40(const char *s, size_t n) {
    if (n != 40)
        return 0;
    for (size_t i = 0; i < 40; i++)
        if (!inst_stamp_is_hex(s[i]))
            return 0;
    return 1;
}

static inline void inst_stamp_lower(char dst[41], const char *src) {
    for (int i = 0; i < 40; i++) {
        char c = src[i];
        if (c >= 'A' && c <= 'F')
            c = (char)(c - 'A' + 'a');
        dst[i] = c;
    }
    dst[40] = 0;
}

static inline int inst_stamp_hex_eq(const char *a, const char *b) {
    for (int i = 0; i < 40; i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'F')
            x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'F')
            y = (char)(y - 'A' + 'a');
        if (x != y)
            return 0;
    }
    return 1;
}

/* One space-separated token of a line copy; advances *pp. */
static inline int inst_stamp_tok(const char **pp, char *out, size_t outn) {
    const char *p = *pp;
    while (*p == ' ')
        p++;
    const char *s = p;
    while (*p && *p != ' ')
        p++;
    size_t n = (size_t)(p - s);
    if (!n || n >= outn)
        return 0;
    memcpy(out, s, n);
    out[n] = 0;
    *pp = p;
    return 1;
}

static inline int inst_stamp_no_more(const char *p) {
    while (*p == ' ')
        p++;
    return *p == 0;
}

/* Decimal non-negative 64-bit value, digits only. */
static inline int inst_stamp_num(const char *s, long long *out) {
    unsigned long long v = 0;
    if (!*s)
        return 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9')
            return 0;
        unsigned d = (unsigned)(*p - '0');
        if (v > (0x7fffffffffffffffULL - d) / 10ULL)
            return 0;
        v = v * 10ULL + d;
    }
    *out = (long long)v;
    return 1;
}

/* Parses a complete stamp text (NUL-terminated). Returns 1 when the text is a well-formed
 * WBINST 1 or WBINST 2 stamp and fills *st; 0 otherwise (*st is left zeroed). */
static inline int inst_stamp_parse(const char *text, inst_stamp *st) {
    memset(st, 0, sizeof(*st));
    st->music = -1;
    int first = 1, seen_expect = 0, seen_so = 0, seen_music = 0;
    const char *p = text;
    if (!p)
        return 0;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n && p[n - 1] == '\r')
            n--;
        if (n >= 128)
            return 0;
        char line[128];
        memcpy(line, p, n);
        line[n] = 0;
        p = e ? e + 1 : p + n;
        if (first) {
            if (!strcmp(line, INST_STAMP_V1))
                st->version = 1;
            else if (!strcmp(line, INST_STAMP_V2))
                st->version = 2;
            else
                goto bad;
            first = 0;
            continue;
        }
        if (!n)
            continue;
        const char *q = line;
        char key[16], t[48], u[48], v[48], w[48];
        if (!inst_stamp_tok(&q, key, sizeof(key)))
            goto bad;
        if (!strcmp(key, "via")) {
            if (!inst_stamp_tok(&q, t, sizeof(t)) || !inst_stamp_no_more(q))
                goto bad;
            snprintf(st->via, sizeof(st->via), "%s", t);
        } else if (!strcmp(key, "so")) {
            if (seen_so || !inst_stamp_tok(&q, t, sizeof(t)) || !inst_stamp_tok(&q, u, sizeof(u)))
                goto bad;
            if (!inst_stamp_num(t, &st->so_size[0]) || !inst_stamp_num(u, &st->so_size[1]))
                goto bad;
            if (st->version == 2) {
                if (!inst_stamp_tok(&q, v, sizeof(v)) || !inst_stamp_tok(&q, w, sizeof(w)))
                    goto bad;
                if (!inst_stamp_hex40(v, strlen(v)) || !inst_stamp_hex40(w, strlen(w)))
                    goto bad;
                inst_stamp_lower(st->so_sha1[0], v);
                inst_stamp_lower(st->so_sha1[1], w);
            }
            if (!inst_stamp_no_more(q))
                goto bad;
            seen_so = 1;
        } else if (!strcmp(key, "expect")) {
            if (st->version != 2 || seen_expect || !inst_stamp_tok(&q, t, sizeof(t)) ||
                !inst_stamp_hex40(t, strlen(t)) || !inst_stamp_no_more(q))
                goto bad;
            inst_stamp_lower(st->expect_sha1, t);
            seen_expect = 1;
        } else if (!strcmp(key, "music")) {
            if (seen_music || !inst_stamp_tok(&q, t, sizeof(t)) || !inst_stamp_no_more(q))
                goto bad;
            if (strcmp(t, "0") && strcmp(t, "1"))
                goto bad;
            st->music = t[0] - '0';
            seen_music = 1;
        } else {
            goto bad;
        }
    }
    if (first || !seen_so || !seen_music || (st->version == 2 && !seen_expect))
        goto bad;
    return st->version;
bad:
    memset(st, 0, sizeof(*st));
    st->music = -1;
    return 0;
}

/* Formats a WBINST 2 stamp (st->version must be 2). Returns 0 on success, -1 on invalid fields or
 * if the buffer is too small. */
static inline int inst_stamp_format(char *buf, size_t n, const inst_stamp *st) {
    if (st->version != 2 || (st->music != 0 && st->music != 1))
        return -1;
    if (!inst_stamp_hex40(st->expect_sha1, strlen(st->expect_sha1)) ||
        !inst_stamp_hex40(st->so_sha1[0], strlen(st->so_sha1[0])) ||
        !inst_stamp_hex40(st->so_sha1[1], strlen(st->so_sha1[1])))
        return -1;
    int w = snprintf(buf, n, INST_STAMP_V2 "\nexpect %s\nso %lld %lld %s %s\nmusic %d\nvia %s\n", st->expect_sha1,
                     st->so_size[0], st->so_size[1], st->so_sha1[0], st->so_sha1[1], st->music, st->via[0] ? st->via : "none");
    return w > 0 && (size_t)w < n ? 0 : -1;
}

/* Compares a parsed stamp with values measured from the current files. Sizes are checked for
 * both versions; a WBINST 2 stamp additionally has to match the expect.txt hash and both
 * library SHA-1 hashes. A WBINST 1 stamp whose sizes match is reported as LEGACY (its contents
 * were never verified); any difference is MISMATCH. */
static inline int inst_stamp_check(const inst_stamp *st, const char *expect_sha1, const long long so_size[2],
                                   const char so_sha1[2][41]) {
    if (st->version != 1 && st->version != 2)
        return INST_STAMP_MISMATCH;
    if (st->so_size[0] != so_size[0] || st->so_size[1] != so_size[1])
        return INST_STAMP_MISMATCH;
    if (st->version == 1)
        return INST_STAMP_LEGACY;
    if (!inst_stamp_hex40(expect_sha1, expect_sha1 ? strlen(expect_sha1) : 0) ||
        !inst_stamp_hex_eq(st->expect_sha1, expect_sha1))
        return INST_STAMP_MISMATCH;
    if (!inst_stamp_hex40(so_sha1[0], strlen(so_sha1[0])) || !inst_stamp_hex40(so_sha1[1], strlen(so_sha1[1])) ||
        !inst_stamp_hex_eq(st->so_sha1[0], so_sha1[0]) || !inst_stamp_hex_eq(st->so_sha1[1], so_sha1[1]))
        return INST_STAMP_MISMATCH;
    return INST_STAMP_MATCH;
}
#endif
