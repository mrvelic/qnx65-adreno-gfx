/* EGL core for the QNX EGL 1.4 / GLESv2 shim: display lifecycle, the single
 * fake EGLConfig token, API-binding state, and every shared global the other
 * QNX EGL TUs reference.  Surface, swap and context entry points live in
 * qnx_egl_surface.c, qnx_egl_swap.c and qnx_egl_context.c. */
#include "qnx_egl_internal.h"

QNX_EGL_HIDDEN struct qnx_egl_display g_default_dpy;
QNX_EGL_HIDDEN __thread EGLint g_last_error = EGL_SUCCESS;
static EGLenum g_bound_api = EGL_OPENGL_ES_API;
QNX_EGL_HIDDEN __thread struct qnx_egl_context *g_cur_ctx = NULL;
QNX_EGL_HIDDEN __thread struct qnx_egl_surface *g_cur_draw = NULL;
QNX_EGL_HIDDEN __thread struct qnx_egl_surface *g_cur_read = NULL;
QNX_EGL_HIDDEN int g_single_config_token = 1;
QNX_EGL_HIDDEN int g_nods_config_token = 2;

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
   (void)display_id;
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
   if (!dpy->initialized) {
      glsl_type_singleton_init_or_ref();
      dpy->fscreen.screen = fd_screen_create(-1, NULL, NULL);
      if (!dpy->fscreen.screen) {
         glsl_type_singleton_decref();
         set_error(EGL_NOT_INITIALIZED);
         return EGL_FALSE;
      }
      dpy->fscreen.get_param = qnx_fscreen_get_param;
      dpy->fscreen.set_background_context = qnx_fscreen_set_background_context;
      dpy->next_drawable_id = 1;
      dpy->initialized = 1;
   }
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
   if (dpy->initialized) {
      if (g_cur_ctx || _mesa_glapi_get_context()) {
         qnx_finish_cur_glthread();
         st_api_make_current(NULL, NULL, NULL);
         _mesa_glapi_set_context(NULL);
         _mesa_glapi_set_dispatch(NULL);
      }
      g_cur_ctx = NULL;
      g_cur_draw = NULL;
      g_cur_read = NULL;
      if (dpy->fscreen.st_screen)
         st_screen_destroy(&dpy->fscreen);
      if (dpy->fscreen.screen)
         dpy->fscreen.screen->destroy(dpy->fscreen.screen);
      if (dpy->screen.lib)
         dlclose(dpy->screen.lib);
      memset(dpy, 0, sizeof(*dpy));
      glsl_type_singleton_decref();
   }
   g_cur_ctx = NULL;
   g_cur_draw = NULL;
   g_cur_read = NULL;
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
   if (!dpy->initialized) {
      set_error(EGL_NOT_INITIALIZED);
      return NULL;
   }
   set_error(EGL_SUCCESS);
   switch (name) {
   case EGL_VENDOR:
      return "Mesa Project (Freedreno QNX)";
   case EGL_VERSION:
      return "1.4 Mesa Freedreno QNX";
   case EGL_CLIENT_APIS:
      return "OpenGL_ES";
   case EGL_EXTENSIONS:
      return "EGL_KHR_create_context EGL_KHR_surfaceless_context";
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

   if (dpy != &g_default_dpy || !dpy->initialized) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_FALSE;
   }
   if (!num_config) {
      set_error(EGL_BAD_PARAMETER);
      return EGL_FALSE;
   }
   if (!configs) {
      *num_config = 2;
      set_error(EGL_SUCCESS);
      return EGL_TRUE;
   }
   if (config_size >= 2) {
      configs[0] = (EGLConfig)&g_single_config_token;
      configs[1] = (EGLConfig)&g_nods_config_token;
      *num_config = 2;
   } else if (config_size == 1) {
      configs[0] = (EGLConfig)&g_single_config_token;
      *num_config = 1;
   } else {
      *num_config = 0;
   }
   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_ChooseConfig(EGLDisplay dpy_in, const EGLint *attrib_list,
                     EGLConfig *configs, EGLint config_size,
                     EGLint *num_config)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;
   int req_depth = -1;
   int req_stencil = -1;

   if (dpy != &g_default_dpy || !dpy->initialized) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_FALSE;
   }
   if (!num_config) {
      set_error(EGL_BAD_PARAMETER);
      return EGL_FALSE;
   }
   if (attrib_list) {
      for (const EGLint *p = attrib_list; *p != EGL_NONE; p += 2) {
         if (p[0] == EGL_DEPTH_SIZE)
            req_depth = p[1];
         else if (p[0] == EGL_STENCIL_SIZE)
            req_stencil = p[1];
      }
   }

   /* Return the zero-depth/stencil config (id=2) first when caller explicitly
    * requests depth=0 and stencil=0 (e.g. RetroArch qnx_ctx.c), doubling FBO 0
    * GMEM bin size; otherwise return Z24S8 (id=1). */
   if (req_depth == 0 && (req_stencil == 0 || req_stencil == -1)) {
      if (!configs) {
         *num_config = 2;
      } else if (config_size >= 2) {
         configs[0] = (EGLConfig)&g_nods_config_token;
         configs[1] = (EGLConfig)&g_single_config_token;
         *num_config = 2;
      } else if (config_size == 1) {
         configs[0] = (EGLConfig)&g_nods_config_token;
         *num_config = 1;
      } else {
         *num_config = 0;
      }
      set_error(EGL_SUCCESS);
      return EGL_TRUE;
   }

   if (!configs) {
      *num_config = 1;
   } else if (config_size >= 1) {
      configs[0] = (EGLConfig)&g_single_config_token;
      *num_config = 1;
   } else {
      *num_config = 0;
   }
   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_GetConfigAttrib(EGLDisplay dpy_in, EGLConfig config,
                        EGLint attribute, EGLint *value)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;

   if (dpy != &g_default_dpy || !dpy->initialized) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_FALSE;
   }
   if (!qnx_is_valid_config(config) || !value) {
      set_error(EGL_BAD_CONFIG);
      return EGL_FALSE;
   }

   int has_ds = qnx_config_has_ds(config);
   set_error(EGL_SUCCESS);
   switch (attribute) {
   case EGL_CONFIG_ID:              *value = has_ds ? 1 : 2; break;
   case EGL_BUFFER_SIZE:            *value = 32; break;
   case EGL_RED_SIZE:               *value = 8; break;
   case EGL_GREEN_SIZE:             *value = 8; break;
   case EGL_BLUE_SIZE:              *value = 8; break;
   case EGL_ALPHA_SIZE:             *value = 8; break;
   case EGL_DEPTH_SIZE:             *value = has_ds ? 24 : 0; break;
   case EGL_STENCIL_SIZE:           *value = has_ds ? 8 : 0; break;
   case EGL_SAMPLES:                *value = 0; break;
   case EGL_SAMPLE_BUFFERS:         *value = 0; break;
   case EGL_SURFACE_TYPE:           *value = EGL_WINDOW_BIT | EGL_PBUFFER_BIT; break;
   case EGL_RENDERABLE_TYPE:        *value = EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT_KHR; break;
   case EGL_CONFORMANT:             *value = EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT_KHR; break;
   case EGL_CONFIG_CAVEAT:          *value = EGL_NONE; break;
   case EGL_NATIVE_RENDERABLE:      *value = EGL_TRUE; break;
   case EGL_NATIVE_VISUAL_ID:       *value = QNX_SCREEN_FORMAT_RGBA8888; break;
   case EGL_NATIVE_VISUAL_TYPE:     *value = 0; break;
   case EGL_MAX_PBUFFER_WIDTH:      *value = 4096; break;
   case EGL_MAX_PBUFFER_HEIGHT:     *value = 4096; break;
   case EGL_MAX_PBUFFER_PIXELS:     *value = 4096 * 4096; break;
   case EGL_MIN_SWAP_INTERVAL:      *value = 0; break;
   case EGL_MAX_SWAP_INTERVAL:      *value = 1; break;
   case EGL_TRANSPARENT_TYPE:       *value = EGL_NONE; break;
   case EGL_LEVEL:                  *value = 0; break;
   case EGL_BIND_TO_TEXTURE_RGB:    *value = EGL_TRUE; break;
   case EGL_BIND_TO_TEXTURE_RGBA:   *value = EGL_TRUE; break;
   default:                         *value = 0; break;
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
