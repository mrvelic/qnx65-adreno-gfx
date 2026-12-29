/* qnx_swap_bench -- standalone QNX 6.5 ARMv7 EGL/GLES2 swapchain & frame-timing
 * diagnostic benchmark for Audi MHI2Q (Adreno 320 / Mesa fd3 / Stock Screen).
 *
 * Follows the exact QNX Screen / libdisplayinit / GSL initialization order from
 * RetroArch's src/gfx/drivers_context/qnx_ctx.c so live measurements match
 * real HMI/compositor swapchain behavior without driver-init faults or leaks.
 */

#define _POSIX_C_SOURCE 200112L
#ifndef _QNX_SOURCE
#define _QNX_SOURCE
#endif

#include <EGL/egl.h>
#include <GLES2/gl2.h>

#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/neutrino.h>
#ifdef __QNXNTO__
#include <sys/syspage.h>
#endif

#ifndef EGL_SWAP_BEHAVIOR
#define EGL_SWAP_BEHAVIOR 0x3093
#endif
#ifndef EGL_BUFFER_DESTROYED
#define EGL_BUFFER_DESTROYED 0x3095
#endif
#ifndef GL_DEPTH24_STENCIL8_OES
#define GL_DEPTH24_STENCIL8_OES 0x88F0
#endif

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define VSYNC_TIMEOUT_NS UINT64_C(25000000)
#define ADAPTIVE_THRESHOLD_NS UINT64_C(16000000)

/* libdisplayinit.so runtime-resolved entry points */
typedef void (*display_init_fn)(int, int);
typedef int  (*display_create_window_fn)(EGLDisplay, EGLConfig, int, int, int,
      EGLNativeWindowType *, int *);
typedef int  (*display_create_window_nbuffers_fn)(EGLDisplay, EGLConfig,
      int, int, int, int, EGLNativeWindowType *, int *);
typedef int  (*display_get_resolution_fn)(int *, int *);

/* /proc/boot/libscreen.so.1 runtime-resolved entry points */
typedef void *qnx_screen_window_t;
typedef void *qnx_screen_display_t;
typedef void *qnx_screen_context_t;
typedef void *qnx_screen_buffer_t;
typedef int (*screen_get_window_property_iv_fn)(qnx_screen_window_t, int, int *);
typedef int (*screen_get_window_property_pv_fn)(qnx_screen_window_t, int, void **);
typedef int (*screen_set_window_property_iv_fn)(qnx_screen_window_t, int, const int *);
typedef int (*screen_set_window_property_cv_fn)(qnx_screen_window_t, int, int, const char *);
typedef int (*screen_set_window_property_pv_fn)(qnx_screen_window_t, int, void **);
typedef int (*screen_create_window_buffers_fn)(qnx_screen_window_t, int);
typedef int (*screen_destroy_window_buffers_fn)(qnx_screen_window_t);
typedef int (*screen_get_context_property_iv_fn)(qnx_screen_context_t, int, int *);
typedef int (*screen_get_context_property_pv_fn)(qnx_screen_context_t, int, void **);
typedef int (*screen_get_display_property_iv_fn)(qnx_screen_display_t, int, int *);
typedef int (*screen_create_context_fn)(qnx_screen_context_t *, int);
typedef int (*screen_destroy_context_fn)(qnx_screen_context_t);
typedef int (*screen_create_window_fn)(qnx_screen_window_t *, qnx_screen_context_t);
typedef int (*screen_destroy_window_fn)(qnx_screen_window_t);
typedef int (*screen_flush_context_fn)(qnx_screen_context_t, int);
typedef int (*screen_post_window_fn)(qnx_screen_window_t, qnx_screen_buffer_t, int,
                                     const int *, int);
typedef int (*screen_get_buffer_property_pv_fn)(qnx_screen_buffer_t, int, void **);
typedef int (*screen_get_buffer_property_iv_fn)(qnx_screen_buffer_t, int, int *);
typedef int (*screen_wait_vsync_fn)(qnx_screen_display_t);

enum {
   QNX_DISPLAYABLE_HMI                     = 16,
   QNX_SCREEN_APPLICATION_CONTEXT          = 0,
   QNX_SCREEN_WINDOW_MANAGER_CONTEXT       = 1,

   QNX_SCREEN_PROPERTY_ALPHA_MODE          = 0x01,
   QNX_SCREEN_PROPERTY_BUFFER_COUNT        = 0x04,
   QNX_SCREEN_PROPERTY_BUFFER_SIZE         = 0x05,
   QNX_SCREEN_PROPERTY_CLASS               = 0x07,
   QNX_SCREEN_PROPERTY_DISPLAY             = 0x0b,
   QNX_SCREEN_PROPERTY_FORMAT              = 0x0e,
   QNX_SCREEN_PROPERTY_GLOBAL_ALPHA        = 0x10,
   QNX_SCREEN_PROPERTY_PIPELINE            = 0x11,
   QNX_SCREEN_PROPERTY_ID_STRING           = 0x14,
   QNX_SCREEN_PROPERTY_POINTER             = 0x22,
   QNX_SCREEN_PROPERTY_POSITION            = 0x23,
   QNX_SCREEN_PROPERTY_RENDER_BUFFERS      = 0x25,
   QNX_SCREEN_PROPERTY_SIZE                = 0x28,
   QNX_SCREEN_PROPERTY_SOURCE_SIZE         = 0x2a,
   QNX_SCREEN_PROPERTY_STRIDE              = 0x2c,
   QNX_SCREEN_PROPERTY_SWAP_INTERVAL       = 0x2d,
   QNX_SCREEN_PROPERTY_TRANSPARENCY        = 0x2e,
   QNX_SCREEN_PROPERTY_USAGE               = 0x30,
   QNX_SCREEN_PROPERTY_VISIBLE             = 0x33,
   QNX_SCREEN_PROPERTY_RENDER_BUFFER_COUNT = 0x35,
   QNX_SCREEN_PROPERTY_ZORDER              = 0x36,
   QNX_SCREEN_PROPERTY_SCALE_QUALITY       = 0x38,
   QNX_SCREEN_PROPERTY_DISPLAY_COUNT       = 0x3b,
   QNX_SCREEN_PROPERTY_DISPLAYS            = 0x3c,
   QNX_SCREEN_PROPERTY_ID                  = 0x57,
   QNX_SCREEN_PROPERTY_CONTEXT             = 0x5f,

   QNX_SCREEN_FORMAT_RGB565                = 6,
   QNX_SCREEN_FORMAT_RGBA8888              = 8,
   QNX_SCREEN_FORMAT_RGBX8888              = 9,

   QNX_SCREEN_USAGE_WRITE                  = 0x0004,
   QNX_SCREEN_USAGE_OPENGL_ES2             = 0x0020,
   QNX_SCREEN_USAGE_VIDEO                  = 0x0080,
   QNX_SCREEN_USAGE_OVERLAY                = 0x0400,

   QNX_SCREEN_TRANSPARENCY_SOURCE_OVER     = 3,
   QNX_SCREEN_TRANSPARENCY_NONE            = 4
};

enum window_mode_id {
   WIN_MODE_DISPLAYINIT = 0,
   WIN_MODE_MDP4_DM,
   WIN_MODE_MDP4_DIRECT
};

enum bench_mode_id {
   MODE_NOVSYNC = 0,
   MODE_SCREEN_VSYNC,
   MODE_EGL_VSYNC,
   MODE_ADAPTIVE,
   MODE_PACED_60,
   MODE_LOW_30,
   MODE_LOW_30_VSYNC,
   MODE_LOW_20,
   MODE_SWEEP_COUNT,
   MODE_STRESS = MODE_SWEEP_COUNT,
   MODE_COUNT
};

struct mode_spec {
   enum bench_mode_id id;
   const char *name;
   const char *upper_name;
   int egl_interval;
   bool use_screen_vsync;
   bool adaptive;
   uint64_t pace_ns;
   float bg[3];
};

static const struct mode_spec g_modes[MODE_COUNT] = {
   { MODE_NOVSYNC,      "novsync",      "NOVSYNC",      0, false, false, 0,
     { 0.05f, 0.08f, 0.18f } },
   { MODE_SCREEN_VSYNC, "screen-vsync", "SCREEN-VSYNC", 0, true,  false, 0,
     { 0.04f, 0.15f, 0.08f } },
   { MODE_EGL_VSYNC,    "egl-vsync",    "EGL-VSYNC",    1, false, false, 0,
     { 0.04f, 0.14f, 0.18f } },
   { MODE_ADAPTIVE,     "adaptive",     "ADAPTIVE",     0, true,  true,  0,
     { 0.17f, 0.10f, 0.03f } },
   { MODE_PACED_60,     "paced-60",     "PACED-60",     0, false, false, UINT64_C(16666667),
     { 0.11f, 0.06f, 0.20f } },
   { MODE_LOW_30,       "low-30",       "LOW-30",       0, false, false, UINT64_C(33333333),
     { 0.18f, 0.04f, 0.07f } },
   { MODE_LOW_30_VSYNC, "low-30-vsync", "LOW-30-VSYNC", 0, true,  false, UINT64_C(33333333),
     { 0.16f, 0.05f, 0.16f } },
   { MODE_LOW_20,       "low-20",       "LOW-20",       0, false, false, UINT64_C(50000000),
     { 0.12f, 0.13f, 0.05f } },
   { MODE_STRESS,       "stress",       "STRESS",       0, false, false, 0,
     { 0.08f, 0.04f, 0.14f } },
};

struct options {
   const char *mode_arg;
   bool sweep;
   enum bench_mode_id single_mode;
   enum window_mode_id window_mode;
   double seconds;
   int buffers;
   unsigned width;
   unsigned height;
   unsigned dst_width;
   unsigned dst_height;
   int displayable;
   int context;
   int display;
   int pipeline;
   int zorder;
   int screen_usage;
   bool route;
   bool time_based;
   bool force_vsync;
   unsigned gpu_passes;
   bool gpu_passes_set;
   unsigned stress_mb;
   unsigned stress_churn_every;
   const char *csv_path;

   bool osd_plane;
   double osd_hz;
   int osd_pipeline;
   unsigned osd_width;
   unsigned osd_height;
   int osd_zorder;
};

struct platform {
   EGLDisplay egl_display;
   EGLConfig egl_config;
   EGLContext egl_context;
   EGLSurface egl_surface;
   EGLNativeWindowType native_window;
   void *display_lib;
   void *screen_lib;
   int kd_window;
   bool routed;
   int routed_display;
   bool owns_screen_win;
   unsigned width;
   unsigned height;
   unsigned disp_w;
   unsigned disp_h;
   int actual_buffers;
   int assigned_pipeline;

   qnx_screen_context_t screen_ctx;
   qnx_screen_display_t screen_display;
   bool screen_vsync_capable;
   screen_get_window_property_iv_fn screen_get_iv;
   screen_get_window_property_pv_fn screen_get_pv;
   screen_set_window_property_iv_fn screen_set_iv;
   screen_set_window_property_cv_fn screen_set_cv;
   screen_set_window_property_pv_fn screen_set_pv;
   screen_create_window_buffers_fn screen_create_buffers;
   screen_destroy_window_buffers_fn screen_destroy_buffers;
   screen_get_context_property_iv_fn screen_get_ctx_iv;
   screen_get_context_property_pv_fn screen_get_ctx_pv;
   screen_get_display_property_iv_fn screen_get_disp_iv;
   screen_create_context_fn screen_create_ctx;
   screen_destroy_context_fn screen_destroy_ctx;
   screen_create_window_fn screen_create_win;
   screen_destroy_window_fn screen_destroy_win;
   screen_flush_context_fn screen_flush_ctx;
   screen_post_window_fn screen_post_win;
   screen_get_buffer_property_pv_fn screen_get_buf_pv;
   screen_get_buffer_property_iv_fn screen_get_buf_iv;
   screen_wait_vsync_fn screen_wait_vsync;

   bool osd_active;
   qnx_screen_context_t osd_ctx;
   qnx_screen_window_t osd_win;
   qnx_screen_buffer_t osd_bufs[3];
   void *osd_ptrs[3];
   int osd_strides[3];
   unsigned osd_w;
   unsigned osd_h;
   unsigned osd_buf_count;
   unsigned osd_cur_buf;
   int osd_assigned_pipeline;
};

struct color_vert {
   float x;
   float y;
};

struct text_vert {
   float x;
   float y;
   float u;
   float v;
};

struct renderer {
   GLuint prog_color;
   GLint col_a_pos;
   GLint col_u_inv_half_vp;
   GLint col_u_color;

   GLuint prog_pass;
   GLint pass_a_pos;
   GLint pass_u_phase;

   GLuint prog_text;
   GLint txt_a_pos;
   GLint txt_a_uv;
   GLint txt_u_inv_half_vp;
   GLint txt_u_font;
   GLint txt_u_color;

   GLuint font_tex;
   GLuint vbo_grid;
   GLsizei grid_dim_verts;
   GLsizei grid_tick_verts;
   GLuint vbo_quad;
   GLuint vbo_dyn;
   GLuint vbo_text;

   unsigned width;
   unsigned height;
   unsigned hud_scale;
   float hud_bottom;
   float band_split_y;
};

struct sample_vec {
   double *data;
   size_t count;
   size_t cap;
};

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
   (void)sig;
   g_stop = 1;
}

static void install_signals(void)
{
   struct sigaction sa;
   memset(&sa, 0, sizeof(sa));
   sa.sa_handler = on_signal;
   sigemptyset(&sa.sa_mask);
   sa.sa_flags = 0; /* Do not set SA_RESTART so blocking calls wake cleanly */
   sigaction(SIGINT, &sa, NULL);
   sigaction(SIGTERM, &sa, NULL);
}

static uint64_t monotonic_ns(void)
{
   struct timespec ts;
   if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
      return 0;
   return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

#ifdef __QNXNTO__
static double g_ns_per_cycle = 0.0;
static uint64_t g_start_cycles = 0;
static unsigned g_cycle_shift = 0;

static void init_clock(void)
{
   const struct qtime_entry *qtime = SYSPAGE_ENTRY(qtime);
   uint64_t cps = qtime ? (uint64_t)qtime->cycles_per_sec : 0;

   /* APQ8064 QNX 6.5 exposes cycles_per_sec as Q32 (6.75 MHz << 32) and
    * ClockCycles() in bits 63..32; normalize both before scaling to ns. */
   if (cps > UINT64_C(1000000000000) &&
       (cps & UINT64_C(0xffffffff)) == 0 &&
       (cps >> 32) >= 1000 &&
       (cps >> 32) <= UINT64_C(1000000000000)) {
      g_cycle_shift = 32;
      cps >>= 32;
   }

   if (cps > 0) {
      g_ns_per_cycle = 1e9 / (double)cps;
      g_start_cycles = (uint64_t)ClockCycles();
   }
}

static uint64_t now_ns(void)
{
   if (g_ns_per_cycle > 0.0) {
      uint64_t delta = ((uint64_t)ClockCycles() - g_start_cycles) >> g_cycle_shift;
      return (uint64_t)((double)delta * g_ns_per_cycle);
   }
   return monotonic_ns();
}
#else
static void init_clock(void) {}
static uint64_t now_ns(void) { return monotonic_ns(); }
#endif

static void sleep_abs_monotonic(uint64_t target_ns)
{
   struct timespec req;
   req.tv_sec = (time_t)(target_ns / UINT64_C(1000000000));
   req.tv_nsec = (long)(target_ns % UINT64_C(1000000000));
   while (!g_stop) {
      int rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &req, NULL);
      if (rc == 0)
         break;
      if (rc != EINTR)
         break;
   }
}

/* 5x7 bitmap font for ASCII 0x20 (' ') .. 0x5F ('_'), 7 rows x 5 bits (MSB=left). */
static const uint8_t g_font5x7[64][7] = {
   /* 0x20 ' ' */ { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },
   /* 0x21 '!' */ { 0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04 },
   /* 0x22 '"' */ { 0x0A, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00 },
   /* 0x23 '#' */ { 0x0A, 0x1F, 0x0A, 0x0A, 0x1F, 0x0A, 0x00 },
   /* 0x24 '$' */ { 0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04 },
   /* 0x25 '%' */ { 0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03 },
   /* 0x26 '&' */ { 0x0C, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0D },
   /* 0x27 ''' */ { 0x04, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00 },
   /* 0x28 '(' */ { 0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02 },
   /* 0x29 ')' */ { 0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08 },
   /* 0x2A '*' */ { 0x00, 0x04, 0x15, 0x0E, 0x15, 0x04, 0x00 },
   /* 0x2B '+' */ { 0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00 },
   /* 0x2C ',' */ { 0x00, 0x00, 0x00, 0x00, 0x04, 0x04, 0x08 },
   /* 0x2D '-' */ { 0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00 },
   /* 0x2E '.' */ { 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C },
   /* 0x2F '/' */ { 0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10 },
   /* 0x30 '0' */ { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E },
   /* 0x31 '1' */ { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E },
   /* 0x32 '2' */ { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F },
   /* 0x33 '3' */ { 0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E },
   /* 0x34 '4' */ { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 },
   /* 0x35 '5' */ { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E },
   /* 0x36 '6' */ { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E },
   /* 0x37 '7' */ { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 },
   /* 0x38 '8' */ { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E },
   /* 0x39 '9' */ { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C },
   /* 0x3A ':' */ { 0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00 },
   /* 0x3B ';' */ { 0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x04, 0x08 },
   /* 0x3C '<' */ { 0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02 },
   /* 0x3D '=' */ { 0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00 },
   /* 0x3E '>' */ { 0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08 },
   /* 0x3F '?' */ { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04 },
   /* 0x40 '@' */ { 0x0E, 0x11, 0x17, 0x15, 0x17, 0x10, 0x0E },
   /* 0x41 'A' */ { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 },
   /* 0x42 'B' */ { 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E },
   /* 0x43 'C' */ { 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E },
   /* 0x44 'D' */ { 0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E },
   /* 0x45 'E' */ { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F },
   /* 0x46 'F' */ { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10 },
   /* 0x47 'G' */ { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F },
   /* 0x48 'H' */ { 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 },
   /* 0x49 'I' */ { 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E },
   /* 0x4A 'J' */ { 0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0C },
   /* 0x4B 'K' */ { 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 },
   /* 0x4C 'L' */ { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F },
   /* 0x4D 'M' */ { 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 },
   /* 0x4E 'N' */ { 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 },
   /* 0x4F 'O' */ { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E },
   /* 0x50 'P' */ { 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10 },
   /* 0x51 'Q' */ { 0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D },
   /* 0x52 'R' */ { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 },
   /* 0x53 'S' */ { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E },
   /* 0x54 'T' */ { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 },
   /* 0x55 'U' */ { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E },
   /* 0x56 'V' */ { 0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04 },
   /* 0x57 'W' */ { 0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11 },
   /* 0x58 'X' */ { 0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11 },
   /* 0x59 'Y' */ { 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04 },
   /* 0x5A 'Z' */ { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F },
   /* 0x5B '[' */ { 0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E },
   /* 0x5C '\' */ { 0x10, 0x10, 0x08, 0x04, 0x02, 0x01, 0x01 },
   /* 0x5D ']' */ { 0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E },
   /* 0x5E '^' */ { 0x04, 0x0A, 0x11, 0x00, 0x00, 0x00, 0x00 },
   /* 0x5F '_' */ { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F },
};

