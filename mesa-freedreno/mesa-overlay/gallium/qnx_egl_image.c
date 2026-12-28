/* EGL_KHR_image / EGL_KHR_image_pixmap implementation for the QNX EGL shim:
 * imports RGB and 2-plane linear NV12 QNX Screen pixmaps into Gallium
 * pipe_resources and exposes them via pipe_frontend_screen callbacks. */
#include "qnx_egl_internal.h"

#define QNX_EGL_IMAGE_MAGIC 0x51494D47u

struct qnx_egl_image {
   uint32_t magic;
   struct qnx_egl_display *dpy;
   EGLenum target;
   EGLClientBuffer buffer;
   void *native_pixmap;
   struct pipe_resource *rsc;
   enum pipe_format format;
   struct qnx_egl_image *next;
};

static pthread_mutex_t g_img_lock = PTHREAD_MUTEX_INITIALIZER;
static struct qnx_egl_image *g_live_images = NULL;

static struct qnx_egl_image *
qnx_image_find_locked(void *ptr)
{
   for (struct qnx_egl_image *cur = g_live_images; cur != NULL; cur = cur->next) {
      if ((void *)cur == ptr)
         return cur;
   }
   return NULL;
}

static void
qnx_image_free_obj(struct qnx_egl_display *dpy, struct qnx_egl_image *img)
{
   pipe_resource_reference(&img->rsc, NULL);
   if (img->native_pixmap && dpy && dpy->screen.unref_pixmap)
      dpy->screen.unref_pixmap(img->native_pixmap);
   free(img);
}

QNX_EGL_HIDDEN void
qnx_egl_images_cleanup(struct qnx_egl_display *dpy)
{
   struct qnx_egl_image *to_free = NULL;
   struct qnx_egl_image **pp;

   if (!dpy)
      return;

   pthread_mutex_lock(&g_img_lock);
   pp = &g_live_images;
   while (*pp) {
      struct qnx_egl_image *cur = *pp;
      if (cur->dpy == dpy) {
         *pp = cur->next;
         cur->magic = 0;
         cur->next = to_free;
         to_free = cur;
      } else {
         pp = &cur->next;
      }
   }
   pthread_mutex_unlock(&g_img_lock);

   while (to_free) {
      struct qnx_egl_image *next = to_free->next;
      qnx_image_free_obj(dpy, to_free);
      to_free = next;
   }
}

QNX_EGL_HIDDEN bool
qnx_fscreen_validate_egl_image(struct pipe_frontend_screen *fscreen,
                               void *egl_image)
{
   struct qnx_egl_image *img;
   bool valid = false;

   if (fscreen != &g_default_dpy.fscreen || !egl_image)
      return false;

   pthread_mutex_lock(&g_img_lock);
   img = qnx_image_find_locked(egl_image);
   if (img && img->magic == QNX_EGL_IMAGE_MAGIC &&
       img->dpy == &g_default_dpy && img->rsc != NULL) {
      valid = true;
   }
   pthread_mutex_unlock(&g_img_lock);
   return valid;
}

QNX_EGL_HIDDEN bool
qnx_fscreen_get_egl_image(struct pipe_frontend_screen *fscreen,
                          void *egl_image, struct st_egl_image *out)
{
   struct qnx_egl_image *img;
   bool ok = false;

   if (!out || fscreen != &g_default_dpy.fscreen || !egl_image)
      return false;

   memset(out, 0, sizeof(*out));
   pthread_mutex_lock(&g_img_lock);
   img = qnx_image_find_locked(egl_image);
   if (img && img->magic == QNX_EGL_IMAGE_MAGIC &&
       img->dpy == &g_default_dpy && img->rsc != NULL) {
      pipe_resource_reference(&out->texture, img->rsc);
      out->format = img->format;
      out->level = 0;
      out->layer = 0;
      out->internalformat = (img->format == PIPE_FORMAT_NV12 ||
                             util_format_has_alpha(img->format))
                               ? GL_RGBA
                               : GL_RGB;
      out->yuv_color_space = __DRI_YUV_COLOR_SPACE_ITU_REC601;
      out->yuv_range = __DRI_YUV_NARROW_RANGE;
      out->imported_dmabuf = false;
      ok = true;
   }
   pthread_mutex_unlock(&g_img_lock);
   return ok;
}

