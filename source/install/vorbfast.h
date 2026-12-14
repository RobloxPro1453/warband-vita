#ifndef VORBFAST_H
#define VORBFAST_H
/* vorbfast.c - a faster residue codeword decoder for libvorbis 1.3.7 (installer only).
 *
 * Why: at the game's ~300 kb/s music, libvorbis spends half of its decode time in
 * vorbis_book_decodevv_add (residue type 2): every codeword goes through oggpack_look/oggpack_adv
 * (calls into libogg) and a first-level table of only 5..8 bits, so the common 6..8-bit codewords
 * of the small residue books take the bisect path (measured on ambushed_by_khergit.ogg: 7.7 M
 * codewords, 38% on the slow path).
 *
 * How: the link wraps the symbol (-Wl,--wrap=vorbis_book_decodevv_add; res0.o calls it across
 * objects). __wrap_vorbis_book_decodevv_add uses a direct lookup table of up to VF_BITS bits per
 * codebook and an inline bit reader while at least 8 bytes of the packet remain; everything else
 * (longer codewords, the last bytes of a packet, single-entry books) goes through an exact copy of
 * libvorbis' decode_packed_entry_number. The decoded entries and the float additions are the same
 * as libvorbis', so the PCM is bit-identical (extras/scripts/inst_vmus_fast_test.sh checks this).
 *
 * The fast path is active only on a thread between vf_begin() and vf_end() (audconv.c brackets
 * every decode with them); anywhere else the wrapper calls __real_vorbis_book_decodevv_add.
 * vf_begin refuses (returns NULL) unless vorbis_version_string() is exactly libVorbis 1.3.7, whose
 * private codebook layout vorbfast.c copies. Tables live until vf_end (one stream). */
#include <stdint.h>

#define VF_BITS 10

typedef struct vf_ctx vf_ctx;

typedef struct {
    uint64_t calls;   /* wrapper calls served by the fast path */
    uint64_t words;   /* codewords decoded */
    uint64_t slow;    /* of them through the exact libvorbis path */
    uint32_t books;   /* tables built */
} vf_stats;

/* 1: the fast path may be used (default); 0: never (the installer's novorbfast switch). */
void vf_enable(int on);
/* Starts a stream on this thread. NULL: disabled, wrong libvorbis or no memory (libvorbis' own
 * path is used, nothing else changes). */
vf_ctx *vf_begin(void);
/* Ends it: frees the tables; adds the counters to *st if st is not NULL. */
void vf_end(vf_ctx *c, vf_stats *st);
#endif
