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

#include "ctl_listener.h"
#include "actor_stacking.h"
#include "capture_listener.h"
#include "error.h"
#include "monitor_geometry.h"

#include <wallpiper/verbose.h>

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib-unix.h>
#include <graphene.h>
#include <meta/meta-cursor-tracker.h>

#include <EGL/eglext.h>

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef EGL_DEVICE_EXT
#define EGL_DEVICE_EXT 0x322C
#endif
#ifndef EGL_DRM_DEVICE_FILE_EXT
#define EGL_DRM_DEVICE_FILE_EXT 0x3233
#endif
#ifndef EGL_DRM_RENDER_NODE_FILE_EXT
#define EGL_DRM_RENDER_NODE_FILE_EXT 0x3377
#endif

typedef struct {
  guint8 *pixels;
  guint32 width;
  guint32 height;
  gchar *path;
  int client_fd;
} wp_gnome_capture_job_t;

static void *wp_gnome_capture_encode_and_reply(void *arg) {
  wp_gnome_capture_job_t *job = arg;

  int rowstride = (int)job->width * 4;
  GdkPixbuf *pixbuf = gdk_pixbuf_new_from_data(
      job->pixels, GDK_COLORSPACE_RGB, TRUE, 8, (int)job->width,
      (int)job->height, rowstride, (GdkPixbufDestroyNotify)g_free, NULL);

  GError *save_error = NULL;
  gboolean saved = gdk_pixbuf_save(pixbuf, job->path, "png", &save_error, NULL);
  g_object_unref(pixbuf);

  gchar *response;
  if (saved) {
    response = g_strdup("OK\n");
  } else {
    response = g_strdup_printf("ERR %s\n", save_error ? save_error->message
                                                      : "failed to write PNG");
  }
  g_clear_error(&save_error);

  send(job->client_fd, response, strlen(response), MSG_NOSIGNAL);
  g_free(response);
  close(job->client_fd);

  g_free(job->path);
  g_free(job);
  return NULL;
}

static gboolean parse_render_node_env(uint32_t *out_major,
                                      uint32_t *out_minor) {
  const char *value = g_getenv("WALLPIPER_CAPTURE_RENDER_NODE");
  if (!value || !*value) {
    WP_VERBOSE("gnome-ctl", "WALLPIPER_CAPTURE_RENDER_NODE not set");
    return FALSE;
  }
  unsigned int parsed_major = 0;
  unsigned int parsed_minor = 0;
  char trailing = '\0';
  if (sscanf(value, "%u:%u%c", &parsed_major, &parsed_minor, &trailing) != 2) {
    WP_VERBOSE("gnome-ctl", "WALLPIPER_CAPTURE_RENDER_NODE=\"%s\" is not in "
               "major:minor form; ignoring", value);
    return FALSE;
  }
  *out_major = parsed_major;
  *out_minor = parsed_minor;
  WP_VERBOSE("gnome-ctl", "using WALLPIPER_CAPTURE_RENDER_NODE=%s -> %u:%u",
             value, parsed_major, parsed_minor);
  return TRUE;
}

