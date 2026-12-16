/*
 * askpath.h - parsing and validation of install.ask (the delete prompt marker).
 *
 * install.ask sits in the user-writable data folder. It holds two generated paths,
 * "<apk>\n<zip>\n", and ask_delete() removes those files if X is pressed. Accept only
 * plain .apk/.zip files directly in the data folder or its install/ drop folder, so a
 * stale, edited or malicious marker cannot point the delete prompt at another file.
 * Kept free of Vita headers for the host test extras/scripts/install_ask_path_test.sh.
 */
#ifndef WARBAND_INSTALL_ASKPATH_H
#define WARBAND_INSTALL_ASKPATH_H

#include <stddef.h>
#include <string.h>

/* data_dir is the port's DATA_PATH (ends in '/'). ext is ".apk" or ".zip". */
static int inst_ask_path_ok(const char *p, const char *data_dir, const char *ext) {
    if (!p || !data_dir || !ext || !*ext)
        return 0;
    size_t dl = strlen(data_dir);
    if (!dl || strncmp(p, data_dir, dl) != 0)
        return 0;
    const char *rest = p + dl;
    if (strncmp(rest, "install/", 8) == 0)
        rest += 8;
    if (!*rest)
        return 0;
    for (const unsigned char *q = (const unsigned char *)rest; *q; q++) {
        if (*q < 0x20 || *q == 0x7f || *q == ':' || *q == '/' || *q == '\\')
            return 0;
    }
    size_t rl = strlen(rest), el = strlen(ext);
    if (rl <= el)
        return 0;
    const char *tail = rest + rl - el;
    for (size_t i = 0; i < el; i++) {
        unsigned char c = (unsigned char)tail[i];
        if (c >= 'A' && c <= 'Z')
            c = (unsigned char)(c - 'A' + 'a');
        if (c != (unsigned char)ext[i])
            return 0;
    }
    return 1;
}

/* Split buf in place and store the validated APK and zip paths (or NULL). */
static void inst_ask_parse(char *buf, const char *data_dir, const char **ap_out, const char **zp_out) {
    const char *ap = buf;
    const char *zp = "";
    char *nl = strchr(buf, '\n');
    if (nl) {
        *nl = 0;
        zp = nl + 1;
        if ((nl = strchr(nl + 1, '\n')))
            *nl = 0;
    }
    if (!inst_ask_path_ok(ap, data_dir, ".apk"))
        ap = NULL;
    if (!inst_ask_path_ok(zp, data_dir, ".zip"))
        zp = NULL;
    *ap_out = ap;
    *zp_out = zp;
}

#endif
