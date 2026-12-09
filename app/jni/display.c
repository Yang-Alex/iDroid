// SPDX-License-Identifier: GPL-3.0-or-later

// The app's end of the display link (kernel/display_link.h): the panel's pictures arrive as
// AHardwareBuffers the GPU drew into, and each becomes the buffer of a layer over the panel's
// view (a child of its surface), which SurfaceFlinger composes or scans out as it is. Nothing
// is copied: not into this process, not into a bitmap.
//
// Java (DisplayLink) says what the layer lies on and where; a thread here serves the link.
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <android/surface_control.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/un.h>
#include <unistd.h>
#include <time.h>

#include "../../kernel/display_link.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "iDroid", __VA_ARGS__)

// Explicit debug capture only. No file IO, fence query or worker exists without the marker
// checked by DisplayLink at startup. Transactions may share a present fence: analysis must
// deduplicate signal times, not count callbacks as displayed frames. No pixels are read.
enum { kTraceQueue = 512, kTraceRows = 4096, kTraceFences = 64 };
struct PresentRow {
  uint32_t generation, seq;
  int64_t submitted_ns, callback_ns, latch_ns, present_ns;
  int status, error;  // 1 valid; 0 unsupported; -1 error; -2 timeout; -3 invalid timestamp
  int release_fence_valid, release_poll_return, release_poll_errno;  // return -2: no poll
  int64_t release_poll_start_ns, release_poll_end_ns, release_done_ns;
};
struct PresentWork { struct PresentRow row; int fence; };
struct PresentTrace {
  char* path;
  struct PresentWork queue[kTraceQueue];
  struct PresentRow rows[kTraceRows];
  unsigned head, count, recorded, submitted, callbacks, dropped, truncated;
  int stop, finished;
  int64_t started_ns, stop_ns;
};
static pthread_mutex_t g_trace_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_trace_cond = PTHREAD_COND_INITIALIZER;
static struct PresentTrace* g_trace;  // one debug session per process; never freed under callbacks
static int g_trace_on;

static int64_t monotonic_ns(void) {
  struct timespec t;
  if (clock_gettime(CLOCK_MONOTONIC, &t)) return 0;
  return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}

// Called on the separate diagnostic worker, never on the display/callback threads.
// Linux SYNC_IOC_FILE_INFO reports dma-fence CLOCK_MONOTONIC signal timestamps. A merged
// sync_file is complete at the latest successful component. No callback-time fallback.
static void present_signal(struct PresentWork* work, int stopping) {
  struct PresentRow* row = &work->row;
  if (work->fence < 0) { row->status = 0; return; }
  struct pollfd p = {work->fence, POLLIN, 0};
  int polled;
  do { polled = poll(&p, 1, stopping ? 0 : 1000); } while (polled < 0 && errno == EINTR);
  if (polled <= 0) {
    row->status = polled == 0 ? -2 : -1;
    row->error = polled < 0 ? errno : 0;
  } else {
    struct sync_fence_info fences[kTraceFences] = {0};
    struct sync_file_info info = {0};
    if (ioctl(work->fence, SYNC_IOC_FILE_INFO, &info) < 0) {
      row->status = -1; row->error = errno;
    } else if (!info.num_fences || info.num_fences > kTraceFences || info.status != 1) {
      row->status = -1; row->error = EPROTO;
    } else {
      info.sync_fence_info = (uint64_t)(uintptr_t)fences;
      if (ioctl(work->fence, SYNC_IOC_FILE_INFO, &info) < 0) {
        row->status = -1; row->error = errno;
      } else if (!info.num_fences || info.num_fences > kTraceFences || info.status != 1) {
        row->status = -1; row->error = EPROTO;
      } else {
        row->status = 1;
        for (unsigned i = 0; i < info.num_fences; ++i) {
          if (fences[i].status != 1 || !fences[i].timestamp_ns || fences[i].timestamp_ns > INT64_MAX) {
            row->status = -1; row->error = EPROTO; break;
          }
          if ((int64_t)fences[i].timestamp_ns > row->present_ns)
            row->present_ns = (int64_t)fences[i].timestamp_ns;
        }
        int64_t now = monotonic_ns();
        if (row->status == 1 && (row->present_ns < row->submitted_ns || !now || row->present_ns > now))
          row->status = -3;
      }
    }
  }
  close(work->fence);
  if (row->status != 1) row->present_ns = 0;
}

