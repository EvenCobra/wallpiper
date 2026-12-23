/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ethan Alexander
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "egl_capture.h"
#include "state_internal.h"

#include <wallpiper/verbose.h>
#include <wallpiper/vk_format.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <gbm.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

typedef EGLImageKHR (*PfnEglCreateImageKHR)(EGLDisplay, EGLContext, EGLenum,
                                            EGLClientBuffer, const EGLint *);
typedef EGLBoolean (*PfnEglDestroyImageKHR)(EGLDisplay, EGLImageKHR);
typedef void (*PfnGlEGLImageTargetTexture2DOES)(GLenum, GLeglImageOES);

typedef struct {
  bool attempted;
  bool ok;

  int drm_fd;
  struct gbm_device *gbm;
  EGLDisplay display;
  EGLContext context;

  PfnEglCreateImageKHR eglCreateImageKHR;
  PfnEglDestroyImageKHR eglDestroyImageKHR;
  PfnGlEGLImageTargetTexture2DOES glEGLImageTargetTexture2DOES;

  GLuint blitProgram;
  GLint blitTexLoc;
} wp_wl_egl_capture_ctx_t;

static wp_wl_egl_capture_ctx_t g_ctx = {.drm_fd = -1};

static bool ensure_drm_fd(int *out_fd);

static bool parse_render_node_env(uint32_t *out_major, uint32_t *out_minor) {
  const char *value = getenv("WALLPIPER_CAPTURE_RENDER_NODE");
  if (!value || !*value) {
    return false;
  }
  unsigned int parsed_major = 0;
  unsigned int parsed_minor = 0;
  char trailing = '\0';
  if (sscanf(value, "%u:%u%c", &parsed_major, &parsed_minor, &trailing) != 2) {
    WP_VERBOSE("wl-egl", "WALLPIPER_CAPTURE_RENDER_NODE=\"%s\" is not in "
               "major:minor form; ignoring", value);
    return false;
  }
  *out_major = parsed_major;
  *out_minor = parsed_minor;
  WP_VERBOSE("wl-egl", "using WALLPIPER_CAPTURE_RENDER_NODE=%s -> %u:%u",
             value, parsed_major, parsed_minor);
  return true;
}

static bool open_render_node(int *out_fd) {
  WP_VERBOSE("wl-egl", "scanning /dev/dri for render nodes");
  DIR *dir = opendir("/dev/dri");
  if (!dir) {
    WP_VERBOSE("wl-egl", "opendir(/dev/dri) failed: %s", strerror(errno));
    return false;
  }

  uint32_t want_major = 0, want_minor = 0;
  bool have_wanted = parse_render_node_env(&want_major, &want_minor);

  bool found = false;
  bool found_wanted = false;
  int best_minor = -1;
  char best_path[64];
  char wanted_path[64] = {0};
  struct dirent *entry;
  while ((entry = readdir(dir)) != NULL) {
    int minor;
    int matched_len = 0;
    if (sscanf(entry->d_name, "renderD%d%n", &minor, &matched_len) != 1 ||
        entry->d_name[matched_len] != '\0') {
      continue;
    }
    char path[64];
    int n = snprintf(path, sizeof(path), "/dev/dri/%s", entry->d_name);
    if (n < 0 || (size_t)n >= sizeof(path)) {
      continue;
    }
    struct stat st;
    if (stat(path, &st) != 0) {
      WP_VERBOSE("wl-egl", "stat(%s) failed: %s", path, strerror(errno));
      continue;
    }
    uint32_t node_major = (uint32_t)major(st.st_rdev);
    uint32_t node_minor = (uint32_t)minor(st.st_rdev);
    WP_VERBOSE("wl-egl", "found render node candidate %s (%u:%u)", path,
               node_major, node_minor);
    if (have_wanted && node_major == want_major && node_minor == want_minor) {
      snprintf(wanted_path, sizeof(wanted_path), "%s", path);
      found_wanted = true;
    }
    if (!found || minor < best_minor) {
      best_minor = minor;
      snprintf(best_path, sizeof(best_path), "%s", path);
      found = true;
    }
  }
  closedir(dir);

  if (have_wanted) {
    if (!found_wanted) {
      WP_VERBOSE("wl-egl", "no /dev/dri node matches "
                 "WALLPIPER_CAPTURE_RENDER_NODE=%u:%u; falling back to "
                 "lowest-minor render node", want_major, want_minor);
    } else {
      snprintf(best_path, sizeof(best_path), "%s", wanted_path);
      found = true;
    }
  }

  if (!found) {
    WP_VERBOSE("wl-egl", "no /dev/dri/renderD* nodes found");
    return false;
  }

  WP_VERBOSE("wl-egl", "opening selected render node %s", best_path);
  int fd = open(best_path, O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    WP_VERBOSE("wl-egl", "open(%s) failed: %s", best_path, strerror(errno));
    return false;
  }
  WP_VERBOSE("wl-egl", "opened render node %s as fd=%d", best_path, fd);
  *out_fd = fd;
  return true;
}

