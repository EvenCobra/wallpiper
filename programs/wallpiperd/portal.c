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

#include "portal.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#include "wallpiper/child_signals.h"
#include "wallpiper/ctl_protocol.h"
#include "wallpiper/steam_paths.h"
#include "wallpiper/verbose.h"

static pthread_mutex_t g_state_mutex = PTHREAD_MUTEX_INITIALIZER;
static int g_display_pid = -1;
static bool g_has_monitor = false;
static wp_monitor_geometry_t g_monitor;
static bool g_has_render_node = false;
static bool g_render_node_attempted = false;
static uint32_t g_render_node_major = 0;
static uint32_t g_render_node_minor = 0;

#define WP_RENDER_NODE_ATTEMPTS 10
#define WP_RENDER_NODE_RETRY_MS 150

static const char *ctl_tag_name(wp_ctl_response_tag_t tag) {
  switch (tag) {
  case WP_CTL_RESPONSE_OK:
    return "OK";
  case WP_CTL_RESPONSE_ERR:
    return "ERR";
  case WP_CTL_RESPONSE_GEOMETRY:
    return "GEOMETRY";
  case WP_CTL_RESPONSE_CURSOR_POS:
    return "CURSOR_POS";
  case WP_CTL_RESPONSE_RENDER_NODE:
    return "RENDER_NODE";
  default:
    return "<unknown>";
  }
}

static void fetch_render_node(const char *name) {
  char last_err[256] = {0};
  WP_VERBOSE("portal", "%s: fetching render node (%d attempts, %dms apart)",
             name, WP_RENDER_NODE_ATTEMPTS, WP_RENDER_NODE_RETRY_MS);
  for (int attempt = 0; attempt < WP_RENDER_NODE_ATTEMPTS; attempt++) {
    wp_ctl_response_t node_resp;
    WP_VERBOSE("portal", "%s: RENDER_NODE attempt %d/%d", name, attempt + 1,
               WP_RENDER_NODE_ATTEMPTS);
    if (wp_send_ctl_request(name, WP_CTL_REQUEST_RENDER_NODE, &node_resp)) {
      WP_VERBOSE("portal", "%s: RENDER_NODE response tag=%s (%d) err=\"%s\"",
                 name, ctl_tag_name(node_resp.tag), (int)node_resp.tag,
                 node_resp.err);
      if (node_resp.tag == WP_CTL_RESPONSE_RENDER_NODE) {
        printf("%s portal render node: %u:%u\n", name,
               node_resp.render_node_major, node_resp.render_node_minor);
        WP_VERBOSE("portal", "%s: accepted render node %u:%u", name,
                   node_resp.render_node_major, node_resp.render_node_minor);
        pthread_mutex_lock(&g_state_mutex);
        g_render_node_major = node_resp.render_node_major;
        g_render_node_minor = node_resp.render_node_minor;
        g_has_render_node = true;
        g_render_node_attempted = true;
        pthread_mutex_unlock(&g_state_mutex);
        return;
      }
      if (node_resp.tag == WP_CTL_RESPONSE_ERR && node_resp.err[0]) {
        snprintf(last_err, sizeof(last_err), "%s", node_resp.err);
      }
    } else {
      WP_VERBOSE("portal", "%s: RENDER_NODE attempt %d failed before response "
                 "(socket missing, timeout, or bad reply)",
                 name, attempt + 1);
    }
    struct timespec ts = {.tv_sec = 0,
                          .tv_nsec = WP_RENDER_NODE_RETRY_MS * 1000000L};
    nanosleep(&ts, NULL);
  }
  if (last_err[0]) {
    printf("%s portal did not report a render node: %s\n", name, last_err);
  } else {
    printf("%s portal did not report a render node\n", name);
  }
  WP_VERBOSE("portal", "%s: giving up on render node; last error: %s", name,
             last_err[0] ? last_err : "<none>");
  pthread_mutex_lock(&g_state_mutex);
  g_render_node_attempted = true;
  pthread_mutex_unlock(&g_state_mutex);
}

void wp_portal_spawn_strategy(const char *name, wp_portal_strategy_t *out) {
  memset(out, 0, sizeof(*out));
  snprintf(out->name, sizeof(out->name), "%s", name);

  if (strcmp(name, "kde") == 0 || strcmp(name, "gnome") == 0) {
    out->kind = WP_PORTAL_EXTERNALLY_MANAGED;
    WP_VERBOSE("portal", "portal %s is externally managed (no spawn)", name);
    return;
  }

  out->kind = WP_PORTAL_SPAWN;
  char install_dir[1024];
  if (wp_install_dir(install_dir, sizeof(install_dir))) {
    snprintf(out->binary, sizeof(out->binary), "%.500s/wallpiper-portal-%.63s",
             install_dir, name);
    WP_VERBOSE("portal", "portal %s spawn binary: %s", name, out->binary);
  } else {
    WP_VERBOSE("portal", "portal %s: failed to resolve install dir", name);
  }
}