static void trace_stop_locked(void) {
  if (g_trace && !g_trace->stop) {
    g_trace->stop = 1;
    g_trace->stop_ns = monotonic_ns();
    __atomic_store_n(&g_trace_on, 0, __ATOMIC_RELAXED);
    pthread_cond_signal(&g_trace_cond);
  }
}

static void* present_worker(void* arg) {
  struct PresentTrace* trace = arg;
  for (;;) {
    pthread_mutex_lock(&g_trace_lock);
    int64_t now = monotonic_ns();
    if (now - trace->started_ns >= 120000000000LL || trace->recorded == kTraceRows)
      trace_stop_locked();
    if (!trace->count) {
      if (trace->stop && (trace->callbacks >= trace->submitted || now - trace->stop_ns >= 2000000000LL)) {
        trace->finished = 1;
        pthread_mutex_unlock(&g_trace_lock);
        break;
      }
      struct timespec wake;
      clock_gettime(CLOCK_REALTIME, &wake);  // timeout scheduling only; not a measured timestamp
      ++wake.tv_sec;
      pthread_cond_timedwait(&g_trace_cond, &g_trace_lock, &wake);
      pthread_mutex_unlock(&g_trace_lock);
      continue;
    }
    struct PresentWork work = trace->queue[trace->head];
    trace->head = (trace->head + 1) % kTraceQueue;
    --trace->count;
    int stopping = trace->stop;
    pthread_mutex_unlock(&g_trace_lock);
    present_signal(&work, stopping);
    if (trace->recorded < kTraceRows) trace->rows[trace->recorded++] = work.row;
    else ++trace->truncated;
  }
  // Bounded dump only after stop/timeout/capacity. Surface destruction merely signals it.
  FILE* out = fopen(trace->path, "w");
  if (out) {
    fprintf(out, "# idroid-present-v1 clock=CLOCK_MONOTONIC started_ns=%lld stopped_ns=%lld capacity_limited=%d submitted=%u callbacks=%u rows=%u queue_dropped=%u truncated=%u pending=%u\n",
            (long long)trace->started_ns, (long long)trace->stop_ns, trace->recorded == kTraceRows,
            trace->submitted, trace->callbacks, trace->recorded, trace->dropped, trace->truncated,
            trace->submitted > trace->callbacks ? trace->submitted - trace->callbacks : 0);
    fprintf(out, "generation,seq,submitted_ns,callback_ns,latch_ns,present_ns,status,error,release_fence_valid,release_poll_start_ns,release_poll_end_ns,release_poll_return,release_poll_errno,release_done_ns\n");
    for (unsigned i = 0; i < trace->recorded; ++i) {
      const struct PresentRow* r = &trace->rows[i];
      fprintf(out, "%u,%u,%lld,%lld,%lld,%lld,%d,%d,%d,%lld,%lld,%d,%d,%lld\n", r->generation, r->seq,
              (long long)r->submitted_ns, (long long)r->callback_ns, (long long)r->latch_ns,
              (long long)r->present_ns, r->status, r->error, r->release_fence_valid,
              (long long)r->release_poll_start_ns, (long long)r->release_poll_end_ns,
              r->release_poll_return, r->release_poll_errno, (long long)r->release_done_ns);
    }
    fprintf(out, "# complete=1\n");
    fclose(out);
  }
  return NULL;
}

static int trace_submit(int64_t* submitted_ns) {
  if (!__atomic_load_n(&g_trace_on, __ATOMIC_RELAXED)) return 0;
  pthread_mutex_lock(&g_trace_lock);
  int active = g_trace && !g_trace->stop;
  if (active) { ++g_trace->submitted; *submitted_ns = monotonic_ns(); }
  pthread_mutex_unlock(&g_trace_lock);
  return active;
}

static struct PresentWork trace_begin(uint32_t generation, uint32_t seq, int64_t submitted_ns,
                                      int64_t callback_ns, ASurfaceTransactionStats* stats) {
  struct PresentWork work = {0};
  work.row = (struct PresentRow){.generation = generation, .seq = seq,
    .submitted_ns = submitted_ns, .callback_ns = callback_ns,
    .latch_ns = ASurfaceTransactionStats_getLatchTime(stats), .release_poll_return = -2};
  work.fence = ASurfaceTransactionStats_getPresentFenceFd(stats);
  return work;
}