static bool ensure_drm_fd(int *out_fd) {
  if (g_ctx.drm_fd < 0) {
    WP_VERBOSE("wl-egl", "no cached DRM fd yet; opening render node");
    if (!open_render_node(&g_ctx.drm_fd)) {
      return false;
    }
  } else {
    WP_VERBOSE("wl-egl", "reusing cached DRM fd=%d", g_ctx.drm_fd);
  }
  *out_fd = g_ctx.drm_fd;
  return true;
}

static GLuint compile_shader(GLenum type, const char *src) {
  GLuint shader = glCreateShader(type);
  glShaderSource(shader, 1, &src, NULL);
  glCompileShader(shader);
  GLint ok = 0;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[512];
    glGetShaderInfoLog(shader, sizeof(log), NULL, log);
    printf("[capture] shader compile failed: %s\n", log);
    glDeleteShader(shader);
    return 0;
  }
  return shader;
}

static bool ensure_blit_program(wp_wl_egl_capture_ctx_t *ctx) {
  if (ctx->blitProgram) {
    return true;
  }

  static const char *vs_src = "attribute vec2 pos;\n"
                              "varying vec2 uv;\n"
                              "void main() {\n"
                              "  uv = pos * 0.5 + 0.5;\n"
                              "  gl_Position = vec4(pos, 0.0, 1.0);\n"
                              "}\n";
  static const char *fs_src = "precision mediump float;\n"
                              "uniform sampler2D tex;\n"
                              "varying vec2 uv;\n"
                              "void main() {\n"
                              "  gl_FragColor = texture2D(tex, uv);\n"
                              "}\n";

  GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
  GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
  if (!vs || !fs) {
    if (vs)
      glDeleteShader(vs);
    if (fs)
      glDeleteShader(fs);
    return false;
  }

  GLuint program = glCreateProgram();
  glAttachShader(program, vs);
  glAttachShader(program, fs);
  glBindAttribLocation(program, 0, "pos");
  glLinkProgram(program);
  glDeleteShader(vs);
  glDeleteShader(fs);

  GLint linked = 0;
  glGetProgramiv(program, GL_LINK_STATUS, &linked);
  if (!linked) {
    char log[512];
    glGetProgramInfoLog(program, sizeof(log), NULL, log);
    printf("[capture] blit program link failed: %s\n", log);
    glDeleteProgram(program);
    return false;
  }

  ctx->blitProgram = program;
  ctx->blitTexLoc = glGetUniformLocation(program, "tex");
  return true;
}