static void *dlopen_first(const char *const *paths)
{
   for (size_t i = 0; paths[i]; i++) {
      void *h = dlopen(paths[i], RTLD_NOW | RTLD_GLOBAL);
      if (h)
         return h;
   }
   return NULL;
}

static bool dmdt_cmd(const char *verb, int a, int b, int c, bool four_args)
{
   char cmd[160];
   int n;
   if (four_args)
      n = snprintf(cmd, sizeof(cmd), "/eso/bin/apps/dmdt %s %d %d %d", verb, a, b, c);
   else if (b >= 0)
      n = snprintf(cmd, sizeof(cmd), "/eso/bin/apps/dmdt %s %d %d", verb, a, b);
   else
      n = snprintf(cmd, sizeof(cmd), "/eso/bin/apps/dmdt %s %d", verb, a);
   if (n < 0 || n >= (int)sizeof(cmd))
      return false;
   fprintf(stderr, "qnx_swap_bench: %s\n", cmd);
   return system(cmd) == 0;
}

static bool qnx_route_context(struct platform *p, const struct options *o)
{
   if (!dmdt_cmd("dc", o->context, QNX_DISPLAYABLE_HMI, o->displayable, true))
      return false;
   if (!dmdt_cmd("sc", o->display, o->context, -1, false))
      return false;
   p->routed = true;
   p->routed_display = o->display;
   return true;
}

static void qnx_restore_context(struct platform *p)
{
   if (!p->routed)
      return;
   if (!dmdt_cmd("sb", p->routed_display, -1, -1, false))
      fprintf(stderr, "qnx_swap_bench: WARNING: dmdt sb %d restore failed\n",
              p->routed_display);
   p->routed = false;
}

static bool qnx_load_screen_lib(struct platform *p)
{
   static const char *const screen_paths[] = {
      "/proc/boot/libscreen.so.1",
      "libscreen.so.1",
      NULL
   };

   if (p->screen_lib)
      return true;

   p->screen_lib = dlopen_first(screen_paths);
   if (!p->screen_lib) {
      fprintf(stderr, "qnx_swap_bench: libscreen.so.1 unavailable: %s\n",
              dlerror());
      return false;
   }

   p->screen_get_pv = (screen_get_window_property_pv_fn)dlsym(p->screen_lib,
         "screen_get_window_property_pv");
   p->screen_get_iv = (screen_get_window_property_iv_fn)dlsym(p->screen_lib,
         "screen_get_window_property_iv");
   p->screen_set_iv = (screen_set_window_property_iv_fn)dlsym(p->screen_lib,
         "screen_set_window_property_iv");
   p->screen_set_cv = (screen_set_window_property_cv_fn)dlsym(p->screen_lib,
         "screen_set_window_property_cv");
   p->screen_set_pv = (screen_set_window_property_pv_fn)dlsym(p->screen_lib,
         "screen_set_window_property_pv");
   p->screen_create_buffers = (screen_create_window_buffers_fn)dlsym(p->screen_lib,
         "screen_create_window_buffers");
   p->screen_destroy_buffers = (screen_destroy_window_buffers_fn)dlsym(p->screen_lib,
         "screen_destroy_window_buffers");
   p->screen_get_ctx_iv = (screen_get_context_property_iv_fn)dlsym(p->screen_lib,
         "screen_get_context_property_iv");
   p->screen_get_ctx_pv = (screen_get_context_property_pv_fn)dlsym(p->screen_lib,
         "screen_get_context_property_pv");
   p->screen_get_disp_iv = (screen_get_display_property_iv_fn)dlsym(p->screen_lib,
         "screen_get_display_property_iv");
   p->screen_create_ctx = (screen_create_context_fn)dlsym(p->screen_lib,
         "screen_create_context");
   p->screen_destroy_ctx = (screen_destroy_context_fn)dlsym(p->screen_lib,
         "screen_destroy_context");
   p->screen_create_win = (screen_create_window_fn)dlsym(p->screen_lib,
         "screen_create_window");
   p->screen_destroy_win = (screen_destroy_window_fn)dlsym(p->screen_lib,
         "screen_destroy_window");
   p->screen_flush_ctx = (screen_flush_context_fn)dlsym(p->screen_lib,
         "screen_flush_context");
   p->screen_post_win = (screen_post_window_fn)dlsym(p->screen_lib,
         "screen_post_window");
   p->screen_get_buf_pv = (screen_get_buffer_property_pv_fn)dlsym(p->screen_lib,
         "screen_get_buffer_property_pv");
   p->screen_get_buf_iv = (screen_get_buffer_property_iv_fn)dlsym(p->screen_lib,
         "screen_get_buffer_property_iv");
   p->screen_wait_vsync = (screen_wait_vsync_fn)dlsym(p->screen_lib,
         "screen_wait_vsync");
   return true;
}

static void qnx_init_screen_vsync(struct platform *p)
{
   qnx_screen_context_t screen_ctx = NULL;

   if (!qnx_load_screen_lib(p))
      return;

   if (!p->screen_get_pv || !p->screen_wait_vsync) {
      fprintf(stderr, "qnx_swap_bench: Screen vsync probe incomplete "
              "(get_pv=%p wait_vsync=%p)\n",
              (void *)p->screen_get_pv, (void *)p->screen_wait_vsync);
      return;
   }

   if (p->screen_get_pv((qnx_screen_window_t)p->native_window,
                        QNX_SCREEN_PROPERTY_DISPLAY,
                        (void **)&p->screen_display) != 0)
      p->screen_display = NULL;

   if (!p->screen_display && p->screen_get_ctx_iv && p->screen_get_ctx_pv &&
       p->screen_get_pv((qnx_screen_window_t)p->native_window,
                        QNX_SCREEN_PROPERTY_CONTEXT, (void **)&screen_ctx) == 0 &&
       screen_ctx) {
      int display_count = 0;
      if (p->screen_get_ctx_iv(screen_ctx, QNX_SCREEN_PROPERTY_DISPLAY_COUNT,
                               &display_count) == 0 &&
          display_count > 0 && display_count < 32) {
         void **displays = (void **)calloc((size_t)display_count, sizeof(void *));
         if (displays) {
            if (p->screen_get_ctx_pv(screen_ctx, QNX_SCREEN_PROPERTY_DISPLAYS,
                                     displays) == 0)
               p->screen_display = (qnx_screen_display_t)displays[0];
            free(displays);
         }
      }
   }

   p->screen_vsync_capable = (p->screen_display != NULL &&
                              p->screen_wait_vsync != NULL);
   fprintf(stderr, "qnx_swap_bench: Screen vsync probe: display=%p capable=%d\n",
           p->screen_display, (int)p->screen_vsync_capable);
}

static bool qnx_configure_screen_buffers(struct platform *p, int requested)
{
   int original = 0;
   int readback = 0;

   if (!p->screen_get_iv || !p->screen_create_buffers ||
       !p->screen_destroy_buffers)
      return true;

   if (p->screen_get_iv((qnx_screen_window_t)p->native_window,
                        QNX_SCREEN_PROPERTY_RENDER_BUFFER_COUNT,
                        &original) != 0 || original <= 0)
      return true;

   p->actual_buffers = original;
   if (original == requested)
      return true;

   if (p->screen_destroy_buffers((qnx_screen_window_t)p->native_window) != 0) {
      fprintf(stderr, "qnx_swap_bench: screen_destroy_window_buffers failed "
              "errno=%d; keeping %d\n", errno, original);
      return true;
   }

   if (p->screen_create_buffers((qnx_screen_window_t)p->native_window,
                                requested) == 0) {
      p->screen_get_iv((qnx_screen_window_t)p->native_window,
                       QNX_SCREEN_PROPERTY_RENDER_BUFFER_COUNT, &readback);
      p->actual_buffers = readback > 0 ? readback : requested;
      fprintf(stderr, "qnx_swap_bench: Screen render buffers %d -> %d (readback=%d)\n",
              original, requested, readback);
      return true;
   }

   fprintf(stderr, "qnx_swap_bench: screen_create_window_buffers(%d) failed "
           "errno=%d; restoring %d\n", requested, errno, original);
   if (p->screen_create_buffers((qnx_screen_window_t)p->native_window,
                                original) == 0)
      return true;

   fprintf(stderr, "qnx_swap_bench: FATAL Screen buffer restore failed\n");
   return false;
}

static void qnx_set_native_swap_interval(struct platform *p, int interval)
{
   if (p->screen_set_iv && p->native_window) {
      if (p->screen_set_iv((qnx_screen_window_t)p->native_window,
                           QNX_SCREEN_PROPERTY_SWAP_INTERVAL, &interval) != 0)
         fprintf(stderr, "qnx_swap_bench: Screen SWAP_INTERVAL=%d failed errno=%d\n",
                 interval, errno);
   }
}

static void qnx_set_swap_behavior_destroyed(struct platform *p)
{
   typedef EGLBoolean (*egl_surface_attrib_fn)(EGLDisplay, EGLSurface, EGLint, EGLint);
   egl_surface_attrib_fn p_surf_attrib =
         (egl_surface_attrib_fn)dlsym(RTLD_DEFAULT, "eglSurfaceAttrib");
   if (p_surf_attrib)
      (void)p_surf_attrib(p->egl_display, p->egl_surface,
                          EGL_SWAP_BEHAVIOR, EGL_BUFFER_DESTROYED);
}

static void platform_destroy(struct platform *p)
{
   if (p->egl_display != EGL_NO_DISPLAY) {
      eglMakeCurrent(p->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                     EGL_NO_CONTEXT);
      if (p->egl_surface != EGL_NO_SURFACE)
         eglDestroySurface(p->egl_display, p->egl_surface);
      if (p->egl_context != EGL_NO_CONTEXT)
         eglDestroyContext(p->egl_display, p->egl_context);
      eglTerminate(p->egl_display);
   }
   qnx_restore_context(p);

   /* Tear down OSD plane first so VIG2 never leaks WFD_ERROR_IN_USE. */
   if (p->osd_win || p->osd_ctx) {
      qnx_screen_context_t osd_flush_ctx = p->osd_ctx ? p->osd_ctx : p->screen_ctx;
      if (p->osd_win) {
         if (p->screen_destroy_buffers)
            (void)p->screen_destroy_buffers(p->osd_win);
         if (p->screen_destroy_win)
            (void)p->screen_destroy_win(p->osd_win);
      }
      if (osd_flush_ctx && p->screen_flush_ctx)
         (void)p->screen_flush_ctx(osd_flush_ctx, 0);
      if (p->osd_ctx && p->screen_destroy_ctx)
         (void)p->screen_destroy_ctx(p->osd_ctx);
   }

   /* Tear down primary MDP4 window and context cleanly. */
   if (p->owns_screen_win && p->native_window) {
      if (p->screen_destroy_buffers)
         (void)p->screen_destroy_buffers((qnx_screen_window_t)p->native_window);
      if (p->screen_destroy_win)
         (void)p->screen_destroy_win((qnx_screen_window_t)p->native_window);
   }
   if (p->screen_ctx) {
      if (p->screen_flush_ctx)
         (void)p->screen_flush_ctx(p->screen_ctx, 0);
      if (p->screen_destroy_ctx)
         (void)p->screen_destroy_ctx(p->screen_ctx);
   }

   if (p->screen_lib)
      dlclose(p->screen_lib);
   if (p->display_lib)
      dlclose(p->display_lib);
   memset(p, 0, sizeof(*p));
   p->egl_display = EGL_NO_DISPLAY;
   p->egl_context = EGL_NO_CONTEXT;
   p->egl_surface = EGL_NO_SURFACE;
   p->actual_buffers = -1;
   p->assigned_pipeline = -1;
   p->osd_assigned_pipeline = -1;
}