static void trace_complete(struct PresentWork work) {
  pthread_mutex_lock(&g_trace_lock);
  if (g_trace && !g_trace->finished) {
    ++g_trace->callbacks;
    if (g_trace->count < kTraceQueue) {
      g_trace->queue[(g_trace->head + g_trace->count++) % kTraceQueue] = work;
      work.fence = -1;
    } else ++g_trace->dropped;
    pthread_cond_signal(&g_trace_cond);
  }
  pthread_mutex_unlock(&g_trace_lock);
  if (work.fence >= 0) close(work.fence);
}

enum { kBuffers = 16 };
struct Buffer {
  uint64_t id;
  AHardwareBuffer* buffer;
  uint32_t width, height;
};

// The layer, held by the surface it lies on and by each transaction whose end is yet to come
// (ASurfaceControl_acquire is Android 12's; this runs from 10).
struct Layer {
  ASurfaceControl* control;
  int holds;  // guarded by g_lock
};

static void layer_drop(struct Layer* layer) {  // g_lock held
  if (--layer->holds) return;
  ASurfaceControl_release(layer->control);
  free(layer);
}

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
// Guarded by g_lock.
static ANativeWindow* g_window;
static struct Layer* g_layer;
static int g_left, g_top, g_width, g_height;  // the panel's rectangle on the surface
static int g_shown = 1;                       // the panel is on
static float g_alpha = 0;                     // how much the layer shows (Java's boot animation is under it)
static int64_t g_frames;                      // frames the host has sent, all told
static int g_client = -1;                     // the host's connection
static uint32_t g_generation;                 // of g_client
static int g_on_screen;                       // a frame of this client's is the layer's buffer
static uint32_t g_on_screen_seq;
static uint32_t g_frame_width, g_frame_height;  // of the frame on the screen
static struct Buffer g_buffers[kBuffers];
static int g_started;
static float g_rate;      // the pictures a second the layer gets at most (0: not said)
static float g_rate_set;  // what the layer was last told

// The layer's frame rate goes with the next transaction where it changed (g_lock held).
// Prefer Android 12's ASurfaceTransaction_setFrameRateWithChangeStrategy so the panel holds
// iOS's rate (e.g. 120 Hz) even when the picture stands still; fall back to Android 11's call.
static void set_rate(ASurfaceTransaction* t) {
  static void (*set_strategy)(ASurfaceTransaction*, ASurfaceControl*, float, int8_t, int8_t);
  static void (*set_compat)(ASurfaceTransaction*, ASurfaceControl*, float, int8_t);
  static int looked;
  if (!looked) {
    looked = 1;
    set_strategy = (void (*)(ASurfaceTransaction*, ASurfaceControl*, float, int8_t, int8_t))
        dlsym(RTLD_DEFAULT, "ASurfaceTransaction_setFrameRateWithChangeStrategy");
    set_compat = (void (*)(ASurfaceTransaction*, ASurfaceControl*, float, int8_t))
        dlsym(RTLD_DEFAULT, "ASurfaceTransaction_setFrameRate");
  }
  if (!g_layer || g_rate == g_rate_set) return;
  if (set_strategy) {
    set_strategy(t, g_layer->control, g_rate, 0 /* ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT */,
                 1 /* ANATIVEWINDOW_CHANGE_FRAME_RATE_ALWAYS */);
    g_rate_set = g_rate;
  } else if (set_compat) {
    set_compat(t, g_layer->control, g_rate, 0 /* ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT */);
    g_rate_set = g_rate;
  }
}

static void send_released(int fd, uint32_t seq) {
  struct DisplayPacket p = {kDisplayReleased, seq, 0, 0, 0};
  send(fd, &p, sizeof p, MSG_NOSIGNAL);
}

static void send_showing(void) {  // g_lock held
  if (g_client < 0) return;
  struct DisplayPacket p = {kDisplayShowing, g_layer != NULL, 0, 0, 0};
  send(g_client, &p, sizeof p, MSG_NOSIGNAL);
}