static bool ensure_egl_ctx(wp_wl_egl_capture_ctx_t *ctx, char *err,
                           size_t err_len) {
  if (ctx->attempted) {
    WP_VERBOSE("wl-egl", "ensure_egl_ctx: already attempted ok=%d", ctx->ok);
    if (!ctx->ok) {
      snprintf(err, err_len, "%s",
               "headless EGL/GBM capture context failed "
               "to initialize earlier, see log");
    }
    return ctx->ok;
  }
  ctx->attempted = true;
  WP_VERBOSE("wl-egl", "initializing headless EGL/GBM capture context");

  if (!ensure_drm_fd(&ctx->drm_fd)) {
    WP_VERBOSE("wl-egl", "EGL init failed: no usable /dev/dri render node");
    snprintf(err, err_len, "%s", "no /dev/dri/renderD* node found");
    return false;
  }

  ctx->gbm = gbm_create_device(ctx->drm_fd);
  if (!ctx->gbm) {
    WP_VERBOSE("wl-egl", "gbm_create_device(fd=%d) failed: %s", ctx->drm_fd,
               strerror(errno));
    snprintf(err, err_len, "%s", "gbm_create_device failed");
    return false;
  }
  WP_VERBOSE("wl-egl", "gbm device created: %p", (void *)ctx->gbm);

  PFNEGLGETPLATFORMDISPLAYEXTPROC eglGetPlatformDisplayEXT =
      (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress(
          "eglGetPlatformDisplayEXT");
  WP_VERBOSE("wl-egl", "eglGetPlatformDisplayEXT=%p",
             (void *)eglGetPlatformDisplayEXT);
  if (eglGetPlatformDisplayEXT) {
    ctx->display =
        eglGetPlatformDisplayEXT(EGL_PLATFORM_GBM_KHR, ctx->gbm, NULL);
  } else {
    ctx->display = eglGetDisplay((EGLNativeDisplayType)ctx->gbm);
  }
  if (ctx->display == EGL_NO_DISPLAY) {
    WP_VERBOSE("wl-egl", "eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR) failed: "
               "0x%x", eglGetError());
    snprintf(err, err_len, "%s",
             "eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR) "
             "failed");
    return false;
  }
  WP_VERBOSE("wl-egl", "EGL display=%p", (void *)ctx->display);

  EGLint major = 0, minor = 0;
  if (!eglInitialize(ctx->display, &major, &minor)) {
    WP_VERBOSE("wl-egl", "eglInitialize failed: 0x%x", eglGetError());
    snprintf(err, err_len, "%s", "eglInitialize failed");
    return false;
  }
  WP_VERBOSE("wl-egl", "eglInitialize succeeded: EGL %d.%d", major, minor);

  if (!eglBindAPI(EGL_OPENGL_ES_API)) {
    WP_VERBOSE("wl-egl", "eglBindAPI(EGL_OPENGL_ES_API) failed: 0x%x",
               eglGetError());
    snprintf(err, err_len, "%s", "eglBindAPI(EGL_OPENGL_ES_API) failed");
    return false;
  }

  const EGLint config_attribs[] = {
      EGL_SURFACE_TYPE,
      EGL_PBUFFER_BIT,
      EGL_RENDERABLE_TYPE,
      EGL_OPENGL_ES2_BIT,
      EGL_RED_SIZE,
      8,
      EGL_GREEN_SIZE,
      8,
      EGL_BLUE_SIZE,
      8,
      EGL_ALPHA_SIZE,
      8,
      EGL_NONE,
  };
  EGLConfig config;
  EGLint num_configs = 0;
  if (!eglChooseConfig(ctx->display, config_attribs, &config, 1,
                       &num_configs) ||
      num_configs == 0) {
    WP_VERBOSE("wl-egl", "eglChooseConfig failed: num_configs=%d err=0x%x",
               num_configs, eglGetError());
    snprintf(err, err_len, "%s", "eglChooseConfig found no usable config");
    return false;
  }
  WP_VERBOSE("wl-egl", "eglChooseConfig: num_configs=%d config=%p",
             num_configs, (void *)config);

  const EGLint context_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
  ctx->context =
      eglCreateContext(ctx->display, config, EGL_NO_CONTEXT, context_attribs);
  if (ctx->context == EGL_NO_CONTEXT) {
    WP_VERBOSE("wl-egl", "eglCreateContext failed: 0x%x", eglGetError());
    snprintf(err, err_len, "%s", "eglCreateContext failed");
    return false;
  }

  if (!eglMakeCurrent(ctx->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                      ctx->context)) {
    WP_VERBOSE("wl-egl", "eglMakeCurrent (surfaceless) failed: 0x%x",
               eglGetError());
    snprintf(err, err_len, "%s",
             "eglMakeCurrent (surfaceless) failed -- is "
             "EGL_KHR_surfaceless_context supported?");
    return false;
  }

  ctx->eglCreateImageKHR =
      (PfnEglCreateImageKHR)eglGetProcAddress("eglCreateImageKHR");
  ctx->eglDestroyImageKHR =
      (PfnEglDestroyImageKHR)eglGetProcAddress("eglDestroyImageKHR");
  ctx->glEGLImageTargetTexture2DOES =
      (PfnGlEGLImageTargetTexture2DOES)eglGetProcAddress(
          "glEGLImageTargetTexture2DOES");
  WP_VERBOSE("wl-egl", "EGL entry points: createImage=%p destroyImage=%p "
             "glEGLImageTargetTexture2DOES=%p",
             (void *)ctx->eglCreateImageKHR, (void *)ctx->eglDestroyImageKHR,
             (void *)ctx->glEGLImageTargetTexture2DOES);
  if (!ctx->eglCreateImageKHR || !ctx->eglDestroyImageKHR ||
      !ctx->glEGLImageTargetTexture2DOES) {
    WP_VERBOSE("wl-egl", "missing EGL_KHR_image_base / GL_OES_EGL_image");
    snprintf(err, err_len, "%s",
             "EGL_KHR_image_base / GL_OES_EGL_image not available");
    return false;
  }

  if (!ensure_blit_program(ctx)) {
    WP_VERBOSE("wl-egl", "failed to compile/link capture blit shader");
    snprintf(err, err_len, "%s", "failed to compile capture blit shader");
    return false;
  }

  ctx->ok = true;
  WP_VERBOSE("wl-egl", "headless EGL/GBM capture context ready");
  return true;
}

bool wp_wl_egl_render_node(uint32_t *out_major, uint32_t *out_minor) {
  WP_VERBOSE("wl-egl", "RENDER_NODE requested");
  if (parse_render_node_env(out_major, out_minor)) {
    return true;
  }

  int drm_fd = -1;
  if (!ensure_drm_fd(&drm_fd)) {
    WP_VERBOSE("wl-egl", "RENDER_NODE failed: no DRM render node");
    return false;
  }
  struct stat st;
  if (fstat(drm_fd, &st) != 0) {
    WP_VERBOSE("wl-egl", "RENDER_NODE failed: fstat(fd=%d): %s", drm_fd,
               strerror(errno));
    return false;
  }
  *out_major = major(st.st_rdev);
  *out_minor = minor(st.st_rdev);
  WP_VERBOSE("wl-egl", "RENDER_NODE resolved fd=%d -> %u:%u", drm_fd,
             *out_major, *out_minor);
  return true;
}

bool wp_wl_egl_capture_readback(wp_wl_state_t *state, uint32_t channel,
                                uint8_t **out_pixels, int *out_width,
                                int *out_height, char *err, size_t err_len) {
  WP_VERBOSE("wl-egl", "capture readback requested for channel %u", channel);
  wp_wl_output_t *out = wp_wl_find_output_for_channel(state, channel);
  if (!out || !out->has_current_source ||
      out->current_source.kind != WP_WL_SOURCE_SLOT) {
    WP_VERBOSE("wl-egl", "no active wallpaper frame on channel %u "
               "(out=%p has_source=%d kind=%d)",
               channel, (void *)out, out ? out->has_current_source : -1,
               out ? (int)out->current_source.kind : -1);
    snprintf(err, err_len, "no active wallpaper frame on channel %u", channel);
    return false;
  }

  uint32_t local_idx = out->current_source.slot % WP_WL_CAPTURE_SLOT_COUNT;
  wp_wl_slot_t *slot = &out->slots[local_idx];
  if (!slot->in_use || slot->slot != out->current_source.slot) {
    WP_VERBOSE("wl-egl", "slot mismatch on channel %u: local=%u in_use=%d "
               "slot=%u source_slot=%u", channel, local_idx, slot->in_use,
               slot->slot, out->current_source.slot);
    snprintf(err, err_len, "no active wallpaper frame on channel %u", channel);
    return false;
  }

  if (!ensure_egl_ctx(&g_ctx, err, err_len)) {
    WP_VERBOSE("wl-egl", "capture readback failed: EGL context unavailable");
    return false;
  }

  const int width = (int)slot->width;
  const int height = (int)slot->height;

  const uint32_t fourcc = wp_drm_fourcc_from_vk_format(slot->format, NULL);
  const EGLint modifier_lo = (EGLint)(slot->modifier & 0xffffffffu);
  const EGLint modifier_hi = (EGLint)(slot->modifier >> 32);
  WP_VERBOSE("wl-egl", "importing dmabuf channel=%u local=%u %dx%d "
             "VkFormat=%u fourcc=0x%08x stride=%u modifier=0x%llx fd=%d",
             channel, local_idx, width, height, slot->format, fourcc,
             slot->stride, (unsigned long long)slot->modifier, slot->fd);
  const EGLint image_attribs[] = {
      EGL_WIDTH,
      width,
      EGL_HEIGHT,
      height,
      EGL_LINUX_DRM_FOURCC_EXT,
      (EGLint)fourcc,
      EGL_DMA_BUF_PLANE0_FD_EXT,
      slot->fd,
      EGL_DMA_BUF_PLANE0_OFFSET_EXT,
      0,
      EGL_DMA_BUF_PLANE0_PITCH_EXT,
      (EGLint)slot->stride,
      EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
      modifier_lo,
      EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
      modifier_hi,
      EGL_NONE,
  };

  EGLImageKHR image =
      g_ctx.eglCreateImageKHR(g_ctx.display, EGL_NO_CONTEXT,
                              EGL_LINUX_DMA_BUF_EXT, NULL, image_attribs);
  if (image == EGL_NO_IMAGE_KHR) {
    EGLint egl_err = eglGetError();
    WP_VERBOSE("wl-egl", "eglCreateImageKHR failed: 0x%x", egl_err);
    snprintf(err, err_len, "eglCreateImageKHR failed (0x%x)", egl_err);
    return false;
  }
  WP_VERBOSE("wl-egl", "EGL image created: %p", (void *)image);

  GLuint src_tex = 0;
  glGenTextures(1, &src_tex);
  glBindTexture(GL_TEXTURE_2D, src_tex);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  g_ctx.glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, image);

  GLuint dst_tex = 0;
  glGenTextures(1, &dst_tex);
  glBindTexture(GL_TEXTURE_2D, dst_tex);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA,
               GL_UNSIGNED_BYTE, NULL);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

  GLuint fbo = 0;
  glGenFramebuffers(1, &fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                         dst_tex, 0);

  bool ok = false;
  GLenum fbo_status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
  if (fbo_status != GL_FRAMEBUFFER_COMPLETE) {
    WP_VERBOSE("wl-egl", "capture FBO incomplete: status=0x%x", fbo_status);
    snprintf(err, err_len, "%s", "capture FBO incomplete");
  } else {
    glViewport(0, 0, width, height);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glUseProgram(g_ctx.blitProgram);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, src_tex);
    glUniform1i(g_ctx.blitTexLoc, 0);

    const float quad[8] = {-1, -1, 1, -1, -1, 1, 1, 1};
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
    glEnableVertexAttribArray(0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    uint8_t *pixels = malloc((size_t)width * (size_t)height * 4);
    if (!pixels) {
      snprintf(err, err_len, "%s", "out of memory");
    } else {
      glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);

      const size_t row_bytes = (size_t)width * 4;
      uint8_t *row_buf = malloc(row_bytes);
      if (row_buf) {
        for (int y = 0; y < height / 2; y++) {
          uint8_t *top = pixels + (size_t)y * row_bytes;
          uint8_t *bottom = pixels + (size_t)(height - 1 - y) * row_bytes;
          memcpy(row_buf, top, row_bytes);
          memcpy(top, bottom, row_bytes);
          memcpy(bottom, row_buf, row_bytes);
        }
        free(row_buf);
      }

      *out_pixels = pixels;
      *out_width = width;
      *out_height = height;
      ok = true;
      WP_VERBOSE("wl-egl", "capture readback succeeded: %dx%d", width, height);
    }
  }

  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glDeleteFramebuffers(1, &fbo);
  glDeleteTextures(1, &dst_tex);
  glDeleteTextures(1, &src_tex);
  g_ctx.eglDestroyImageKHR(g_ctx.display, image);

  return ok;
}