QNX_EGL_EXPORT EGLImageKHR
qnx_egl_CreateImageKHR(EGLDisplay dpy_in, EGLContext ctx_in, EGLenum target,
                       EGLClientBuffer buffer, const EGLint *attrib_list)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;
   struct pipe_screen *pscreen;
   struct qnx_screen_buf_info binfo;
   struct qnx_egl_image *img;
   void *pixmap = (void *)buffer;
   void *screen_buf = NULL;
   enum pipe_format pipe_fmt;
   int reffed = 0;

   if (dpy != &g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_NO_IMAGE_KHR;
   }
   if (!__atomic_load_n(&dpy->initialized, __ATOMIC_ACQUIRE)) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_NO_IMAGE_KHR;
   }
   if (target != EGL_NATIVE_PIXMAP_KHR || ctx_in != EGL_NO_CONTEXT) {
      set_error(EGL_BAD_PARAMETER);
      return EGL_NO_IMAGE_KHR;
   }
   if (attrib_list) {
      for (const EGLint *p = attrib_list; *p != EGL_NONE; p += 2) {
         if (p[0] == EGL_IMAGE_PRESERVED_KHR) {
            if (p[1] != EGL_TRUE && p[1] != EGL_FALSE) {
               set_error(EGL_BAD_PARAMETER);
               return EGL_NO_IMAGE_KHR;
            }
         } else {
            set_error(EGL_BAD_PARAMETER);
            return EGL_NO_IMAGE_KHR;
         }
      }
   }
   if (!pixmap || qnx_load_screen_fns(&dpy->screen) != 0 ||
       !dpy->screen.get_pixmap_pv) {
      set_error(EGL_BAD_NATIVE_PIXMAP);
      return EGL_NO_IMAGE_KHR;
   }

   if (dpy->screen.ref_pixmap) {
      if (qnx_screen_retry_ref_pixmap(&dpy->screen, pixmap) != 0) {
         set_error(EGL_BAD_NATIVE_PIXMAP);
         return EGL_NO_IMAGE_KHR;
      }
      reffed = 1;
   }

   if (qnx_screen_retry_get_pixmap_pv(&dpy->screen, pixmap,
                                      QNX_SCREEN_PROPERTY_RENDER_BUFFERS,
                                      &screen_buf) != 0 || !screen_buf) {
      if (qnx_screen_retry_get_pixmap_pv(&dpy->screen, pixmap,
                                         QNX_SCREEN_PROPERTY_FRONT_BUFFER,
                                         &screen_buf) != 0 || !screen_buf) {
         if (reffed && dpy->screen.unref_pixmap)
            dpy->screen.unref_pixmap(pixmap);
         set_error(EGL_BAD_NATIVE_PIXMAP);
         return EGL_NO_IMAGE_KHR;
      }
   }

   if (qnx_query_screen_buffer(&dpy->screen, screen_buf, &binfo) != 0) {
      if (reffed && dpy->screen.unref_pixmap)
         dpy->screen.unref_pixmap(pixmap);
      set_error(EGL_BAD_NATIVE_PIXMAP);
      return EGL_NO_IMAGE_KHR;
   }

   pipe_fmt = qnx_screen_format_to_pipe(binfo.screen_format);
   if (pipe_fmt == PIPE_FORMAT_NONE) {
      if (reffed && dpy->screen.unref_pixmap)
         dpy->screen.unref_pixmap(pixmap);
      set_error(EGL_BAD_PARAMETER);
      return EGL_NO_IMAGE_KHR;
   }

   img = (struct qnx_egl_image *)calloc(1, sizeof(*img));
   if (!img) {
      if (reffed && dpy->screen.unref_pixmap)
         dpy->screen.unref_pixmap(pixmap);
      set_error(EGL_BAD_ALLOC);
      return EGL_NO_IMAGE_KHR;
   }

   pscreen = dpy->fscreen.screen;
   if (pipe_fmt == PIPE_FORMAT_NV12) {
      struct fd_bo *shared_bo = NULL;
      struct pipe_resource *plane0;
      struct pipe_resource *plane1 = NULL;

      plane0 = qnx_import_screen_buf_plane(pscreen, &shared_bo, &binfo,
                                           PIPE_FORMAT_R8_UNORM,
                                           (unsigned)binfo.dims[0],
                                           (unsigned)binfo.dims[1],
                                           (unsigned)binfo.stride,
                                           (unsigned)binfo.planar_offsets[0],
                                           PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_LINEAR,
                                           QNX_GSL_SMMU_FLAGS_SCREEN);
      if (plane0) {
         plane1 = qnx_import_screen_buf_plane(pscreen, &shared_bo, &binfo,
                                              PIPE_FORMAT_R8G8_UNORM,
                                              (unsigned)binfo.dims[0] / 2u,
                                              (unsigned)binfo.dims[1] / 2u,
                                              (unsigned)binfo.stride,
                                              (unsigned)binfo.planar_offsets[1],
                                              PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_LINEAR,
                                              QNX_GSL_SMMU_FLAGS_SCREEN);
      }
      if (shared_bo)
         fd_bo_del(shared_bo);
      if (!plane0 || !plane1) {
         pipe_resource_reference(&plane0, NULL);
         pipe_resource_reference(&plane1, NULL);
         free(img);
         if (reffed && dpy->screen.unref_pixmap)
            dpy->screen.unref_pixmap(pixmap);
         set_error(EGL_BAD_ALLOC);
         return EGL_NO_IMAGE_KHR;
      }
      plane0->next = plane1;
      img->rsc = plane0;
      img->format = PIPE_FORMAT_NV12;
   } else {
      struct pipe_resource *rsc =
         qnx_import_screen_buf(pscreen, &binfo, pipe_fmt,
                               PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET |
                               PIPE_BIND_LINEAR,
                               QNX_GSL_SMMU_FLAGS_SCREEN);
      if (!rsc) {
         free(img);
         if (reffed && dpy->screen.unref_pixmap)
            dpy->screen.unref_pixmap(pixmap);
         set_error(EGL_BAD_ALLOC);
         return EGL_NO_IMAGE_KHR;
      }
      img->rsc = rsc;
      img->format = pipe_fmt;
   }

   img->magic = QNX_EGL_IMAGE_MAGIC;
   img->dpy = dpy;
   img->target = target;
   img->buffer = buffer;
   img->native_pixmap = reffed ? pixmap : NULL;

   pthread_mutex_lock(&g_img_lock);
   img->next = g_live_images;
   g_live_images = img;
   pthread_mutex_unlock(&g_img_lock);

   set_error(EGL_SUCCESS);
   return (EGLImageKHR)img;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_DestroyImageKHR(EGLDisplay dpy_in, EGLImageKHR image)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;
   struct qnx_egl_image *img = NULL;
   struct qnx_egl_image **pp;

   if (dpy != &g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_FALSE;
   }
   if (!image) {
      set_error(EGL_BAD_PARAMETER);
      return EGL_FALSE;
   }

   pthread_mutex_lock(&g_img_lock);
   pp = &g_live_images;
   while (*pp) {
      if ((void *)*pp == (void *)image) {
         struct qnx_egl_image *found = *pp;
         if (found->magic == QNX_EGL_IMAGE_MAGIC && found->dpy == dpy) {
            *pp = found->next;
            found->next = NULL;
            found->magic = 0;
            img = found;
         }
         break;
      }
      pp = &(*pp)->next;
   }
   pthread_mutex_unlock(&g_img_lock);

   if (!img) {
      set_error(EGL_BAD_PARAMETER);
      return EGL_FALSE;
   }

   qnx_image_free_obj(dpy, img);
   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}
