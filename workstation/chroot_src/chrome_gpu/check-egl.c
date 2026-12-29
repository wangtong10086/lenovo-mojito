// SPDX-License-Identifier: Apache-2.0
// Offscreen check. Onscreen presentation is verified separately on the panel.
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <stdio.h>
#include <string.h>

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "%s failed\n", #x); return 1; } } while (0)

static int test(EGLDisplay d, int es) {
    const EGLint attrs[] = {EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE,
                            es ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_BIT, EGL_NONE};
    const EGLint core[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 6,
                           EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
                           EGL_NONE};
    const EGLint gles[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE};
    EGLConfig config;
    EGLint count;
    REQUIRE(eglBindAPI(es ? EGL_OPENGL_ES_API : EGL_OPENGL_API));
    REQUIRE(eglChooseConfig(d, attrs, &config, 1, &count) && count == 1);
    EGLContext ctx = eglCreateContext(d, config, EGL_NO_CONTEXT, es ? gles : core);
    REQUIRE(ctx != EGL_NO_CONTEXT);
    REQUIRE(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
    const char *renderer = (const char *)glGetString(GL_RENDERER);
    REQUIRE(renderer && strstr(renderer, "Adreno") && strstr(renderer, "830"));
    GLuint tex, fbo;
    glGenTextures(1, &tex);
    glGenFramebuffers(1, &fbo);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 763, 511, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    REQUIRE(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    unsigned char px[4];
    glClearColor(0.2f, 0.6f, 1.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glReadPixels(381, 255, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    REQUIRE(glGetError() == GL_NO_ERROR && px[0] == 51 && px[1] == 153 && px[2] == 255);
    printf("PASS %s / %s\n", renderer, glGetString(GL_VERSION));
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
    eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(d, ctx);
    return 0;
}

int main(void) {
    EGLDisplay d = eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    REQUIRE(d != EGL_NO_DISPLAY && eglInitialize(d, NULL, NULL));
    int result = test(d, 0) || test(d, 1);
    eglTerminate(d);
    return result;
}
