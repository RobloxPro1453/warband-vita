/*
 * Host test of source/install/askpath.h: install.ask parsing and path validation.
 * install.ask is a user-writable file; only plain .apk/.zip files directly in the data
 * folder or its install/ drop folder may be accepted for the delete prompt.
 */
#include <stdio.h>
#include <string.h>

#include "install/askpath.h"

#define DD "ux0:data/warband/"

static int fails;

static void expect_path(const char *name, const char *path, const char *ext, int want) {
    int got = inst_ask_path_ok(path, DD, ext);
    if (got != want) {
        printf("FAIL %s: path '%s' ext '%s' got %d want %d\n", name, path ? path : "(null)", ext, got, want);
        fails++;
    } else {
        printf("PASS %s\n", name);
    }
}

static void expect_parse(const char *name, const char *input, const char *want_ap, const char *want_zp) {
    char b[600];
    snprintf(b, sizeof(b), "%s", input);
    const char *ap = NULL, *zp = NULL;
    inst_ask_parse(b, DD, &ap, &zp);
    const char *ga = ap ? ap : "(null)";
    const char *gz = zp ? zp : "(null)";
    const char *wa = want_ap ? want_ap : "(null)";
    const char *wz = want_zp ? want_zp : "(null)";
    if (strcmp(ga, wa) || strcmp(gz, wz)) {
        printf("FAIL %s: got ap='%s' zp='%s', want ap='%s' zp='%s'\n", name, ga, gz, wa, wz);
        fails++;
    } else {
        printf("PASS %s\n", name);
    }
}

int main(void) {
    expect_path("null path", NULL, ".apk", 0);
    expect_path("root apk", DD "game.apk", ".apk", 1);
    expect_path("install apk", DD "install/game.apk", ".apk", 1);
    expect_path("root zip", DD "obb.zip", ".zip", 1);
    expect_path("install zip", DD "install/obb.zip", ".zip", 1);
    expect_path("uppercase ext", DD "GAME.APK", ".apk", 1);
    expect_path("mixed ext", DD "install/Obb.ZiP", ".zip", 1);
    expect_path("wrong ext for slot", DD "game.zip", ".apk", 0);
    expect_path("empty name", DD ".apk", ".apk", 0);
    expect_path("empty path", "", ".apk", 0);
    expect_path("install dir only", DD "install/", ".apk", 0);
    expect_path("other device", "ur0:data/warband/x.apk", ".apk", 0);
    expect_path("absolute path", "/data/warband/x.apk", ".apk", 0);
    expect_path("traversal root", DD "../x.apk", ".apk", 0);
    expect_path("traversal install", DD "install/../x.apk", ".apk", 0);
    expect_path("nested dir", DD "install/sub/x.apk", ".apk", 0);
    expect_path("double slash", DD "//x.apk", ".apk", 0);
    expect_path("backslash", DD "install\\x.apk", ".apk", 0);
    expect_path("colon in name", DD "x:y.apk", ".apk", 0);
    expect_path("carriage return", DD "x.apk\r", ".apk", 0);
    expect_path("missing ext", DD "x", ".apk", 0);

    expect_parse("both valid",
                 DD "game.apk\n" DD "install/obb.zip\n",
                 DD "game.apk", DD "install/obb.zip");
    expect_parse("apk only", DD "game.apk\n\n", DD "game.apk", NULL);
    expect_parse("zip only", "\n" DD "install/obb.zip\n", NULL, DD "install/obb.zip");
    expect_parse("empty file", "", NULL, NULL);
    expect_parse("traversal apk ignored, valid zip kept",
                 DD "install/../save.apk\n" DD "install/obb.zip\n",
                 NULL, DD "install/obb.zip");
    expect_parse("valid apk kept, wrong-ext zip ignored",
                 DD "game.apk\n" DD "install/obb.apk\n",
                 DD "game.apk", NULL);
    expect_parse("other device ignored",
                 "ur0:/x.apk\n" "ux0:data/warband/x.sav\n",
                 NULL, NULL);
    expect_parse("crlf rejected", DD "game.apk\r\n" DD "obb.zip\r\n", NULL, NULL);

    return fails ? 1 : 0;
}
