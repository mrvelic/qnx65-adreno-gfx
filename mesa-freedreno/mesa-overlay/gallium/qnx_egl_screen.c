/* Gallium-side screen glue for the QNX EGL shim: libscreen dlopen/loading,
 * the pipe_frontend_screen stubs, linear color resource creation and the
 * default st_visual initializer shared with the surface and context TUs. */
#include "qnx_egl_internal.h"

QNX_EGL_HIDDEN int
qnx_load_screen_fns(struct qnx_screen_fns *fns)
{
   static const char *const paths[] = {
      "/proc/boot/libscreen.so.1",
      "libscreen.so.1",
      "libscreen.so"
   };

   if (fns->lib)
      return 0;

   for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
      fns->lib = dlopen(paths[i], RTLD_NOW | RTLD_LOCAL);
      if (fns->lib)
         break;
   }
   if (!fns->lib)
      return -1;

   fns->get_window_iv =
      (qnx_screen_get_window_iv_fn)dlsym(fns->lib,
                                         "screen_get_window_property_iv");
   fns->set_window_iv =
      (qnx_screen_set_window_iv_fn)dlsym(fns->lib,
                                         "screen_set_window_property_iv");
   fns->get_window_pv =
      (qnx_screen_get_window_pv_fn)dlsym(fns->lib,
                                         "screen_get_window_property_pv");
   fns->get_buffer_iv =
      (qnx_screen_get_buffer_iv_fn)dlsym(fns->lib,
                                         "screen_get_buffer_property_iv");
   fns->get_buffer_pv =
      (qnx_screen_get_buffer_pv_fn)dlsym(fns->lib,
                                         "screen_get_buffer_property_pv");
   fns->get_buffer_llv =
      (qnx_screen_get_buffer_llv_fn)dlsym(fns->lib,
                                          "screen_get_buffer_property_llv");
   fns->post_window =
      (qnx_screen_post_window_fn)dlsym(fns->lib, "screen_post_window");

   if (!fns->get_window_iv || !fns->get_window_pv ||
       !fns->get_buffer_iv || !fns->get_buffer_pv ||
       !fns->get_buffer_llv || !fns->post_window) {
      dlclose(fns->lib);
      memset(fns, 0, sizeof(*fns));
      return -1;
   }
   return 0;
}

QNX_EGL_HIDDEN int
qnx_fscreen_get_param(struct pipe_frontend_screen *fscreen,
                      enum st_manager_param param)
{
   (void)fscreen;
   (void)param;
   return 0;
}

QNX_EGL_HIDDEN void
qnx_fscreen_set_background_context(struct st_context *st,
                                   struct util_queue_monitoring *queue_info)
{
   (void)st;
   (void)queue_info;
}

QNX_EGL_HIDDEN struct pipe_resource *
qnx_create_linear_color(struct pipe_screen *pscreen, unsigned width,
                        unsigned height, enum pipe_format fmt)
{
   struct pipe_resource templ = {0};

   templ.target = PIPE_TEXTURE_2D;
   templ.format = fmt;
   templ.width0 = width;
   templ.height0 = height;
   templ.depth0 = 1;
   templ.array_size = 1;
   templ.nr_samples = 1;
   templ.nr_storage_samples = 1;
   templ.usage = PIPE_USAGE_DEFAULT;
   templ.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW |
                PIPE_BIND_LINEAR;
   return pscreen->resource_create(pscreen, &templ);
}

QNX_EGL_HIDDEN void
qnx_init_visual_for_config(struct st_visual *v, int has_ds)
{
   memset(v, 0, sizeof(*v));
   v->buffer_mask = ST_ATTACHMENT_BACK_LEFT_MASK;
   /* QNX SCREEN_FORMAT_RGBA8888 (8) is 0xAARRGGBB in little-endian memory
    * order [B, G, R, A], which maps to PIPE_FORMAT_B8G8R8A8_UNORM. */
   v->color_format = PIPE_FORMAT_B8G8R8A8_UNORM;
   if (has_ds) {
      v->buffer_mask |= ST_ATTACHMENT_DEPTH_STENCIL_MASK;
      v->depth_stencil_format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
   } else {
      v->depth_stencil_format = PIPE_FORMAT_NONE;
   }
   v->samples = 0;
}

QNX_EGL_HIDDEN void
qnx_init_default_visual(struct st_visual *v)
{
   qnx_init_visual_for_config(v, 1);
}
