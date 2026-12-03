/*
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 * By contributing to this project, you agree to license your contributions
 * under the GPLv3 (or any later version) or any future licenses chosen by
 * the project author(s). Contributions include any modifications,
 * enhancements, or additions to the project. These contributions become
 * part of the project and are adopted by the project author(s).
 *
 * Album art thumbnails (see music_art_thumb.h).  MuPDF decodes the cover at
 * the smallest power-of-two reduction that is still at least the large size
 * (JPEG's own DCT scaling, so a big scan never decodes whole), a box filter
 * finishes each size, and libjpeg writes it as a JPEG, or MuPDF as a PNG where
 * the cover has transparency.  One fz_context per pass, used by the scanner thread
 * alone, with an allocator that refuses past a budget: a small file can
 * declare an image that decodes to gigabytes, and only JPEG decodes reduced.
 * The system libjpeg's own working memory (a progressive JPEG's coefficients)
 * isn't counted; the side limit bounds it.
 */

#include "audio/music_art_thumb.h"

#include "dawn_error.h"

#ifdef HAVE_ART_THUMBS

#include <fcntl.h>
#include <limits.h>
#include <mupdf/fitz.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* After stdio.h and stddef.h: it uses FILE and size_t without including them */
#include <jpeglib.h>

#include "audio/audio_decoder.h"
#include "audio/music_art.h"
#include "audio/music_art_scale.h"
#include "logging.h"

/* MuPDF's resource store (a cache, emptied after each cover) */
#define THUMB_STORE_BYTES (16u * 1024u * 1024u)
/* All MuPDF itself may allocate at once (not the system libjpeg's working
 * memory): a real 4000 px PNG decodes and converts in ~110 MB; past this a
 * cover fails instead of taking the memory */
#define THUMB_ALLOC_BUDGET ((size_t)256 * 1024 * 1024)
/* Covers remembered as failed this run (more are just tried again) */
#define THUMB_FAILED_MAX 256
/* RGB, or RGB and alpha */
#define THUMB_RGB_CHANNELS 3
#define THUMB_RGBA_CHANNELS 4
/* Room before each allocation for its size, kept aligned for any type */
#define THUMB_ALLOC_HEADER 16
/* make_thumbs(): made but not written; the next cycle tries again */
#define THUMB_NOT_STORED 2
/* JPEG quality: a 64 px cover averages ~2 KB, with no artefacts at its size */
#define THUMB_JPEG_QUALITY 85

static const int k_sizes[] = { MUSIC_ART_THUMB_SMALL, MUSIC_ART_THUMB_LARGE };
#define THUMB_SIZE_COUNT ((int)(sizeof(k_sizes) / sizeof(k_sizes[0])))

/* Scanner thread only */
static char s_failed[THUMB_FAILED_MAX][MUSIC_ART_NAME_MAX];
static int s_failed_count;
static size_t s_alloc_used; /* bytes MuPDF holds now */

/* MuPDF's allocator for the pass: malloc with each block's size before it,
 * refusing (MuPDF then throws) once THUMB_ALLOC_BUDGET is in use */
static void *budget_malloc(void *user, size_t size) {
   (void)user;
   if (size > THUMB_ALLOC_BUDGET - s_alloc_used) {
      return NULL;
   }
   unsigned char *p = malloc(THUMB_ALLOC_HEADER + size);
   if (!p) {
      return NULL;
   }
   memcpy(p, &size, sizeof(size));
   s_alloc_used += size;
   return p + THUMB_ALLOC_HEADER;
}

static void budget_free(void *user, void *ptr) {
   (void)user;
   if (!ptr) {
      return;
   }
   unsigned char *p = (unsigned char *)ptr - THUMB_ALLOC_HEADER;
   size_t size;
   memcpy(&size, p, sizeof(size));
   s_alloc_used -= size;
   free(p);
}

