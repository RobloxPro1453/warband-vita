#ifndef INSTALLER_H
#define INSTALLER_H
/* installer.c - first-run installer, inside the eboot.
 *
 * installer_boot() runs in main() before the engine, vitaGL or the .so are loaded (nothing big is
 * allocated yet), and returns when the game may start. It decides from ux0:data/warband/install.ok:
 *   - "noinstall" switch file: nothing (dev).
 *   - install.ok (WBINST 2) valid: its expect.txt hash and both library SHA-1 values match the
 *     files on the card, music complete, shcache.ok current: nothing (the libraries are hashed,
 *     the other checks are a few getstats and two small reads).
 *   - install.ok valid, music pending: the music phase (skippable with O), with the shader step
 *     (install/shprecomp.c) on one more thread when it is due.
 *   - install.ok valid, music complete, no shcache.ok for the current shader cache tag: the shader
 *     step alone (skippable with O). Also after a full install when no music is left.
 *   - install.ok present but stale (another expect.txt, a library whose size or SHA-1 differs, or
 *     a malformed stamp): the repair path, which checks the libraries against the APK and rebuilds
 *     outputs that no longer match expect.txt.
 *   - a WBINST 1 stamp (older installs, library sizes only): the library SHA-1 checks and the
 *     output sizes are verified first; a valid install is migrated to WBINST 2, anything else
 *     takes the repair path.
 *   - no install.ok, no install.run, every essential generated file (.so, vsnd/, vmus/, vtex/)
 *     present with the size listed in app0:install/expect.txt and both libraries matching their
 *     expected SHA-1: an existing set (a device set up before the installer, the Vita3K folder);
 *     install.ok is written, nothing is converted.
 *   - otherwise, or L+R held at launch (repair): the installer screen. It finds the user's APK and
 *     OBBs (ux0:data/warband/install/ or ux0:data/warband/, any name; the OBBs may also be in a
 *     zip there, they are unpacked first), checks space and battery, then builds everything missing
 *     in parallel lanes, then the music. The shader step starts beside the lanes as soon as
 *     glslpack.bin is verified and the music phase waits for that same thread.
 * The steps (the other files in source/install/) keep outputs that are already present and correct, write through
 * .tmp + rename and resume per file, so an interrupted install just continues next time. */
void installer_boot(void);
#endif