void wp_portal_spawn(const wp_portal_strategy_t *strategy) {
  if (strategy->kind == WP_PORTAL_EXTERNALLY_MANAGED) {
    printf("portal %s is externally managed, not spawning: waiting for its ctl "
           "socket to appear\n",
           strategy->name);
    WP_VERBOSE("portal", "portal %s: waiting for externally started ctl socket",
               strategy->name);
    return;
  }

  char logpath[512];
  snprintf(logpath, sizeof(logpath), "/tmp/wallpiperd-portal-%s.log",
           strategy->name);
  int logfd = open(logpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (logfd < 0) {
    printf("failed to create portal logfile\n");
    WP_VERBOSE("portal", "portal %s: failed to create logfile %s: %s",
               strategy->name, logpath, strerror(errno));
    return;
  }
  WP_VERBOSE("portal", "portal %s: log file %s", strategy->name, logpath);

  pid_t pid = fork();
  if (pid < 0) {
    printf("failed to spawn portal (%s): fork failed\n", strategy->binary);
    WP_VERBOSE("portal", "portal %s: fork failed: %s", strategy->name,
               strerror(errno));
    close(logfd);
    return;
  }

  if (pid == 0) {
    wp_child_reset_signal_mask();
    dup2(logfd, STDOUT_FILENO);
    dup2(logfd, STDERR_FILENO);
    close(logfd);
    setpgid(0, 0);
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (getppid() == 1) {
      raise(SIGKILL);
    }
    WP_VERBOSE("portal", "exec %s", strategy->binary);
    execl(strategy->binary, strategy->binary, (char *)NULL);
    WP_VERBOSE("portal", "exec %s failed: %s", strategy->binary,
               strerror(errno));
    _exit(127);
  }

  close(logfd);
  printf("spawned portal (%s) pid=%d\n", strategy->binary, (int)pid);
  WP_VERBOSE("portal", "portal %s: spawned pid=%d", strategy->name, (int)pid);
  pthread_mutex_lock(&g_state_mutex);
  g_display_pid = (int)pid;
  pthread_mutex_unlock(&g_state_mutex);
}

typedef struct {
  char name[64];
  bool patient;
} readiness_watcher_args_t;

static void *readiness_watcher_thread(void *arg) {
  readiness_watcher_args_t *args = arg;
  char name[64];
  snprintf(name, sizeof(name), "%s", args->name);
  bool patient = args->patient;
  free(args);

  bool use_geometry = strcmp(name, "kde") == 0;

  long interval_ms = patient ? 2000 : 300;
  unsigned attempt = 0;
  WP_VERBOSE("portal", "portal %s: readiness watcher started "
             "(patient=%d, interval=%ldms, probe=%s)",
             name, patient ? 1 : 0, interval_ms,
             use_geometry ? "GEOMETRY" : "PING");

  for (;;) {
    attempt++;
    wp_ctl_response_t resp;
    bool ready;

    if (use_geometry) {
      ready = wp_send_ctl_request(name, WP_CTL_REQUEST_GEOMETRY, &resp) &&
              resp.tag == WP_CTL_RESPONSE_GEOMETRY;
    } else {
      ready = wp_send_ctl_request(name, WP_CTL_REQUEST_PING, &resp);
    }
    WP_VERBOSE("portal", "portal %s: readiness attempt %u ready=%d", name,
               attempt, ready ? 1 : 0);

    if (ready) {
      printf("%s portal ready...\n", name);
      WP_VERBOSE("portal", "portal %s: ready after %u attempts", name, attempt);
      if (use_geometry) {
        WP_VERBOSE("portal", "portal %s: geometry x=%d y=%d %ux%u "
                   "logical=%ux%u scale=%.4f",
                   name, resp.geometry.x, resp.geometry.y, resp.geometry.width,
                   resp.geometry.height, resp.geometry.logical_width,
                   resp.geometry.logical_height, resp.geometry.scale);
      }
      pthread_mutex_lock(&g_state_mutex);
      if (use_geometry) {
        g_monitor = resp.geometry;
      }
      g_has_monitor = true;
      pthread_mutex_unlock(&g_state_mutex);

      fetch_render_node(name);
      return NULL;
    }

    if (!patient && attempt >= 10) {
      printf("portal %s never answered on its ctl socket, proceeding anyway\n",
             name);
      WP_VERBOSE("portal", "portal %s: no ctl answer after %u attempts", name,
                 attempt);
      pthread_mutex_lock(&g_state_mutex);
      g_has_monitor = true;
      pthread_mutex_unlock(&g_state_mutex);
      fetch_render_node(name);
      return NULL;
    }

    struct timespec ts = {.tv_sec = interval_ms / 1000,
                          .tv_nsec = (interval_ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
  }
}

void wp_portal_spawn_readiness_watcher(const char *name, bool patient) {
  readiness_watcher_args_t *args = malloc(sizeof(*args));
  if (!args) {
    return;
  }
  snprintf(args->name, sizeof(args->name), "%s", name);
  args->patient = patient;

  pthread_t thread;
  if (pthread_create(&thread, NULL, readiness_watcher_thread, args) != 0) {
    free(args);
    return;
  }
  pthread_detach(thread);
}

void wp_portal_wait_ready(void) {
  WP_VERBOSE("portal", "waiting for portal monitor and render-node readiness");
  for (;;) {
    pthread_mutex_lock(&g_state_mutex);
    bool has = g_has_monitor && g_render_node_attempted;
    pthread_mutex_unlock(&g_state_mutex);
    if (has) {
      return;
    }
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 200000000L};
    nanosleep(&ts, NULL);
  }
}

bool wp_portal_current_monitor(wp_monitor_geometry_t *out) {
  pthread_mutex_lock(&g_state_mutex);
  bool has = g_has_monitor;
  if (has) {
    *out = g_monitor;
  }
  pthread_mutex_unlock(&g_state_mutex);
  return has;
}

bool wp_portal_current_render_node(uint32_t *major, uint32_t *minor) {
  pthread_mutex_lock(&g_state_mutex);
  bool has = g_has_render_node;
  if (has) {
    *major = g_render_node_major;
    *minor = g_render_node_minor;
  }
  pthread_mutex_unlock(&g_state_mutex);
  return has;
}

bool wp_portal_query_monitor_once(const char *name,
                                  wp_monitor_geometry_t *out) {
  wp_ctl_response_t resp;
  if (wp_send_ctl_request(name, WP_CTL_REQUEST_GEOMETRY, &resp) &&
      resp.tag == WP_CTL_RESPONSE_GEOMETRY) {
    *out = resp.geometry;
    WP_VERBOSE("portal", "portal %s: one-shot geometry x=%d y=%d %ux%u",
               name, resp.geometry.x, resp.geometry.y, resp.geometry.width,
               resp.geometry.height);
    return true;
  }
  WP_VERBOSE("portal", "portal %s: one-shot geometry request failed", name);
  return false;
}

bool wp_portal_detach_display(void) {
  char portal_name[64];
  char err[256];
  if (!wp_portal_name(portal_name, sizeof(portal_name), err, sizeof(err))) {
    return false;
  }
  wp_ctl_response_t resp;
  return wp_send_ctl_request(portal_name, WP_CTL_REQUEST_DETACH, &resp) &&
         resp.tag == WP_CTL_RESPONSE_OK;
}

void wp_portal_set_debug_overlay(bool enabled) {
  char portal_name[64];
  char err[256];
  if (!wp_portal_name(portal_name, sizeof(portal_name), err, sizeof(err))) {
    return;
  }
  wp_ctl_response_t resp;
  bool ok = wp_send_ctl_request(portal_name,
                                enabled ? WP_CTL_REQUEST_DEBUG_ON
                                        : WP_CTL_REQUEST_DEBUG_OFF,
                                &resp) &&
            resp.tag == WP_CTL_RESPONSE_OK;
  printf("debug overlay %s -> %s\n", enabled ? "on" : "off",
         ok ? "ok" : "failed");
  WP_VERBOSE("portal", "portal %s: debug overlay %s -> %s", portal_name,
             enabled ? "on" : "off", ok ? "ok" : "failed");
}

bool wp_portal_capture_frame(uint32_t channel, const char *path, char *err,
                             size_t err_len) {
  char portal_name[64];
  if (!wp_portal_name(portal_name, sizeof(portal_name), err, err_len)) {
    return false;
  }
  wp_ctl_response_t resp;
  WP_VERBOSE("portal", "portal %s: CAPTURE channel=%u path=%s", portal_name,
             channel, path);
  if (!wp_send_ctl_capture_request(portal_name, channel, path, &resp)) {
    snprintf(err, err_len, "no response from portal %s", portal_name);
    WP_VERBOSE("portal", "portal %s: no CAPTURE response", portal_name);
    return false;
  }
  if (resp.tag == WP_CTL_RESPONSE_OK) {
    WP_VERBOSE("portal", "portal %s: CAPTURE ok", portal_name);
    return true;
  }
  if (resp.tag == WP_CTL_RESPONSE_ERR) {
    snprintf(err, err_len, "%s", resp.err);
    WP_VERBOSE("portal", "portal %s: CAPTURE error: %s", portal_name, resp.err);
  } else {
    snprintf(err, err_len, "unexpected response from portal");
    WP_VERBOSE("portal", "portal %s: CAPTURE unexpected tag=%s", portal_name,
               ctl_tag_name(resp.tag));
  }
  return false;
}

bool wp_portal_take_display_pid(int *out_pid) {
  pthread_mutex_lock(&g_state_mutex);
  bool has = g_display_pid >= 0;
  if (has) {
    *out_pid = g_display_pid;
    g_display_pid = -1;
  }
  pthread_mutex_unlock(&g_state_mutex);
  return has;
}