static gboolean
query_egl_render_node(EGLDisplay display, uint32_t *out_major,
                      uint32_t *out_minor) {
  if (display == EGL_NO_DISPLAY) {
    WP_VERBOSE("gnome-ctl", "EGL render-node query skipped: EGL_NO_DISPLAY");
    return FALSE;
  }
  WP_VERBOSE("gnome-ctl", "querying EGL display %p for render node",
             (void *)display);

  typedef EGLBoolean (*EglQueryDisplayAttribEXTFunc)(EGLDisplay, EGLint,
                                                     EGLAttrib *);
  typedef const char *(*EglQueryDeviceStringEXTFunc)(EGLDeviceEXT, EGLint);
  EglQueryDisplayAttribEXTFunc query_display_attrib =
      (EglQueryDisplayAttribEXTFunc)eglGetProcAddress(
          "eglQueryDisplayAttribEXT");
  EglQueryDeviceStringEXTFunc query_device_string =
      (EglQueryDeviceStringEXTFunc)eglGetProcAddress(
          "eglQueryDeviceStringEXT");
  WP_VERBOSE("gnome-ctl", "eglQueryDisplayAttribEXT=%p "
             "eglQueryDeviceStringEXT=%p",
             (void *)query_display_attrib, (void *)query_device_string);
  if (!query_display_attrib || !query_device_string) {
    WP_VERBOSE("gnome-ctl", "EGL device query extensions unavailable");
    return FALSE;
  }

  EGLAttrib device_attrib = 0;
  if (!query_display_attrib(display, EGL_DEVICE_EXT, &device_attrib)) {
    WP_VERBOSE("gnome-ctl", "eglQueryDisplayAttribEXT(EGL_DEVICE_EXT) failed: "
               "0x%x", eglGetError());
    return FALSE;
  }
  EGLDeviceEXT device = (EGLDeviceEXT)device_attrib;
  if (!device) {
    WP_VERBOSE("gnome-ctl", "EGL display reported no EGLDeviceEXT");
    return FALSE;
  }
  WP_VERBOSE("gnome-ctl", "EGL device=%p", (void *)device);

  const char *path =
      query_device_string(device, EGL_DRM_RENDER_NODE_FILE_EXT);
  WP_VERBOSE("gnome-ctl", "EGL_DRM_RENDER_NODE_FILE_EXT path=%s",
             path ? path : "<none>");
  if (!path) {
    path = query_device_string(device, EGL_DRM_DEVICE_FILE_EXT);
    WP_VERBOSE("gnome-ctl", "EGL_DRM_DEVICE_FILE_EXT path=%s",
               path ? path : "<none>");
  }
  if (!path) {
    WP_VERBOSE("gnome-ctl", "EGL device has no DRM render/device path");
    return FALSE;
  }

  struct stat st;
  if (stat(path, &st) != 0) {
    WP_VERBOSE("gnome-ctl", "stat(%s) failed: %s", path, g_strerror(errno));
    return FALSE;
  }
  *out_major = major(st.st_rdev);
  *out_minor = minor(st.st_rdev);
  WP_VERBOSE("gnome-ctl", "EGL device path %s -> %u:%u", path, *out_major,
             *out_minor);
  return TRUE;
}

static gboolean scan_render_node(uint32_t *out_major, uint32_t *out_minor) {
  WP_VERBOSE("gnome-ctl", "falling back to /dev/dri render-node scan");
  DIR *dir = opendir("/dev/dri");
  if (!dir) {
    WP_VERBOSE("gnome-ctl", "opendir(/dev/dri) failed: %s", g_strerror(errno));
    return FALSE;
  }

  gboolean found = FALSE;
  int best_minor = -1;
  char best_path[64] = {0};
  struct dirent *entry;
  while ((entry = readdir(dir)) != NULL) {
    int minor_value = 0;
    int matched_len = 0;
    if (sscanf(entry->d_name, "renderD%d%n", &minor_value, &matched_len) !=
            1 ||
        entry->d_name[matched_len] != '\0')
      continue;
    WP_VERBOSE("gnome-ctl", "render node candidate /dev/dri/%s (minor=%d)",
               entry->d_name, minor_value);
    if (!found || minor_value < best_minor) {
      int written = snprintf(best_path, sizeof(best_path),
                             "/dev/dri/renderD%d", minor_value);
      if (written > 0 && (size_t)written < sizeof(best_path)) {
        best_minor = minor_value;
        found = TRUE;
      }
    }
  }
  closedir(dir);

  if (!found) {
    WP_VERBOSE("gnome-ctl", "no /dev/dri/renderD* nodes found");
    return FALSE;
  }
  WP_VERBOSE("gnome-ctl", "selected fallback render node %s", best_path);
  struct stat st;
  if (stat(best_path, &st) != 0) {
    WP_VERBOSE("gnome-ctl", "stat(%s) failed: %s", best_path, g_strerror(errno));
    return FALSE;
  }
  *out_major = major(st.st_rdev);
  *out_minor = minor(st.st_rdev);
  WP_VERBOSE("gnome-ctl", "fallback render node %s -> %u:%u", best_path,
             *out_major, *out_minor);
  return TRUE;
}

static gboolean gnome_render_node(WallpiperPortalState *state,
                                  uint32_t *out_major, uint32_t *out_minor) {
  WP_VERBOSE("gnome-ctl", "RENDER_NODE requested");
  if (parse_render_node_env(out_major, out_minor))
    return TRUE;
  if (query_egl_render_node(state->egl_display, out_major, out_minor))
    return TRUE;
  return scan_render_node(out_major, out_minor);
}