// A transaction's end: the frame it replaced is off the screen once its release fence
// signals. The context is the frame replaced.
struct Shown {
  uint32_t generation;
  uint32_t replaced_seq;
  int replaced;
  struct Layer* layer;  // held
  int trace;
  uint32_t seq;
  int64_t submitted_ns;
};

static void on_complete(void* context, ASurfaceTransactionStats* stats) {
  struct Shown* shown = context;
  const int64_t callback_ns = shown->trace ? monotonic_ns() : 0;
  struct PresentWork trace = {0};
  if (shown->trace)
    trace = trace_begin(shown->generation, shown->seq, shown->submitted_ns, callback_ns, stats);
  int fence = ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, shown->layer->control);
  if (fence >= 0) {
    struct pollfd p = {fence, POLLIN, 0};
    if (shown->trace) {
      trace.row.release_fence_valid = 1;
      trace.row.release_poll_start_ns = monotonic_ns();
    }
    // Preserve the original one-shot wait and release behavior, including timeout/error.
    const int result = poll(&p, 1, 1000);
    if (shown->trace) {
      trace.row.release_poll_errno = result < 0 ? errno : 0;
      trace.row.release_poll_return = result;
      trace.row.release_poll_end_ns = monotonic_ns();
    }
    close(fence);
  }
  pthread_mutex_lock(&g_lock);
  if (shown->replaced && shown->generation == g_generation && g_client >= 0)
    send_released(g_client, shown->replaced_seq);
  layer_drop(shown->layer);
  pthread_mutex_unlock(&g_lock);
  if (shown->trace) {
    trace.row.release_done_ns = monotonic_ns();  // after the original release decision and lock
    // Enqueue only diagnostics after the existing release operation. callback_ns is
    // still the true entry time; present_ns comes solely from the owned present fence.
    trace_complete(trace);
  }
  free(shown);
}

// Shows or hides the layer, and how much (g_lock held, g_layer there).
static void set_shown(ASurfaceTransaction* t) {
  int visible = g_shown && g_on_screen && g_alpha > 0;
  ASurfaceTransaction_setVisibility(t, g_layer->control,
                                    visible ? ASURFACE_TRANSACTION_VISIBILITY_SHOW : ASURFACE_TRANSACTION_VISIBILITY_HIDE);
  if (visible) ASurfaceTransaction_setBufferAlpha(t, g_layer->control, g_alpha);
}

