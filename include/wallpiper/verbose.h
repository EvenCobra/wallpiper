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

#pragma once

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
#define WP_VERBOSE_PRINTF_LIKE(fmt_idx, arg_idx)                                \
  __attribute__((format(printf, fmt_idx, arg_idx)))
#else
#define WP_VERBOSE_PRINTF_LIKE(fmt_idx, arg_idx)
#endif

/* Verbose diagnostics are opt-in and only enabled when WALLPIPER_DEBUG=1. */
static inline int wp_verbose_enabled(void) {
  const char *value = getenv("WALLPIPER_DEBUG");
  return value != NULL && strcmp(value, "1") == 0;
}

static void wp_verbose_log(const char *component, const char *fmt, ...)
    WP_VERBOSE_PRINTF_LIKE(2, 3);

static inline void wp_verbose_log(const char *component, const char *fmt, ...) {
  if (!wp_verbose_enabled()) {
    return;
  }
  va_list args;
  va_start(args, fmt);
  fprintf(stderr, "[wallpiper:%s] ", component);
  vfprintf(stderr, fmt, args);
  fputc('\n', stderr);
  fflush(stderr);
  va_end(args);
}

#define WP_VERBOSE(component, ...) wp_verbose_log((component), __VA_ARGS__)