static gboolean on_ctl_socket_connectable(gint fd, GIOCondition condition,
                                          gpointer user_data) {
  WallpiperPortalState *state = user_data;

  if (condition & (G_IO_ERR | G_IO_HUP)) {
    g_warning("wallpiper-gnome: ctl socket error/hangup");
    return G_SOURCE_REMOVE;
  }

  int client_fd = accept(fd, NULL, NULL);
  if (client_fd < 0)
    return G_SOURCE_CONTINUE;

  char buf[512];
  size_t total = 0;
  while (total + 1 < sizeof(buf)) {
    char c;
    ssize_t n = recv(client_fd, &c, 1, 0);
    if (n <= 0) {
      break;
    }
    buf[total++] = c;
    if (c == '\n') {
      break;
    }
  }
  buf[total] = '\0';
  if (total == 0) {
    WP_VERBOSE("gnome-ctl", "empty ctl connection, closing");
    close(client_fd);
    return G_SOURCE_CONTINUE;
  }
  WP_VERBOSE("gnome-ctl", "accepted ctl connection fd=%d request=%s",
             client_fd, buf);

  const gchar *line = g_strstrip(buf);
  g_message("wallpiper-gnome: ctl request: %s", line);
  gchar *response;

  if (g_strcmp0(line, "GEOMETRY") == 0) {
    // gchar *json = wallpiper_monitor_geometry_to_json(&state->geometry);
    // response = g_strdup_printf("GEOMETRY %s\n", json);
    // g_free(json);
    response = g_strdup("ERR geometry detection disabled\n");
  } else if (g_strcmp0(line, "DETACH") == 0) {
    wallpiper_capture_listener_detach(state);
    response = g_strdup("OK\n");
  } else if (g_strcmp0(line, "DEBUG_ON") == 0) {
    state->debug_enabled = TRUE;
    g_message("wallpiper-gnome: debug enabled");
    wallpiper_actor_stacking_dump_children(state->parent, "debug-on");
    {
      for (int ch = 0; ch < WP_MAX_CAPTURE_CHANNELS; ch++) {
        ClutterActor *actor = state->channels[ch].display_actor;
        if (!actor)
          continue;
        guint idx = 0;
        gboolean found = FALSE;
        for (ClutterActor *child = clutter_actor_get_first_child(state->parent);
             child != NULL;
             child = clutter_actor_get_next_sibling(child), idx++) {
          if (child == actor) {
            g_message("wallpiper-gnome: [debug-on] channel %d display_actor "
                      "is at index %u",
                      ch, idx);
            found = TRUE;
            break;
          }
        }
        if (!found)
          g_message("wallpiper-gnome: [debug-on] channel %d display_actor "
                    "NOT FOUND among window_group children!",
                    ch);
      }
    }
    response = g_strdup("OK\n");
  } else if (g_strcmp0(line, "DEBUG_OFF") == 0) {
    state->debug_enabled = FALSE;
    g_message("wallpiper-gnome: debug disabled");
    response = g_strdup("OK\n");
  } else if (g_strcmp0(line, "CURSOR_POS") == 0) {
    MetaCursorTracker *tracker =
        meta_backend_get_cursor_tracker(state->backend);
    graphene_point_t point = GRAPHENE_POINT_INIT(0.f, 0.f);
    if (tracker)
      meta_cursor_tracker_get_pointer(tracker, &point, NULL);
    response =
        g_strdup_printf("CURSOR_POS %d %d\n", (int)point.x, (int)point.y);
  } else if (g_strcmp0(line, "PING") == 0) {
    response = g_strdup("OK\n");
  } else if (g_strcmp0(line, "RENDER_NODE") == 0) {
    uint32_t node_major = 0;
    uint32_t node_minor = 0;
    if (gnome_render_node(state, &node_major, &node_minor)) {
      response =
          g_strdup_printf("RENDER_NODE %u %u\n", node_major, node_minor);
    } else {
      WP_VERBOSE("gnome-ctl", "RENDER_NODE failed: render node unavailable");
      response = g_strdup("ERR render node unavailable\n");
    }
  } else if (g_str_has_prefix(line, "CAPTURE ")) {
    gchar **parts = g_strsplit(line + strlen("CAPTURE "), " ", 2);
    gchar *channel_end = NULL;
    guint64 parsed_channel =
        parts[0] ? g_ascii_strtoull(parts[0], &channel_end, 10) : 0;
    gboolean channel_valid = parts[0] && channel_end != parts[0] &&
                             *channel_end == '\0' &&
                             parsed_channel <= G_MAXUINT32;
    guint32 channel = channel_valid ? (guint32)parsed_channel : 0;
    const gchar *path = channel_valid && parts[1] ? parts[1] : NULL;
    if (!path) {
      response = g_strdup("ERR malformed capture request\n");
      g_strfreev(parts);
    } else {
      guint8 *pixels = NULL;
      guint32 width = 0, height = 0;
      GError *capture_error = NULL;
      if (!wallpiper_capture_listener_readback(state, channel, &pixels, &width,
                                               &height, &capture_error)) {
        WP_VERBOSE("gnome-ctl", "CAPTURE channel=%u failed: %s", channel,
                   capture_error ? capture_error->message : "capture failed");
        response =
            g_strdup_printf("ERR %s\n", capture_error ? capture_error->message
                                                      : "capture failed");
        g_clear_error(&capture_error);
        g_strfreev(parts);
      } else {
        WP_VERBOSE("gnome-ctl", "CAPTURE channel=%u readback %ux%u -> %s",
                   channel, width, height, path);
        wp_gnome_capture_job_t *job = g_new0(wp_gnome_capture_job_t, 1);
        job->pixels = pixels;
        job->width = width;
        job->height = height;
        job->path = g_strdup(path);
        job->client_fd = client_fd;
        g_strfreev(parts);

        pthread_t thread;
        if (pthread_create(&thread, NULL, wp_gnome_capture_encode_and_reply,
                           job) != 0) {
          g_free(pixels);
          g_free(job->path);
          g_free(job);
          response = g_strdup("ERR failed to spawn capture encode thread\n");
        } else {
          pthread_detach(thread);
          return G_SOURCE_CONTINUE;
        }
      }
    }
  } else {
    response = g_strdup_printf("ERR unrecognized command\n");
  }

  WP_VERBOSE("gnome-ctl", "ctl response: %s", response);
  send(client_fd, response, strlen(response), MSG_NOSIGNAL);
  g_free(response);
  close(client_fd);

  return G_SOURCE_CONTINUE;
}

