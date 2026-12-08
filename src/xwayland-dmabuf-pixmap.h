/*
 * Copyright © 2026 eMoonT
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

#ifndef XWAYLAND_DMABUF_PIXMAP_H
#define XWAYLAND_DMABUF_PIXMAP_H

#include <xwayland-config.h>

#include "pixmapstr.h"

/* Metadata the passthrough backend keeps for a DRI3 pixmap whose backing
 * store is a client-owned dma-buf (see xwayland-dmabuf-pixmap.c).
 */
struct wl_buffer;
struct zwp_linux_buffer_params_v1;

struct xwl_dmabuf_pixmap {
    int fd;                     /* our dup of the client's dma-buf fd */
    uint32_t stride;
    uint32_t offset;
    uint64_t modifier;
    struct wl_buffer *buffer;   /* compositor buffer wrapping the dma-buf */
    struct zwp_linux_buffer_params_v1 *params; /* kept until destroy so a late
                                                * 'failed' event can reach us */
    Bool buffer_failed;         /* compositor rejected the dma-buf once */
    void *map;                  /* CPU mapping of the dma-buf, or NULL */
    size_t map_size;            /* length of map */
};

/* Register the DRI3 dma-buf passthrough provider on this screen.
 *
 * Only takes effect when the environment variable XWL_DMABUF_PASSTHROUGH
 * is set; returns TRUE (without doing anything) otherwise, so the backend
 * can never disturb a stock Xwayland run.
 */
Bool xwl_dmabuf_passthrough_init(ScreenPtr screen);

/* Fetch the passthrough metadata of a pixmap, or NULL when the pixmap is
 * not a passthrough pixmap.
 */
struct xwl_dmabuf_pixmap *xwl_dmabuf_pixmap_get(PixmapPtr pixmap);

/* Get (creating on first use) the wl_buffer that wraps this pixmap's
 * dma-buf for presentation to the compositor. Returns NULL for
 * non-passthrough pixmaps, when the compositor offers no linux-dmabuf,
 * or after the compositor rejected this pixmap's dma-buf; the caller
 * then falls back to the regular (shm) presentation path.
 */
struct wl_buffer *xwl_dmabuf_passthrough_get_wl_buffer(PixmapPtr pixmap);

#endif /* XWAYLAND_DMABUF_PIXMAP_H */
