/* splash.c -- static Warband loading picture shown from gl_init() until the
 * engine draws its first frame (replaces vitaGL's animated splash, which is
 * turned off with NO_SPLASHSCREEN=1). Art comes from the user's own data. */
#include <vitaGL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "obbio.h"

static GLuint load_dds(const char *path) {
    FILE *f = vio_fopen(path, "rb"); /* the pictures may be in the OBB */
    if (!f) return 0;
    uint8_t h[128];
    GLuint tex = 0;
    if (fread(h, 1, 128, f) == 128 && !memcmp(h, "DDS ", 4)) {
        uint32_t height = *(uint32_t *)(h + 12), width = *(uint32_t *)(h + 16);
        GLenum fmt = 0; uint32_t bpb = 16;
        if (!memcmp(h + 84, "DXT1", 4)) { fmt = GL_COMPRESSED_RGBA_S3TC_DXT1_EXT; bpb = 8; }
        else if (!memcmp(h + 84, "DXT3", 4)) fmt = GL_COMPRESSED_RGBA_S3TC_DXT3_EXT;
        else if (!memcmp(h + 84, "DXT5", 4)) fmt = GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
        size_t size = ((width + 3) / 4) * ((height + 3) / 4) * bpb;
        void *buf = fmt ? malloc(size) : NULL;
        if (buf && fread(buf, 1, size, f) == size) {
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glCompressedTexImage2D(GL_TEXTURE_2D, 0, fmt, width, height, 0, size, buf);
        }
        free(buf);
    }
    fclose(f);
    return tex;
}

static void quad(GLuint tex, float x0, float y0, float x1, float y1,
                 float u0, float v0, float u1, float v1) {
    const float pos[8] = { x0, y0, x1, y0, x0, y1, x1, y1 };
    const float uv[8]  = { u0, v0, u1, v0, u0, v1, u1, v1 };
    glBindTexture(GL_TEXTURE_2D, tex);
    glVertexPointer(2, GL_FLOAT, 0, pos);
    glTexCoordPointer(2, GL_FLOAT, 0, uv);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void splash_show(void) {
    GLuint bg = load_dds(DATA_PATH "main/Textures/loadscreen.dds");      /* 1024x1024 DXT1 */
    GLuint logo = load_dds(DATA_PATH "main/Textures/warrider_logo.dds"); /* 1024x256 DXT5 */
    glViewport(0, 0, 960, 544);
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, 960, 544, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glEnable(GL_TEXTURE_2D);
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glClearColor(0.f, 0.f, 0.f, 1.f);
    for (int i = 0; i < 2; i++) { /* both display buffers hold the picture */
        glClear(GL_COLOR_BUFFER_BIT);
        if (bg) quad(bg, 0, 0, 960, 544, 16 / 1024.f, 24 / 1024.f, 1008 / 1024.f, 582 / 1024.f);
        if (logo) {
            glEnable(GL_BLEND);
            quad(logo, 220, 372, 740, 531, 87 / 1024.f, 0.f, 924 / 1024.f, 1.f);
            glDisable(GL_BLEND);
        }
        vglSwapBuffers(GL_FALSE);
    }
    glFinish();
    /* leave vitaGL as gl_mt.c's `cur` expects it: nothing bound, defaults */
    glDisableClientState(GL_VERTEX_ARRAY);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    glDisable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBlendFunc(GL_ONE, GL_ZERO);
    glClearColor(0.f, 0.f, 0.f, 0.f);
    if (bg) glDeleteTextures(1, &bg);
    if (logo) glDeleteTextures(1, &logo);
}
