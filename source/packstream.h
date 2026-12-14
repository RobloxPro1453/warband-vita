#ifndef PACKSTREAM_H
#define PACKSTREAM_H
/* packstream.c: a pack file read ahead in file order on a low-priority thread. */
#include <stdint.h>
#include <psp2/types.h>

typedef struct pstream pstream;

/* Starts reading [start, end) of fd in chunk-byte preads, at most window bytes ahead of the
 * oldest byte not yet passed by a reader. NULL if off or the thread could not start. id: 0 tex, 1 snd, 2 hg. */
pstream *ps_start(int id, const char *name, SceUID fd, uint32_t start, uint32_t end, uint32_t window, uint32_t chunk);
/* 1: dst holds [off, off + len) of the file (from the stream, waiting for it if needed).
 * 0: not served (stopped, behind the stream, too large, timeout): the caller preads as before.
 * A call also drops every chunk that ends at or before off (readers move forward). */
int ps_read(pstream *s, void *dst, uint32_t off, uint32_t len);
/* Stops the thread, frees every buffer, logs one [ps] line. Safe to call twice; s may be NULL. */
void ps_stop(pstream *s, const char *why);
#endif