// Places the layer and shows or hides it (g_lock held). With a buffer, a frame of it.
static void apply(AHardwareBuffer* buffer, uint32_t width, uint32_t height, int fence, uint32_t seq) {
  if (!g_layer) {
    if (fence >= 0) close(fence);
    if (buffer && g_client >= 0) send_released(g_client, seq);
    return;
  }
  ASurfaceTransaction* t = ASurfaceTransaction_create();
  if (buffer) {
    ASurfaceTransaction_setBuffer(t, g_layer->control, buffer, fence);
    ASurfaceTransaction_setBufferTransparency(t, g_layer->control, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
    ARect source = {0, 0, (int32_t)width, (int32_t)height};
    ARect dest = {g_left, g_top, g_left + g_width, g_top + g_height};
    if (g_width > 0 && g_height > 0)
      ASurfaceTransaction_setGeometry(t, g_layer->control, &source, &dest, ANATIVEWINDOW_TRANSFORM_IDENTITY);
    struct Shown* shown = calloc(1, sizeof *shown);
    shown->generation = g_generation;
    shown->replaced = g_on_screen;
    shown->replaced_seq = g_on_screen_seq;
    shown->layer = g_layer;
    shown->seq = seq;
    // Hidden boot/geometry transactions do not count as visible presentation samples.
    if (g_shown && g_alpha > 0 && g_width > 0 && g_height > 0)
      shown->trace = trace_submit(&shown->submitted_ns);
    ++g_layer->holds;
    ASurfaceTransaction_setOnComplete(t, shown, on_complete);
    g_on_screen = 1;
    g_on_screen_seq = seq;
    g_frame_width = width, g_frame_height = height;
  }
  set_shown(t);
  ASurfaceTransaction_setZOrder(t, g_layer->control, 1);
  set_rate(t);
  ASurfaceTransaction_apply(t);
  ASurfaceTransaction_delete(t);
}

static void forget_buffers(void) {
  for (int i = 0; i < kBuffers; ++i) {
    if (g_buffers[i].buffer) AHardwareBuffer_release(g_buffers[i].buffer);
    g_buffers[i].buffer = NULL;
  }
}

static void serve(int fd) {
  pthread_mutex_lock(&g_lock);
  g_client = fd;
  ++g_generation;
  g_on_screen = 0;
  send_showing();
  pthread_mutex_unlock(&g_lock);
  LOGI("display link: the host is here");
  for (;;) {
    struct DisplayPacket p;
    char control[CMSG_SPACE(sizeof(int) * 4)];
    struct iovec iov = {&p, sizeof p};
    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    ssize_t n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
    if (n < 0 && errno == EINTR) continue;
    if (n != (ssize_t)sizeof p) break;
    int fence = -1;
    for (struct cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
      if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
      int count = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
      for (int i = 0; i < count; ++i) {
        int got;
        memcpy(&got, CMSG_DATA(c) + i * sizeof(int), sizeof got);
        if (fence < 0) fence = got; else close(got);
      }
    }
    uint64_t id = (uint64_t)p.b << 32 | p.a;
    if (p.magic == kDisplayBuffer) {
      if (fence >= 0) close(fence);
      AHardwareBuffer* buffer = NULL;
      if (AHardwareBuffer_recvHandleFromUnixSocket(fd, &buffer) != 0 || !buffer) break;
      pthread_mutex_lock(&g_lock);
      int slot = -1;
      for (int i = 0; i < kBuffers; ++i)
        if (g_buffers[i].buffer && g_buffers[i].id == id) slot = i;
      for (int i = 0; slot < 0 && i < kBuffers; ++i)
        if (!g_buffers[i].buffer) slot = i;
      if (slot < 0) slot = (int)(id % kBuffers);
      if (g_buffers[slot].buffer) AHardwareBuffer_release(g_buffers[slot].buffer);
      g_buffers[slot] = (struct Buffer){id, buffer, p.c, p.d};
      pthread_mutex_unlock(&g_lock);
    } else if (p.magic == kDisplayFrame) {
      pthread_mutex_lock(&g_lock);
      struct Buffer* b = NULL;
      for (int i = 0; i < kBuffers; ++i)
        if (g_buffers[i].buffer && g_buffers[i].id == id) b = &g_buffers[i];
      if (b) {
        ++g_frames;
        apply(b->buffer, b->width, b->height, fence, p.c);
      } else {
        if (fence >= 0) close(fence);
        send_released(fd, p.c);
      }
      pthread_mutex_unlock(&g_lock);
    } else {
      if (fence >= 0) close(fence);
      break;
    }
  }
  pthread_mutex_lock(&g_lock);
  g_client = -1;
  ++g_generation;
  g_on_screen = 0;
  forget_buffers();
  apply(NULL, 0, 0, -1, 0);  // the layer hides: what is under it shows
  pthread_mutex_unlock(&g_lock);
  close(fd);
  LOGI("display link: the host is gone");
}

static void* listen_main(void* arg) {
  (void)arg;
  struct sockaddr_un sa = {0};
  sa.sun_family = AF_UNIX;
  const size_t n = strlen(IDROID_DISPLAY_LINK_NAME);
  memcpy(sa.sun_path + 1, IDROID_DISPLAY_LINK_NAME, n);
  int ls = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (ls < 0 || bind(ls, (struct sockaddr*)&sa, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n)) != 0 ||
      listen(ls, 1) != 0) {
    LOGI("display link: cannot listen: %s", strerror(errno));
    if (ls >= 0) close(ls);
    return NULL;
  }
  for (;;) {
    int fd = accept4(ls, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR) continue;
      break;
    }
    serve(fd);
  }
  close(ls);
  return NULL;
}