gboolean wallpiper_ctl_listener_start(WallpiperPortalState *state,
                                      GError **error) {
  WP_VERBOSE("gnome-ctl", "starting ctl listener on %s",
             WALLPIPER_CTL_SOCKET_PATH);
  int ctl_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (ctl_fd < 0) {
    WP_VERBOSE("gnome-ctl", "ctl socket() failed: %s", g_strerror(errno));
    g_set_error(error, WALLPIPER_ERROR, 0, "ctl socket() failed: %s",
                g_strerror(errno));
    return FALSE;
  }

  unlink(WALLPIPER_CTL_SOCKET_PATH);

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  g_strlcpy(addr.sun_path, WALLPIPER_CTL_SOCKET_PATH, sizeof(addr.sun_path));
  if (bind(ctl_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
      listen(ctl_fd, 4) != 0) {
    WP_VERBOSE("gnome-ctl", "bind/listen(%s) failed: %s",
               WALLPIPER_CTL_SOCKET_PATH, g_strerror(errno));
    g_set_error(error, WALLPIPER_ERROR, 0, "bind/listen(%s) failed: %s",
                WALLPIPER_CTL_SOCKET_PATH, g_strerror(errno));
    close(ctl_fd);
    return FALSE;
  }

  state->ctl_socket_fd = ctl_fd;
  state->ctl_source_id =
      g_unix_fd_add(ctl_fd, G_IO_IN, on_ctl_socket_connectable, state);
  WP_VERBOSE("gnome-ctl", "ctl listener ready: fd=%d", ctl_fd);

  return TRUE;
}

void wallpiper_ctl_listener_stop(WallpiperPortalState *state) {
  WP_VERBOSE("gnome-ctl", "stopping ctl listener");
  g_source_remove(state->ctl_source_id);
  close(state->ctl_socket_fd);
  unlink(WALLPIPER_CTL_SOCKET_PATH);
}
