/* vorbfast.c - faster residue codeword decoding for libvorbis 1.3.7, see vorbfast.h.
 *
 * vf_slow and the codebook layout are copied from libvorbis 1.3.7 (lib/codebook.c
 * decode_packed_entry_number, lib/codebook.h struct codebook), Copyright (c) 2002-2020 Xiph.org
 * Foundation, BSD-style license (see the libvorbis COPYING file). */
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <ogg/ogg.h>
#include <vorbis/codec.h>

#include "vorbfast.h"

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "vorbfast.c reads the bitstream with little-endian word loads"
#endif

#define VF_MAXBOOKS 256
#define VF_VERSION "Xiph.Org libVorbis 1.3.7"

/* libvorbis 1.3.7 lib/codebook.h, struct codebook (decode side) */
typedef struct vf_codebook {
    long dim;
    long entries;
    long used_entries;
    const void *c;
    float *valuelist;
    ogg_uint32_t *codelist;
    int *dec_index;
    char *dec_codelengths;
    ogg_uint32_t *dec_firsttable;
    int dec_firsttablen;
    int dec_maxlength;
    int quantvals;
    int minval;
    int delta;
} vf_codebook;

typedef struct {
    const vf_codebook *book;
    uint16_t *tab;  /* (sorted index + 1) << 4 | length; 0 = not a codeword of <= bits bits */
    uint32_t mask;
    int ok;         /* 0: this book goes through libvorbis */
} vf_tab;

struct vf_ctx {
    int n;
    vf_tab *last;
    vf_stats st;
    vf_tab t[VF_MAXBOOKS];
};

long __real_vorbis_book_decodevv_add(vf_codebook *book, float **a, long offset, int ch, oggpack_buffer *b, int n);
long __wrap_vorbis_book_decodevv_add(vf_codebook *book, float **a, long offset, int ch, oggpack_buffer *b, int n);

static volatile int vf_on = 1;
static volatile int vf_version_ok = -1;
static pthread_key_t vf_key;
static pthread_once_t vf_once = PTHREAD_ONCE_INIT;
static int vf_key_ok;

static void vf_key_init(void) { vf_key_ok = pthread_key_create(&vf_key, NULL) == 0; }

void vf_enable(int on) { vf_on = on ? 1 : 0; }

vf_ctx *vf_begin(void) {
    if (!vf_on)
        return NULL;
    if (vf_version_ok < 0) {
        const char *v = vorbis_version_string();
        vf_version_ok = v && !strcmp(v, VF_VERSION);
    }
    if (!vf_version_ok)
        return NULL;
    pthread_once(&vf_once, vf_key_init);
    if (!vf_key_ok)
        return NULL;
    vf_ctx *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    if (pthread_setspecific(vf_key, c)) {
        free(c);
        return NULL;
    }
    return c;
}

void vf_end(vf_ctx *c, vf_stats *st) {
    if (!c)
        return;
    pthread_setspecific(vf_key, NULL);
    for (int i = 0; i < c->n; i++)
        free(c->t[i].tab);
    if (st) {
        st->calls += c->st.calls;
        st->words += c->st.words;
        st->slow += c->st.slow;
        st->books += c->st.books;
    }
    free(c);
}

static ogg_uint32_t bitreverse(ogg_uint32_t x) {
    x = ((x >> 16) & 0x0000ffff) | ((x << 16) & 0xffff0000);
    x = ((x >> 8) & 0x00ff00ff) | ((x << 8) & 0xff00ff00);
    x = ((x >> 4) & 0x0f0f0f0f) | ((x << 4) & 0xf0f0f0f0);
    x = ((x >> 2) & 0x33333333) | ((x << 2) & 0xcccccccc);
    return ((x >> 1) & 0x55555555) | ((x << 1) & 0xaaaaaaaa);
}

/* The direct table of one book; e->ok stays 0 (libvorbis path) for anything unusual. */
static void vf_build(vf_ctx *c, vf_tab *e, const vf_codebook *bk) {
    memset(e, 0, sizeof(*e));
    e->book = bk;
    long n = bk->used_entries;
    if (n < 2 || n > 4095 || bk->dim < 1 || !bk->valuelist || !bk->codelist || !bk->dec_codelengths ||
        !bk->dec_firsttable || bk->dec_maxlength < 1 || bk->dec_maxlength > 32)
        return;
    int T = bk->dec_maxlength < VF_BITS ? bk->dec_maxlength : VF_BITS;
    uint16_t *tab = calloc((size_t)1 << T, sizeof(*tab));
    if (!tab)
        return;
    for (long i = 0; i < n; i++) {
        int len = (unsigned char)bk->dec_codelengths[i];
        if (len < 1 || len > 32)
            goto bad;
        if (len > T)
            continue;
        ogg_uint32_t code = bitreverse(bk->codelist[i]); /* LSb-first, as the packer reads it */
        if (code >> len)
            goto bad;
        uint16_t v = (uint16_t)((uint32_t)(i + 1) << 4 | (uint32_t)len);
        for (uint32_t j = 0; j < (1u << (T - len)); j++) {
            uint32_t s = code | j << len;
            if (tab[s])
                goto bad; /* not a prefix code */
            tab[s] = v;
        }
    }
    e->tab = tab;
    e->mask = (1u << T) - 1;
    e->ok = 1;
    c->st.books++;
    return;
bad:
    free(tab);
}

