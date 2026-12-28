/* EGL core for the QNX EGL 1.4 / GLESv2 shim: display lifecycle (mutex +
 * refcount), 27-entry EGLConfig matrix, spec-compliant eglChooseConfig
 * filtering & Table 3.4 sorting, API-binding state, and shared globals. */
#include "qnx_egl_internal.h"

#define QNX_NUM_CONFIGS 27

QNX_EGL_HIDDEN struct qnx_egl_display g_default_dpy;
QNX_EGL_HIDDEN __thread EGLint g_last_error = EGL_SUCCESS;
static __thread EGLenum g_bound_api = EGL_OPENGL_ES_API;
QNX_EGL_HIDDEN __thread struct qnx_egl_context *g_cur_ctx = NULL;
QNX_EGL_HIDDEN __thread struct qnx_egl_surface *g_cur_draw = NULL;
QNX_EGL_HIDDEN __thread struct qnx_egl_surface *g_cur_read = NULL;
static pthread_mutex_t g_dpy_lock = PTHREAD_MUTEX_INITIALIZER;

#define QNX_STD_SURF_TYPE (EGL_WINDOW_BIT | EGL_PBUFFER_BIT | EGL_PIXMAP_BIT)
#define QNX_STD_REND_TYPE (EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT_KHR)

#define CFG_ROW(id, r, g, b, a, bsz, d, s, samp, sb, vis, cfmt, dfmt) \
   { (id), (r), (g), (b), (a), (bsz), (d), (s), (samp), (sb),         \
     QNX_STD_SURF_TYPE, QNX_STD_REND_TYPE, (vis), (cfmt), (dfmt) }

#define CFG_GROUP(base_id, samp, sb)                                          \
   CFG_ROW((base_id) + 0, 8, 8, 8, 8, 32, 24, 8, (samp), (sb),                \
           QNX_SCREEN_FORMAT_RGBA8888, PIPE_FORMAT_B8G8R8A8_UNORM,            \
           PIPE_FORMAT_Z24_UNORM_S8_UINT),                                    \
   CFG_ROW((base_id) + 1, 8, 8, 8, 8, 32, 16, 0, (samp), (sb),                \
           QNX_SCREEN_FORMAT_RGBA8888, PIPE_FORMAT_B8G8R8A8_UNORM,            \
           PIPE_FORMAT_Z16_UNORM),                                            \
   CFG_ROW((base_id) + 2, 8, 8, 8, 8, 32,  0, 0, (samp), (sb),                \
           QNX_SCREEN_FORMAT_RGBA8888, PIPE_FORMAT_B8G8R8A8_UNORM,            \
           PIPE_FORMAT_NONE),                                                 \
   CFG_ROW((base_id) + 3, 8, 8, 8, 0, 24, 24, 8, (samp), (sb),                \
           QNX_SCREEN_FORMAT_RGBX8888, PIPE_FORMAT_B8G8R8X8_UNORM,            \
           PIPE_FORMAT_Z24_UNORM_S8_UINT),                                    \
   CFG_ROW((base_id) + 4, 8, 8, 8, 0, 24, 16, 0, (samp), (sb),                \
           QNX_SCREEN_FORMAT_RGBX8888, PIPE_FORMAT_B8G8R8X8_UNORM,            \
           PIPE_FORMAT_Z16_UNORM),                                            \
   CFG_ROW((base_id) + 5, 8, 8, 8, 0, 24,  0, 0, (samp), (sb),                \
           QNX_SCREEN_FORMAT_RGBX8888, PIPE_FORMAT_B8G8R8X8_UNORM,            \
           PIPE_FORMAT_NONE),                                                 \
   CFG_ROW((base_id) + 6, 5, 6, 5, 0, 16, 24, 8, (samp), (sb),                \
           QNX_SCREEN_FORMAT_RGB565, PIPE_FORMAT_B5G6R5_UNORM,                \
           PIPE_FORMAT_Z24_UNORM_S8_UINT),                                    \
   CFG_ROW((base_id) + 7, 5, 6, 5, 0, 16, 16, 0, (samp), (sb),                \
           QNX_SCREEN_FORMAT_RGB565, PIPE_FORMAT_B5G6R5_UNORM,                \
           PIPE_FORMAT_Z16_UNORM),                                            \
   CFG_ROW((base_id) + 8, 5, 6, 5, 0, 16,  0, 0, (samp), (sb),                \
           QNX_SCREEN_FORMAT_RGB565, PIPE_FORMAT_B5G6R5_UNORM,                \
           PIPE_FORMAT_NONE)

