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

#include "state_internal.h"

#include <wallpiper/vk_format.h>

#include <errno.h>
#include <stdio.h>
#include <string.h>

typedef struct {
  struct wl_buffer *buffer;
  bool created;
  bool failed;
} wp_wl_dmabuf_create_ctx_t;

static void dmabuf_params_created(void *data,
                                  struct zwp_linux_buffer_params_v1 *params,
                                  struct wl_buffer *buffer) {
  (void)params;
  wp_wl_dmabuf_create_ctx_t *ctx = data;
  ctx->created = true;
  ctx->buffer = buffer;
}

static void dmabuf_params_failed(void *data,
                                 struct zwp_linux_buffer_params_v1 *params) {
  (void)params;
  wp_wl_dmabuf_create_ctx_t *ctx = data;
  ctx->failed = true;
}

static const struct zwp_linux_buffer_params_v1_listener dmabuf_params_listener = {
    .created = dmabuf_params_created,
    .failed = dmabuf_params_failed,
};

struct wl_buffer *wp_wl_create_dmabuf_buffer(wp_wl_state_t *state, int fd,
                                             uint32_t width, uint32_t height,
                                             uint32_t format, uint32_t stride,
                                             uint64_t modifier) {
  if (!state->dmabuf) {
    printf("[dmabuf] zwp_linux_dmabuf_v1 not available, cannot create "
           "%ux%u buffer\n", width, height);
    return NULL;
  }
  if (fd < 0 || width == 0 || height == 0 || stride == 0) {
    printf("[dmabuf] refusing invalid buffer params fd=%d %ux%u stride=%u\n",
           fd, width, height, stride);
    return NULL;
  }

  int matched = 0;
  uint32_t fourcc = wp_drm_fourcc_from_vk_format(format, &matched);
  if (!matched) {
    printf("[dmabuf] warning: unrecognized Vulkan format %u, falling back to "
           "DRM fourcc 0x%08x\n", format, fourcc);
  }

  struct zwp_linux_buffer_params_v1 *params =
      zwp_linux_dmabuf_v1_create_params(state->dmabuf);
  if (!params) {
    printf("[dmabuf] failed to create linux_buffer_params object\n");
    return NULL;
  }

  uint32_t modifier_hi = (uint32_t)(modifier >> 32);
  uint32_t modifier_lo = (uint32_t)(modifier & 0xffffffffu);
  zwp_linux_buffer_params_v1_add(params, fd, 0, 0, stride, modifier_hi,
                                 modifier_lo);

  wp_wl_dmabuf_create_ctx_t ctx = {0};
  zwp_linux_buffer_params_v1_add_listener(params, &dmabuf_params_listener,
                                          &ctx);
  zwp_linux_buffer_params_v1_create(params, (int32_t)width, (int32_t)height,
                                    fourcc, 0);

  /* Wait for created/failed so import errors are reported instead of silently
   * attaching an invalid buffer. */
  if (wl_display_roundtrip(state->display) < 0) {
    printf("[dmabuf] roundtrip failed while creating %ux%u buffer "
           "(VkFormat=%u fourcc=0x%08x stride=%u modifier=%llu fd=%d): %s\n",
           width, height, format, fourcc, stride,
           (unsigned long long)modifier, fd, strerror(errno));
    zwp_linux_buffer_params_v1_destroy(params);
    return NULL;
  }
  zwp_linux_buffer_params_v1_destroy(params);

  if (ctx.failed || !ctx.created || !ctx.buffer) {
    printf("[dmabuf] compositor rejected %ux%u buffer "
           "(VkFormat=%u fourcc=0x%08x stride=%u modifier=%llu fd=%d, "
           "created=%d failed=%d)\n",
           width, height, format, fourcc, stride,
           (unsigned long long)modifier, fd, ctx.created, ctx.failed);
    return NULL;
  }

  return ctx.buffer;
}
