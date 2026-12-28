/*
 * qfd_mesa_demo.c - Live 3D GLES2/ES3 demo + crisp HUD overlay for Audi MHI2Q
 * (1024x480, QNX 6.5, Adreno 320). Links dynamically against libEGL + libGLESv2
 * so it runs on Mesa Freedreno A3xx (or stock OpenGLES20.so for A/B comparison).
 */
#define _POSIX_C_SOURCE 200809L
#include <dlfcn.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <EGL/egl.h>
#include <GLES2/gl2.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
   (void)sig;
   g_stop = 1;
}

static double now_sec(void)
{
   struct timespec ts;
   if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
      return 0.0;
   return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* Compact 5x7 uppercase/ASCII bitmap font (chars 32..95) */
static const uint8_t font5x7[64][7] = {
   {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* ' ' */
   {0x04,0x04,0x04,0x04,0x04,0x00,0x04}, /* '!' */
   {0x0a,0x0a,0x00,0x00,0x00,0x00,0x00}, /* '"' */
   {0x0a,0x1f,0x0a,0x0a,0x1f,0x0a,0x00}, /* '#' */
   {0x04,0x0f,0x14,0x0e,0x05,0x1e,0x04}, /* '$' */
   {0x18,0x19,0x02,0x04,0x08,0x13,0x03}, /* '%' */
   {0x0c,0x12,0x14,0x08,0x15,0x12,0x0d}, /* '&' */
   {0x04,0x04,0x00,0x00,0x00,0x00,0x00}, /* ''' */
   {0x02,0x04,0x08,0x08,0x08,0x04,0x02}, /* '(' */
   {0x08,0x04,0x02,0x02,0x02,0x04,0x08}, /* ')' */
   {0x00,0x04,0x15,0x0e,0x15,0x04,0x00}, /* '*' */
   {0x00,0x04,0x04,0x1f,0x04,0x04,0x00}, /* '+' */
   {0x00,0x00,0x00,0x00,0x00,0x04,0x08}, /* ',' */
   {0x00,0x00,0x00,0x1f,0x00,0x00,0x00}, /* '-' */
   {0x00,0x00,0x00,0x00,0x00,0x00,0x04}, /* '.' */
   {0x01,0x02,0x02,0x04,0x08,0x08,0x10}, /* '/' */
   {0x0e,0x11,0x13,0x15,0x19,0x11,0x0e}, /* '0' */
   {0x04,0x0c,0x04,0x04,0x04,0x04,0x0e}, /* '1' */
   {0x0e,0x11,0x01,0x02,0x04,0x08,0x1f}, /* '2' */
   {0x1f,0x02,0x04,0x02,0x01,0x11,0x0e}, /* '3' */
   {0x02,0x06,0x0a,0x12,0x1f,0x02,0x02}, /* '4' */
   {0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e}, /* '5' */
   {0x06,0x08,0x10,0x1e,0x11,0x11,0x0e}, /* '6' */
   {0x1f,0x01,0x02,0x04,0x08,0x08,0x08}, /* '7' */
   {0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e}, /* '8' */
   {0x0e,0x11,0x11,0x0f,0x01,0x02,0x0c}, /* '9' */
   {0x00,0x00,0x04,0x00,0x00,0x04,0x00}, /* ':' */
   {0x00,0x00,0x04,0x00,0x00,0x04,0x08}, /* ';' */
   {0x02,0x04,0x08,0x10,0x08,0x04,0x02}, /* '<' */
   {0x00,0x00,0x1f,0x00,0x1f,0x00,0x00}, /* '=' */
   {0x08,0x04,0x02,0x01,0x02,0x04,0x08}, /* '>' */
   {0x0e,0x11,0x01,0x02,0x04,0x00,0x04}, /* '?' */
   {0x0e,0x11,0x17,0x15,0x17,0x10,0x0e}, /* '@' */
   {0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}, /* 'A' */
   {0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e}, /* 'B' */
   {0x0e,0x11,0x10,0x10,0x10,0x11,0x0e}, /* 'C' */
   {0x1c,0x12,0x11,0x11,0x11,0x12,0x1c}, /* 'D' */
   {0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f}, /* 'E' */
   {0x1f,0x10,0x10,0x1e,0x10,0x10,0x10}, /* 'F' */
   {0x0e,0x11,0x10,0x17,0x11,0x11,0x0f}, /* 'G' */
   {0x11,0x11,0x11,0x1f,0x11,0x11,0x11}, /* 'H' */
   {0x0e,0x04,0x04,0x04,0x04,0x04,0x0e}, /* 'I' */
   {0x07,0x02,0x02,0x02,0x02,0x12,0x0c}, /* 'J' */
   {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, /* 'K' */
   {0x10,0x10,0x10,0x10,0x10,0x10,0x1f}, /* 'L' */
   {0x11,0x1b,0x15,0x15,0x11,0x11,0x11}, /* 'M' */
   {0x11,0x19,0x15,0x13,0x11,0x11,0x11}, /* 'N' */
   {0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}, /* 'O' */
   {0x1e,0x11,0x11,0x1e,0x10,0x10,0x10}, /* 'P' */
   {0x0e,0x11,0x11,0x11,0x15,0x12,0x0d}, /* 'Q' */
   {0x1e,0x11,0x11,0x1e,0x14,0x12,0x11}, /* 'R' */
   {0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e}, /* 'S' */
   {0x1f,0x04,0x04,0x04,0x04,0x04,0x04}, /* 'T' */
   {0x11,0x11,0x11,0x11,0x11,0x11,0x0e}, /* 'U' */
   {0x11,0x11,0x11,0x11,0x11,0x0a,0x04}, /* 'V' */
   {0x11,0x11,0x11,0x15,0x15,0x1b,0x11}, /* 'W' */
   {0x11,0x11,0x0a,0x04,0x0a,0x11,0x11}, /* 'X' */
   {0x11,0x11,0x0a,0x04,0x04,0x04,0x04}, /* 'Y' */
   {0x1f,0x01,0x02,0x04,0x08,0x10,0x1f}, /* 'Z' */
   {0x0e,0x08,0x08,0x08,0x08,0x08,0x0e}, /* '[' */
   {0x10,0x08,0x08,0x04,0x02,0x02,0x01}, /* '\' */
   {0x0e,0x02,0x02,0x02,0x02,0x02,0x0e}, /* ']' */
   {0x04,0x0a,0x11,0x00,0x00,0x00,0x00}, /* '^' */
   {0x00,0x00,0x00,0x00,0x00,0x00,0x1f}, /* '_' */
};

#define HUD_W 512
#define HUD_H 160
static uint8_t g_hud_rgba[HUD_W * HUD_H * 4];

static void hud_clear(void)
{
   for (int y = 0; y < HUD_H; y++) {
      for (int x = 0; x < HUD_W; x++) {
         int idx = (y * HUD_W + x) * 4;
         int border = (x < 2 || x >= HUD_W - 2 || y < 2 || y >= HUD_H - 2);
         if (border) {
            g_hud_rgba[idx + 0] = 220;
            g_hud_rgba[idx + 1] = 30;
            g_hud_rgba[idx + 2] = 50;
            g_hud_rgba[idx + 3] = 220;
         } else {
            g_hud_rgba[idx + 0] = 10;
            g_hud_rgba[idx + 1] = 14;
            g_hud_rgba[idx + 2] = 22;
            g_hud_rgba[idx + 3] = 195;
         }
      }
   }
}

static void hud_draw_text(int x0, int y0, int scale, const char *s,
                          uint8_t r, uint8_t g, uint8_t b)
{
   int cx = x0;
   for (; *s; s++) {
      char c = *s;
      if (c >= 'a' && c <= 'z')
         c = (char)(c - 'a' + 'A');
      if (c < 32 || c > 95)
         c = ' ';
      const uint8_t *glyph = font5x7[(int)c - 32];
      for (int row = 0; row < 7; row++) {
         uint8_t bits = glyph[row];
         for (int col = 0; col < 5; col++) {
            if (!(bits & (1u << (4 - col))))
               continue;
            for (int sy = 0; sy < scale; sy++) {
               int py = y0 + row * scale + sy;
               if (py < 0 || py >= HUD_H) continue;
               for (int sx = 0; sx < scale; sx++) {
                  int px = cx + col * scale + sx;
                  if (px < 0 || px >= HUD_W) continue;
                  int idx = (py * HUD_W + px) * 4;
                  g_hud_rgba[idx + 0] = r;
                  g_hud_rgba[idx + 1] = g;
                  g_hud_rgba[idx + 2] = b;
                  g_hud_rgba[idx + 3] = 255;
               }
            }
         }
      }
      cx += 6 * scale;
   }
}

static GLuint compile_shader(GLenum type, const char *src)
{
   GLuint sh = glCreateShader(type);
   GLint ok = 0;
   glShaderSource(sh, 1, &src, NULL);
   glCompileShader(sh);
   glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[1024];
      GLsizei n = 0;
      glGetShaderInfoLog(sh, sizeof(log), &n, log);
      fprintf(stderr, "shader err: %.*s\n", (int)n, log);
      glDeleteShader(sh);
      return 0;
   }
   return sh;
}

static GLuint link_program(const char *vs_src, const char *fs_src,
                           const char *a0, const char *a1)
{
   GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
   GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
   GLuint p;
   GLint ok = 0;
   if (!vs || !fs) return 0;
   p = glCreateProgram();
   glAttachShader(p, vs);
   glAttachShader(p, fs);
   if (a0) glBindAttribLocation(p, 0, a0);
   if (a1) glBindAttribLocation(p, 1, a1);
   glLinkProgram(p);
   glDeleteShader(vs);
   glDeleteShader(fs);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      char log[1024];
      GLsizei n = 0;
      glGetProgramInfoLog(p, sizeof(log), &n, log);
      fprintf(stderr, "link err: %.*s\n", (int)n, log);
      glDeleteProgram(p);
      return 0;
   }
   return p;
}

/* Build a smooth parametric 3D torus knot mesh (pos3 + norm3) */
#define KNOT_U 96
#define KNOT_V 20
static float g_knot_verts[(KNOT_U + 1) * (KNOT_V + 1) * 6];
static uint16_t g_knot_indices[KNOT_U * KNOT_V * 6];

static void knot_point(float u, float out[3])
{
   float p = 2.0f, q = 3.0f;
   float r = 0.52f * (2.0f + cosf(q * u));
   out[0] = r * cosf(p * u);
   out[1] = r * sinf(p * u);
   out[2] = 0.52f * sinf(q * u);
}

static void vec3_norm(float v[3])
{
   float l = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
   if (l > 1e-6f) { v[0] /= l; v[1] /= l; v[2] /= l; }
}

static void vec3_cross(const float a[3], const float b[3], float out[3])
{
   out[0] = a[1]*b[2] - a[2]*b[1];
   out[1] = a[2]*b[0] - a[0]*b[2];
   out[2] = a[0]*b[1] - a[1]*b[0];
}

static void build_torus_knot(void)
{
   const float tube_r = 0.24f;
   int vi = 0;
   for (int iu = 0; iu <= KNOT_U; iu++) {
      float u = (float)iu / (float)KNOT_U * (float)(2.0 * M_PI);
      float c0[3], c1[3], T[3], up[3] = {0, 0, 1}, N[3], B[3];
      knot_point(u, c0);
      knot_point(u + 0.005f, c1);
      T[0] = c1[0] - c0[0]; T[1] = c1[1] - c0[1]; T[2] = c1[2] - c0[2];
      vec3_norm(T);
      vec3_cross(T, up, N);
      if (N[0]*N[0] + N[1]*N[1] + N[2]*N[2] < 1e-4f) {
         up[0] = 1; up[1] = 0; up[2] = 0;
         vec3_cross(T, up, N);
      }
      vec3_norm(N);
      vec3_cross(T, N, B);
      vec3_norm(B);
      for (int iv = 0; iv <= KNOT_V; iv++) {
         float v = (float)iv / (float)KNOT_V * (float)(2.0 * M_PI);
         float cv = cosf(v), sv = sinf(v);
         float n[3] = {
            N[0]*cv + B[0]*sv,
            N[1]*cv + B[1]*sv,
            N[2]*cv + B[2]*sv
         };
         vec3_norm(n);
         g_knot_verts[vi++] = c0[0] + tube_r * n[0];
         g_knot_verts[vi++] = c0[1] + tube_r * n[1];
         g_knot_verts[vi++] = c0[2] + tube_r * n[2];
         g_knot_verts[vi++] = n[0];
         g_knot_verts[vi++] = n[1];
         g_knot_verts[vi++] = n[2];
      }
   }
   int ii = 0;
   for (int iu = 0; iu < KNOT_U; iu++) {
      for (int iv = 0; iv < KNOT_V; iv++) {
         uint16_t a = (uint16_t)(iu * (KNOT_V + 1) + iv);
         uint16_t b = (uint16_t)((iu + 1) * (KNOT_V + 1) + iv);
         uint16_t c = (uint16_t)((iu + 1) * (KNOT_V + 1) + iv + 1);
         uint16_t d = (uint16_t)(iu * (KNOT_V + 1) + iv + 1);
         g_knot_indices[ii++] = a; g_knot_indices[ii++] = b; g_knot_indices[ii++] = c;
         g_knot_indices[ii++] = a; g_knot_indices[ii++] = c; g_knot_indices[ii++] = d;
      }
   }
}

typedef int (*display_init_fn)(int, int);
typedef int (*display_create_window_nbuffers_fn)(EGLDisplay, EGLConfig,
   int, int, int, int, EGLNativeWindowType *, int *);

int main(int argc, char **argv)
{
   double duration_s = 15.0;
   int pace_60hz = 1;
   const int W = 1024, H = 480;
   EGLDisplay dpy;
   EGLConfig cfg;
   EGLContext ctx;
   EGLSurface surf;
   EGLint major = 0, minor = 0, ncfg = 0;
   EGLNativeWindowType native_win = 0;
   int kd_win = 0;
   void *disp_lib = NULL;

   static const EGLint cfg_attrs[] = {
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
      EGL_DEPTH_SIZE, 16, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
      EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_NONE
   };
   static const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };

   for (int i = 1; i < argc; i++) {
      if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc)
         duration_s = atof(argv[++i]);
      else if (strcmp(argv[i], "--uncapped") == 0)
         pace_60hz = 0;
   }

   signal(SIGINT, on_signal);
   signal(SIGTERM, on_signal);

   eglBindAPI(EGL_OPENGL_ES_API);
   dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &major, &minor) ||
       !eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
      fprintf(stderr, "qfd_mesa_demo: EGL init failed\n");
      return 1;
   }

   disp_lib = dlopen("/eso/lib/libdisplayinit.so", RTLD_NOW | RTLD_LOCAL);
   if (!disp_lib) disp_lib = dlopen("libdisplayinit.so", RTLD_NOW | RTLD_LOCAL);
   if (!disp_lib) {
      fprintf(stderr, "qfd_mesa_demo: dlopen(libdisplayinit) failed\n");
      return 1;
   }
   {
      display_init_fn d_init = (display_init_fn)dlsym(disp_lib, "display_init");
      display_create_window_nbuffers_fn d_win =
         (display_create_window_nbuffers_fn)dlsym(disp_lib, "display_create_window_nbuffers");
      if (!d_init || !d_win) {
         fprintf(stderr, "qfd_mesa_demo: libdisplayinit symbols missing\n");
         return 1;
      }
      d_init(0, 0);
      d_win(dpy, cfg, W, H, 43, 3, &native_win, &kd_win);
      if (!native_win) {
         fprintf(stderr, "qfd_mesa_demo: display_create_window_nbuffers failed\n");
         return 1;
      }
   }

   ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
   surf = eglCreateWindowSurface(dpy, cfg, native_win, NULL);
   if (ctx == EGL_NO_CONTEXT || surf == EGL_NO_SURFACE ||
       !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "qfd_mesa_demo: EGL context/surface failed\n");
      return 1;
   }
   eglSwapInterval(dpy, 0);

   const char *gl_vendor = (const char *)glGetString(GL_VENDOR);
   const char *gl_renderer = (const char *)glGetString(GL_RENDERER);
   const char *gl_version = (const char *)glGetString(GL_VERSION);
   if (!gl_vendor) gl_vendor = "UNKNOWN";
   if (!gl_renderer) gl_renderer = "UNKNOWN";
   if (!gl_version) gl_version = "UNKNOWN";
   fprintf(stderr, "qfd_mesa_demo: %s | %s | %s\n", gl_vendor, gl_renderer, gl_version);

   /* Background animated shader */
   const char *bg_vs =
      "attribute vec2 a_pos;\n"
      "varying vec2 v_uv;\n"
      "void main() { v_uv = a_pos * 0.5 + 0.5; gl_Position = vec4(a_pos, 0.999, 1.0); }\n";
   const char *bg_fs =
      "precision mediump float;\n"
      "uniform float u_time;\n"
      "varying vec2 v_uv;\n"
      "void main() {\n"
      "  vec2 p = v_uv * 2.0 - 1.0;\n"
      "  p.x *= 2.133;\n"
      "  float w1 = sin(p.x * 2.2 + u_time * 1.1) * cos(p.y * 2.5 - u_time * 0.8);\n"
      "  float w2 = sin(length(p) * 3.8 - u_time * 1.6);\n"
      "  float v = 0.5 + 0.5 * (w1 * 0.5 + w2 * 0.5);\n"
      "  vec3 c1 = vec3(0.03, 0.05, 0.11);\n"
      "  vec3 c2 = vec3(0.22, 0.03, 0.08);\n"
      "  vec3 c3 = vec3(0.04, 0.16, 0.24);\n"
      "  vec3 col = mix(c1, mix(c2, c3, 0.5 + 0.5 * sin(u_time * 0.5)), v * 0.85);\n"
      "  float grid = smoothstep(0.95, 1.0, abs(sin(p.x * 10.0 + u_time))) +\n"
      "               smoothstep(0.95, 1.0, abs(sin(p.y * 10.0)));\n"
      "  col += vec3(0.05, 0.09, 0.14) * grid * 0.35;\n"
      "  gl_FragColor = vec4(col, 1.0);\n"
      "}\n";

   /* 3D lit torus knot shader */
   const char *knot_vs =
      "precision mediump float;\n"
      "attribute vec3 a_pos;\n"
      "attribute vec3 a_norm;\n"
      "uniform float u_time;\n"
      "uniform float u_aspect;\n"
      "varying vec3 v_norm;\n"
      "varying vec3 v_pos;\n"
      "void main() {\n"
      "  float a = u_time * 0.85;\n"
      "  float b = u_time * 0.55;\n"
      "  float ca = cos(a), sa = sin(a);\n"
      "  float cb = cos(b), sb = sin(b);\n"
      "  vec3 p = a_pos;\n"
      "  vec3 n = a_norm;\n"
      "  p = vec3(p.x*ca + p.z*sa, p.y, -p.x*sa + p.z*ca);\n"
      "  n = vec3(n.x*ca + n.z*sa, n.y, -n.x*sa + n.z*ca);\n"
      "  p = vec3(p.x, p.y*cb - p.z*sb, p.y*sb + p.z*cb);\n"
      "  n = vec3(n.x, n.y*cb - n.z*sb, n.y*sb + n.z*cb);\n"
      "  p.x += 0.95;\n"
      "  p.z -= 3.8;\n"
      "  v_pos = p;\n"
      "  v_norm = normalize(n);\n"
      "  float fov = 1.65;\n"
      "  gl_Position = vec4(p.x * fov / u_aspect, p.y * fov, -p.z * 0.25 - 0.5, -p.z);\n"
      "}\n";
   const char *knot_fs =
      "precision mediump float;\n"
      "uniform float u_time;\n"
      "varying vec3 v_norm;\n"
      "varying vec3 v_pos;\n"
      "void main() {\n"
      "  vec3 N = normalize(v_norm);\n"
      "  vec3 V = normalize(-v_pos);\n"
      "  vec3 L1 = normalize(vec3(0.7, 0.8, 0.9));\n"
      "  vec3 L2 = normalize(vec3(-0.8, -0.4, 0.5));\n"
      "  float d1 = max(dot(N, L1), 0.0);\n"
      "  float d2 = max(dot(N, L2), 0.0);\n"
      "  vec3 H1 = normalize(L1 + V);\n"
      "  float spec = pow(max(dot(N, H1), 0.0), 36.0);\n"
      "  float rim = pow(1.0 - max(dot(N, V), 0.0), 2.5);\n"
      "  vec3 base = mix(vec3(0.88, 0.12, 0.22), vec3(0.10, 0.72, 0.96),\n"
      "                  0.5 + 0.5 * sin(N.y * 2.5 + u_time));\n"
      "  vec3 col = base * (0.18 + 0.82 * d1) + vec3(0.15, 0.35, 0.65) * d2 * 0.4;\n"
      "  col += vec3(1.0, 0.95, 0.92) * spec * 0.85 + vec3(0.95, 0.25, 0.4) * rim * 0.75;\n"
      "  gl_FragColor = vec4(col, 1.0);\n"
      "}\n";

   /* HUD overlay shader */
   const char *hud_vs =
      "attribute vec2 a_pos;\n"
      "attribute vec2 a_uv;\n"
      "varying vec2 v_uv;\n"
      "void main() { v_uv = a_uv; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
   const char *hud_fs =
      "precision mediump float;\n"
      "uniform sampler2D u_tex;\n"
      "varying vec2 v_uv;\n"
      "void main() { gl_FragColor = texture2D(u_tex, v_uv); }\n";

   GLuint prog_bg = link_program(bg_vs, bg_fs, "a_pos", NULL);
   GLuint prog_knot = link_program(knot_vs, knot_fs, "a_pos", "a_norm");
   GLuint prog_hud = link_program(hud_vs, hud_fs, "a_pos", "a_uv");
   if (!prog_bg || !prog_knot || !prog_hud) {
      fprintf(stderr, "qfd_mesa_demo: shader program failed\n");
      return 1;
   }

   build_torus_knot();

   GLuint vbo_bg, vbo_knot, ibo_knot, vbo_hud, tex_hud;
   static const float bg_quad[] = { -1,-1, 1,-1, -1,1, 1,1 };
   /* HUD panel on left side of 1024x480 screen */
   static const float hud_quad[] = {
      -0.96f,  0.22f, 0.0f, 1.0f,
       0.06f,  0.22f, 1.0f, 1.0f,
      -0.96f,  0.92f, 0.0f, 0.0f,
       0.06f,  0.92f, 1.0f, 0.0f,
   };

   glGenBuffers(1, &vbo_bg);
   glBindBuffer(GL_ARRAY_BUFFER, vbo_bg);
   glBufferData(GL_ARRAY_BUFFER, sizeof(bg_quad), bg_quad, GL_STATIC_DRAW);

   glGenBuffers(1, &vbo_knot);
   glBindBuffer(GL_ARRAY_BUFFER, vbo_knot);
   glBufferData(GL_ARRAY_BUFFER, sizeof(g_knot_verts), g_knot_verts, GL_STATIC_DRAW);

   glGenBuffers(1, &ibo_knot);
   glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo_knot);
   glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(g_knot_indices), g_knot_indices, GL_STATIC_DRAW);

   glGenBuffers(1, &vbo_hud);
   glBindBuffer(GL_ARRAY_BUFFER, vbo_hud);
   glBufferData(GL_ARRAY_BUFFER, sizeof(hud_quad), hud_quad, GL_STATIC_DRAW);

   glGenTextures(1, &tex_hud);
   glBindTexture(GL_TEXTURE_2D, tex_hud);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   hud_clear();
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, HUD_W, HUD_H, 0, GL_RGBA,
                GL_UNSIGNED_BYTE, g_hud_rgba);

   GLint u_bg_time = glGetUniformLocation(prog_bg, "u_time");
   GLint u_knot_time = glGetUniformLocation(prog_knot, "u_time");
   GLint u_knot_aspect = glGetUniformLocation(prog_knot, "u_aspect");
   GLint u_hud_tex = glGetUniformLocation(prog_hud, "u_tex");

   double t_start = now_sec();
   double t_fps = t_start;
   double next_frame_t = t_start;
   const double frame_period = 1.0 / 60.0;
   unsigned fps_frames = 0;
   double cur_fps = 60.0, cur_ms = 16.7;
   unsigned total_frames = 0;

   while (!g_stop) {
      double t_now = now_sec();
      double elapsed = t_now - t_start;
      if (elapsed >= duration_s)
         break;

      if (t_now - t_fps >= 0.5 || total_frames == 0) {
         if (fps_frames > 0) {
            double dt = t_now - t_fps;
            cur_fps = (double)fps_frames / dt;
            cur_ms = (dt * 1000.0) / (double)fps_frames;
         }
         t_fps = t_now;
         fps_frames = 0;

         char line1[80], line2[80], line3[80], line4[80];
         snprintf(line1, sizeof(line1), "AUDI MHI2Q  QNX 6.5  ADRENO 320");
         snprintf(line2, sizeof(line2), "GPU: %s  (%s)", gl_renderer, gl_vendor);
         snprintf(line3, sizeof(line3), "%.38s", gl_version);
         snprintf(line4, sizeof(line4), "FPS: %5.1f   FRAME: %4.1f MS   1024X480",
                  cur_fps, cur_ms);

         hud_clear();
         hud_draw_text(14, 14, 2, line1, 240, 65, 85);
         hud_draw_text(14, 46, 2, line2, 235, 240, 250);
         hud_draw_text(14, 78, 2, line3, 120, 215, 255);
         hud_draw_text(14, 114, 2, line4, 90, 255, 140);
         glBindTexture(GL_TEXTURE_2D, tex_hud);
         glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, HUD_W, HUD_H, GL_RGBA,
                         GL_UNSIGNED_BYTE, g_hud_rgba);
      }

      glViewport(0, 0, W, H);
      glClearColor(0.02f, 0.03f, 0.06f, 1.0f);
      glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

      /* 1. Animated background */
      glDisable(GL_DEPTH_TEST);
      glDisable(GL_BLEND);
      glUseProgram(prog_bg);
      glUniform1f(u_bg_time, (float)elapsed);
      glBindBuffer(GL_ARRAY_BUFFER, vbo_bg);
      glEnableVertexAttribArray(0);
      glDisableVertexAttribArray(1);
      glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

      /* 2. Rotating 3D lit torus knot */
      glEnable(GL_DEPTH_TEST);
      glUseProgram(prog_knot);
      glUniform1f(u_knot_time, (float)elapsed);
      glUniform1f(u_knot_aspect, (float)W / (float)H);
      glBindBuffer(GL_ARRAY_BUFFER, vbo_knot);
      glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo_knot);
      glEnableVertexAttribArray(0);
      glEnableVertexAttribArray(1);
      glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (const void *)0);
      glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (const void *)(3 * sizeof(float)));
      glDrawElements(GL_TRIANGLES, KNOT_U * KNOT_V * 6, GL_UNSIGNED_SHORT, (const void *)0);

      /* 3. Crisp HUD overlay */
      glDisable(GL_DEPTH_TEST);
      glEnable(GL_BLEND);
      glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
      glUseProgram(prog_hud);
      glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_2D, tex_hud);
      glUniform1i(u_hud_tex, 0);
      glBindBuffer(GL_ARRAY_BUFFER, vbo_hud);
      glEnableVertexAttribArray(0);
      glEnableVertexAttribArray(1);
      glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (const void *)0);
      glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (const void *)(2 * sizeof(float)));
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

      eglSwapBuffers(dpy, surf);
      fps_frames++;
      total_frames++;

      if (pace_60hz) {
         next_frame_t += frame_period;
         double rem = next_frame_t - now_sec();
         if (rem > 0.0005) {
            struct timespec req;
            req.tv_sec = (time_t)rem;
            req.tv_nsec = (long)((rem - (double)req.tv_sec) * 1e9);
            nanosleep(&req, NULL);
         } else if (rem < -frame_period) {
            next_frame_t = now_sec();
         }
      }
   }

   double total_dt = now_sec() - t_start;
   fprintf(stderr, "qfd_mesa_demo: rendered %u frames in %.2fs (avg %.1f FPS)\n",
           total_frames, total_dt, total_dt > 0 ? (double)total_frames / total_dt : 0.0);

   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroySurface(dpy, surf);
   eglDestroyContext(dpy, ctx);
   eglTerminate(dpy);
   if (disp_lib) dlclose(disp_lib);
   return 0;
}