static const struct qnx_egl_config g_configs[QNX_NUM_CONFIGS] = {
   CFG_GROUP(1,  0, 0), /* 0x MSAA: config_id 1..9   */
   CFG_GROUP(10, 2, 1), /* 2x MSAA: config_id 10..18 */
   CFG_GROUP(19, 4, 1), /* 4x MSAA: config_id 19..27 */
};

#undef CFG_GROUP
#undef CFG_ROW

QNX_EGL_HIDDEN int
qnx_msaa_enabled(void)
{
   const char *env = getenv("QFD_MSAA");
   return (!env || strcmp(env, "0") != 0) ? 1 : 0;
}

QNX_EGL_HIDDEN int
qnx_egl_trace_enabled(void)
{
   static int cached = -1;
   int val = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
   if (val < 0) {
      const char *env = getenv("QFD_EGL_TRACE");
      val = (env && strcmp(env, "0") != 0 && env[0] != '\0') ? 1 : 0;
      __atomic_store_n(&cached, val, __ATOMIC_RELEASE);
   }
   return val;
}

QNX_EGL_HIDDEN const struct qnx_egl_config *
qnx_lookup_config(EGLConfig cfg)
{
   const struct qnx_egl_config *c = (const struct qnx_egl_config *)cfg;

   if (!c)
      return NULL;
   for (unsigned i = 0; i < QNX_NUM_CONFIGS; i++) {
      if (c == &g_configs[i]) {
         if (c->samples > 0 && !qnx_msaa_enabled())
            return NULL;
         return c;
      }
   }
   return NULL;
}

QNX_EGL_HIDDEN void
set_error(EGLint err)
{
   g_last_error = err;
}

/* --- Exported QNX Mesa EGL 1.4 entry points (qnx_egl_*) --- */

QNX_EGL_EXPORT EGLint
qnx_egl_GetError(void)
{
   EGLint err = g_last_error;
   g_last_error = EGL_SUCCESS;
   return err;
}

QNX_EGL_EXPORT EGLDisplay
qnx_egl_GetDisplay(EGLNativeDisplayType display_id)
{
   pthread_mutex_lock(&g_dpy_lock);
   if (!__atomic_load_n(&g_default_dpy.initialized, __ATOMIC_ACQUIRE))
      g_default_dpy.native_display = display_id;
   pthread_mutex_unlock(&g_dpy_lock);
   set_error(EGL_SUCCESS);
   return (EGLDisplay)&g_default_dpy;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_Initialize(EGLDisplay dpy_in, EGLint *major, EGLint *minor)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;

   if (dpy != &g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_FALSE;
   }

   pthread_mutex_lock(&g_dpy_lock);
   if (dpy->init_count == 0) {
      (void)qnx_screen_init(&dpy->screen);
      glsl_type_singleton_init_or_ref();
      dpy->fscreen.screen = fd_screen_create(-1, NULL, NULL);
      if (!dpy->fscreen.screen) {
         glsl_type_singleton_decref();
         if (dpy->screen.lib && dpy->screen.owns_lib)
            dlclose(dpy->screen.lib);
         memset(&dpy->screen, 0, sizeof(dpy->screen));
         pthread_mutex_unlock(&g_dpy_lock);
         set_error(EGL_NOT_INITIALIZED);
         return EGL_FALSE;
      }
      dpy->fscreen.get_param = qnx_fscreen_get_param;
      dpy->fscreen.set_background_context = qnx_fscreen_set_background_context;
      dpy->fscreen.validate_egl_image = qnx_fscreen_validate_egl_image;
      dpy->fscreen.get_egl_image = qnx_fscreen_get_egl_image;
      dpy->next_drawable_id = 1;
      __atomic_store_n(&dpy->initialized, 1, __ATOMIC_RELEASE);
   }
   dpy->init_count++;
   pthread_mutex_unlock(&g_dpy_lock);

   if (major)
      *major = 1;
   if (minor)
      *minor = 4;
   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_Terminate(EGLDisplay dpy_in)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;

   if (dpy != &g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_FALSE;
   }

   pthread_mutex_lock(&g_dpy_lock);
   if (dpy->init_count <= 0) {
      pthread_mutex_unlock(&g_dpy_lock);
      set_error(EGL_SUCCESS);
      return EGL_TRUE;
   }

   dpy->init_count--;
   if (dpy->init_count == 0 &&
       __atomic_load_n(&dpy->initialized, __ATOMIC_ACQUIRE)) {
      if (g_cur_ctx || _mesa_glapi_get_context()) {
         qnx_finish_cur_glthread();
         st_api_make_current(NULL, NULL, NULL);
         _mesa_glapi_set_context(NULL);
         _mesa_glapi_set_dispatch(NULL);
      }
      g_cur_ctx = NULL;
      g_cur_draw = NULL;
      g_cur_read = NULL;
      qnx_egl_images_cleanup(dpy);
      qnx_egl_syncs_cleanup(dpy);
      if (dpy->fscreen.st_screen)
         st_screen_destroy(&dpy->fscreen);
      if (dpy->fscreen.screen)
         dpy->fscreen.screen->destroy(dpy->fscreen.screen);
      if (dpy->screen.lib && dpy->screen.owns_lib)
         dlclose(dpy->screen.lib);
      __atomic_store_n(&dpy->initialized, 0, __ATOMIC_RELEASE);
      dpy->init_count = 0;
      dpy->native_display = 0;
      dpy->next_drawable_id = 0;
      memset(&dpy->fscreen, 0, sizeof(dpy->fscreen));
      memset(&dpy->screen, 0, sizeof(dpy->screen));
      glsl_type_singleton_decref();
   }
   pthread_mutex_unlock(&g_dpy_lock);

   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}