static void *budget_realloc(void *user, void *ptr, size_t size) {
   if (!ptr) {
      return budget_malloc(user, size);
   }
   unsigned char *p = (unsigned char *)ptr - THUMB_ALLOC_HEADER;
   size_t old;
   memcpy(&old, p, sizeof(old));
   if (size > old && size - old > THUMB_ALLOC_BUDGET - s_alloc_used) {
      return NULL;
   }
   unsigned char *grown = realloc(p, THUMB_ALLOC_HEADER + size);
   if (!grown) {
      return NULL;
   }
   memcpy(grown, &size, sizeof(size));
   s_alloc_used = s_alloc_used - old + size;
   return grown + THUMB_ALLOC_HEADER;
}

static fz_alloc_context s_budget_alloc = {
   .user = NULL,
   .malloc = budget_malloc,
   .realloc = budget_realloc,
   .free = budget_free,
};

typedef struct {
   fz_context *ctx;
   const atomic_bool *stopping;
   int made;
   int failed;
} thumb_pass_t;

static bool failed_before(const char *name) {
   for (int i = 0; i < s_failed_count; i++) {
      if (strcmp(s_failed[i], name) == 0) {
         return true;
      }
   }
   return false;
}

static void remember_failed(const char *name) {
   if (s_failed_count < THUMB_FAILED_MAX) {
      snprintf(s_failed[s_failed_count++], MUSIC_ART_NAME_MAX, "%s", name);
   }
}

static bool has_all_thumbs(const char *name) {
   for (int i = 0; i < THUMB_SIZE_COUNT; i++) {
      char path[PATH_MAX];
      if (music_art_thumb_find(name, k_sizes[i], path, sizeof(path), NULL) != SUCCESS) {
         return false;
      }
   }
   return true;
}

/* libjpeg reports an error by calling error_exit, which by default ends the
 * process: this one jumps back to the encode instead */
typedef struct {
   struct jpeg_error_mgr pub;
   jmp_buf jump;
} jpeg_err_t;

static void jpeg_error_jump(j_common_ptr cinfo) {
   longjmp(((jpeg_err_t *)cinfo->err)->jump, 1);
}

/* Encode @p w x @p h RGB pixels as a JPEG into a malloc'd buffer (free() it);
 * SUCCESS or FAILURE */
static int encode_jpeg(const unsigned char *px,
                       int w,
                       int h,
                       unsigned char **out,
                       unsigned long *len) {
   struct jpeg_compress_struct cinfo;
   jpeg_err_t err;
   *out = NULL;
   *len = 0;
   cinfo.err = jpeg_std_error(&err.pub);
   err.pub.error_exit = jpeg_error_jump;
   if (setjmp(err.jump)) {
      jpeg_destroy_compress(&cinfo);
      /* Not freed: libjpeg swaps its buffer as it grows and only reports the
       * current one at the end, so *out may already be freed.  An error here
       * is an allocation failure; a few KB lost is the safe side. */
      *out = NULL;
      return FAILURE;
   }
   jpeg_create_compress(&cinfo);
   jpeg_mem_dest(&cinfo, out, len);
   cinfo.image_width = (JDIMENSION)w;
   cinfo.image_height = (JDIMENSION)h;
   cinfo.input_components = 3;
   cinfo.in_color_space = JCS_RGB;
   jpeg_set_defaults(&cinfo);
   jpeg_set_quality(&cinfo, THUMB_JPEG_QUALITY, TRUE);
   jpeg_start_compress(&cinfo, TRUE);
   while (cinfo.next_scanline < cinfo.image_height) {
      JSAMPROW row = (JSAMPROW)(px + (size_t)cinfo.next_scanline * (size_t)w * 3);
      jpeg_write_scanlines(&cinfo, &row, 1);
   }
   jpeg_finish_compress(&cinfo);
   jpeg_destroy_compress(&cinfo);
   return SUCCESS;
}

/* The cover's bytes, malloc'd; NULL if it can't be read or is too large */
static unsigned char *read_cover(const char *name, size_t *len_out) {
   char path[PATH_MAX];
   if (music_art_path(name, path, sizeof(path)) != SUCCESS) {
      return NULL;
   }
   int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
   if (fd < 0) {
      return NULL;
   }
   struct stat st;
   unsigned char *data = NULL;
   if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
       (unsigned long long)st.st_size <= AUDIO_PICTURE_MAX_BYTES) {
      size_t len = (size_t)st.st_size;
      data = malloc(len);
      size_t got = 0;
      while (data && got < len) {
         ssize_t r = read(fd, data + got, len - got);
         if (r <= 0) {
            free(data);
            data = NULL;
            break;
         }
         got += (size_t)r;
      }
      *len_out = len;
   }
   close(fd);
   return data;
}