static bool platform_init_mdp4(struct platform *p, const struct options *o)
{
   qnx_screen_window_t win = NULL;
   qnx_screen_display_t target = NULL;
   int disp_w = 1024;
   int disp_h = 480;
   int ctx_type = (o->window_mode == WIN_MODE_MDP4_DM)
         ? QNX_SCREEN_APPLICATION_CONTEXT
         : QNX_SCREEN_WINDOW_MANAGER_CONTEXT;
   int display_count = 0;

   if (!qnx_load_screen_lib(p))
      return false;

   if (!p->screen_create_ctx || !p->screen_destroy_ctx ||
       !p->screen_create_win || !p->screen_destroy_win ||
       !p->screen_flush_ctx || !p->screen_set_cv || !p->screen_set_pv ||
       !p->screen_get_disp_iv || !p->screen_get_iv || !p->screen_get_pv ||
       !p->screen_set_iv || !p->screen_create_buffers ||
       !p->screen_destroy_buffers || !p->screen_get_ctx_iv ||
       !p->screen_get_ctx_pv) {
      fprintf(stderr, "qnx_swap_bench: required libscreen.so.1 MDP4 symbols missing\n");
      return false;
   }

   if (p->screen_create_ctx(&p->screen_ctx, ctx_type) != 0 || !p->screen_ctx) {
      fprintf(stderr, "qnx_swap_bench: screen_create_context(type=%d) failed errno=%d\n",
              ctx_type, errno);
      return false;
   }

   if (p->screen_create_win(&win, p->screen_ctx) != 0 || !win) {
      fprintf(stderr, "qnx_swap_bench: screen_create_window failed errno=%d\n",
              errno);
      return false;
   }
   p->native_window = (EGLNativeWindowType)win;
   p->owns_screen_win = true;

   if (p->screen_get_ctx_iv(p->screen_ctx, QNX_SCREEN_PROPERTY_DISPLAY_COUNT,
                            &display_count) == 0 &&
       display_count > 0 && display_count < 32) {
      void **displays = (void **)calloc((size_t)display_count, sizeof(void *));
      if (!displays) {
         fprintf(stderr, "qnx_swap_bench: display list allocation failed\n");
         return false;
      }
      if (p->screen_get_ctx_pv(p->screen_ctx, QNX_SCREEN_PROPERTY_DISPLAYS,
                               displays) == 0) {
         target = (qnx_screen_display_t)displays[0];
         for (int di = 0; di < display_count; di++) {
            int sz[2] = { 0, 0 };
            int did = 0;
            if (!displays[di])
               continue;
            (void)p->screen_get_disp_iv((qnx_screen_display_t)displays[di],
                                        QNX_SCREEN_PROPERTY_SIZE, sz);
            (void)p->screen_get_disp_iv((qnx_screen_display_t)displays[di],
                                        QNX_SCREEN_PROPERTY_ID, &did);
            if (did == 4 || sz[0] == 1024 || sz[0] == 800) {
               target = (qnx_screen_display_t)displays[di];
               if (sz[0] > 0 && sz[1] > 0) {
                  disp_w = sz[0];
                  disp_h = sz[1];
               }
               break;
            }
         }
         if (target == (qnx_screen_display_t)displays[0] && displays[0]) {
            int sz0[2] = { 0, 0 };
            if (p->screen_get_disp_iv(target, QNX_SCREEN_PROPERTY_SIZE, sz0) == 0 &&
                sz0[0] > 0 && sz0[1] > 0) {
               disp_w = sz0[0];
               disp_h = sz0[1];
            }
         }
      }
      free(displays);
   }

   if (!target) {
      fprintf(stderr, "qnx_swap_bench: no QNX Screen displays found\n");
      return false;
   }

   p->screen_display = target;
   p->disp_w = (unsigned)disp_w;
   p->disp_h = (unsigned)disp_h;
   p->screen_vsync_capable = (p->screen_display != NULL &&
                              p->screen_wait_vsync != NULL);

   int dst_w = o->dst_width ? (int)o->dst_width : (int)o->width;
   int dst_h = o->dst_height ? (int)o->dst_height : (int)o->height;
   if (dst_w < 1) dst_w = 1;
   if (dst_h < 1) dst_h = 1;
   if (dst_w > disp_w) dst_w = disp_w;
   if (dst_h > disp_h) dst_h = disp_h;
   int dst_x = (disp_w - dst_w) / 2;
   int dst_y = (disp_h - dst_h) / 2;
   if (dst_x < 0) dst_x = 0;
   if (dst_y < 0) dst_y = 0;

   if (o->window_mode == WIN_MODE_MDP4_DM) {
      char id_buf[32];
      snprintf(id_buf, sizeof(id_buf), "%d", o->displayable);
      if (p->screen_set_cv(win, QNX_SCREEN_PROPERTY_ID_STRING,
                           (int)strlen(id_buf), id_buf) != 0) {
         fprintf(stderr, "qnx_swap_bench: set ID_STRING='%s' failed errno=%d\n",
                 id_buf, errno);
         return false;
      }
      if (o->pipeline > 0) {
         if (p->screen_set_pv(win, QNX_SCREEN_PROPERTY_DISPLAY,
                              (void **)&target) != 0) {
            fprintf(stderr, "qnx_swap_bench: set DISPLAY failed errno=%d\n", errno);
            return false;
         }
         int req_pipe = o->pipeline;
         if (p->screen_set_iv(win, QNX_SCREEN_PROPERTY_PIPELINE, &req_pipe) != 0) {
            fprintf(stderr, "qnx_swap_bench: set PIPELINE=%d failed errno=%d\n",
                    req_pipe, errno);
            return false;
         }
      } else {
         const char *cls = "media";
         if (p->screen_set_cv(win, QNX_SCREEN_PROPERTY_CLASS,
                              (int)strlen(cls), cls) != 0) {
            fprintf(stderr, "qnx_swap_bench: set CLASS='%s' failed errno=%d\n",
                    cls, errno);
            return false;
         }
      }
      int visible = 0;
      if (p->screen_set_iv(win, QNX_SCREEN_PROPERTY_VISIBLE, &visible) != 0)
         fprintf(stderr, "qnx_swap_bench: set VISIBLE=0 failed errno=%d\n", errno);
   } else {
      const char *id_str = "swapbench";
      if (p->screen_set_pv(win, QNX_SCREEN_PROPERTY_DISPLAY,
                           (void **)&target) != 0) {
         fprintf(stderr, "qnx_swap_bench: set DISPLAY failed errno=%d\n", errno);
         return false;
      }
      if (p->screen_set_cv(win, QNX_SCREEN_PROPERTY_ID_STRING,
                           (int)strlen(id_str), id_str) != 0) {
         fprintf(stderr, "qnx_swap_bench: set ID_STRING='%s' failed errno=%d\n",
                 id_str, errno);
         return false;
      }
      if (o->pipeline > 0) {
         int req_pipe = o->pipeline;
         if (p->screen_set_iv(win, QNX_SCREEN_PROPERTY_PIPELINE, &req_pipe) != 0) {
            fprintf(stderr, "qnx_swap_bench: set PIPELINE=%d failed errno=%d\n",
                    req_pipe, errno);
            return false;
         }
      } else {
         static const int probe_pipes[3] = { 6, 7, 2 };
         bool pipe_ok = false;
         for (size_t pi = 0; pi < ARRAY_SIZE(probe_pipes); pi++) {
            int cand = probe_pipes[pi];
            if (o->osd_plane && cand == o->osd_pipeline)
               continue;
            if (p->screen_set_iv(win, QNX_SCREEN_PROPERTY_PIPELINE, &cand) == 0) {
               pipe_ok = true;
               break;
            }
            fprintf(stderr, "qnx_swap_bench: probe PIPELINE=%d failed errno=%d\n",
                    cand, errno);
         }
         if (!pipe_ok) {
            fprintf(stderr, "qnx_swap_bench: no direct MDP4 pipeline available\n");
            return false;
         }
      }
      int zorder = o->zorder;
      if (p->screen_set_iv(win, QNX_SCREEN_PROPERTY_ZORDER, &zorder) != 0)
         fprintf(stderr, "qnx_swap_bench: set ZORDER=%d failed errno=%d\n",
                 zorder, errno);
      int visible = 1;
      if (p->screen_set_iv(win, QNX_SCREEN_PROPERTY_VISIBLE, &visible) != 0)
         fprintf(stderr, "qnx_swap_bench: set VISIBLE=1 failed errno=%d\n", errno);
   }

   {
      int usage = o->screen_usage;
      int fmt = QNX_SCREEN_FORMAT_RGBA8888;
      int alpha_mode = 0;
      int global_alpha = 255;
      int transp = QNX_SCREEN_TRANSPARENCY_NONE;
      int swap_int = 0;
      int buf_sz[2] = { (int)o->width, (int)o->height };
      int src_sz[2] = { (int)o->width, (int)o->height };
      int dst_sz[2] = { dst_w, dst_h };
      int dst_pos[2] = { dst_x, dst_y };

      if (p->screen_set_iv(win, QNX_SCREEN_PROPERTY_USAGE, &usage) != 0) {
         fprintf(stderr, "qnx_swap_bench: set USAGE=0x%x failed errno=%d\n",
                 (unsigned)usage, errno);
         return false;
      }
      if (p->screen_set_iv(win, QNX_SCREEN_PROPERTY_FORMAT, &fmt) != 0) {
         fprintf(stderr, "qnx_swap_bench: set FORMAT=%d failed errno=%d\n",
                 fmt, errno);
         return false;
      }
      (void)p->screen_set_iv(win, QNX_SCREEN_PROPERTY_ALPHA_MODE, &alpha_mode);
      (void)p->screen_set_iv(win, QNX_SCREEN_PROPERTY_GLOBAL_ALPHA, &global_alpha);
      (void)p->screen_set_iv(win, QNX_SCREEN_PROPERTY_TRANSPARENCY, &transp);
      (void)p->screen_set_iv(win, QNX_SCREEN_PROPERTY_SWAP_INTERVAL, &swap_int);
      if (p->screen_set_iv(win, QNX_SCREEN_PROPERTY_BUFFER_SIZE, buf_sz) != 0) {
         fprintf(stderr, "qnx_swap_bench: set BUFFER_SIZE=%dx%d failed errno=%d\n",
                 buf_sz[0], buf_sz[1], errno);
         return false;
      }
      (void)p->screen_set_iv(win, QNX_SCREEN_PROPERTY_SOURCE_SIZE, src_sz);
      (void)p->screen_set_iv(win, QNX_SCREEN_PROPERTY_SIZE, dst_sz);
      (void)p->screen_set_iv(win, QNX_SCREEN_PROPERTY_POSITION, dst_pos);
   }

   if (p->screen_create_buffers(win, o->buffers) != 0) {
      fprintf(stderr, "qnx_swap_bench: screen_create_window_buffers(%d) failed errno=%d\n",
              o->buffers, errno);
      return false;
   }
   if (p->screen_flush_ctx(p->screen_ctx, 0) != 0)
      fprintf(stderr, "qnx_swap_bench: screen_flush_context failed errno=%d\n", errno);

   {
      int rb_usage = 0, rb_pipe = -1, rb_cnt = 0, rb_fmt = 0;
      int rb_bsz[2] = { 0, 0 }, rb_sz[2] = { 0, 0 }, rb_pos[2] = { 0, 0 };
      int rb_swap = -1, rb_vis = -1, rb_z = -1;

      (void)p->screen_get_iv(win, QNX_SCREEN_PROPERTY_USAGE, &rb_usage);
      (void)p->screen_get_iv(win, QNX_SCREEN_PROPERTY_PIPELINE, &rb_pipe);
      (void)p->screen_get_iv(win, QNX_SCREEN_PROPERTY_RENDER_BUFFER_COUNT, &rb_cnt);
      (void)p->screen_get_iv(win, QNX_SCREEN_PROPERTY_FORMAT, &rb_fmt);
      (void)p->screen_get_iv(win, QNX_SCREEN_PROPERTY_BUFFER_SIZE, rb_bsz);
      (void)p->screen_get_iv(win, QNX_SCREEN_PROPERTY_SIZE, rb_sz);
      (void)p->screen_get_iv(win, QNX_SCREEN_PROPERTY_POSITION, rb_pos);
      (void)p->screen_get_iv(win, QNX_SCREEN_PROPERTY_SWAP_INTERVAL, &rb_swap);
      (void)p->screen_get_iv(win, QNX_SCREEN_PROPERTY_VISIBLE, &rb_vis);
      (void)p->screen_get_iv(win, QNX_SCREEN_PROPERTY_ZORDER, &rb_z);

      p->actual_buffers = (rb_cnt > 0) ? rb_cnt : o->buffers;
      p->assigned_pipeline = rb_pipe;

      fprintf(stderr,
              "qnx_swap_bench: mdp4 (%s) disp=%dx%d pipe=%d usage=0x%x fmt=%d "
              "bufs=%d buf=%dx%d dst=%dx%d@(%d,%d) swap_int=%d vis=%d zorder=%d\n",
              (o->window_mode == WIN_MODE_MDP4_DM) ? "mdp4-dm" : "mdp4-direct",
              disp_w, disp_h, rb_pipe, (unsigned)rb_usage, rb_fmt,
              p->actual_buffers, rb_bsz[0], rb_bsz[1],
              rb_sz[0], rb_sz[1], rb_pos[0], rb_pos[1],
              rb_swap, rb_vis, rb_z);
   }

   if (o->window_mode == WIN_MODE_MDP4_DM && o->route) {
      if (!qnx_route_context(p, o)) {
         fprintf(stderr, "qnx_swap_bench: context routing failed\n");
         return false;
      }
   }

   return true;
}

static bool platform_init_osd(struct platform *p, const struct options *o)
{
   qnx_screen_context_t osd_ctx = NULL;
   qnx_screen_display_t target = p->screen_display;
   int disp_w = (p->disp_w > 0U) ? (int)p->disp_w : 1024;
   int disp_h = (p->disp_h > 0U) ? (int)p->disp_h : 480;
   int osd_w = (int)o->osd_width;
   int osd_h = (int)o->osd_height;

   if (!p->screen_post_win || !p->screen_get_buf_pv || !p->screen_get_buf_iv ||
       !p->screen_create_win || !p->screen_destroy_win || !p->screen_flush_ctx ||
       !p->screen_set_cv || !p->screen_set_pv || !p->screen_set_iv ||
       !p->screen_get_iv || !p->screen_get_pv ||
       !p->screen_create_buffers || !p->screen_destroy_buffers) {
      fprintf(stderr, "qnx_swap_bench: libscreen.so.1 OSD symbols missing\n");
      return false;
   }
   if (!target) {
      fprintf(stderr, "qnx_swap_bench: OSD requires a valid Screen display\n");
      return false;
   }

   if (o->window_mode == WIN_MODE_MDP4_DM) {
      if (p->screen_create_ctx(&p->osd_ctx, QNX_SCREEN_WINDOW_MANAGER_CONTEXT) != 0 ||
          !p->osd_ctx) {
         fprintf(stderr, "qnx_swap_bench: OSD screen_create_context(WM) failed errno=%d\n",
                 errno);
         return false;
      }
      osd_ctx = p->osd_ctx;
   } else {
      p->osd_ctx = NULL;
      osd_ctx = p->screen_ctx;
   }

   if (p->screen_create_win(&p->osd_win, osd_ctx) != 0 || !p->osd_win) {
      fprintf(stderr, "qnx_swap_bench: OSD screen_create_window failed errno=%d\n",
              errno);
      return false;
   }

   if (p->screen_set_pv(p->osd_win, QNX_SCREEN_PROPERTY_DISPLAY,
                        (void **)&target) != 0) {
      fprintf(stderr, "qnx_swap_bench: OSD set DISPLAY failed errno=%d\n", errno);
      return false;
   }

   {
      const char *id_str = "swapbench-osd";
      if (p->screen_set_cv(p->osd_win, QNX_SCREEN_PROPERTY_ID_STRING,
                           (int)strlen(id_str), id_str) != 0) {
         fprintf(stderr, "qnx_swap_bench: OSD set ID_STRING failed errno=%d\n",
                 errno);
         return false;
      }
   }

   {
      int pipe_id = o->osd_pipeline;
      if (p->screen_set_iv(p->osd_win, QNX_SCREEN_PROPERTY_PIPELINE, &pipe_id) != 0) {
         fprintf(stderr, "qnx_swap_bench: OSD set PIPELINE=%d failed errno=%d\n",
                 pipe_id, errno);
         return false;
      }
   }

   if (osd_w < 32) osd_w = 32;
   if (osd_h < 32) osd_h = 32;
   if (osd_w > disp_w) osd_w = disp_w;
   if (osd_h > disp_h) osd_h = disp_h;
   int osd_x = disp_w - osd_w - 16;
   if (osd_x < 0) osd_x = 0;
   int osd_y = 16;
   if (osd_y + osd_h > disp_h) {
      osd_y = disp_h - osd_h;
      if (osd_y < 0) osd_y = 0;
   }

   {
      int zorder = (o->osd_zorder >= 0) ? o->osd_zorder
            : ((o->window_mode == WIN_MODE_MDP4_DM) ? 1 : (o->zorder + 1));
      int usage = QNX_SCREEN_USAGE_WRITE | QNX_SCREEN_USAGE_OVERLAY;
      int fmt = QNX_SCREEN_FORMAT_RGBA8888;
      int alpha_mode = 0;
      int global_alpha = 255;
      int transp = QNX_SCREEN_TRANSPARENCY_SOURCE_OVER;
      int swap_int = 0;
      int visible = 1;
      int buf_sz[2] = { osd_w, osd_h };
      int src_sz[2] = { osd_w, osd_h };
      int dst_sz[2] = { osd_w, osd_h };
      int dst_pos[2] = { osd_x, osd_y };

      if (p->screen_set_iv(p->osd_win, QNX_SCREEN_PROPERTY_ZORDER, &zorder) != 0)
         fprintf(stderr, "qnx_swap_bench: OSD set ZORDER=%d failed errno=%d\n",
                 zorder, errno);
      if (p->screen_set_iv(p->osd_win, QNX_SCREEN_PROPERTY_USAGE, &usage) != 0) {
         fprintf(stderr, "qnx_swap_bench: OSD set USAGE=0x%x failed errno=%d\n",
                 (unsigned)usage, errno);
         return false;
      }
      if (p->screen_set_iv(p->osd_win, QNX_SCREEN_PROPERTY_FORMAT, &fmt) != 0) {
         fprintf(stderr, "qnx_swap_bench: OSD set FORMAT=%d failed errno=%d\n",
                 fmt, errno);
         return false;
      }
      (void)p->screen_set_iv(p->osd_win, QNX_SCREEN_PROPERTY_ALPHA_MODE, &alpha_mode);
      (void)p->screen_set_iv(p->osd_win, QNX_SCREEN_PROPERTY_GLOBAL_ALPHA, &global_alpha);
      (void)p->screen_set_iv(p->osd_win, QNX_SCREEN_PROPERTY_TRANSPARENCY, &transp);
      (void)p->screen_set_iv(p->osd_win, QNX_SCREEN_PROPERTY_SWAP_INTERVAL, &swap_int);
      (void)p->screen_set_iv(p->osd_win, QNX_SCREEN_PROPERTY_VISIBLE, &visible);
      if (p->screen_set_iv(p->osd_win, QNX_SCREEN_PROPERTY_BUFFER_SIZE, buf_sz) != 0) {
         fprintf(stderr, "qnx_swap_bench: OSD set BUFFER_SIZE failed errno=%d\n",
                 errno);
         return false;
      }
      (void)p->screen_set_iv(p->osd_win, QNX_SCREEN_PROPERTY_SOURCE_SIZE, src_sz);
      (void)p->screen_set_iv(p->osd_win, QNX_SCREEN_PROPERTY_SIZE, dst_sz);
      (void)p->screen_set_iv(p->osd_win, QNX_SCREEN_PROPERTY_POSITION, dst_pos);
   }

   if (p->screen_create_buffers(p->osd_win, o->buffers) != 0) {
      fprintf(stderr, "qnx_swap_bench: OSD screen_create_window_buffers(%d) failed errno=%d\n",
              o->buffers, errno);
      return false;
   }
   (void)p->screen_flush_ctx(osd_ctx, 0);

   p->osd_w = (unsigned)osd_w;
   p->osd_h = (unsigned)osd_h;
   p->osd_buf_count = (unsigned)o->buffers;
   p->osd_cur_buf = 0;

   memset(p->osd_bufs, 0, sizeof(p->osd_bufs));
   if (p->screen_get_pv(p->osd_win, QNX_SCREEN_PROPERTY_RENDER_BUFFERS,
                        (void **)p->osd_bufs) != 0) {
      fprintf(stderr, "qnx_swap_bench: OSD get RENDER_BUFFERS failed errno=%d\n",
              errno);
      return false;
   }

   for (int bi = 0; bi < o->buffers; bi++) {
      if (!p->osd_bufs[bi]) {
         fprintf(stderr, "qnx_swap_bench: OSD buffer[%d] is NULL\n", bi);
         return false;
      }
      if (p->screen_get_buf_pv(p->osd_bufs[bi], QNX_SCREEN_PROPERTY_POINTER,
                               &p->osd_ptrs[bi]) != 0 || !p->osd_ptrs[bi]) {
         fprintf(stderr, "qnx_swap_bench: OSD buffer[%d] POINTER failed errno=%d\n",
                 bi, errno);
         return false;
      }
      if (p->screen_get_buf_iv(p->osd_bufs[bi], QNX_SCREEN_PROPERTY_STRIDE,
                               &p->osd_strides[bi]) != 0 ||
          p->osd_strides[bi] < osd_w * 4) {
         fprintf(stderr, "qnx_swap_bench: OSD buffer[%d] STRIDE=%d invalid errno=%d\n",
                 bi, p->osd_strides[bi], errno);
         return false;
      }
   }

   {
      int rb_pipe = -1, rb_usage = 0, rb_fmt = 0, rb_transp = 0, rb_z = -1;
      int rb_sz[2] = { 0, 0 }, rb_pos[2] = { 0, 0 };

      (void)p->screen_get_iv(p->osd_win, QNX_SCREEN_PROPERTY_PIPELINE, &rb_pipe);
      (void)p->screen_get_iv(p->osd_win, QNX_SCREEN_PROPERTY_USAGE, &rb_usage);
      (void)p->screen_get_iv(p->osd_win, QNX_SCREEN_PROPERTY_FORMAT, &rb_fmt);
      (void)p->screen_get_iv(p->osd_win, QNX_SCREEN_PROPERTY_TRANSPARENCY, &rb_transp);
      (void)p->screen_get_iv(p->osd_win, QNX_SCREEN_PROPERTY_ZORDER, &rb_z);
      (void)p->screen_get_iv(p->osd_win, QNX_SCREEN_PROPERTY_SIZE, rb_sz);
      (void)p->screen_get_iv(p->osd_win, QNX_SCREEN_PROPERTY_POSITION, rb_pos);
      p->osd_assigned_pipeline = rb_pipe;

      fprintf(stderr,
              "qnx_swap_bench: osd_plane pipe=%d usage=0x%x fmt=%d transp=%d "
              "zorder=%d size=%dx%d pos=(%d,%d) bufs=%u stride=%d hz=%.2f\n",
              rb_pipe, (unsigned)rb_usage, rb_fmt, rb_transp, rb_z,
              rb_sz[0], rb_sz[1], rb_pos[0], rb_pos[1],
              p->osd_buf_count, p->osd_strides[0], o->osd_hz);
   }

   p->osd_active = true;
   return true;
}