static vf_tab *vf_find(vf_ctx *c, const vf_codebook *bk) {
    if (c->last && c->last->book == bk)
        return c->last;
    for (int i = 0; i < c->n; i++)
        if (c->t[i].book == bk)
            return c->last = &c->t[i];
    if (c->n >= VF_MAXBOOKS)
        return NULL;
    vf_tab *e = &c->t[c->n++];
    vf_build(c, e, bk);
    return c->last = e;
}

/* libvorbis 1.3.7 decode_packed_entry_number, unchanged */
static long vf_slow(const vf_codebook *book, oggpack_buffer *b) {
    int read = book->dec_maxlength;
    long lo, hi;
    long lok = oggpack_look(b, book->dec_firsttablen);

    if (lok >= 0) {
        long entry = book->dec_firsttable[lok];
        if (entry & 0x80000000UL) {
            lo = (entry >> 15) & 0x7fff;
            hi = book->used_entries - (entry & 0x7fff);
        } else {
            oggpack_adv(b, book->dec_codelengths[entry - 1]);
            return (entry - 1);
        }
    } else {
        lo = 0;
        hi = book->used_entries;
    }

    lok = oggpack_look(b, read);

    while (lok < 0 && read > 1)
        lok = oggpack_look(b, --read);
    if (lok < 0)
        return -1;

    {
        ogg_uint32_t testword = bitreverse((ogg_uint32_t)lok);

        while (hi - lo > 1) {
            long p = (hi - lo) >> 1;
            long test = book->codelist[lo + p] > testword;
            lo += p & (test - 1);
            hi -= p & (-test);
        }

        if (book->dec_codelengths[lo] <= read) {
            oggpack_adv(b, book->dec_codelengths[lo]);
            return (lo);
        }
    }

    oggpack_adv(b, read);

    return (-1);
}

/* libvorbis 1.3.7 vorbis_book_decodevv_add with the table: same entries, same additions.
 * The fast case needs 8 bytes left in the packet: then libogg's oggpack_look takes its main path
 * and a codeword of <= T bits is what libvorbis' first table or bisect finds too. The bit reader
 * state lives in locals (the port builds with -fno-strict-aliasing: every float store would
 * otherwise reload it) and is written back before the exact slow path and on return. */
long __wrap_vorbis_book_decodevv_add(vf_codebook *book, float **a, long offset, int ch, oggpack_buffer *b, int n) {
    vf_ctx *c = vf_on && vf_key_ok ? pthread_getspecific(vf_key) : NULL;
    vf_tab *e = c ? vf_find(c, book) : NULL;
    if (!e || !e->ok)
        return __real_vorbis_book_decodevv_add(book, a, offset, ch, b, n);
    c->st.calls++;
    const uint16_t *tab = e->tab;
    const uint32_t mask = e->mask;
    const float *values = book->valuelist;
    const long dim = book->dim;
    const int pairs = ch == 2 && !(dim & 1);
    float *a0 = a[0], *a1 = ch > 1 ? a[1] : NULL;
    const unsigned char *ptr = b->ptr;
    long endbyte = b->endbyte;
    const long lim = b->storage - 8;
    int endbit = b->endbit;
    uint32_t words = 0, slow = 0;
    long i, j, entry;
    int chptr = 0;
    int m = (offset + n) / ch;
    long ret = 0;
    for (i = offset / ch; i < m;) {
        uint32_t t = 0;
        if (endbyte <= lim) {
            uint32_t w;
            memcpy(&w, ptr, 4);
            t = tab[(w >> endbit) & mask];
        }
        if (t) {
            int bits = endbit + (int)(t & 15);
            ptr += bits >> 3;
            endbyte += bits >> 3;
            endbit = bits & 7;
            entry = (long)(t >> 4) - 1;
        } else {
            b->ptr = (unsigned char *)ptr;
            b->endbyte = endbyte;
            b->endbit = endbit;
            slow++;
            entry = vf_slow(book, b);
            ptr = b->ptr;
            endbyte = b->endbyte;
            endbit = b->endbit;
            if (entry == -1) {
                ret = -1;
                break;
            }
        }
        words++;
        const float *v = values + entry * dim;
        if (pairs && chptr == 0 && i + dim / 2 <= m) {
            for (j = 0; j < dim; j += 2, i++) {
                a0[i] += v[j];
                a1[i] += v[j + 1];
            }
        } else {
            for (j = 0; i < m && j < dim; j++) {
                a[chptr++][i] += v[j];
                if (chptr == ch) {
                    chptr = 0;
                    i++;
                }
            }
        }
    }
    b->ptr = (unsigned char *)ptr;
    b->endbyte = endbyte;
    b->endbit = endbit;
    c->st.words += words;
    c->st.slow += slow;
    return ret;
}