/* Scale @p rgb to @p size and store it: a JPEG, or a PNG when it has alpha.
 * Throws on any failure; *store_failed set when it was the write (the disk,
 * not the cover). */
static void make_one(fz_context *ctx,
                     fz_pixmap *rgb,
                     const char *name,
                     int size,
                     bool *store_failed) {
   int w = 0;
   int h = 0;
   music_art_fit(rgb->w, rgb->h, size, &w, &h);
   unsigned char *px = fz_malloc(ctx, (size_t)w * (size_t)h * (size_t)rgb->n);
   fz_pixmap *thumb = NULL;
   fz_buffer *png = NULL;
   unsigned char *jpeg = NULL;
   fz_var(thumb);
   fz_var(png);
   fz_var(jpeg);
   fz_try(ctx) {
      if (music_art_box_scale(rgb->samples, rgb->w, rgb->h, (size_t)rgb->stride, rgb->n, px, w,
                              h) != SUCCESS) {
         fz_throw(ctx, FZ_ERROR_GENERIC, "scale failed");
      }
      int stored;
      if (!rgb->alpha) {
         unsigned long len = 0;
         if (encode_jpeg(px, w, h, &jpeg, &len) != SUCCESS) {
            fz_throw(ctx, FZ_ERROR_GENERIC, "JPEG encoding failed");
         }
         stored = music_art_store_thumb(name, size, "jpg", jpeg, len);
      } else {
         /* Premultiplied, as MuPDF's samples are: averaging those is right
          * for alpha, and the PNG writer undoes it */
         thumb = fz_new_pixmap_with_data(ctx, fz_device_rgb(ctx), w, h, NULL, 1, w * rgb->n, px);
         png = fz_new_buffer_from_pixmap_as_png(ctx, thumb, fz_default_color_params);
         unsigned char *data = NULL;
         size_t len = fz_buffer_storage(ctx, png, &data);
         stored = music_art_store_thumb(name, size, "png", data, len);
      }
      if (stored != SUCCESS) {
         *store_failed = true;
         fz_throw(ctx, FZ_ERROR_GENERIC, "can't store it");
      }
   }
   fz_always(ctx) {
      free(jpeg); /* libjpeg's own buffer */
      fz_drop_buffer(ctx, png);
      fz_drop_pixmap(ctx, thumb); /* doesn't own px */
      fz_free(ctx, px);
   }
   fz_catch(ctx) {
      fz_rethrow(ctx);
   }
}

/* Decode one cover and write each size: SUCCESS, FAILURE (it can't be made
 * thumbnails of), or THUMB_NOT_STORED (made, but not written: try again) */