static bool platform_init(struct platform *p, const struct options *o)
{
   static const char *const display_paths[] = {
      "/eso/lib/libdisplayinit.so",
      "/mnt/app/eso/lib/libdisplayinit.so",
      "libdisplayinit.so",
      NULL
   };
   const EGLint attribs_nods[] = {
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
      EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,
      EGL_RED_SIZE,        1,
      EGL_GREEN_SIZE,      1,
      EGL_BLUE_SIZE,       1,
      EGL_ALPHA_SIZE,      1,
      EGL_DEPTH_SIZE,      0,
      EGL_STENCIL_SIZE,    0,
      EGL_NONE
   };
   const EGLint attribs_fallback[] = {
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
      EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,
      EGL_RED_SIZE,        1,
      EGL_GREEN_SIZE,      1,
      EGL_BLUE_SIZE,       1,
      EGL_ALPHA_SIZE,      1,
      EGL_NONE
   };
   const EGLint ctx_attribs[] = {
      EGL_CONTEXT_CLIENT_VERSION, 2,
      EGL_NONE
   };
   EGLint major = 0, minor = 0, count = 0;
   EGLint cfg_id = 0, r = 0, g = 0, b = 0, a = 0;
   EGLint surf_w = 0, surf_h = 0;

   memset(p, 0, sizeof(*p));
   p->egl_display = EGL_NO_DISPLAY;
   p->egl_context = EGL_NO_CONTEXT;
   p->egl_surface = EGL_NO_SURFACE;
   p->actual_buffers = -1;
   p->assigned_pipeline = -1;
   p->osd_assigned_pipeline = -1;

   if (!getenv("GRAPHICS_ROOT"))
      setenv("GRAPHICS_ROOT", "/proc/boot/", 0);
   if (!getenv("IPL_CONFIG_DIR"))
      setenv("IPL_CONFIG_DIR", "/etc/eso/production", 0);
   unsetenv("EGL_PLATFORM");

   if (!eglBindAPI(EGL_OPENGL_ES_API)) {
      fprintf(stderr, "qnx_swap_bench: eglBindAPI failed: 0x%x\n",
              (unsigned)eglGetError());
      return false;
   }

   /* Strict qnx_ctx.c order: bring EGL display/config up BEFORE window init. */
   p->egl_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (p->egl_display == EGL_NO_DISPLAY ||
       !eglInitialize(p->egl_display, &major, &minor)) {
      fprintf(stderr, "qnx_swap_bench: eglGetDisplay/eglInitialize failed: 0x%x\n",
              (unsigned)eglGetError());
      goto fail;
   }
   if (!eglChooseConfig(p->egl_display, attribs_nods, &p->egl_config, 1, &count) ||
       count < 1) {
      if (!eglChooseConfig(p->egl_display, attribs_fallback, &p->egl_config, 1,
                           &count) || count < 1) {
         fprintf(stderr, "qnx_swap_bench: eglChooseConfig failed: 0x%x\n",
                 (unsigned)eglGetError());
         goto fail;
      }
   }

   eglGetConfigAttrib(p->egl_display, p->egl_config, EGL_CONFIG_ID, &cfg_id);
   eglGetConfigAttrib(p->egl_display, p->egl_config, EGL_RED_SIZE, &r);
   eglGetConfigAttrib(p->egl_display, p->egl_config, EGL_GREEN_SIZE, &g);
   eglGetConfigAttrib(p->egl_display, p->egl_config, EGL_BLUE_SIZE, &b);
   eglGetConfigAttrib(p->egl_display, p->egl_config, EGL_ALPHA_SIZE, &a);
   fprintf(stderr, "qnx_swap_bench: EGL %d.%d config=%d rgba=%d/%d/%d/%d\n",
           (int)major, (int)minor, (int)cfg_id, (int)r, (int)g, (int)b, (int)a);

   if (o->window_mode == WIN_MODE_DISPLAYINIT) {
      display_init_fn display_init;
      display_create_window_fn create_window;
      display_create_window_nbuffers_fn create_window_nbuffers;
      display_get_resolution_fn get_resolution;
      int res_w = 0, res_h = 0;
      int dcw_ret = 0;

      p->display_lib = dlopen_first(display_paths);
      if (!p->display_lib) {
         fprintf(stderr, "qnx_swap_bench: dlopen(libdisplayinit.so) failed: %s\n",
                 dlerror());
         goto fail;
      }
      display_init = (display_init_fn)dlsym(p->display_lib, "display_init");
      create_window = (display_create_window_fn)dlsym(p->display_lib,
            "display_create_window");
      create_window_nbuffers = (display_create_window_nbuffers_fn)dlsym(
            p->display_lib, "display_create_window_nbuffers");
      get_resolution = (display_get_resolution_fn)dlsym(p->display_lib,
            "display_get_resolution");
      if (!display_init || (!create_window && !create_window_nbuffers)) {
         fprintf(stderr, "qnx_swap_bench: libdisplayinit symbols missing\n");
         goto fail;
      }

      display_init(0, 0);
      if (get_resolution && get_resolution(&res_w, &res_h) == 0 &&
          res_w > 0 && res_h > 0)
         fprintf(stderr, "qnx_swap_bench: native display resolution=%dx%d\n",
                 res_w, res_h);

      if (create_window_nbuffers)
         dcw_ret = create_window_nbuffers(p->egl_display, p->egl_config,
               (int)o->width, (int)o->height, o->displayable, o->buffers,
               &p->native_window, &p->kd_window);
      else
         dcw_ret = create_window(p->egl_display, p->egl_config,
               (int)o->width, (int)o->height, o->displayable,
               &p->native_window, &p->kd_window);

      fprintf(stderr, "qnx_swap_bench: display_create_window%s req=%ux%u "
              "disp=%d buf=%d ret=%d win=%p kd=%d\n",
              create_window_nbuffers ? "_nbuffers" : "",
              o->width, o->height, o->displayable, o->buffers, dcw_ret,
              (void *)p->native_window, p->kd_window);
      if (p->native_window == 0) {
         fprintf(stderr, "qnx_swap_bench: native_window is NULL\n");
         goto fail;
      }

      /* Route display 0 -> context BEFORE eglCreateContext / eglCreateWindowSurface. */
      if (o->route) {
         if (!qnx_route_context(p, o)) {
            fprintf(stderr, "qnx_swap_bench: context routing failed\n");
            goto fail;
         }
      }

      qnx_init_screen_vsync(p);
      if (!qnx_configure_screen_buffers(p, o->buffers))
         goto fail;
      qnx_set_native_swap_interval(p, 0);
   } else {
      if (!platform_init_mdp4(p, o))
         goto fail;
   }

   p->egl_context = eglCreateContext(p->egl_display, p->egl_config,
         EGL_NO_CONTEXT, ctx_attribs);
   if (p->egl_context == EGL_NO_CONTEXT) {
      fprintf(stderr, "qnx_swap_bench: eglCreateContext failed: 0x%x\n",
              (unsigned)eglGetError());
      goto fail;
   }

   p->egl_surface = eglCreateWindowSurface(p->egl_display, p->egl_config,
         p->native_window, NULL);
   if (p->egl_surface == EGL_NO_SURFACE ||
       !eglMakeCurrent(p->egl_display, p->egl_surface, p->egl_surface,
                       p->egl_context)) {
      fprintf(stderr, "qnx_swap_bench: EGL surface/MakeCurrent failed: 0x%x\n",
              (unsigned)eglGetError());
      goto fail;
   }

   qnx_set_swap_behavior_destroyed(p);

   eglQuerySurface(p->egl_display, p->egl_surface, EGL_WIDTH, &surf_w);
   eglQuerySurface(p->egl_display, p->egl_surface, EGL_HEIGHT, &surf_h);
   p->width = (surf_w > 0) ? (unsigned)surf_w : o->width;
   p->height = (surf_h > 0) ? (unsigned)surf_h : o->height;

   if (o->osd_plane && !platform_init_osd(p, o))
      goto fail;

   fprintf(stderr, "qnx_swap_bench: surface=%ux%u buffers=%d EGL='%s' GL='%s'\n",
           p->width, p->height, p->actual_buffers,
           eglQueryString(p->egl_display, EGL_VENDOR) ?
              eglQueryString(p->egl_display, EGL_VENDOR) : "?",
           glGetString(GL_RENDERER) ?
              (const char *)glGetString(GL_RENDERER) : "?");
   return true;

fail:
   platform_destroy(p);
   return false;
}

static bool qnx_wait_screen_vsync_guarded(struct platform *p,
                                          unsigned *timeouts_out)
{
   int eintr_retries = 0;

   if (!p->screen_vsync_capable)
      return false;

   for (;;) {
      _Uint64t timeout_ns = (_Uint64t)VSYNC_TIMEOUT_NS;

      if (g_stop)
         return false;

      if (TimerTimeout(CLOCK_MONOTONIC,
                       _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                       NULL, &timeout_ns, NULL) != 0) {
         int err = errno;
         if (err == EINTR && !g_stop && ++eintr_retries <= 3)
            continue;
         fprintf(stderr, "qnx_swap_bench: TimerTimeout failed errno=%d\n", err);
         return false;
      }

      if (p->screen_wait_vsync(p->screen_display) == 0)
         return true;

      {
         int err = errno;
         if (err == EINTR) {
            if (g_stop)
               return false;
            if (++eintr_retries <= 3)
               continue;
            return false;
         }
         if (err == ETIMEDOUT) {
            (*timeouts_out)++;
            return true;
         }
         fprintf(stderr, "qnx_swap_bench: screen_wait_vsync failed errno=%d\n",
                 err);
         return false;
      }
   }
}

static GLuint compile_shader(GLenum type, const char *src)
{
   GLuint sh = glCreateShader(type);
   GLint ok = GL_FALSE;
   glShaderSource(sh, 1, &src, NULL);
   glCompileShader(sh);
   glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[1024];
      GLsizei n = 0;
      glGetShaderInfoLog(sh, sizeof(log), &n, log);
      fprintf(stderr, "qnx_swap_bench: shader compile error: %.*s\n",
              (int)n, log);
      glDeleteShader(sh);
      return 0;
   }
   return sh;
}

static GLuint link_program(const char *vs_src, const char *fs_src)
{
   GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
   GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
   GLuint prog = 0;
   GLint ok = GL_FALSE;
   if (!vs || !fs)
      goto fail;
   prog = glCreateProgram();
   glAttachShader(prog, vs);
   glAttachShader(prog, fs);
   glLinkProgram(prog);
   glGetProgramiv(prog, GL_LINK_STATUS, &ok);
   if (!ok) {
      char log[1024];
      GLsizei n = 0;
      glGetProgramInfoLog(prog, sizeof(log), &n, log);
      fprintf(stderr, "qnx_swap_bench: program link error: %.*s\n",
              (int)n, log);
      glDeleteProgram(prog);
      prog = 0;
   }
fail:
   if (vs) glDeleteShader(vs);
   if (fs) glDeleteShader(fs);
   return prog;
}

static void push_rect_verts(struct color_vert *dst, size_t *idx,
                            float x, float y, float w, float h)
{
   float x0 = x, y0 = y, x1 = x + w, y1 = y + h;
   size_t i = *idx;
   dst[i++] = (struct color_vert){ x0, y0 };
   dst[i++] = (struct color_vert){ x1, y0 };
   dst[i++] = (struct color_vert){ x0, y1 };
   dst[i++] = (struct color_vert){ x1, y0 };
   dst[i++] = (struct color_vert){ x1, y1 };
   dst[i++] = (struct color_vert){ x0, y1 };
   *idx = i;
}

static void push_bar_wrapped(struct color_vert *dst, size_t *idx,
                             float x, float y, float w, float h, float screen_w)
{
   float x_mod = fmodf(x, screen_w);
   if (x_mod < 0.0f)
      x_mod += screen_w;
   if (x_mod + w <= screen_w) {
      push_rect_verts(dst, idx, x_mod, y, w, h);
   } else {
      float first_w = screen_w - x_mod;
      push_rect_verts(dst, idx, x_mod, y, first_w, h);
      push_rect_verts(dst, idx, 0.0f, y, w - first_w, h);
   }
}

static void build_font_texture(struct renderer *r)
{
   /* 64 chars * 8 px stride = 512 x 8 RGBA texture, GL_NEAREST. */
   uint8_t pixels[8 * 512 * 4];
   memset(pixels, 0, sizeof(pixels));

   for (int ch = 0; ch < 64; ch++) {
      for (int row = 0; row < 7; row++) {
         uint8_t bits = g_font5x7[ch][row];
         for (int col = 0; col < 5; col++) {
            if (bits & (1U << (4 - col))) {
               int px = ch * 8 + col;
               int py = row;
               size_t off = ((size_t)py * 512U + (size_t)px) * 4U;
               pixels[off + 0] = 255;
               pixels[off + 1] = 255;
               pixels[off + 2] = 255;
               pixels[off + 3] = 255;
            }
         }
      }
   }

   glGenTextures(1, &r->font_tex);
   glBindTexture(GL_TEXTURE_2D, r->font_tex);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 512, 8, 0, GL_RGBA,
                GL_UNSIGNED_BYTE, pixels);
}

