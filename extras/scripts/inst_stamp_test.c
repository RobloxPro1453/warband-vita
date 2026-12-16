/* Host test of source/install/inststamp.h: install.ok (WBINST) format and matching rules.
 * Covers WBINST 2 round-trip and mismatch cases (expect.txt change, same-size library SHA-1
 * change, size change), WBINST 1 legacy detection, malformed stamps and buffer limits. */
#include <stdio.h>
#include <string.h>
#include "install/inststamp.h"

static int fails;
#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                     \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

static const char *EXPECT_SHA = "0123456789abcdef0123456789abcdef01234567";
static const char *SO_SHA0 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
static const char *SO_SHA1 = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";

int main(void) {
    inst_stamp st, rd;
    char buf[256], expect2[41], so2[2][41];
    long long sizes2[2] = { 4037868, 1045372 };
    memcpy(expect2, EXPECT_SHA, 41);
    memcpy(so2[0], SO_SHA0, 41);
    memcpy(so2[1], SO_SHA1, 41);

    /* WBINST 2 round trip */
    memset(&st, 0, sizeof(st));
    st.version = INST_STAMP_PARSE_V2;
    st.music = 1;
    st.so_size[0] = sizes2[0];
    st.so_size[1] = sizes2[1];
    memcpy(st.expect_sha1, EXPECT_SHA, 41);
    memcpy(st.so_sha1[0], SO_SHA0, 41);
    memcpy(st.so_sha1[1], SO_SHA1, 41);
    snprintf(st.via, sizeof(st.via), "migrated");
    CHECK(inst_stamp_format(buf, sizeof(buf), &st) == 0);
    CHECK(strstr(buf, "WBINST 2\nexpect ") == buf);
    CHECK(inst_stamp_parse(buf, &rd) == INST_STAMP_PARSE_V2);
    CHECK(rd.version == 2 && rd.music == 1 && !strcmp(rd.via, "migrated"));
    CHECK(rd.so_size[0] == sizes2[0] && rd.so_size[1] == sizes2[1]);
    CHECK(!strcmp(rd.expect_sha1, EXPECT_SHA));
    CHECK(!strcmp(rd.so_sha1[0], SO_SHA0) && !strcmp(rd.so_sha1[1], SO_SHA1));
    CHECK(inst_stamp_check(&rd, expect2, sizes2, (const char (*)[41])so2) == INST_STAMP_MATCH);

    /* same-size corruption of one library is detected through the SHA-1 */
    {
        char bad[2][41];
        memcpy(bad[0], SO_SHA0, 41);
        memcpy(bad[1], SO_SHA1, 41);
        bad[1][39] = bad[1][39] == '0' ? '1' : '0';
        CHECK(inst_stamp_check(&rd, expect2, sizes2, (const char (*)[41])bad) == INST_STAMP_MISMATCH);
    }
    /* expect.txt changed in a new VPK */
    {
        char ex[41];
        memcpy(ex, EXPECT_SHA, 41);
        ex[0] = 'f';
        CHECK(inst_stamp_check(&rd, ex, sizes2, (const char (*)[41])so2) == INST_STAMP_MISMATCH);
    }
    /* a size change is caught before the hashes */
    {
        long long sz[2] = { sizes2[0] + 1, sizes2[1] };
        CHECK(inst_stamp_check(&rd, expect2, sz, (const char (*)[41])so2) == INST_STAMP_MISMATCH);
    }
    /* measured hex is accepted in either case; the parser normalises stored hex to lowercase */
    {
        char upper_exp[41], upper_so[2][41];
        for (int i = 0; i < 40; i++) {
            upper_exp[i] = (EXPECT_SHA[i] >= 'a' && EXPECT_SHA[i] <= 'f') ? (char)(EXPECT_SHA[i] - 'a' + 'A') : EXPECT_SHA[i];
            upper_so[0][i] = 'A';
            upper_so[1][i] = 'B';
        }
        upper_exp[40] = 0;
        upper_so[0][40] = 0;
        upper_so[1][40] = 0;
        char mixed[256];
        snprintf(mixed, sizeof(mixed), "WBINST 2\nexpect %s\nso 4037868 1045372 %s %s\nmusic 1\nvia test\n", upper_exp,
                 upper_so[0], upper_so[1]);
        inst_stamp m;
        CHECK(inst_stamp_parse(mixed, &m) == INST_STAMP_PARSE_V2);
        CHECK(!strcmp(m.expect_sha1, EXPECT_SHA));
        CHECK(!strcmp(m.so_sha1[0], SO_SHA0) && !strcmp(m.so_sha1[1], SO_SHA1));
        CHECK(inst_stamp_check(&m, EXPECT_SHA, sizes2, (const char (*)[41])so2) == INST_STAMP_MATCH);
    }

    /* WBINST 1: parsed, reports LEGACY only when the sizes match */
    {
        const char *v1 = "WBINST 1\nso 4037868 1045372\nmusic 0\nvia install\n";
        CHECK(inst_stamp_parse(v1, &rd) == INST_STAMP_PARSE_V1);
        CHECK(rd.version == 1 && rd.music == 0 && !strcmp(rd.via, "install"));
        CHECK(rd.expect_sha1[0] == 0 && rd.so_sha1[0][0] == 0);
        CHECK(inst_stamp_check(&rd, expect2, sizes2, (const char (*)[41])so2) == INST_STAMP_LEGACY);
        long long sz[2] = { sizes2[0], sizes2[1] + 1 };
        CHECK(inst_stamp_check(&rd, expect2, sz, (const char (*)[41])so2) == INST_STAMP_MISMATCH);
    }
    /* fields may appear in another order and via is optional */
    CHECK(inst_stamp_parse("WBINST 2\nmusic 0\nso 1 2 aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\nexpect "
                           "0123456789abcdef0123456789abcdef01234567\n",
                           &rd) == INST_STAMP_PARSE_V2);
    CHECK(rd.music == 0 && rd.so_size[0] == 1 && rd.so_size[1] == 2 && rd.via[0] == 0);
    /* CRLF line endings are tolerated */
    CHECK(inst_stamp_parse("WBINST 1\r\nso 1 2\r\nmusic 0\r\n", &rd) == INST_STAMP_PARSE_V1);

    /* malformed texts are rejected and leave the struct zeroed */
    static const char *bad[] = {
        "",
        "WBINST 3\nso 1 2\nmusic 0\n",
        "WBINST 1\nso 1 2\n",                                                 /* no music */
        "WBINST 1\nso 1 2\nmusic 2\n",                                        /* bad music */
        "WBINST 1\nso 1 2\nmusic 0 extra\n",                                  /* trailing token */
        "WBINST 1\nso -1 2\nmusic 0\n",                                       /* negative size */
        "WBINST 1\nso 18446744073709551616 2\nmusic 0\n",                     /* overflow */
        "WBINST 1\nso 1 2\nmusic 0\nso 1 2\n",                                /* duplicate */
        "WBINST 1\nexpect 0123456789abcdef0123456789abcdef01234567\nso 1 2\nmusic 0\n", /* v1 has no expect */
        "WBINST 2\nso 1 2 aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\nmusic 0\n", /* no expect */
        "WBINST 2\nexpect 0123456789abcdef0123456789abcdef0123456\nso 1 2 aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa "
        "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\nmusic 0\n",                /* expect hex too short */
        "WBINST 2\nexpect 0123456789abcdef0123456789abcdef0123456g\nso 1 2 aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa "
        "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\nmusic 0\n",                /* non-hex expect */
        "WBINST 2\nexpect 0123456789abcdef0123456789abcdef01234567\nso 1 2 aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\nmusic 0\n", /* one sha */
        "WBINST 2\nexpect 0123456789abcdef0123456789abcdef01234567\nso 1 2 "
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb x\nmusic 0\n", /* junk */
        "WBINST 1\nso 1 2\nmusic 0\nunknown 1\n",                             /* unknown key */
        "WBINST 1\nso 1 2\nmusic 0\nvia\n",                                   /* empty via */
        "WBINST 4\nso 1 2\nmusic 0\n",
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        inst_stamp b;
        memset(&b, 0x5a, sizeof(b));
        int r = inst_stamp_parse(bad[i], &b);
        if (r != 0 || b.version != 0 || b.music != -1) {
            printf("FAIL bad case %u accepted or not reset (r=%d)\n", i, r);
            fails++;
        }
    }
    CHECK(inst_stamp_parse(NULL, &rd) == 0);
    /* format: rejects invalid inputs and buffers that are too small */
    {
        char small[16];
        CHECK(inst_stamp_format(small, sizeof(small), &st) < 0);
        inst_stamp badst = st;
        badst.version = 1;
        CHECK(inst_stamp_format(buf, sizeof(buf), &badst) < 0);
    }
    /* a WBINST 2 stamp with a non-hex library hash is rejected by the parser */
    CHECK(inst_stamp_parse("WBINST 2\nexpect 0123456789abcdef0123456789abcdef01234567\nso 1 2 "
                           "zzaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\nmusic 0\n",
                           &rd) == 0);

    if (fails) {
        printf("inst_stamp_test: %d failure(s)\n", fails);
        return 1;
    }
    printf("inst_stamp_test: all checks passed\n");
    return 0;
}