static int make_thumbs(fz_context *ctx, const char *name, const unsigned char *data, size_t len) {
   fz_buffer *buf = NULL;
   fz_image *img = NULL;
   fz_pixmap *pix = NULL;
   fz_pixmap *rgb = NULL;
   int rc = SUCCESS;
   bool store_failed = false;
   fz_var(store_failed); /* set inside fz_try, read in fz_catch */
   fz_var(buf);
   fz_var(img);
   fz_var(pix);
   fz_var(rgb);
   fz_try(ctx) {
      buf = fz_new_buffer_from_shared_data(ctx, data, len); /* data outlives it */
      img = fz_new_image_from_buffer(ctx, buf);
      /* The pixels are as stored: a cover the EXIF data says to rotate would
       * get a sideways thumbnail, while browsers show the full cover upright */
      if (fz_image_orientation(ctx, img) > 1) {
         fz_throw(ctx, FZ_ERROR_GENERIC, "rotated by its EXIF data");
      }
      /* The header is read, nothing decoded: refuse a size that would decode
       * to gigabytes */
      if (img->w < 1 || img->h < 1 || img->w > MUSIC_ART_THUMB_MAX_SIDE ||
          img->h > MUSIC_ART_THUMB_MAX_SIDE) {
         fz_throw(ctx, FZ_ERROR_GENERIC, "%dx%d is out of range", img->w, img->h);
      }
      int tw = 0;
      int th = 0;
      music_art_fit(img->w, img->h, MUSIC_ART_THUMB_LARGE, &tw, &th);
      fz_matrix ctm = fz_scale((float)tw, (float)th);
      int dw = 0;
      int dh = 0;
      pix = fz_get_pixmap_from_image(ctx, img, NULL, &ctm, &dw, &dh);
      if (!pix->colorspace) {
         fz_throw(ctx, FZ_ERROR_GENERIC, "no colour");
      }
      /* RGB, keeping any alpha (gray, CMYK, palette converted) */
      rgb = fz_convert_pixmap(ctx, pix, fz_device_rgb(ctx), NULL, NULL, fz_default_color_params, 1);
      if (rgb->n != THUMB_RGB_CHANNELS + rgb->alpha ||
          (rgb->n != THUMB_RGB_CHANNELS && rgb->n != THUMB_RGBA_CHANNELS)) {
         fz_throw(ctx, FZ_ERROR_GENERIC, "%d channels", rgb->n);
      }
      for (int i = 0; i < THUMB_SIZE_COUNT; i++) {
         make_one(ctx, rgb, name, k_sizes[i], &store_failed);
      }
   }
   fz_always(ctx) {
      fz_drop_pixmap(ctx, rgb);
      fz_drop_pixmap(ctx, pix);
      fz_drop_image(ctx, img);
      fz_drop_buffer(ctx, buf);
      fz_empty_store(ctx);
   }
   fz_catch(ctx) {
      OLOG_WARNING("Album art: no thumbnails for %s: %s", name, fz_caught_message(ctx));
      rc = store_failed ? THUMB_NOT_STORED : FAILURE;
   }
   return rc;
}

/* MuPDF's own messages: each failure is logged once by the pass, so these
 * would only repeat it on stderr, outside the log */
static void mupdf_quiet(void *user, const char *message) {
   (void)user;
   (void)message;
}

static int thumb_each(const char *name, void *arg) {
   thumb_pass_t *pass = arg;
   if (pass->stopping && atomic_load(pass->stopping)) {
      return FAILURE; /* stop the walk */
   }
   if (!music_art_has_thumbs(name) || failed_before(name) || has_all_thumbs(name)) {
      return SUCCESS;
   }
   size_t len = 0;
   unsigned char *data = read_cover(name, &len);
   if (!data) {
      return SUCCESS; /* can't be read now: the next cycle tries again */
   }
   int rc = make_thumbs(pass->ctx, name, data, len);
   free(data);
   if (rc == SUCCESS) {
      pass->made++;
   } else {
      pass->failed++;
      if (rc == FAILURE) {
         remember_failed(name); /* decoding it fails every time */
      }
   }
   return SUCCESS;
}

int music_art_thumbs_make(const atomic_bool *stopping) {
   fz_context *ctx = fz_new_context(&s_budget_alloc, NULL, THUMB_STORE_BYTES);
   if (!ctx) {
      OLOG_WARNING("Album art: can't start MuPDF; no thumbnails this cycle");
      return FAILURE;
   }
   fz_set_error_callback(ctx, mupdf_quiet, NULL);
   fz_set_warning_callback(ctx, mupdf_quiet, NULL);
   struct timespec t0, t1;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   thumb_pass_t pass = { .ctx = ctx, .stopping = stopping };
   int rc = music_art_each(thumb_each, &pass);
   fz_drop_context(ctx);
   clock_gettime(CLOCK_MONOTONIC, &t1);
   if (pass.made > 0 || pass.failed > 0) {
      double secs = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
      OLOG_INFO("Album art: thumbnails for %d cover%s (%.1fs)%s", pass.made,
                pass.made == 1 ? "" : "s", secs, pass.failed ? ", some failed (above)" : "");
   }
   return rc;
}

#else /* !HAVE_ART_THUMBS */

int music_art_thumbs_make(const atomic_bool *stopping) {
   (void)stopping;
   return SUCCESS; /* no MuPDF or libjpeg: the route serves full covers */
}

#endif /* HAVE_ART_THUMBS */