static bool renderer_init(struct renderer *r, unsigned w, unsigned h)
{
   static const char *vs_color =
      "attribute vec2 a_pos;\n"
      "uniform vec2 u_inv_half_vp;\n"
      "void main() {\n"
      "   gl_Position = vec4(a_pos.x * u_inv_half_vp.x - 1.0,\n"
      "                      1.0 + a_pos.y * u_inv_half_vp.y,\n"
      "                      0.0, 1.0);\n"
      "}\n";
   static const char *fs_color =
      "precision mediump float;\n"
      "uniform vec4 u_color;\n"
      "void main() {\n"
      "   gl_FragColor = u_color;\n"
      "}\n";
   static const char *vs_pass =
      "attribute vec2 a_pos;\n"
      "varying vec2 v_uv;\n"
      "void main() {\n"
      "   v_uv = a_pos * 0.5 + 0.5;\n"
      "   gl_Position = vec4(a_pos, 0.0, 1.0);\n"
      "}\n";
   static const char *fs_pass =
      "precision mediump float;\n"
      "varying vec2 v_uv;\n"
      "uniform float u_phase;\n"
      "void main() {\n"
      "   float w = 0.5 + 0.5 * sin(v_uv.x * 18.0 + u_phase) * cos(v_uv.y * 12.0 - u_phase);\n"
      "   gl_FragColor = vec4(0.02 * w, 0.015 * w, 0.025 * w, 0.06);\n"
      "}\n";
   static const char *vs_text =
      "attribute vec2 a_pos;\n"
      "attribute vec2 a_uv;\n"
      "varying vec2 v_uv;\n"
      "uniform vec2 u_inv_half_vp;\n"
      "void main() {\n"
      "   v_uv = a_uv;\n"
      "   gl_Position = vec4(a_pos.x * u_inv_half_vp.x - 1.0,\n"
      "                      1.0 + a_pos.y * u_inv_half_vp.y,\n"
      "                      0.0, 1.0);\n"
      "}\n";
   static const char *fs_text =
      "precision mediump float;\n"
      "varying vec2 v_uv;\n"
      "uniform sampler2D u_font;\n"
      "uniform vec4 u_color;\n"
      "void main() {\n"
      "   float a = texture2D(u_font, v_uv).a;\n"
      "   gl_FragColor = vec4(u_color.rgb, u_color.a * a);\n"
      "}\n";

   memset(r, 0, sizeof(*r));
   r->width = w;
   r->height = h;
   r->hud_scale = (w >= 900 && h >= 400) ? 3U : ((w >= 560) ? 2U : 1U);
   r->hud_bottom = 8.0f + (float)(2 * 7 + 4) * (float)r->hud_scale + 10.0f;
   r->band_split_y = (float)h * 0.72f;
   if (r->band_split_y < r->hud_bottom + 40.0f)
      r->band_split_y = r->hud_bottom + 40.0f;

   r->prog_color = link_program(vs_color, fs_color);
   r->prog_pass = link_program(vs_pass, fs_pass);
   r->prog_text = link_program(vs_text, fs_text);
   if (!r->prog_color || !r->prog_pass || !r->prog_text)
      return false;

   r->col_a_pos = glGetAttribLocation(r->prog_color, "a_pos");
   r->col_u_inv_half_vp = glGetUniformLocation(r->prog_color, "u_inv_half_vp");
   r->col_u_color = glGetUniformLocation(r->prog_color, "u_color");

   r->pass_a_pos = glGetAttribLocation(r->prog_pass, "a_pos");
   r->pass_u_phase = glGetUniformLocation(r->prog_pass, "u_phase");

   r->txt_a_pos = glGetAttribLocation(r->prog_text, "a_pos");
   r->txt_a_uv = glGetAttribLocation(r->prog_text, "a_uv");
   r->txt_u_inv_half_vp = glGetUniformLocation(r->prog_text, "u_inv_half_vp");
   r->txt_u_font = glGetUniformLocation(r->prog_text, "u_font");
   r->txt_u_color = glGetUniformLocation(r->prog_text, "u_color");

   build_font_texture(r);

   /* Build static vertical 64px grid + top/bottom tick caps + band divider. */
   unsigned num_cols = (w + 63U) / 64U;
   size_t max_rects = num_cols * 3U + 1U;
   struct color_vert *grid = (struct color_vert *)calloc(max_rects * 6U,
         sizeof(struct color_vert));
   if (!grid)
      return false;

   size_t idx = 0;
   for (unsigned gx = 0; gx < w; gx += 64U)
      push_rect_verts(grid, &idx, (float)gx, 0.0f, 1.5f, (float)h);
   push_rect_verts(grid, &idx, 0.0f, r->band_split_y - 1.0f, (float)w, 2.0f);
   r->grid_dim_verts = (GLsizei)idx;

   for (unsigned gx = 0; gx < w; gx += 64U) {
      push_rect_verts(grid, &idx, (float)gx, 0.0f, 3.0f, 14.0f);
      push_rect_verts(grid, &idx, (float)gx, (float)h - 14.0f, 3.0f, 14.0f);
   }
   r->grid_tick_verts = (GLsizei)idx - r->grid_dim_verts;

   glGenBuffers(1, &r->vbo_grid);
   glBindBuffer(GL_ARRAY_BUFFER, r->vbo_grid);
   glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(idx * sizeof(struct color_vert)),
                grid, GL_STATIC_DRAW);
   free(grid);

   static const struct color_vert full_quad[6] = {
      { -1.0f, -1.0f }, {  1.0f, -1.0f }, { -1.0f,  1.0f },
      {  1.0f, -1.0f }, {  1.0f,  1.0f }, { -1.0f,  1.0f }
   };
   glGenBuffers(1, &r->vbo_quad);
   glBindBuffer(GL_ARRAY_BUFFER, r->vbo_quad);
   glBufferData(GL_ARRAY_BUFFER, sizeof(full_quad), full_quad, GL_STATIC_DRAW);

   glGenBuffers(1, &r->vbo_dyn);
   glGenBuffers(1, &r->vbo_text);
   glBindBuffer(GL_ARRAY_BUFFER, 0);

   glViewport(0, 0, (GLsizei)w, (GLsizei)h);
   glDisable(GL_DEPTH_TEST);
   glDisable(GL_CULL_FACE);
   glEnable(GL_BLEND);
   glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
   return glGetError() == GL_NO_ERROR;
}

static void renderer_destroy(struct renderer *r)
{
   if (r->vbo_grid) glDeleteBuffers(1, &r->vbo_grid);
   if (r->vbo_quad) glDeleteBuffers(1, &r->vbo_quad);
   if (r->vbo_dyn) glDeleteBuffers(1, &r->vbo_dyn);
   if (r->vbo_text) glDeleteBuffers(1, &r->vbo_text);
   if (r->font_tex) glDeleteTextures(1, &r->font_tex);
   if (r->prog_color) glDeleteProgram(r->prog_color);
   if (r->prog_pass) glDeleteProgram(r->prog_pass);
   if (r->prog_text) glDeleteProgram(r->prog_text);
   memset(r, 0, sizeof(*r));
}

static size_t append_text_quads(struct text_vert *dst, size_t max_chars,
                                float x, float y, float scale, const char *str)
{
   size_t count = 0;
   float adv = 6.0f * scale;
   float cw = 5.0f * scale;
   float ch_h = 7.0f * scale;

   for (const char *p = str; *p && count < max_chars; p++) {
      unsigned char c = (unsigned char)*p;
      if (c >= 'a' && c <= 'z')
         c = (unsigned char)(c - ('a' - 'A'));
      if (c < 0x20 || c > 0x5F)
         c = '?';
      int glyph = (int)(c - 0x20);
      float u0 = ((float)glyph * 8.0f) / 512.0f;
      float u1 = ((float)glyph * 8.0f + 5.0f) / 512.0f;
      float v0 = 0.0f;
      float v1 = 7.0f / 8.0f;
      float x0 = x + (float)count * adv;
      float x1 = x0 + cw;
      float y0 = y;
      float y1 = y0 + ch_h;

      size_t base = count * 6U;
      dst[base + 0] = (struct text_vert){ x0, y0, u0, v0 };
      dst[base + 1] = (struct text_vert){ x1, y0, u1, v0 };
      dst[base + 2] = (struct text_vert){ x0, y1, u0, v1 };
      dst[base + 3] = (struct text_vert){ x1, y0, u1, v0 };
      dst[base + 4] = (struct text_vert){ x1, y1, u1, v1 };
      dst[base + 5] = (struct text_vert){ x0, y1, u0, v1 };
      count++;
   }
   return count;
}

static void render_overlay(struct renderer *r, const struct mode_spec *m,
                           const struct options *o, uint64_t frame,
                           double t_sec, double rolling_fps, double last_swap_ms)
{
   float inv_half_x = 2.0f / (float)r->width;
   float inv_half_y = -2.0f / (float)r->height;

   /* Static 64px vertical grid + tick marks */
   glUseProgram(r->prog_color);
   glUniform2f(r->col_u_inv_half_vp, inv_half_x, inv_half_y);
   glBindBuffer(GL_ARRAY_BUFFER, r->vbo_grid);
   glEnableVertexAttribArray((GLuint)r->col_a_pos);
   glVertexAttribPointer((GLuint)r->col_a_pos, 2, GL_FLOAT, GL_FALSE,
                         sizeof(struct color_vert), (const void *)0);
   glUniform4f(r->col_u_color, 0.45f, 0.55f, 0.65f, 0.40f);
   glDrawArrays(GL_TRIANGLES, 0, r->grid_dim_verts);
   glUniform4f(r->col_u_color, 0.80f, 0.90f, 1.00f, 0.85f);
   glDrawArrays(GL_TRIANGLES, r->grid_dim_verts, r->grid_tick_verts);

   /* Dynamic geometry: HUD backing box, primary bar, secondary bar, 4 corners */
   float s = (float)r->hud_scale;
   float hud_x = (r->width >= 160) ? 36.0f : 4.0f;
   float hud_y = 6.0f;
   float line_h = 7.0f * s;
   float line_gap = 4.0f * s;

   char line1[64], line2[64];
   snprintf(line1, sizeof(line1), "MODE:%-12s FPS:%5.1f",
            m->upper_name, rolling_fps);
   snprintf(line2, sizeof(line2), "FRM:%06llu SWAP:%6.2f MS",
            (unsigned long long)frame, last_swap_ms);

   size_t max_len = strlen(line1);
   size_t len2 = strlen(line2);
   if (len2 > max_len)
      max_len = len2;
   float box_w = (float)max_len * 6.0f * s + 12.0f;
   float box_h = line_h * 2.0f + line_gap + 10.0f;

   /* Max quads in dyn: 1 HUD box + 2 primary wrap + 2 secondary wrap + 4 corners = 9 */
   struct color_vert dyn_verts[9 * 6];
   size_t d_idx = 0;

   /* [0] HUD backing box */
   push_rect_verts(dyn_verts, &d_idx, hud_x - 6.0f, hud_y - 4.0f, box_w, box_h);

   /* [1..] Primary sweeping vertical bar */
   double primary_x = o->time_based
         ? fmod(t_sec * 512.0, (double)r->width)
         : (double)((frame * UINT64_C(16)) % (uint64_t)r->width);
   float bar1_y0 = r->hud_bottom;
   float bar1_h = (r->band_split_y - 6.0f) - bar1_y0;
   if (bar1_h < 20.0f) bar1_h = 20.0f;
   size_t pri_start = d_idx;
   push_bar_wrapped(dyn_verts, &d_idx, (float)primary_x, bar1_y0, 12.0f, bar1_h,
                    (float)r->width);
   size_t pri_count = d_idx - pri_start;

   /* Secondary time-based 512 px/sec reference bar underneath */
   double ref_x = fmod(t_sec * 512.0, (double)r->width);
   float bar2_y0 = r->band_split_y + 6.0f;
   float bar2_h = ((float)r->height - 28.0f) - bar2_y0;
   if (bar2_h < 16.0f) bar2_h = 16.0f;
   size_t sec_start = d_idx;
   push_bar_wrapped(dyn_verts, &d_idx, (float)ref_x, bar2_y0, 12.0f, bar2_h,
                    (float)r->width);
   size_t sec_count = d_idx - sec_start;

   /* 4 corner alternating frame-parity flash blocks */
   float c_sz = (r->width >= 200 && r->height >= 160) ? 24.0f : 12.0f;
   float c_pad = 4.0f;
   size_t cor_start = d_idx;
   push_rect_verts(dyn_verts, &d_idx, c_pad, c_pad, c_sz, c_sz);
   push_rect_verts(dyn_verts, &d_idx, (float)r->width - c_pad - c_sz, c_pad, c_sz, c_sz);
   push_rect_verts(dyn_verts, &d_idx, c_pad, (float)r->height - c_pad - c_sz, c_sz, c_sz);
   push_rect_verts(dyn_verts, &d_idx, (float)r->width - c_pad - c_sz,
                   (float)r->height - c_pad - c_sz, c_sz, c_sz);
   size_t cor_count = d_idx - cor_start;

   glBindBuffer(GL_ARRAY_BUFFER, r->vbo_dyn);
   glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(d_idx * sizeof(struct color_vert)),
                dyn_verts, GL_DYNAMIC_DRAW);
   glVertexAttribPointer((GLuint)r->col_a_pos, 2, GL_FLOAT, GL_FALSE,
                         sizeof(struct color_vert), (const void *)0);

   glUniform4f(r->col_u_color, 0.0f, 0.0f, 0.0f, 0.72f);
   glDrawArrays(GL_TRIANGLES, 0, 6);

   glUniform4f(r->col_u_color, 1.0f, 1.0f, 1.0f, 1.0f);
   glDrawArrays(GL_TRIANGLES, (GLint)pri_start, (GLsizei)pri_count);

   glUniform4f(r->col_u_color, 1.0f, 0.85f, 0.12f, 1.0f);
   glDrawArrays(GL_TRIANGLES, (GLint)sec_start, (GLsizei)sec_count);

   if ((frame & 1U) == 0U)
      glUniform4f(r->col_u_color, 1.0f, 1.0f, 1.0f, 1.0f);
   else
      glUniform4f(r->col_u_color, 1.0f, 0.0f, 1.0f, 1.0f);
   glDrawArrays(GL_TRIANGLES, (GLint)cor_start, (GLsizei)cor_count);

   glDisableVertexAttribArray((GLuint)r->col_a_pos);

   /* 5x7 bitmap HUD text */
   struct text_vert txt_verts[128 * 6];
   size_t n1 = append_text_quads(txt_verts, 64, hud_x, hud_y, s, line1);
   size_t n2 = append_text_quads(txt_verts + n1 * 6U, 64, hud_x,
                                 hud_y + line_h + line_gap, s, line2);
   size_t total_chars = n1 + n2;

   glUseProgram(r->prog_text);
   glUniform2f(r->txt_u_inv_half_vp, inv_half_x, inv_half_y);
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_2D, r->font_tex);
   glUniform1i(r->txt_u_font, 0);

   glBindBuffer(GL_ARRAY_BUFFER, r->vbo_text);
   glBufferData(GL_ARRAY_BUFFER,
                (GLsizeiptr)(total_chars * 6U * sizeof(struct text_vert)),
                txt_verts, GL_DYNAMIC_DRAW);
   glEnableVertexAttribArray((GLuint)r->txt_a_pos);
   glEnableVertexAttribArray((GLuint)r->txt_a_uv);
   glVertexAttribPointer((GLuint)r->txt_a_pos, 2, GL_FLOAT, GL_FALSE,
                         sizeof(struct text_vert), (const void *)0);
   glVertexAttribPointer((GLuint)r->txt_a_uv, 2, GL_FLOAT, GL_FALSE,
                         sizeof(struct text_vert),
                         (const void *)(2U * sizeof(float)));

   glUniform4f(r->txt_u_color, 0.95f, 1.0f, 0.95f, 1.0f);
   glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(n1 * 6U));
   glUniform4f(r->txt_u_color, 1.0f, 0.92f, 0.35f, 1.0f);
   glDrawArrays(GL_TRIANGLES, (GLint)(n1 * 6U), (GLsizei)(n2 * 6U));

   glDisableVertexAttribArray((GLuint)r->txt_a_pos);
   glDisableVertexAttribArray((GLuint)r->txt_a_uv);
   glBindBuffer(GL_ARRAY_BUFFER, 0);
}

static void render_frame(struct renderer *r, const struct mode_spec *m,
                         const struct options *o, uint64_t frame,
                         double t_sec, double rolling_fps, double last_swap_ms)
{
   glClearColor(m->bg[0], m->bg[1], m->bg[2], 1.0f);
   glClear(GL_COLOR_BUFFER_BIT);

   /* Optional extra full-screen GPU load passes before bars/HUD */
   if (o->gpu_passes > 1) {
      glUseProgram(r->prog_pass);
      glBindBuffer(GL_ARRAY_BUFFER, r->vbo_quad);
      glEnableVertexAttribArray((GLuint)r->pass_a_pos);
      glVertexAttribPointer((GLuint)r->pass_a_pos, 2, GL_FLOAT, GL_FALSE,
                            sizeof(struct color_vert), (const void *)0);
      for (unsigned p = 1; p < o->gpu_passes; p++) {
         glUniform1f(r->pass_u_phase, (float)(t_sec * 3.0 + (double)p * 0.7));
         glDrawArrays(GL_TRIANGLES, 0, 6);
      }
      glDisableVertexAttribArray((GLuint)r->pass_a_pos);
   }

   render_overlay(r, m, o, frame, t_sec, rolling_fps, last_swap_ms);
}

struct stress_vert {
   float x;
   float y;
   float z;
   float u;
   float v;
};

struct stress_state {
   bool active;
   unsigned num_slots;
   GLuint fbo;
   GLuint fbo_tex;
   GLuint depth_rbo;
   bool has_stencil;

   GLuint prog_stress;
   GLint st_a_pos;
   GLint st_a_uv;
   GLint st_u_z_bias;
   GLint st_u_uv_shift;
   GLint st_u_tex0;
   GLint st_u_tex1;
   GLint st_u_phase;

   GLuint prog_blit;
   GLint bl_a_pos;
   GLint bl_u_tex;

   GLuint *textures;
   GLuint *vbos;
   uint8_t *tex_upload_buf;
   struct stress_vert *vbo_template;
   GLsizei vbo_vert_count;
   GLsizeiptr vbo_bytes;
   unsigned long long churns;
};

static void stress_destroy(struct stress_state *s)
{
   if (s->textures) {
      for (unsigned i = 0; i < s->num_slots; i++) {
         if (s->textures[i])
            glDeleteTextures(1, &s->textures[i]);
      }
      free(s->textures);
   }
   if (s->vbos) {
      for (unsigned i = 0; i < s->num_slots; i++) {
         if (s->vbos[i])
            glDeleteBuffers(1, &s->vbos[i]);
      }
      free(s->vbos);
   }
   if (s->fbo) glDeleteFramebuffers(1, &s->fbo);
   if (s->fbo_tex) glDeleteTextures(1, &s->fbo_tex);
   if (s->depth_rbo) glDeleteRenderbuffers(1, &s->depth_rbo);
   if (s->prog_stress) glDeleteProgram(s->prog_stress);
   if (s->prog_blit) glDeleteProgram(s->prog_blit);
   free(s->tex_upload_buf);
   free(s->vbo_template);
   memset(s, 0, sizeof(*s));
}