QNX_EGL_EXPORT const char *
qnx_egl_QueryString(EGLDisplay dpy_in, EGLint name)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;

   if (dpy != &g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return NULL;
   }
   if (!__atomic_load_n(&dpy->initialized, __ATOMIC_ACQUIRE)) {
      set_error(EGL_NOT_INITIALIZED);
      return NULL;
   }
   set_error(EGL_SUCCESS);
   switch (name) {
   case EGL_VENDOR: {
      const char *v = getenv("QFD_EGL_VENDOR");
      return (v && *v) ? v : "Mesa Project";
   }
   case EGL_VERSION:
      return "1.4 Mesa Freedreno QNX";
   case EGL_CLIENT_APIS:
      return "OpenGL_ES";
   case EGL_EXTENSIONS:
      return "EGL_KHR_create_context EGL_KHR_surfaceless_context "
             "EGL_KHR_image EGL_KHR_image_base EGL_KHR_image_pixmap "
             "EGL_KHR_fence_sync EGL_KHR_get_all_proc_addresses";
   default:
      set_error(EGL_BAD_PARAMETER);
      return NULL;
   }
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_GetConfigs(EGLDisplay dpy_in, EGLConfig *configs,
                   EGLint config_size, EGLint *num_config)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;
   int msaa = qnx_msaa_enabled();
   EGLint count = 0;

   if (dpy != &g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_FALSE;
   }
   if (!__atomic_load_n(&dpy->initialized, __ATOMIC_ACQUIRE)) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_FALSE;
   }
   if (!num_config) {
      set_error(EGL_BAD_PARAMETER);
      return EGL_FALSE;
   }

   for (unsigned i = 0; i < QNX_NUM_CONFIGS; i++) {
      if (g_configs[i].samples > 0 && !msaa)
         continue;
      if (configs && count < config_size)
         configs[count] = (EGLConfig)&g_configs[i];
      count++;
   }
   if (configs && config_size <= 0)
      *num_config = 0;
   else if (configs)
      *num_config = (count < config_size) ? count : config_size;
   else
      *num_config = count;

   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}

struct qnx_choose_req {
   EGLint config_id;
   EGLint red_size;
   EGLint green_size;
   EGLint blue_size;
   EGLint alpha_size;
   EGLint luminance_size;
   EGLint alpha_mask_size;
   EGLint buffer_size;
   EGLint depth_size;
   EGLint stencil_size;
   EGLint samples;
   EGLint sample_buffers;
   EGLint surface_type;
   EGLint renderable_type;
   EGLint conformant;
   EGLint color_buffer_type;
   EGLint config_caveat;
   EGLint level;
   EGLint transparent_type;
   EGLint native_renderable;
   EGLint native_visual_id;
   EGLint native_visual_type;
   EGLint bind_rgb;
   EGLint bind_rgba;
   EGLint min_swap_interval;
   EGLint max_swap_interval;
   EGLint match_native_pixmap;
   int pixmap_format;
   int have_pixmap_format;
};

