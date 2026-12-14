#ifndef BOOTCUTS_H
#define BOOTCUTS_H
/* bootcuts.c: boot cuts (1 = cut on; ux0:data/warband/noboot_<name> sets it to 0). */
extern int bc_epoll, bc_dxwait, bc_obbsleep, bc_texbatch, bc_hirespart, bc_listthread, bc_membench;
/* more cuts (same switches, noboot_<name>): mipcut, hiresunbuf, texstream, sndstream */
extern int bc_mipcut, bc_hiresunbuf, bc_texstream, bc_sndstream;
/* noboot_hgpack, noshotsync: hgpack.bin for the flora512/sky textures; swap-synced shot.req */
extern int bc_hgpack, bc_shotsync;

void bootcuts_init(void);       /* first thing in main() */
int port_flag(const char *name); /* a file of that name in ux0:data/warband/ (listed once at start) */

enum {
    BM_SO, BM_LISTS, BM_LISTJOIN, BM_SPILL, BM_GLINIT, BM_SPLASH, BM_LIFECYCLE, BM_FRAME1,
    BM_ST1, BM_ST2, BM_ST3, BM_ST4, BM_ST5, BM_ST6, BM_ST7, BM_DONE, BM_N
};
void boot_mark(int id);  /* first call per id wins */
void boot_summary(void); /* bootload.c, at do_load done */
#endif
