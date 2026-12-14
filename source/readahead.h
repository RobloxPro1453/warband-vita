#ifndef READAHEAD_H
#define READAHEAD_H
/* readahead.c: module.ini BRFs read ahead on a low-priority thread. */
#include <stdio.h>

void readahead_patch(void);              /* bootload_patch (so_patch): hook rglString::read_file */
void readahead_start(int early);         /* main(): 1 after warband_spill_init (skipped with
                                            noboot_raearly), 0 after texset_join; runs once */
void readahead_finish(const char *why);  /* bootload.c: end of do_load state 2 and do_load done */
void ra_note_open(FILE *f, const char *path); /* io.c: a .brf opened for reading */
void ra_note_close(FILE *f);                  /* io.c: before fclose */
/* Foreground gate: every sceIo card call of another thread (stallwd.c / io.c wrappers) runs
 * between ra_fg_begin and ra_fg_end(token); the read-ahead thread reads only in the gaps. */
int ra_fg_begin(void);
void ra_fg_end(int tok);
void ra_fg_exempt_self(void);                 /* log writer thread: its writes are not counted */
#endif