static int
qnx_config_matches(const struct qnx_egl_config *c,
                   const struct qnx_choose_req *req, int msaa_on)
{
   if (c->samples > 0 && !msaa_on)
      return 0;

   if (req->config_id != EGL_DONT_CARE)
      return c->config_id == req->config_id;

   if (req->have_pixmap_format && c->native_visual_id != req->pixmap_format)
      return 0;

   if (req->color_buffer_type != EGL_DONT_CARE &&
       req->color_buffer_type != EGL_RGB_BUFFER)
      return 0;

   if (req->config_caveat != EGL_DONT_CARE && req->config_caveat != EGL_NONE)
      return 0;

   if (req->level != EGL_DONT_CARE && req->level != 0)
      return 0;

   if (req->transparent_type != EGL_DONT_CARE &&
       req->transparent_type != EGL_NONE)
      return 0;

   if (req->native_renderable != EGL_DONT_CARE &&
       req->native_renderable != EGL_TRUE)
      return 0;

   if (req->native_visual_id != EGL_DONT_CARE &&
       c->native_visual_id != req->native_visual_id)
      return 0;

   if (req->native_visual_type != EGL_DONT_CARE &&
       req->native_visual_type != 0)
      return 0;

   if (req->bind_rgb != EGL_DONT_CARE && req->bind_rgb != EGL_TRUE)
      return 0;

   if (req->bind_rgba != EGL_DONT_CARE) {
      EGLint cfg_rgba = (c->alpha_size > 0) ? EGL_TRUE : EGL_FALSE;
      if (cfg_rgba != req->bind_rgba)
         return 0;
   }

   if (req->min_swap_interval != EGL_DONT_CARE && req->min_swap_interval != 0)
      return 0;

   if (req->max_swap_interval != EGL_DONT_CARE && req->max_swap_interval != 1)
      return 0;

   if (req->surface_type != EGL_DONT_CARE &&
       (c->surface_type & req->surface_type) != req->surface_type)
      return 0;

   if (req->renderable_type != EGL_DONT_CARE &&
       (c->renderable_type & req->renderable_type) != req->renderable_type)
      return 0;

   if (req->conformant != EGL_DONT_CARE &&
       (c->renderable_type & req->conformant) != req->conformant)
      return 0;

   if (req->buffer_size > 0 && c->buffer_size < req->buffer_size)
      return 0;
   if (req->red_size > 0 && c->red_size < req->red_size)
      return 0;
   if (req->green_size > 0 && c->green_size < req->green_size)
      return 0;
   if (req->blue_size > 0 && c->blue_size < req->blue_size)
      return 0;
   if (req->alpha_size > 0 && c->alpha_size < req->alpha_size)
      return 0;
   if (req->luminance_size > 0)
      return 0;
   if (req->alpha_mask_size > 0)
      return 0;
   if (req->depth_size > 0 && c->depth_size < req->depth_size)
      return 0;
   if (req->stencil_size > 0 && c->stencil_size < req->stencil_size)
      return 0;
   if (req->sample_buffers > 0 && c->sample_buffers < req->sample_buffers)
      return 0;
   if (req->samples > 0 && c->samples < req->samples)
      return 0;

   return 1;
}

static int
qnx_config_rgb_sum(const struct qnx_egl_config *c,
                   const struct qnx_choose_req *req)
{
   int sum = 0;
   if (req->red_size > 0)
      sum += c->red_size;
   if (req->green_size > 0)
      sum += c->green_size;
   if (req->blue_size > 0)
      sum += c->blue_size;
   if (req->alpha_size > 0)
      sum += c->alpha_size;
   return sum;
}