static bool stress_init(struct stress_state *s, const struct renderer *r,
                        const struct options *o)
{
   static const char *vs_stress =
      "attribute vec3 a_pos;\n"
      "attribute vec2 a_uv;\n"
      "uniform float u_z_bias;\n"
      "uniform vec2 u_uv_shift;\n"
      "varying vec2 v_uv0;\n"
      "varying vec2 v_uv1;\n"
      "void main() {\n"
      "   v_uv0 = a_uv + u_uv_shift;\n"
      "   v_uv1 = a_uv * 1.37 - u_uv_shift.yx;\n"
      "   gl_Position = vec4(a_pos.xy, clamp(a_pos.z + u_z_bias, -0.95, 0.95), 1.0);\n"
      "}\n";
   static const char *fs_stress =
      "precision mediump float;\n"
      "varying vec2 v_uv0;\n"
      "varying vec2 v_uv1;\n"
      "uniform sampler2D u_tex0;\n"
      "uniform sampler2D u_tex1;\n"
      "uniform float u_phase;\n"
      "void main() {\n"
      "   vec4 t0 = texture2D(u_tex0, v_uv0);\n"
      "   vec4 t1 = texture2D(u_tex1, v_uv1);\n"
      "   vec2 p = v_uv0 * 6.2831853 + vec2(u_phase, -u_phase * 0.7);\n"
      "   float sw = sin(p.x + t0.r * 3.14159) * cos(p.y - t1.g * 3.14159);\n"
      "   float dp = dot(t0.rgb, t1.gbr);\n"
      "   vec3 col = mix(t0.rgb, t1.rgb, 0.5 + 0.5 * sw);\n"
      "   vec3 alt = vec3(dp * 0.35, 0.5 + 0.5 * cos(u_phase + dp),\n"
      "                   0.5 + 0.5 * sin(u_phase - dp));\n"
      "   col = mix(col, alt, 0.35);\n"
      "   gl_FragColor = vec4(col, 0.30);\n"
      "}\n";
   static const char *vs_blit =
      "attribute vec2 a_pos;\n"
      "varying vec2 v_uv;\n"
      "void main() {\n"
      "   v_uv = a_pos * 0.5 + 0.5;\n"
      "   gl_Position = vec4(a_pos, 0.0, 1.0);\n"
      "}\n";
   static const char *fs_blit =
      "precision mediump float;\n"
      "varying vec2 v_uv;\n"
      "uniform sampler2D u_tex;\n"
      "void main() {\n"
      "   gl_FragColor = vec4(texture2D(u_tex, v_uv).rgb * 0.50, 1.0);\n"
      "}\n";

   memset(s, 0, sizeof(*s));
   s->num_slots = o->stress_mb;

   s->prog_stress = link_program(vs_stress, fs_stress);
   s->prog_blit = link_program(vs_blit, fs_blit);
   if (!s->prog_stress || !s->prog_blit)
      goto fail;

   s->st_a_pos = glGetAttribLocation(s->prog_stress, "a_pos");
   s->st_a_uv = glGetAttribLocation(s->prog_stress, "a_uv");
   s->st_u_z_bias = glGetUniformLocation(s->prog_stress, "u_z_bias");
   s->st_u_uv_shift = glGetUniformLocation(s->prog_stress, "u_uv_shift");
   s->st_u_tex0 = glGetUniformLocation(s->prog_stress, "u_tex0");
   s->st_u_tex1 = glGetUniformLocation(s->prog_stress, "u_tex1");
   s->st_u_phase = glGetUniformLocation(s->prog_stress, "u_phase");

   s->bl_a_pos = glGetAttribLocation(s->prog_blit, "a_pos");
   s->bl_u_tex = glGetUniformLocation(s->prog_blit, "u_tex");

   /* Offscreen FBO matching hw_render_fbo (RGBA + D24S8 fallback to D16). */
   glGenTextures(1, &s->fbo_tex);
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_2D, s->fbo_tex);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)r->width, (GLsizei)r->height,
                0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);

   glGenFramebuffers(1, &s->fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                          GL_TEXTURE_2D, s->fbo_tex, 0);

   glGenRenderbuffers(1, &s->depth_rbo);
   glBindRenderbuffer(GL_RENDERBUFFER, s->depth_rbo);

   while (glGetError() != GL_NO_ERROR) {}
   s->has_stencil = false;
   glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8_OES,
                         (GLsizei)r->width, (GLsizei)r->height);
   if (glGetError() == GL_NO_ERROR) {
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                GL_RENDERBUFFER, s->depth_rbo);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT,
                                GL_RENDERBUFFER, s->depth_rbo);
      if (glGetError() == GL_NO_ERROR &&
          glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
         s->has_stencil = true;
      } else {
         glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT,
                                   GL_RENDERBUFFER, 0);
         glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                   GL_RENDERBUFFER, 0);
         while (glGetError() != GL_NO_ERROR) {}
      }
   }

   if (!s->has_stencil) {
      glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16,
                            (GLsizei)r->width, (GLsizei)r->height);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                GL_RENDERBUFFER, s->depth_rbo);
   }

   GLenum fb_status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glBindRenderbuffer(GL_RENDERBUFFER, 0);
   if (fb_status != GL_FRAMEBUFFER_COMPLETE) {
      fprintf(stderr, "qnx_swap_bench: stress FBO incomplete: 0x%x\n",
              (unsigned)fb_status);
      goto fail;
   }

   /* Build reusable 4x4 tiled quad VBO template (~1.9 KiB). */
   s->vbo_vert_count = 16 * 6;
   s->vbo_bytes = (GLsizeiptr)((size_t)s->vbo_vert_count * sizeof(struct stress_vert));
   s->vbo_template = (struct stress_vert *)malloc((size_t)s->vbo_bytes);
   if (!s->vbo_template)
      goto fail;

   size_t vi = 0;
   for (unsigned ty = 0; ty < 4U; ty++) {
      for (unsigned tx = 0; tx < 4U; tx++) {
         float x0 = -1.0f + 0.5f * (float)tx;
         float x1 = x0 + 0.5f;
         float y0 = -1.0f + 0.5f * (float)ty;
         float y1 = y0 + 0.5f;
         float z = 0.04f * (float)((tx + ty * 4U) % 8U) - 0.14f;
         float u0 = 0.25f * (float)tx;
         float u1 = u0 + 0.25f;
         float v0 = 0.25f * (float)ty;
         float v1 = v0 + 0.25f;

         s->vbo_template[vi++] = (struct stress_vert){ x0, y0, z, u0, v0 };
         s->vbo_template[vi++] = (struct stress_vert){ x1, y0, z, u1, v0 };
         s->vbo_template[vi++] = (struct stress_vert){ x0, y1, z, u0, v1 };
         s->vbo_template[vi++] = (struct stress_vert){ x1, y0, z, u1, v0 };
         s->vbo_template[vi++] = (struct stress_vert){ x1, y1, z, u1, v1 };
         s->vbo_template[vi++] = (struct stress_vert){ x0, y1, z, u0, v1 };
      }
   }

   /* Reusable 1 MiB (512x512 RGBA8) texture staging pattern. */
   const size_t tex_bytes = 512U * 512U * 4U;
   s->tex_upload_buf = (uint8_t *)malloc(tex_bytes);
   s->textures = (GLuint *)calloc(s->num_slots, sizeof(GLuint));
   s->vbos = (GLuint *)calloc(s->num_slots, sizeof(GLuint));
   if (!s->tex_upload_buf || !s->textures || !s->vbos)
      goto fail;

   uint32_t *px32 = (uint32_t *)s->tex_upload_buf;
   for (unsigned y = 0; y < 512U; y++) {
      for (unsigned x = 0; x < 512U; x++) {
         uint8_t cr = (uint8_t)((x ^ (y * 3U)) & 0xffU);
         uint8_t cg = (uint8_t)(((x * 2U + y) ^ 0x5aU) & 0xffU);
         uint8_t cb = (uint8_t)((((x >> 4) ^ (y >> 4)) & 1U) ? 0xd0U : 0x30U);
         px32[y * 512U + x] = ((uint32_t)0xffU << 24) |
                              ((uint32_t)cb << 16) |
                              ((uint32_t)cg << 8) |
                              (uint32_t)cr;
      }
   }

   glGenTextures((GLsizei)s->num_slots, s->textures);
   glGenBuffers((GLsizei)s->num_slots, s->vbos);

   for (unsigned i = 0; i < s->num_slots; i++) {
      /* Patch first row per slot so every 1 MiB texture has distinct contents. */
      uint32_t tag = (uint32_t)(i * 0x01010101U) | 0xff000000U;
      for (unsigned x = 0; x < 512U; x++)
         px32[x] = tag ^ (x * 0x00020408U);

      glBindTexture(GL_TEXTURE_2D, s->textures[i]);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 512, 512, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, s->tex_upload_buf);

      glBindBuffer(GL_ARRAY_BUFFER, s->vbos[i]);
      glBufferData(GL_ARRAY_BUFFER, s->vbo_bytes, s->vbo_template,
                   GL_STATIC_DRAW);
   }
   glBindTexture(GL_TEXTURE_2D, 0);
   glBindBuffer(GL_ARRAY_BUFFER, 0);

   GLenum err = glGetError();
   if (err != GL_NO_ERROR) {
      fprintf(stderr, "qnx_swap_bench: stress_init GL error 0x%x\n",
              (unsigned)err);
      goto fail;
   }

   fprintf(stderr, "qnx_swap_bench: stress init fbo=%ux%u depth=%s tex=%uMB churn_every=%u\n",
           r->width, r->height,
           s->has_stencil ? "D24S8" : "D16",
           s->num_slots, o->stress_churn_every);
   s->active = true;
   return true;

fail:
   stress_destroy(s);
   return false;
}

static void stress_render_frame(struct stress_state *s, struct renderer *r,
                                const struct mode_spec *m,
                                const struct options *o, unsigned passes,
                                uint64_t frame, double t_sec,
                                double rolling_fps, double last_swap_ms)
{
   if (o->stress_churn_every > 0U && frame > 0U &&
       (frame % (uint64_t)o->stress_churn_every) == 0U) {
      size_t slot = (size_t)(s->churns % (unsigned long long)s->num_slots);

      glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_2D, 0);
      glDeleteTextures(1, &s->textures[slot]);
      glGenTextures(1, &s->textures[slot]);
      glBindTexture(GL_TEXTURE_2D, s->textures[slot]);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 512, 512, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, s->tex_upload_buf);

      glBindBuffer(GL_ARRAY_BUFFER, 0);
      glDeleteBuffers(1, &s->vbos[slot]);
      glGenBuffers(1, &s->vbos[slot]);
      glBindBuffer(GL_ARRAY_BUFFER, s->vbos[slot]);
      glBufferData(GL_ARRAY_BUFFER, s->vbo_bytes, s->vbo_template,
                   GL_STATIC_DRAW);
      glBindBuffer(GL_ARRAY_BUFFER, 0);
      s->churns++;
   }

   glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
   glViewport(0, 0, (GLsizei)r->width, (GLsizei)r->height);
   glClearColor(m->bg[0], m->bg[1], m->bg[2], 1.0f);
   glClearDepthf(1.0f);
   glClearStencil(0);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT |
           (s->has_stencil ? GL_STENCIL_BUFFER_BIT : 0));

   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_LEQUAL);
   glDepthMask(GL_TRUE);
   if (s->has_stencil) {
      glEnable(GL_STENCIL_TEST);
      glStencilMask(0xff);
      glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
   }
   glEnable(GL_BLEND);
   glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

   glUseProgram(s->prog_stress);
   glUniform1i(s->st_u_tex0, 0);
   glUniform1i(s->st_u_tex1, 1);
   glEnableVertexAttribArray((GLuint)s->st_a_pos);
   glEnableVertexAttribArray((GLuint)s->st_a_uv);

   for (unsigned p = 0; p < passes; p++) {
      size_t idx0 = (size_t)((frame * (uint64_t)passes + p) % s->num_slots);
      size_t idx1 = (idx0 + (size_t)(s->num_slots / 2U) + 1U) % s->num_slots;
      float z_bias = 0.7f - 1.4f * ((float)p / (float)(passes > 1U ? passes - 1U : 1U));
      float phase = (float)(t_sec * 2.5 + (double)p * 0.43);
      float shift_x = fmodf((float)(t_sec * 0.17 + (double)p * 0.11), 1.0f);
      float shift_y = fmodf((float)(t_sec * 0.13 + (double)p * 0.07), 1.0f);

      if (s->has_stencil)
         glStencilFunc(GL_ALWAYS, (GLint)((p + 1U) & 0xffU), 0xffU);

      glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_2D, s->textures[idx0]);
      glActiveTexture(GL_TEXTURE1);
      glBindTexture(GL_TEXTURE_2D, s->textures[idx1]);

      glBindBuffer(GL_ARRAY_BUFFER, s->vbos[idx0]);
      glVertexAttribPointer((GLuint)s->st_a_pos, 3, GL_FLOAT, GL_FALSE,
                            sizeof(struct stress_vert), (const void *)0);
      glVertexAttribPointer((GLuint)s->st_a_uv, 2, GL_FLOAT, GL_FALSE,
                            sizeof(struct stress_vert),
                            (const void *)(3U * sizeof(float)));

      glUniform1f(s->st_u_z_bias, z_bias);
      glUniform2f(s->st_u_uv_shift, shift_x, shift_y);
      glUniform1f(s->st_u_phase, phase);
      glDrawArrays(GL_TRIANGLES, 0, s->vbo_vert_count);
   }

   glDisableVertexAttribArray((GLuint)s->st_a_pos);
   glDisableVertexAttribArray((GLuint)s->st_a_uv);
   glActiveTexture(GL_TEXTURE1);
   glBindTexture(GL_TEXTURE_2D, 0);
   glActiveTexture(GL_TEXTURE0);

   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glDisable(GL_DEPTH_TEST);
   glDisable(GL_STENCIL_TEST);
   glDisable(GL_BLEND);
   glViewport(0, 0, (GLsizei)r->width, (GLsizei)r->height);

   glUseProgram(s->prog_blit);
   glBindTexture(GL_TEXTURE_2D, s->fbo_tex);
   glUniform1i(s->bl_u_tex, 0);
   glBindBuffer(GL_ARRAY_BUFFER, r->vbo_quad);
   glEnableVertexAttribArray((GLuint)s->bl_a_pos);
   glVertexAttribPointer((GLuint)s->bl_a_pos, 2, GL_FLOAT, GL_FALSE,
                         sizeof(struct color_vert), (const void *)0);
   glDrawArrays(GL_TRIANGLES, 0, 6);
   glDisableVertexAttribArray((GLuint)s->bl_a_pos);

   glEnable(GL_BLEND);
   glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
   render_overlay(r, m, o, frame, t_sec, rolling_fps, last_swap_ms);
}

static bool sample_push(struct sample_vec *v, double val)
{
   if (v->count == v->cap) {
      size_t new_cap = v->cap ? v->cap * 2U : 1024U;
      double *p = (double *)realloc(v->data, new_cap * sizeof(double));
      if (!p)
         return false;
      v->data = p;
      v->cap = new_cap;
   }
   v->data[v->count++] = val;
   return true;
}

static void sample_free(struct sample_vec *v)
{
   free(v->data);
   v->data = NULL;
   v->count = 0;
   v->cap = 0;
}

static int cmp_double(const void *a, const void *b)
{
   double da = *(const double *)a;
   double db = *(const double *)b;
   if (da < db) return -1;
   if (da > db) return 1;
   return 0;
}

struct stats {
   double avg;
   double p50;
   double p95;
   double p99;
   double max;
};

static struct stats compute_stats(const struct sample_vec *v)
{
   struct stats st = { 0.0, 0.0, 0.0, 0.0, 0.0 };
   if (v->count == 0)
      return st;

   double *sorted = (double *)malloc(v->count * sizeof(double));
   if (!sorted)
      return st;

   double sum = 0.0;
   for (size_t i = 0; i < v->count; i++) {
      sorted[i] = v->data[i];
      sum += v->data[i];
   }
   qsort(sorted, v->count, sizeof(double), cmp_double);

   size_t n = v->count;
   st.avg = sum / (double)n;
   st.p50 = sorted[(size_t)((double)(n - 1) * 0.50)];
   st.p95 = sorted[(size_t)((double)(n - 1) * 0.95)];
   st.p99 = sorted[(size_t)((double)(n - 1) * 0.99)];
   st.max = sorted[n - 1];
   free(sorted);
   return st;
}

struct flo_fps_sample {
   bool valid;
   bool is_structured;
   bool is_plain_num;
   double fps_val;
   unsigned long long frames;
   unsigned long long posts;
   unsigned long long reprog;
   unsigned long long to;
   char raw[192];
};

static bool parse_ull_field(const char *str, const char *key,
                            unsigned long long *out)
{
   size_t klen = strlen(key);
   const char *p = str;
   while ((p = strstr(p, key)) != NULL) {
      if (p == str || p[-1] == ' ' || p[-1] == ',' || p[-1] == '(' || p[-1] == '\t') {
         char *end = NULL;
         unsigned long long v = strtoull(p + klen, &end, 10);
         if (end != p + klen) {
            *out = v;
            return true;
         }
      }
      p += klen;
   }
   return false;
}