// The surface the layer lies on (null: none), from the panel's view.
JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_setSurface(JNIEnv* env, jclass cls, jobject surface) {
  (void)cls;
  if (!surface && __atomic_load_n(&g_trace_on, __ATOMIC_RELAXED)) {
    pthread_mutex_lock(&g_trace_lock);
    trace_stop_locked();
    pthread_mutex_unlock(&g_trace_lock);
  }
  pthread_mutex_lock(&g_lock);
  if (g_layer) layer_drop(g_layer);
  if (g_window) ANativeWindow_release(g_window);
  g_layer = NULL;
  g_window = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
  ASurfaceControl* control = g_window ? ASurfaceControl_createFromWindow(g_window, "iDroid panel") : NULL;
  if (control) {
    g_layer = calloc(1, sizeof *g_layer);
    g_layer->control = control;
    g_layer->holds = 1;
  }
  g_rate_set = 0;  // a new layer has no rate yet
  // The frame that was on the old layer went with it.
  if (g_on_screen && g_client >= 0) send_released(g_client, g_on_screen_seq);
  g_on_screen = 0;
  send_showing();
  if (!g_started) {
    g_started = 1;
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&t, &attr, listen_main, NULL);
    pthread_attr_destroy(&attr);
  }
  pthread_mutex_unlock(&g_lock);
}

JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_startDiagnostics(JNIEnv* env, jclass cls, jstring path) {
  (void)cls;
  if (!path) return;
  const char* chars = (*env)->GetStringUTFChars(env, path, NULL);
  if (!chars) return;
  pthread_mutex_lock(&g_trace_lock);
  if (!g_trace) {
    struct PresentTrace* trace = calloc(1, sizeof *trace);
    if (trace) {
      trace->path = strdup(chars);
      trace->started_ns = monotonic_ns();
      pthread_t thread;
      if (trace->path && trace->started_ns && pthread_create(&thread, NULL, present_worker, trace) == 0) {
        g_trace = trace;
        pthread_detach(thread);
        __atomic_store_n(&g_trace_on, 1, __ATOMIC_RELAXED);
      } else { free(trace->path); free(trace); }
    }
  }
  pthread_mutex_unlock(&g_trace_lock);
  (*env)->ReleaseStringUTFChars(env, path, chars);
}

// How many pictures a second the host sends at most.
JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_setFrameRate(JNIEnv* env, jclass cls, jfloat hz) {
  (void)env;
  (void)cls;
  pthread_mutex_lock(&g_lock);
  g_rate = hz;
  if (g_layer && g_rate != g_rate_set) {
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    set_rate(t);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
  }
  pthread_mutex_unlock(&g_lock);
}

// The panel's rectangle on the surface, in its pixels, and whether the panel is on.
JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_setPanel(JNIEnv* env, jclass cls, jint left, jint top,
                                                                   jint width, jint height, jboolean on) {
  (void)env;
  (void)cls;
  pthread_mutex_lock(&g_lock);
  g_left = left, g_top = top, g_width = width, g_height = height;
  g_shown = on;
  if (g_layer) {
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    if (g_on_screen && g_width > 0 && g_height > 0) {
      ARect source = {0, 0, (int32_t)g_frame_width, (int32_t)g_frame_height};
      ARect dest = {g_left, g_top, g_left + g_width, g_top + g_height};
      ASurfaceTransaction_setGeometry(t, g_layer->control, &source, &dest, ANATIVEWINDOW_TRANSFORM_IDENTITY);
    }
    set_shown(t);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
  }
  pthread_mutex_unlock(&g_lock);
}

// How much the layer shows, from 0 (hidden) to 1: the panel fades in over the boot animation.
JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_setAlpha(JNIEnv* env, jclass cls, jfloat alpha) {
  (void)env;
  (void)cls;
  if (alpha < 0) alpha = 0;
  if (alpha > 1) alpha = 1;
  pthread_mutex_lock(&g_lock);
  if (alpha != g_alpha) {
    g_alpha = alpha;
    if (g_layer) {
      ASurfaceTransaction* t = ASurfaceTransaction_create();
      set_shown(t);
      ASurfaceTransaction_apply(t);
      ASurfaceTransaction_delete(t);
    }
  }
  pthread_mutex_unlock(&g_lock);
}

// How many frames the host has sent: the panel tells from them when iOS's screen moves.
JNIEXPORT jlong JNICALL Java_dev_idroid_panel_DisplayLink_frameCount(JNIEnv* env, jclass cls) {
  (void)env;
  (void)cls;
  pthread_mutex_lock(&g_lock);
  int64_t n = g_frames;
  pthread_mutex_unlock(&g_lock);
  return n;
}