/* EGL 1.4 Table 3.4 deterministic sort order: return <0 if a precedes b. */
static int
qnx_config_cmp(const struct qnx_egl_config *a, const struct qnx_egl_config *b,
               const struct qnx_choose_req *req)
{
   int sum_a = qnx_config_rgb_sum(a, req);
   int sum_b = qnx_config_rgb_sum(b, req);

   if (sum_a != sum_b)
      return (sum_a > sum_b) ? -1 : 1;
   if (a->buffer_size != b->buffer_size)
      return (a->buffer_size < b->buffer_size) ? -1 : 1;
   if (a->sample_buffers != b->sample_buffers)
      return (a->sample_buffers < b->sample_buffers) ? -1 : 1;
   if (a->samples != b->samples)
      return (a->samples < b->samples) ? -1 : 1;
   if (a->depth_size != b->depth_size)
      return (a->depth_size < b->depth_size) ? -1 : 1;
   if (a->stencil_size != b->stencil_size)
      return (a->stencil_size < b->stencil_size) ? -1 : 1;
   return (a->config_id < b->config_id) ? -1 : (a->config_id > b->config_id);
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_ChooseConfig(EGLDisplay dpy_in, const EGLint *attrib_list,
                     EGLConfig *configs, EGLint config_size,
                     EGLint *num_config)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;
   struct qnx_choose_req req;
   const struct qnx_egl_config *matched[QNX_NUM_CONFIGS];
   int n_match = 0;
   int msaa = qnx_msaa_enabled();

   if (dpy != &g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_FALSE;
   }
   if (!__atomic_load_n(&dpy->initialized, __ATOMIC_ACQUIRE)) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_FALSE;
   }
   if (!num_config) {
      set_error(EGL_BAD_PARAMETER);
      return EGL_FALSE;
   }

   req.config_id = EGL_DONT_CARE;
   req.red_size = 0;
   req.green_size = 0;
   req.blue_size = 0;
   req.alpha_size = 0;
   req.luminance_size = 0;
   req.alpha_mask_size = 0;
   req.buffer_size = 0;
   req.depth_size = 0;
   req.stencil_size = 0;
   req.samples = 0;
   req.sample_buffers = 0;
   req.surface_type = EGL_WINDOW_BIT;
   req.renderable_type = EGL_DONT_CARE;
   req.conformant = EGL_DONT_CARE;
   req.color_buffer_type = EGL_RGB_BUFFER;
   req.config_caveat = EGL_DONT_CARE;
   req.level = 0;
   req.transparent_type = EGL_NONE;
   req.native_renderable = EGL_DONT_CARE;
   req.native_visual_id = EGL_DONT_CARE;
   req.native_visual_type = EGL_DONT_CARE;
   req.bind_rgb = EGL_DONT_CARE;
   req.bind_rgba = EGL_DONT_CARE;
   req.min_swap_interval = EGL_DONT_CARE;
   req.max_swap_interval = EGL_DONT_CARE;
   req.match_native_pixmap = EGL_NONE;
   req.pixmap_format = 0;
   req.have_pixmap_format = 0;

   if (attrib_list) {
      for (const EGLint *p = attrib_list; *p != EGL_NONE; p += 2) {
         EGLint attr = p[0];
         EGLint val = p[1];
         switch (attr) {
         case EGL_CONFIG_ID:           req.config_id = val; break;
         case EGL_BUFFER_SIZE:         req.buffer_size = val; break;
         case EGL_RED_SIZE:            req.red_size = val; break;
         case EGL_GREEN_SIZE:          req.green_size = val; break;
         case EGL_BLUE_SIZE:           req.blue_size = val; break;
         case EGL_ALPHA_SIZE:          req.alpha_size = val; break;
         case EGL_LUMINANCE_SIZE:      req.luminance_size = val; break;
         case EGL_ALPHA_MASK_SIZE:     req.alpha_mask_size = val; break;
         case EGL_DEPTH_SIZE:          req.depth_size = val; break;
         case EGL_STENCIL_SIZE:        req.stencil_size = val; break;
         case EGL_SAMPLES:             req.samples = val; break;
         case EGL_SAMPLE_BUFFERS:      req.sample_buffers = val; break;
         case EGL_SURFACE_TYPE:        req.surface_type = val; break;
         case EGL_RENDERABLE_TYPE:     req.renderable_type = val; break;
         case EGL_CONFORMANT:          req.conformant = val; break;
         case EGL_COLOR_BUFFER_TYPE:
            if (val != EGL_DONT_CARE && val != EGL_RGB_BUFFER &&
                val != EGL_LUMINANCE_BUFFER) {
               set_error(EGL_BAD_ATTRIBUTE);
               return EGL_FALSE;
            }
            req.color_buffer_type = val;
            break;
         case EGL_CONFIG_CAVEAT:
            if (val != EGL_DONT_CARE && val != EGL_NONE &&
                val != EGL_SLOW_CONFIG && val != EGL_NON_CONFORMANT_CONFIG) {
               set_error(EGL_BAD_ATTRIBUTE);
               return EGL_FALSE;
            }
            req.config_caveat = val;
            break;
         case EGL_LEVEL:               req.level = val; break;
         case EGL_TRANSPARENT_TYPE:
            if (val != EGL_DONT_CARE && val != EGL_NONE &&
                val != EGL_TRANSPARENT_RGB) {
               set_error(EGL_BAD_ATTRIBUTE);
               return EGL_FALSE;
            }
            req.transparent_type = val;
            break;
         case EGL_TRANSPARENT_RED_VALUE:
         case EGL_TRANSPARENT_GREEN_VALUE:
         case EGL_TRANSPARENT_BLUE_VALUE:
            break;
         case EGL_NATIVE_RENDERABLE:   req.native_renderable = val; break;
         case EGL_NATIVE_VISUAL_ID:    req.native_visual_id = val; break;
         case EGL_NATIVE_VISUAL_TYPE:  req.native_visual_type = val; break;
         case EGL_BIND_TO_TEXTURE_RGB: req.bind_rgb = val; break;
         case EGL_BIND_TO_TEXTURE_RGBA:req.bind_rgba = val; break;
         case EGL_MIN_SWAP_INTERVAL:   req.min_swap_interval = val; break;
         case EGL_MAX_SWAP_INTERVAL:   req.max_swap_interval = val; break;
         case EGL_MAX_PBUFFER_WIDTH:
         case EGL_MAX_PBUFFER_HEIGHT:
         case EGL_MAX_PBUFFER_PIXELS:
            break;
         case EGL_MATCH_NATIVE_PIXMAP: req.match_native_pixmap = val; break;
         default:
            set_error(EGL_BAD_ATTRIBUTE);
            return EGL_FALSE;
         }
      }
   }

   if (req.config_id == EGL_DONT_CARE &&
       req.match_native_pixmap != EGL_NONE &&
       req.match_native_pixmap != EGL_DONT_CARE) {
      void *pix = (void *)(uintptr_t)(uint32_t)req.match_native_pixmap;
      if (!pix || qnx_load_screen_fns(&dpy->screen) != 0) {
         set_error(EGL_BAD_ATTRIBUTE);
         return EGL_FALSE;
      }
      if (qnx_screen_retry_get_pixmap_iv(&dpy->screen, pix,
                                         QNX_SCREEN_PROPERTY_FORMAT,
                                         &req.pixmap_format) != 0) {
         void *buf = NULL;
         if (qnx_screen_retry_get_pixmap_pv(&dpy->screen, pix,
                                            QNX_SCREEN_PROPERTY_RENDER_BUFFERS,
                                            &buf) != 0 || !buf ||
             !dpy->screen.get_buffer_iv ||
             dpy->screen.get_buffer_iv(buf, QNX_SCREEN_PROPERTY_FORMAT,
                                       &req.pixmap_format) != 0) {
            set_error(EGL_BAD_ATTRIBUTE);
            return EGL_FALSE;
         }
      }
      req.have_pixmap_format = 1;
   }

   for (unsigned i = 0; i < QNX_NUM_CONFIGS; i++) {
      if (qnx_config_matches(&g_configs[i], &req, msaa))
         matched[n_match++] = &g_configs[i];
   }

   for (int i = 1; i < n_match; i++) {
      const struct qnx_egl_config *key = matched[i];
      int j = i - 1;
      while (j >= 0 && qnx_config_cmp(key, matched[j], &req) < 0) {
         matched[j + 1] = matched[j];
         j--;
      }
      matched[j + 1] = key;
   }

   if (!configs) {
      *num_config = n_match;
   } else if (config_size <= 0) {
      *num_config = 0;
   } else {
      EGLint out = (n_match < config_size) ? n_match : config_size;
      for (EGLint i = 0; i < out; i++)
         configs[i] = (EGLConfig)matched[i];
      *num_config = out;
   }

   if (qnx_egl_trace_enabled()) {
      fprintf(stderr,
              "qnx_egl_trace: ChooseConfig req(rgba=%d,%d,%d,%d d=%d s=%d samp=%d/%d stype=0x%x rtype=0x%x) -> n_match=%d first_id=%d\n",
              req.red_size, req.green_size, req.blue_size, req.alpha_size,
              req.depth_size, req.stencil_size, req.sample_buffers, req.samples,
              req.surface_type, req.renderable_type, n_match,
              n_match > 0 ? matched[0]->config_id : -1);
   }

   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_GetConfigAttrib(EGLDisplay dpy_in, EGLConfig config,
                        EGLint attribute, EGLint *value)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;
   const struct qnx_egl_config *cfg;

   if (dpy != &g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_FALSE;
   }
   if (!__atomic_load_n(&dpy->initialized, __ATOMIC_ACQUIRE)) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_FALSE;
   }
   cfg = qnx_lookup_config(config);
   if (!cfg) {
      set_error(EGL_BAD_CONFIG);
      return EGL_FALSE;
   }
   if (!value) {
      set_error(EGL_BAD_PARAMETER);
      return EGL_FALSE;
   }

   set_error(EGL_SUCCESS);
   switch (attribute) {
   case EGL_CONFIG_ID:              *value = cfg->config_id; break;
   case EGL_BUFFER_SIZE:            *value = cfg->buffer_size; break;
   case EGL_RED_SIZE:               *value = cfg->red_size; break;
   case EGL_GREEN_SIZE:             *value = cfg->green_size; break;
   case EGL_BLUE_SIZE:              *value = cfg->blue_size; break;
   case EGL_ALPHA_SIZE:             *value = cfg->alpha_size; break;
   case EGL_LUMINANCE_SIZE:         *value = 0; break;
   case EGL_ALPHA_MASK_SIZE:        *value = 0; break;
   case EGL_DEPTH_SIZE:             *value = cfg->depth_size; break;
   case EGL_STENCIL_SIZE:           *value = cfg->stencil_size; break;
   case EGL_SAMPLES:                *value = cfg->samples; break;
   case EGL_SAMPLE_BUFFERS:         *value = cfg->sample_buffers; break;
   case EGL_SURFACE_TYPE:           *value = cfg->surface_type; break;
   case EGL_RENDERABLE_TYPE:        *value = cfg->renderable_type; break;
   case EGL_CONFORMANT:             *value = cfg->renderable_type; break;
   case EGL_COLOR_BUFFER_TYPE:      *value = EGL_RGB_BUFFER; break;
   case EGL_CONFIG_CAVEAT:          *value = EGL_NONE; break;
   case EGL_NATIVE_RENDERABLE:      *value = EGL_TRUE; break;
   case EGL_NATIVE_VISUAL_ID:       *value = cfg->native_visual_id; break;
   case EGL_NATIVE_VISUAL_TYPE:     *value = 0; break;
   case EGL_MAX_PBUFFER_WIDTH:      *value = 4096; break;
   case EGL_MAX_PBUFFER_HEIGHT:     *value = 4096; break;
   case EGL_MAX_PBUFFER_PIXELS:     *value = 4096 * 4096; break;
   case EGL_MIN_SWAP_INTERVAL:      *value = 0; break;
   case EGL_MAX_SWAP_INTERVAL:      *value = 1; break;
   case EGL_TRANSPARENT_TYPE:       *value = EGL_NONE; break;
   case EGL_TRANSPARENT_RED_VALUE:
   case EGL_TRANSPARENT_GREEN_VALUE:
   case EGL_TRANSPARENT_BLUE_VALUE: *value = 0; break;
   case EGL_LEVEL:                  *value = 0; break;
   case EGL_BIND_TO_TEXTURE_RGB:    *value = EGL_TRUE; break;
   case EGL_BIND_TO_TEXTURE_RGBA:
      *value = (cfg->alpha_size > 0) ? EGL_TRUE : EGL_FALSE;
      break;
   default:
      set_error(EGL_BAD_ATTRIBUTE);
      return EGL_FALSE;
   }
   return EGL_TRUE;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_BindAPI(EGLenum api)
{
   if (api != EGL_OPENGL_ES_API) {
      set_error(EGL_BAD_PARAMETER);
      return EGL_FALSE;
   }
   g_bound_api = api;
   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}

QNX_EGL_EXPORT EGLenum
qnx_egl_QueryAPI(void)
{
   return g_bound_api;
}