static bool read_flo_fps(struct flo_fps_sample *s)
{
   memset(s, 0, sizeof(*s));
   FILE *fp = fopen("/dev/shmem/flo_fps", "r");
   if (!fp)
      return false;
   if (!fgets(s->raw, (int)sizeof(s->raw), fp)) {
      fclose(fp);
      return false;
   }
   fclose(fp);

   size_t len = strlen(s->raw);
   while (len > 0 && (s->raw[len - 1] == '\n' || s->raw[len - 1] == '\r' ||
                      s->raw[len - 1] == ' ' || s->raw[len - 1] == '\t'))
      s->raw[--len] = '\0';

   char *end = NULL;
   double val = strtod(s->raw, &end);
   if (end != s->raw && *end == '\0' && isfinite(val)) {
      s->is_plain_num = true;
      s->fps_val = val;
      s->valid = true;
      return true;
   }

   double fps = 0.0;
   bool have_fps = (sscanf(s->raw, "%lf FPS", &fps) == 1 && isfinite(fps));
   bool have_frames = parse_ull_field(s->raw, "frames=", &s->frames);
   bool have_posts = parse_ull_field(s->raw, "posts=", &s->posts);
   bool have_reprog = parse_ull_field(s->raw, "reprog=", &s->reprog);
   bool have_to = parse_ull_field(s->raw, "to=", &s->to);
   if (have_fps)
      s->fps_val = fps;
   if (have_frames && have_posts && have_reprog && have_to)
      s->is_structured = true;

   s->valid = true;
   return true;
}

static void osd_fill_rect(uint8_t *base, int stride, unsigned buf_w, unsigned buf_h,
                          int rx, int ry, int rw, int rh, uint32_t bgra)
{
   if (rw <= 0 || rh <= 0)
      return;
   int x0 = (rx < 0) ? 0 : rx;
   int y0 = (ry < 0) ? 0 : ry;
   int x1 = rx + rw;
   int y1 = ry + rh;
   if (x1 > (int)buf_w) x1 = (int)buf_w;
   if (y1 > (int)buf_h) y1 = (int)buf_h;
   for (int py = y0; py < y1; py++) {
      uint32_t *row = (uint32_t *)(void *)(base + (size_t)py * (size_t)stride);
      for (int px = x0; px < x1; px++)
         row[px] = bgra;
   }
}

static void osd_draw_text(uint8_t *base, int stride, unsigned buf_w, unsigned buf_h,
                          int x0, int y0, unsigned scale, const char *str,
                          uint32_t bgra)
{
   int adv = (int)(6U * scale);
   int pos_x = x0;

   for (const char *chp = str; *chp; chp++) {
      unsigned char c = (unsigned char)*chp;
      if (c >= 'a' && c <= 'z')
         c = (unsigned char)(c - ('a' - 'A'));
      if (c < 0x20 || c > 0x5F)
         c = '?';
      int glyph = (int)(c - 0x20);
      for (unsigned row = 0; row < 7U; row++) {
         uint8_t bits = g_font5x7[glyph][row];
         for (unsigned col = 0; col < 5U; col++) {
            if (bits & (1U << (4U - col))) {
               osd_fill_rect(base, stride, buf_w, buf_h,
                             pos_x + (int)(col * scale),
                             y0 + (int)(row * scale),
                             (int)scale, (int)scale, bgra);
            }
         }
      }
      pos_x += adv;
      if (pos_x >= (int)buf_w)
         break;
   }
}

static void osd_render_and_post(struct platform *p, const struct options *o,
                                unsigned long long post_count, double pri_fps,
                                struct sample_vec *v_osd_draw)
{
   if (!p->osd_active || !p->osd_win || p->osd_buf_count == 0U)
      return;

   uint64_t t0 = now_ns();
   unsigned idx = p->osd_cur_buf % p->osd_buf_count;
   uint8_t *base = (uint8_t *)p->osd_ptrs[idx];
   int stride = p->osd_strides[idx];
   int w = (int)p->osd_w;
   int h = (int)p->osd_h;

   /* Write-only background: 2px transparent border, 2px cyan frame, dark fill. */
   osd_fill_rect(base, stride, p->osd_w, p->osd_h, 0, 0, w, 2, 0x00000000U);
   osd_fill_rect(base, stride, p->osd_w, p->osd_h, 0, h - 2, w, 2, 0x00000000U);
   osd_fill_rect(base, stride, p->osd_w, p->osd_h, 0, 2, 2, h - 4, 0x00000000U);
   osd_fill_rect(base, stride, p->osd_w, p->osd_h, w - 2, 2, 2, h - 4, 0x00000000U);

   osd_fill_rect(base, stride, p->osd_w, p->osd_h, 2, 2, w - 4, 2, 0xff00d8ffU);
   osd_fill_rect(base, stride, p->osd_w, p->osd_h, 2, h - 4, w - 4, 2, 0xff00d8ffU);
   osd_fill_rect(base, stride, p->osd_w, p->osd_h, 2, 4, 2, h - 8, 0xff00d8ffU);
   osd_fill_rect(base, stride, p->osd_w, p->osd_h, w - 4, 4, 2, h - 8, 0xff00d8ffU);

   osd_fill_rect(base, stride, p->osd_w, p->osd_h, 4, 4, w - 8, h - 8, 0xd0101824U);

   /* Sweeping activity indicator bar to visualize OSD update cadence. */
   if (w >= 140 && h >= 24) {
      int track_w = (w >= 280) ? 72 : 40;
      int track_x = w - track_w - 8;
      int track_y = h - 14;
      int marker_w = 10;
      int span = track_w - marker_w;
      int marker_x = track_x + ((span > 0) ? (int)((post_count * 6ULL) % (unsigned long long)span) : 0);
      uint32_t marker_col = (post_count & 1ULL) ? 0xff38ff70U : 0xff00e5ffU;

      osd_fill_rect(base, stride, p->osd_w, p->osd_h,
                    track_x, track_y, track_w, 6, 0xff223344U);
      osd_fill_rect(base, stride, p->osd_w, p->osd_h,
                    marker_x, track_y, marker_w, 6, marker_col);
   }

   {
      unsigned scale = (p->osd_w >= 260U && p->osd_h >= 44U) ? 2U : 1U;
      char line1[48], line2[48];
      snprintf(line1, sizeof(line1), "OSD HZ:%4.1f #%05llu",
               o->osd_hz, post_count % 100000ULL);
      snprintf(line2, sizeof(line2), "PRI FPS:%5.1f", pri_fps);
      osd_draw_text(base, stride, p->osd_w, p->osd_h, 8, 7, scale, line1,
                    0xffffffffU);
      osd_draw_text(base, stride, p->osd_w, p->osd_h, 8,
                    7 + (int)(7U * scale) + 4, scale, line2, 0xff38ff70U);
   }

   {
      int post_rc = p->screen_post_win(p->osd_win, p->osd_bufs[idx], 0, NULL, 0);
      if (post_rc != 0) {
         fprintf(stderr, "qnx_swap_bench: osd screen_post_window failed rc=%d errno=%d\n",
                 post_rc, errno);
      }
   }
   p->osd_cur_buf = (idx + 1U) % p->osd_buf_count;

   uint64_t t1 = now_ns();
   if (v_osd_draw)
      sample_push(v_osd_draw, (double)(t1 - t0) * 1e-6);
}

static void configure_mode(struct platform *p, const struct mode_spec *m)
{
   /* Serialize interval changes safely after draining GPU/swap activity. */
   glFinish();
   if (!eglSwapInterval(p->egl_display, m->egl_interval))
      fprintf(stderr, "qnx_swap_bench: eglSwapInterval(%d) failed: 0x%x\n",
              m->egl_interval, (unsigned)eglGetError());
   qnx_set_native_swap_interval(p, m->egl_interval);
}

static bool run_mode(struct platform *p, struct renderer *r,
                     const struct options *o, const struct mode_spec *m,
                     FILE *csv)
{
   bool is_stress = (m->id == MODE_STRESS);
   bool use_screen_vsync = m->use_screen_vsync ||
         (o->force_vsync && (m->pace_ns > 0 || is_stress));
   unsigned eff_passes = o->gpu_passes_set ? o->gpu_passes
                                           : (is_stress ? 12U : o->gpu_passes);
   uint64_t duration_ns = (uint64_t)(o->seconds * 1e9);

   struct stress_state stress;
   memset(&stress, 0, sizeof(stress));
   if (is_stress && !stress_init(&stress, r, o))
      return false;

   configure_mode(p, m);

   struct flo_fps_sample flo_start;
   (void)read_flo_fps(&flo_start);

   struct sample_vec v_draw = {0}, v_swap = {0}, v_vsync = {0}, v_total = {0};
   struct sample_vec v_osd_draw = {0};
   uint64_t ts_ring[32] = {0};
   size_t ts_count = 0;

   uint64_t mode_start_ns = now_ns();
   uint64_t last_swap_end_ns = 0;
   uint64_t last_hb_ns = mode_start_ns;
   uint64_t hb_frames = 0;
   double hb_draw_sum_ms = 0.0;
   double hb_swap_sum_ms = 0.0;
   uint64_t next_pace_ns = (m->pace_ns > 0) ? (monotonic_ns() + m->pace_ns) : 0;
   uint64_t osd_period_ns = 0;
   uint64_t next_osd_ns = 0;
   unsigned long long osd_post_count = 0;
   uint64_t frame = 0;
   unsigned vsync_timeouts = 0;
   double last_swap_ms = 0.0;
   double rolling_fps = 0.0;

   if (p->osd_active) {
      if (o->osd_hz > 0.0) {
         osd_period_ns = (uint64_t)(1e9 / o->osd_hz);
         if (osd_period_ns == 0)
            osd_period_ns = 1;
      }
      osd_render_and_post(p, o, osd_post_count, rolling_fps, &v_osd_draw);
      osd_post_count++;
      if (osd_period_ns > 0)
         next_osd_ns = mode_start_ns + osd_period_ns;
   }

   while (!g_stop) {
      uint64_t f_start_ns = now_ns();
      if (f_start_ns - mode_start_ns >= duration_ns)
         break;

      double t_sec = (double)(f_start_ns - mode_start_ns) * 1e-9;
      if (is_stress)
         stress_render_frame(&stress, r, m, o, eff_passes, frame, t_sec,
                             rolling_fps, last_swap_ms);
      else
         render_frame(r, m, o, frame, t_sec, rolling_fps, last_swap_ms);
      uint64_t f_after_draw_ns = now_ns();

      eglSwapBuffers(p->egl_display, p->egl_surface);
      uint64_t f_after_swap_ns = now_ns();

      if (use_screen_vsync && p->screen_vsync_capable) {
         bool skip_wait = false;
         if (m->adaptive && last_swap_end_ns != 0 &&
             f_after_swap_ns > last_swap_end_ns &&
             (f_after_swap_ns - last_swap_end_ns) >= ADAPTIVE_THRESHOLD_NS)
            skip_wait = true;
         if (!skip_wait)
            (void)qnx_wait_screen_vsync_guarded(p, &vsync_timeouts);
      }

      if (m->pace_ns > 0 && !g_stop) {
         uint64_t pace_now_ns = monotonic_ns();
         if (pace_now_ns > next_pace_ns + m->pace_ns * 4U)
            next_pace_ns = pace_now_ns;
         else if (pace_now_ns < next_pace_ns)
            sleep_abs_monotonic(next_pace_ns);
         next_pace_ns += m->pace_ns;
      }

      uint64_t f_end_ns = now_ns();
      last_swap_end_ns = f_end_ns;

      double draw_ms = (double)(f_after_draw_ns - f_start_ns) * 1e-6;
      double swap_ms = (double)(f_after_swap_ns - f_after_draw_ns) * 1e-6;
      double vsync_ms = (double)(f_end_ns - f_after_swap_ns) * 1e-6;
      double total_ms = (double)(f_end_ns - f_start_ns) * 1e-6;
      double t_ms = (double)(f_end_ns - mode_start_ns) * 1e-6;

      last_swap_ms = swap_ms;

      ts_ring[ts_count & 31U] = f_end_ns;
      ts_count++;
      size_t win = ts_count < 32U ? ts_count : 32U;
      if (win >= 2U) {
         uint64_t oldest = ts_ring[(ts_count - win) & 31U];
         if (f_end_ns > oldest)
            rolling_fps = (double)(win - 1U) / ((double)(f_end_ns - oldest) * 1e-9);
      }

      sample_push(&v_draw, draw_ms);
      sample_push(&v_swap, swap_ms);
      sample_push(&v_vsync, vsync_ms);
      sample_push(&v_total, total_ms);

      if (csv)
         fprintf(csv, "%s,%llu,%.3f,%.3f,%.3f,%.3f,%.3f\n",
                 m->name, (unsigned long long)frame,
                 t_ms, draw_ms, swap_ms, vsync_ms, total_ms);

      if (is_stress) {
         hb_frames++;
         hb_draw_sum_ms += draw_ms;
         hb_swap_sum_ms += swap_ms;
         if (f_end_ns - last_hb_ns >= UINT64_C(1000000000)) {
            double dt_s = (double)(f_end_ns - last_hb_ns) * 1e-9;
            double hb_fps = (dt_s > 0.0) ? ((double)hb_frames / dt_s) : 0.0;
            double hb_draw_avg = hb_frames ? (hb_draw_sum_ms / (double)hb_frames) : 0.0;
            double hb_swap_avg = hb_frames ? (hb_swap_sum_ms / (double)hb_frames) : 0.0;
            GLenum gl_err = glGetError();
            while (gl_err != GL_NO_ERROR && glGetError() != GL_NO_ERROR) {}
            struct flo_fps_sample flo_hb;
            (void)read_flo_fps(&flo_hb);

            printf("[stress t=%5.1fs] fps=%5.1f swap=%.2fms draw=%.2fms tex=%uMB churns=%llu gl_err=0x%x",
                   (double)(f_end_ns - mode_start_ns) * 1e-9,
                   hb_fps, hb_swap_avg, hb_draw_avg,
                   o->stress_mb, (unsigned long long)stress.churns,
                   (unsigned)gl_err);
            if (flo_hb.valid)
               printf(" flo_fps=\"%s\"", flo_hb.raw);
            printf("\n");
            fflush(stdout);

            last_hb_ns = f_end_ns;
            hb_frames = 0;
            hb_draw_sum_ms = 0.0;
            hb_swap_sum_ms = 0.0;
         }
      }

      if (p->osd_active && osd_period_ns > 0) {
         uint64_t osd_now = now_ns();
         if (osd_now >= next_osd_ns) {
            osd_render_and_post(p, o, osd_post_count, rolling_fps, &v_osd_draw);
            osd_post_count++;
            next_osd_ns += osd_period_ns;
            if (osd_now > next_osd_ns + osd_period_ns * 4U)
               next_osd_ns = osd_now + osd_period_ns;
         }
      }

      frame++;
   }

   if (is_stress) {
      glFinish();
      stress_destroy(&stress);
   }

   uint64_t mode_end_ns = now_ns();
   double elapsed_s = (double)(mode_end_ns - mode_start_ns) * 1e-9;
   double eff_fps = (elapsed_s > 0.0) ? ((double)frame / elapsed_s) : 0.0;

   struct stats s_draw = compute_stats(&v_draw);
   struct stats s_swap = compute_stats(&v_swap);
   struct stats s_vsync = compute_stats(&v_vsync);
   struct stats s_total = compute_stats(&v_total);

   struct flo_fps_sample flo_end;
   (void)read_flo_fps(&flo_end);

   printf("MODE %-12s frames=%llu elapsed_s=%.3f eff_fps=%.2f vsync_timeouts=%u%s\n",
          m->name, (unsigned long long)frame, elapsed_s, eff_fps,
          vsync_timeouts,
          (use_screen_vsync && !p->screen_vsync_capable) ? " (no_screen_vsync)" : "");
   printf("  draw_ms : avg=%6.3f p50=%6.3f p95=%6.3f p99=%6.3f max=%6.3f\n",
          s_draw.avg, s_draw.p50, s_draw.p95, s_draw.p99, s_draw.max);
   printf("  swap_ms : avg=%6.3f p50=%6.3f p95=%6.3f p99=%6.3f max=%6.3f\n",
          s_swap.avg, s_swap.p50, s_swap.p95, s_swap.p99, s_swap.max);
   printf("  vsync_ms: avg=%6.3f p50=%6.3f p95=%6.3f p99=%6.3f max=%6.3f\n",
          s_vsync.avg, s_vsync.p50, s_vsync.p95, s_vsync.p99, s_vsync.max);
   printf("  total_ms: avg=%6.3f p50=%6.3f p95=%6.3f p99=%6.3f max=%6.3f\n",
          s_total.avg, s_total.p50, s_total.p95, s_total.p99, s_total.max);
   if (p->osd_active) {
      struct stats s_osd = compute_stats(&v_osd_draw);
      double actual_hz = (elapsed_s > 0.0)
            ? ((double)osd_post_count / elapsed_s) : 0.0;
      printf("  osd_plane: posts=%llu target_hz=%.2f actual_hz=%.2f cpu_post_ms avg=%6.3f p95=%6.3f max=%6.3f\n",
             osd_post_count, o->osd_hz, actual_hz,
             s_osd.avg, s_osd.p95, s_osd.max);
   }
   if (flo_start.valid && flo_end.valid) {
      if (flo_start.is_structured && flo_end.is_structured) {
         unsigned long long d_frames = (flo_end.frames >= flo_start.frames)
               ? (flo_end.frames - flo_start.frames) : flo_end.frames;
         unsigned long long d_posts = (flo_end.posts >= flo_start.posts)
               ? (flo_end.posts - flo_start.posts) : flo_end.posts;
         unsigned long long d_reprog = (flo_end.reprog >= flo_start.reprog)
               ? (flo_end.reprog - flo_start.reprog) : flo_end.reprog;
         unsigned long long d_to = (flo_end.to >= flo_start.to)
               ? (flo_end.to - flo_start.to) : flo_end.to;
         double frames_hz = (elapsed_s > 0.0) ? ((double)d_frames / elapsed_s) : 0.0;
         double posts_hz = (elapsed_s > 0.0) ? ((double)d_posts / elapsed_s) : 0.0;
         printf("  flo_mirror: frames=+%llu (%.2f Hz) posts=+%llu (%.2f Hz) reprog=+%llu to=+%llu fps=%.1f->%.1f\n",
                d_frames, frames_hz, d_posts, posts_hz, d_reprog, d_to,
                flo_start.fps_val, flo_end.fps_val);
      } else if (flo_start.is_plain_num && flo_end.is_plain_num &&
                 flo_end.fps_val >= flo_start.fps_val && elapsed_s > 0.0) {
         double delta = flo_end.fps_val - flo_start.fps_val;
         printf("  flo_fps : start=%.3f end=%.3f delta=%.3f rate=%.2f/s\n",
                flo_start.fps_val, flo_end.fps_val, delta, delta / elapsed_s);
      } else {
         printf("  flo_fps : start=\"%s\" end=\"%s\"\n",
                flo_start.raw, flo_end.raw);
      }
   }
   fflush(stdout);

   sample_free(&v_draw);
   sample_free(&v_swap);
   sample_free(&v_vsync);
   sample_free(&v_total);
   sample_free(&v_osd_draw);
   return true;
}

static void print_usage(const char *argv0)
{
   printf("Usage: %s [options]\n"
          "\n"
          "Standalone QNX 6.5 ARMv7 EGL/GLES2 swapchain & frame-timing benchmark.\n"
          "\n"
          "Options:\n"
          "  --mode <name>       Mode to run (default: screen-vsync):\n"
          "                        novsync       eglSwapInterval(0), no vsync wait\n"
          "                        screen-vsync  eglSwapInterval(0) + screen_wait_vsync()\n"
          "                        egl-vsync     eglSwapInterval(1), no screen_wait_vsync\n"
          "                        adaptive      screen_wait_vsync() if frame < 16.0 ms\n"
          "                        paced-60      eglSwapInterval(0) + 60.0 Hz clock_nanosleep\n"
          "                        low-30        eglSwapInterval(0) + 30.0 Hz clock_nanosleep\n"
          "                        low-30-vsync  screen_wait_vsync() + 30.0 Hz clock_nanosleep\n"
          "                        low-20        eglSwapInterval(0) + 20.0 Hz clock_nanosleep\n"
          "                        stress        D24S8 FBO + rotating tex/VBO SMMU stress\n"
          "                        sweep         run all 8 pacing modes back-to-back\n"
          "  --window-mode <m>   Window backend (default: displayinit):\n"
          "                        displayinit   libdisplayinit.so (legacy HMI path)\n"
          "                        mdp4-dm       Screen APP ctx + class=media/displayable\n"
          "                        mdp4-direct   Screen WM ctx + direct pipeline/zorder\n"
          "  --pipeline <N>      MDP4 pipeline ID > 0 (default: auto; mdp4-* only)\n"
          "  --zorder <N>        Window zorder in mdp4-direct (default: 10)\n"
          "  --screen-usage <U>  Window usage flags hex/int (default: 0x0420)\n"
          "  --dst-width <W>     MDP4 scaled destination width (default: match --width)\n"
          "  --dst-height <H>    MDP4 scaled destination height (default: match --height)\n"
          "  --osd-plane         Enable 2nd transparent RGBA8888 overlay plane (mdp4-* only)\n"
          "  --osd-hz <rate>     OSD plane CPU update/post rate in Hz (default: 4.0; 0=static)\n"
          "  --osd-pipeline <N>  OSD plane MDP4 pipeline ID > 0 (default: 7 = VIG2)\n"
          "  --osd-width <W>     OSD plane width in pixels (default: 320)\n"
          "  --osd-height <H>    OSD plane height in pixels (default: 48)\n"
          "  --osd-zorder <N>    OSD plane zorder (default: auto; 1 in mdp4-dm, zorder+1 in direct)\n"
          "  --seconds <N>       Duration per mode in seconds (default: 8)\n"
          "  --buffers <2|3>     Screen render buffer count (default: 3; 4 disallowed)\n"
          "  --width <W>         Window width in pixels (default: 1024)\n"
          "  --height <H>        Window height in pixels (default: 480)\n"
          "  --displayable <ID>  Displayable ID (default: 43)\n"
          "  --context <ID>      dmdt display-manager context ID (default: 90)\n"
          "  --no-route          Skip dmdt context routing (when outside HMI)\n"
          "  --gpu-passes <N>    Fragment passes per frame (default: 1; 12 in stress)\n"
          "  --stress-mb <N>     Rotating 512x512 RGBA pool in MiB (default: 32, 4..128)\n"
          "  --stress-churn      Enable tex+VBO slot churn every 15 frames in stress mode\n"
          "  --stress-churn-every <K>  Churn 1 tex+VBO every K frames (default: 15; 0=off)\n"
          "  --time-based        Move primary bar at 512 px/sec instead of 16 px/frame\n"
          "  --vsync             Also call screen_wait_vsync() in paced-*/low-*/stress\n"
          "  --csv <path>        Write per-frame CSV (mode,frame,t_ms,draw_ms,swap_ms,vsync_ms,total_ms)\n"
          "  --help              Show this help and exit\n",
          argv0);
}

static bool parse_mode(const char *arg, struct options *o)
{
   if (strcmp(arg, "sweep") == 0) {
      o->sweep = true;
      return true;
   }
   for (size_t i = 0; i < MODE_COUNT; i++) {
      if (strcmp(arg, g_modes[i].name) == 0) {
         o->sweep = false;
         o->single_mode = g_modes[i].id;
         return true;
      }
   }
   return false;
}

static bool parse_window_mode(const char *arg, enum window_mode_id *out)
{
   if (strcmp(arg, "displayinit") == 0) {
      *out = WIN_MODE_DISPLAYINIT;
      return true;
   }
   if (strcmp(arg, "mdp4-dm") == 0) {
      *out = WIN_MODE_MDP4_DM;
      return true;
   }
   if (strcmp(arg, "mdp4-direct") == 0) {
      *out = WIN_MODE_MDP4_DIRECT;
      return true;
   }
   return false;
}

static int parse_args(int argc, char **argv, struct options *o)
{
   o->mode_arg = "screen-vsync";
   o->sweep = false;
   o->single_mode = MODE_SCREEN_VSYNC;
   o->window_mode = WIN_MODE_DISPLAYINIT;
   o->seconds = 8.0;
   o->buffers = 3;
   o->width = 1024;
   o->height = 480;
   o->dst_width = 0;
   o->dst_height = 0;
   o->displayable = 43;
   o->context = 90;
   o->display = 0;
   o->pipeline = -1;
   o->zorder = 10;
   o->screen_usage = QNX_SCREEN_USAGE_OPENGL_ES2 | QNX_SCREEN_USAGE_OVERLAY;
   o->route = true;
   o->time_based = false;
   o->force_vsync = false;
   o->gpu_passes = 1;
   o->gpu_passes_set = false;
   o->stress_mb = 32;
   o->stress_churn_every = 15;
   o->csv_path = NULL;
   o->osd_plane = false;
   o->osd_hz = 4.0;
   o->osd_pipeline = 7;
   o->osd_width = 320;
   o->osd_height = 48;
   o->osd_zorder = -1;

   for (int i = 1; i < argc; i++) {
      const char *a = argv[i];
      if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
         print_usage(argv[0]);
         return 1;
      } else if (strcmp(a, "--mode") == 0 && i + 1 < argc) {
         o->mode_arg = argv[++i];
         if (!parse_mode(o->mode_arg, o)) {
            fprintf(stderr, "qnx_swap_bench: unknown mode '%s'\n", o->mode_arg);
            return -1;
         }
      } else if (strcmp(a, "--window-mode") == 0 && i + 1 < argc) {
         const char *wm = argv[++i];
         if (!parse_window_mode(wm, &o->window_mode)) {
            fprintf(stderr, "qnx_swap_bench: unknown window-mode '%s'\n", wm);
            return -1;
         }
      } else if (strcmp(a, "--pipeline") == 0 && i + 1 < argc) {
         char *end = NULL;
         long v = strtol(argv[++i], &end, 10);
         if (end == argv[i] || *end != '\0' || v <= 0 || v > 64) {
            fprintf(stderr, "qnx_swap_bench: --pipeline must be > 0\n");
            return -1;
         }
         o->pipeline = (int)v;
      } else if (strcmp(a, "--zorder") == 0 && i + 1 < argc) {
         char *end = NULL;
         long v = strtol(argv[++i], &end, 10);
         if (end == argv[i] || *end != '\0' || v < -128 || v > 128) {
            fprintf(stderr, "qnx_swap_bench: invalid --zorder value\n");
            return -1;
         }
         o->zorder = (int)v;
      } else if (strcmp(a, "--screen-usage") == 0 && i + 1 < argc) {
         char *end = NULL;
         long v = strtol(argv[++i], &end, 0);
         if (end == argv[i] || *end != '\0' || v <= 0 || v > 0x7fffffffL) {
            fprintf(stderr, "qnx_swap_bench: invalid --screen-usage value\n");
            return -1;
         }
         o->screen_usage = (int)v;
      } else if (strcmp(a, "--dst-width") == 0 && i + 1 < argc) {
         char *end = NULL;
         long v = strtol(argv[++i], &end, 10);
         if (end == argv[i] || *end != '\0' || v < 32 || v > 4096) {
            fprintf(stderr, "qnx_swap_bench: invalid --dst-width\n");
            return -1;
         }
         o->dst_width = (unsigned)v;
      } else if (strcmp(a, "--dst-height") == 0 && i + 1 < argc) {
         char *end = NULL;
         long v = strtol(argv[++i], &end, 10);
         if (end == argv[i] || *end != '\0' || v < 32 || v > 4096) {
            fprintf(stderr, "qnx_swap_bench: invalid --dst-height\n");
            return -1;
         }
         o->dst_height = (unsigned)v;
      } else if (strcmp(a, "--osd-plane") == 0) {
         o->osd_plane = true;
      } else if (strcmp(a, "--osd-hz") == 0 && i + 1 < argc) {
         char *end = NULL;
         double v = strtod(argv[++i], &end);
         if (end == argv[i] || *end != '\0' || !isfinite(v) || v < 0.0) {
            fprintf(stderr, "qnx_swap_bench: --osd-hz must be >= 0\n");
            return -1;
         }
         o->osd_hz = v;
      } else if (strcmp(a, "--osd-pipeline") == 0 && i + 1 < argc) {
         char *end = NULL;
         long v = strtol(argv[++i], &end, 10);
         if (end == argv[i] || *end != '\0' || v <= 0 || v > 64) {
            fprintf(stderr, "qnx_swap_bench: --osd-pipeline must be > 0\n");
            return -1;
         }
         o->osd_pipeline = (int)v;
      } else if (strcmp(a, "--osd-width") == 0 && i + 1 < argc) {
         char *end = NULL;
         long v = strtol(argv[++i], &end, 10);
         if (end == argv[i] || *end != '\0' || v < 32 || v > 4096) {
            fprintf(stderr, "qnx_swap_bench: --osd-width must be 32..4096\n");
            return -1;
         }
         o->osd_width = (unsigned)v;
      } else if (strcmp(a, "--osd-height") == 0 && i + 1 < argc) {
         char *end = NULL;
         long v = strtol(argv[++i], &end, 10);
         if (end == argv[i] || *end != '\0' || v < 32 || v > 4096) {
            fprintf(stderr, "qnx_swap_bench: --osd-height must be 32..4096\n");
            return -1;
         }
         o->osd_height = (unsigned)v;
      } else if (strcmp(a, "--osd-zorder") == 0 && i + 1 < argc) {
         char *end = NULL;
         long v = strtol(argv[++i], &end, 10);
         if (end == argv[i] || *end != '\0' || v < 0 || v > 128) {
            fprintf(stderr, "qnx_swap_bench: --osd-zorder must be 0..128\n");
            return -1;
         }
         o->osd_zorder = (int)v;
      } else if (strcmp(a, "--seconds") == 0 && i + 1 < argc) {
         o->seconds = strtod(argv[++i], NULL);
         if (!isfinite(o->seconds) || o->seconds <= 0.0) {
            fprintf(stderr, "qnx_swap_bench: --seconds must be > 0\n");
            return -1;
         }
      } else if (strcmp(a, "--buffers") == 0 && i + 1 < argc) {
         o->buffers = atoi(argv[++i]);
         if (o->buffers < 2 || o->buffers > 3) {
            fprintf(stderr, "qnx_swap_bench: --buffers must be 2 or 3 (4 disallowed)\n");
            return -1;
         }
      } else if (strcmp(a, "--width") == 0 && i + 1 < argc) {
         long v = strtol(argv[++i], NULL, 10);
         if (v < 64 || v > 4096) {
            fprintf(stderr, "qnx_swap_bench: invalid --width\n");
            return -1;
         }
         o->width = (unsigned)v;
      } else if (strcmp(a, "--height") == 0 && i + 1 < argc) {
         long v = strtol(argv[++i], NULL, 10);
         if (v < 64 || v > 4096) {
            fprintf(stderr, "qnx_swap_bench: invalid --height\n");
            return -1;
         }
         o->height = (unsigned)v;
      } else if (strcmp(a, "--displayable") == 0 && i + 1 < argc) {
         o->displayable = atoi(argv[++i]);
      } else if (strcmp(a, "--context") == 0 && i + 1 < argc) {
         o->context = atoi(argv[++i]);
      } else if (strcmp(a, "--no-route") == 0) {
         o->route = false;
      } else if (strcmp(a, "--gpu-passes") == 0 && i + 1 < argc) {
         long v = strtol(argv[++i], NULL, 10);
         if (v < 1 || v > 256) {
            fprintf(stderr, "qnx_swap_bench: --gpu-passes must be 1..256\n");
            return -1;
         }
         o->gpu_passes = (unsigned)v;
         o->gpu_passes_set = true;
      } else if (strcmp(a, "--stress-mb") == 0 && i + 1 < argc) {
         char *end = NULL;
         long v = strtol(argv[++i], &end, 10);
         if (end == argv[i] || *end != '\0') {
            fprintf(stderr, "qnx_swap_bench: invalid --stress-mb value\n");
            return -1;
         }
         if (v < 4) v = 4;
         if (v > 128) v = 128;
         o->stress_mb = (unsigned)v;
      } else if (strcmp(a, "--stress-churn") == 0) {
         if (o->stress_churn_every == 0U)
            o->stress_churn_every = 15U;
      } else if (strcmp(a, "--stress-churn-every") == 0 && i + 1 < argc) {
         char *end = NULL;
         long v = strtol(argv[++i], &end, 10);
         if (end == argv[i] || *end != '\0' || v < 0 || v > 1000000) {
            fprintf(stderr, "qnx_swap_bench: invalid --stress-churn-every value\n");
            return -1;
         }
         o->stress_churn_every = (unsigned)v;
      } else if (strcmp(a, "--time-based") == 0) {
         o->time_based = true;
      } else if (strcmp(a, "--vsync") == 0) {
         o->force_vsync = true;
      } else if (strcmp(a, "--csv") == 0 && i + 1 < argc) {
         o->csv_path = argv[++i];
      } else {
         fprintf(stderr, "qnx_swap_bench: unknown or incomplete option '%s'\n", a);
         return -1;
      }
   }

   if (o->osd_plane && o->window_mode == WIN_MODE_DISPLAYINIT) {
      fprintf(stderr, "qnx_swap_bench: --osd-plane requires --window-mode mdp4-dm or mdp4-direct\n");
      return -1;
   }
   if (o->osd_plane && o->pipeline > 0 && o->pipeline == o->osd_pipeline) {
      fprintf(stderr, "qnx_swap_bench: --pipeline (%d) cannot equal --osd-pipeline (%d)\n",
              o->pipeline, o->osd_pipeline);
      return -1;
   }
   return 0;
}

int main(int argc, char **argv)
{
   struct options opts;
   int rc = parse_args(argc, argv, &opts);
   if (rc > 0)
      return 0;
   if (rc < 0)
      return 2;

   install_signals();
   init_clock();

   struct platform plat;
   if (!platform_init(&plat, &opts))
      return 1;

   struct renderer rend;
   if (!renderer_init(&rend, plat.width, plat.height)) {
      fprintf(stderr, "qnx_swap_bench: GLES2 renderer init failed\n");
      renderer_destroy(&rend);
      platform_destroy(&plat);
      return 1;
   }

   FILE *csv = NULL;
   if (opts.csv_path) {
      csv = fopen(opts.csv_path, "w");
      if (!csv) {
         fprintf(stderr, "qnx_swap_bench: cannot open CSV '%s': %s\n",
                 opts.csv_path, strerror(errno));
         renderer_destroy(&rend);
         platform_destroy(&plat);
         return 1;
      }
      fprintf(csv, "mode,frame,t_ms,draw_ms,swap_ms,vsync_ms,total_ms\n");
   }

   bool ok = true;
   if (opts.sweep) {
      for (size_t i = 0; i < MODE_SWEEP_COUNT && !g_stop && ok; i++)
         ok = run_mode(&plat, &rend, &opts, &g_modes[i], csv);
   } else {
      ok = run_mode(&plat, &rend, &opts, &g_modes[opts.single_mode], csv);
   }

   if (csv)
      fclose(csv);

   glFinish();
   renderer_destroy(&rend);
   platform_destroy(&plat);
   if (!ok)
      return 1;
   return g_stop ? 130 : 0;
}
