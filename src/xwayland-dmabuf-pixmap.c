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

/*
 * DRI3 dma-buf passthrough backend for Xwayland.
 *
 * On devices whose GPU is only exposed through a vendor kernel interface
 * (e.g. /dev/mali0 via mali_kbase on MediaTek Dimensity) there is no DRM
 * render node, so the stock glamor/GBM DRI3 provider in
 * xwayland-glamor-gbm.c can never initialize and Xwayland advertises no
 * usable DRI3 at all.
 *
 * This backend is the server half of the arrangement that the kbase Mesa
 * forks (PANVK_KBASE_DRI3=raw) already implement on the client half, and
 * that Termux:X11's Lorie DDX proved on the server half: pixmaps wrap the
 * client's dma-buf fd directly, no GBM import, no GPU copy in the server.
 * Presentation wraps the same dma-buf as a wl_buffer (linux-dmabuf) for
 * the compositor; see xwl_dmabuf_passthrough_get_wl_buffer() below, which
 * the pixmap-to-buffer dispatch in xwayland-pixmap.c consults first.
 *
 * Modeled on Lorie's dri3_screen_info (termux-x11, InitOutput.c):
 * version 2, minimal formats/modifiers, no syncobj (DRI3 1.2 xshmfence
 * fences are handled by the core). Like Lorie, open_client refuses by
 * default: the forked Mesa raw path takes its device from
 * PANVK_KBASE_DEVICE, and handing out a real fd sends the EGL dri2
 * loader down its standard branch, which fails on the non-DRM mali
 * node. XWL_KBASE_OPEN_DEVICE=1 restores the fd handout for clients
 * that use the standard DRI3 path.
 */

#include <xwayland-config.h>

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

#include <drm_fourcc.h>

#include "fb.h"
#include "misc.h"
#include "os.h"
#include "pixmapstr.h"
#include "privates.h"
#include "scrnintstr.h"

#include <dri3.h>

#include "xwayland-pixmap.h"
#include "xwayland-screen.h"

#include "../../miext/sync/misyncshm.h"

#include "linux-dmabuf-unstable-v1-client-protocol.h"

#include "xwayland-dmabuf-pixmap.h"

/* Termux:X11 and Winlator X servers use 1274 as a private marker
 * modifier for a directly mmap-able raw FD (see the forked Mesa
 * wsi_common_x11.c, x11_image_init). It is deliberately not a real
 * DRM format modifier; its layout semantics are LINEAR. The kbase
 * WSI in PANVK_KBASE_DRI3=raw mode creates every swapchain pixmap
 * with it, so rejecting it breaks all raw-mode clients. Accept it
 * in pixmap_from_fds and translate it to LINEAR before talking to
 * the compositor, which would not know the marker. */
#define XWL_DMABUF_RAW_FD_MODIFIER 1274

/* AFBC modifiers proven importable by niri on this stack (direction #5,
 * B0/B1 2026-12-09): niri's zwp_linux_dmabuf_v1 (v3) advertises these
 * seven AFBC variants for XRGB8888/ARGB8888, and a native Wayland vkcube
 * using one of them renders (rc=0), so the compositor imports them.
 * Only these seven are advertised and accepted. The plain 32x8|SPARSE
 * (0x42) and the U-interleaved/64K modifiers are NOT advertised by niri
 * for these formats and are deliberately left out: advertising a
 * modifier the compositor cannot import turns working clients into
 * failed imports. Values are the raw DRM fourcc codes (ARM vendor
 * 0x08); see the probe plan's modifier table for the derivation. */
static const uint64_t xwl_dmabuf_afbc_modifiers[] = {
    0x0800000000000041ULL, /* AFBC 16x16 | SPARSE */
    0x0800000000000051ULL, /* AFBC 16x16 | YTR | SPARSE */
    0x0800000000000061ULL, /* AFBC 16x16 | SPLIT | SPARSE */
    0x0800000000000341ULL, /* AFBC 16x16 | SPARSE | TILED | SC */
    0x0800000000000351ULL, /* AFBC 16x16 | YTR | SPARSE | TILED | SC */
    0x0800000000000062ULL, /* AFBC 32x8 | SPLIT | SPARSE */
    0x0800000000000072ULL, /* AFBC 32x8 | YTR | SPLIT | SPARSE */
};

/* Modifiers advertised for XRGB8888/ARGB8888: INVALID and LINEAR plus
 * the seven proven AFBC variants above. get_modifiers and
 * get_drawable_modifiers share this one list. */
static const uint64_t xwl_dmabuf_supported_modifiers[] = {
    DRM_FORMAT_MOD_INVALID,
    DRM_FORMAT_MOD_LINEAR,
    0x0800000000000041ULL, /* AFBC 16x16 | SPARSE */
    0x0800000000000051ULL, /* AFBC 16x16 | YTR | SPARSE */
    0x0800000000000061ULL, /* AFBC 16x16 | SPLIT | SPARSE */
    0x0800000000000341ULL, /* AFBC 16x16 | SPARSE | TILED | SC */
    0x0800000000000351ULL, /* AFBC 16x16 | YTR | SPARSE | TILED | SC */
    0x0800000000000062ULL, /* AFBC 32x8 | SPLIT | SPARSE */
    0x0800000000000072ULL, /* AFBC 32x8 | YTR | SPLIT | SPARSE */
};

static Bool
xwl_dmabuf_is_afbc_modifier(uint64_t modifier)
{
    size_t i;

    for (i = 0; i < ARRAY_SIZE(xwl_dmabuf_afbc_modifiers); i++) {
        if (modifier == xwl_dmabuf_afbc_modifiers[i])
            return TRUE;
    }
    return FALSE;
}

static DevPrivateKeyRec xwl_dmabuf_pixmap_private_key;
static DevPrivateKeyRec xwl_dmabuf_screen_private_key;

static DestroyPixmapProcPtr xwl_dmabuf_saved_destroy_pixmap;
static Bool (*xwl_dmabuf_saved_close_screen)(ScreenPtr screen);

/* Per-screen backend state. The stock xwl_screen->dmabuf is only set up
 * by the glamor/GBM dmabuf feedback code, so the passthrough backend
 * binds the compositor's linux-dmabuf global itself (see init below).
 */
struct xwl_dmabuf_screen {
    struct zwp_linux_dmabuf_v1 *dmabuf;
    /* Version of the linux-dmabuf global actually bound (2 or 3).
     * Version 3 adds the modifier event, so only then can the
     * (format, modifier) pair be pre-validated exactly; on version 2
     * only the format is known. */
    uint32_t dmabuf_version;
    /* (format, modifier) pairs the compositor advertised via the
     * linux-dmabuf global's format/modifier events. A bare format
     * event is recorded as (format, INVALID). get_wl_buffer checks
     * against this before create_immed. */
    struct {
        uint32_t format;
        uint64_t modifier;
    } *advertised;
    size_t num_advertised;
    size_t advertised_cap;
};

/* An environment variable counts as set only when it is present and
 * non-empty: wrappers sometimes export variables as empty strings,
 * and treating "" as set inverts the intended default (e.g.
 * XWL_KBASE_OPEN_DEVICE="" would hand out the device fd although
 * the default is to refuse it). All getenv() checks in this file go
 * through here.
 */
static const char *
xwl_dmabuf_getenv(const char *name)
{
    const char *value = getenv(name);

    return (value && *value) ? value : NULL;
}

static const char *
xwl_dmabuf_device_path(void)
{
    const char *path = xwl_dmabuf_getenv("XWL_KBASE_DEVICE");

    return path ? path : "/dev/mali0";
}

static Bool
xwl_dmabuf_debug(void)
{
    static int debug = -1;

    if (debug < 0)
        debug = xwl_dmabuf_getenv("XWL_DMABUF_DEBUG") != NULL;
    return debug;
}

struct xwl_dmabuf_pixmap *
xwl_dmabuf_pixmap_get(PixmapPtr pixmap)
{
    return dixLookupPrivate(&pixmap->devPrivates,
                            &xwl_dmabuf_pixmap_private_key);
}

static struct xwl_dmabuf_screen *
xwl_dmabuf_screen_get(ScreenPtr screen)
{
    return dixLookupPrivate(&screen->devPrivates,
                            &xwl_dmabuf_screen_private_key);
}

static void
xwl_dmabuf_buffer_release(void *data, struct wl_buffer *wl_buffer)
{
    static unsigned release_count;

    /* data is the pixmap; it is cleared to NULL in destroy_pixmap before
     * wl_buffer_destroy so a late release never dereferences a freed
     * pixmap. */
    if (!data)
        return;

    if (xwl_dmabuf_debug() && release_count < 3) {
        release_count++;
        ErrorF("xwayland-kbase: buffer of pixmap %p released by compositor\n",
               data);
    }

    /* Hand over to the pixmap release-callback registry: this is what
     * drives PresentIdleNotify and window-buffer recycling.
     */
    xwl_pixmap_buffer_release_cb(data, wl_buffer);
}

static const struct wl_buffer_listener xwl_dmabuf_buffer_listener = {
    .release = xwl_dmabuf_buffer_release,
};

static void
xwl_dmabuf_params_created(void *data,
                          struct zwp_linux_buffer_params_v1 *params,
                          struct wl_buffer *wl_buffer)
{
    /* Unused: buffers are created with create_immed, so the compositor
     * never sends this event. */
    (void) data;
    (void) params;
    (void) wl_buffer;
}

static void
xwl_dmabuf_params_failed(void *data,
                         struct zwp_linux_buffer_params_v1 *params)
{
    PixmapPtr pixmap = data;
    struct xwl_dmabuf_pixmap *priv;

    (void) params;

    /* Cleared to NULL in destroy_pixmap before the params proxy goes away,
     * so a late failed does not dereference a freed pixmap. */
    if (!pixmap)
        return;

    priv = xwl_dmabuf_pixmap_get(pixmap);
    if (!priv)
        return;

    /* Mark the pixmap, but do not destroy the buffer or the params proxy
     * here: the wl_buffer may already have been handed to the
     * present/window code, and destroying a proxy that other layers still
     * reference (or that the compositor still has attached) is a
     * use-after-free. The buffer is destroyed with the pixmap; the flag
     * just keeps it from being handed out again.
     */
    ErrorF("xwayland-kbase: compositor rejected dma-buf of pixmap %p, "
           "no longer handing it out\n", (void *) pixmap);
    priv->buffer_failed = TRUE;

    /* Fallback completion (issue #5 Problem 1): if a flip is already in
     * flight for this pixmap, the compositor will never release the
     * rejected buffer, so that flip would sit in flip_queue forever and
     * the client would hang waiting for PresentCompleteNotify /
     * PresentIdleNotify until timeout. Invoke the pixmap's buffer release
     * callback now, exactly as a normal wl_buffer.release would:
     * xwl_present_buffer_release sends PresentIdleNotify and frees the
     * queued flip. If no flip is in flight (no callback registered)
     * this is a no-op. This must be the last thing done here: the
     * callback may destroy the pixmap (dropping the Present reference),
     * so neither pixmap nor priv may be touched after it.
     */
    xwl_pixmap_buffer_release_cb(pixmap, priv->buffer);
}

static const struct zwp_linux_buffer_params_v1_listener
    xwl_dmabuf_params_listener = {
    .created = xwl_dmabuf_params_created,
    .failed = xwl_dmabuf_params_failed,
};

/* Map a pixmap depth to its wl_buffer format, like upstream
 * wl_drm_format_for_depth() (hw/xwayland/xwayland-dmabuf.c). The depth
 * selects the format, not the bpp: pixmap_from_fds requires bpp 32
 * for every depth, so drm_format_for_depth(depth, bpp) labels even
 * depth-24 pixmaps ARGB8888 and a compositor would treat unpainted
 * (alpha 0) areas as transparent. Only depths 24/32 ever reach here.
 */
static uint32_t
xwl_dmabuf_format_for_depth(int depth)
{
    switch (depth) {
    case 24:
        return DRM_FORMAT_XRGB8888;
    case 32:
        return DRM_FORMAT_ARGB8888;
    default:
        return 0;
    }
}

/* Record one (format, modifier) pair the compositor advertised.
 * Duplicates are ignored; the list is small (tens of entries) and
 * lives for the server's lifetime. */
static void
xwl_dmabuf_record_advertised(struct xwl_dmabuf_screen *state,
                             uint32_t format, uint64_t modifier)
{
    size_t i;

    for (i = 0; i < state->num_advertised; i++) {
        if (state->advertised[i].format == format &&
            state->advertised[i].modifier == modifier)
            return;
    }

    if (state->num_advertised == state->advertised_cap) {
        size_t new_cap = state->advertised_cap ? state->advertised_cap * 2 : 16;
        void *new_buf = realloc(state->advertised,
                                new_cap * sizeof(*state->advertised));
        if (!new_buf)
            return;
        state->advertised = new_buf;
        state->advertised_cap = new_cap;
    }

    state->advertised[state->num_advertised].format = format;
    state->advertised[state->num_advertised].modifier = modifier;
    state->num_advertised++;
}

/* Direction #7: pre-validate (format, modifier) against what the
 * compositor advertised, like upstream xwl_glamor_is_modifier_supported.
 * A create_immed for a pair the compositor never offered can only come
 * back as a failed event, so rejecting it here avoids the doomed import
 * and falls back to the copy path. No events received yet means the
 * compositor has not sent them (a get_wl_buffer may run before the
 * bind roundtrip's events arrive): fail open and let the failed event
 * catch a rejected import, rather than stalling the first frames. */
static Bool
xwl_dmabuf_is_advertised(struct xwl_dmabuf_screen *state,
                         uint32_t format, uint64_t modifier)
{
    size_t i;

    if (state->num_advertised == 0)
        return TRUE;

    for (i = 0; i < state->num_advertised; i++) {
        if (state->advertised[i].format != format)
            continue;
        /* Version 2 has no modifier events: only the format is known,
         * so any modifier is accepted. Version 3 records exact pairs. */
        if (state->dmabuf_version < 3 ||
            state->advertised[i].modifier == modifier)
            return TRUE;
    }
    return FALSE;
}

struct wl_buffer *
xwl_dmabuf_passthrough_get_wl_buffer(PixmapPtr pixmap)
{
    struct xwl_dmabuf_pixmap *priv = xwl_dmabuf_pixmap_get(pixmap);
    struct xwl_dmabuf_screen *state;
    struct zwp_linux_buffer_params_v1 *params;
    uint32_t format;
    uint64_t wl_modifier;

    /* XWL_KBASE_NO_FLIP forces the Present copy path (which reads
     * the pixmap's CPU mapping of the dma-buf). Some compositors --
     * notably xwayland-satellite -- accept flipped dma-buf buffers
     * but never release them, which starves the client's swapchain
     * after one cycle of images; shm buffers, by contrast, are
     * released as soon as the compositor has copied them, so the
     * copy path keeps cycling there.
     */
    if (xwl_dmabuf_getenv("XWL_KBASE_NO_FLIP"))
        return NULL;

    if (!priv || priv->buffer_failed) {
        if (priv && xwl_dmabuf_debug())
            ErrorF("xwayland-kbase: get_wl_buffer: pixmap %p marked failed\n",
                   (void *) pixmap);
        return NULL;
    }

    if (priv->buffer)
        return priv->buffer;

    /* A previous create_immed that the compositor then rejected leaves the
     * params proxy behind without a buffer; drop it before making a new one.
     */
    if (priv->params) {
        /* Detach the listener first, like destroy_pixmap does: a
         * failed event already queued for this proxy must not call
         * back into it after it is gone. */
        wl_proxy_set_user_data((struct wl_proxy *) priv->params, NULL);
        zwp_linux_buffer_params_v1_destroy(priv->params);
        priv->params = NULL;
    }

    state = xwl_dmabuf_screen_get(pixmap->drawable.pScreen);
    if (!state || !state->dmabuf) {
        if (xwl_dmabuf_debug())
            ErrorF("xwayland-kbase: get_wl_buffer: pixmap %p but no "
                   "linux-dmabuf state\n", (void *) pixmap);
        return NULL;
    }

    format = xwl_dmabuf_format_for_depth(pixmap->drawable.depth);
    if (!format)
        return NULL;

    /* The raw fd marker 1274 is not a layout: translate it to LINEAR
     * before validating and before add(), as before. */
    wl_modifier = priv->modifier ==
        XWL_DMABUF_RAW_FD_MODIFIER ? DRM_FORMAT_MOD_LINEAR :
        priv->modifier;

    /* Direction #7: skip a create_immed the compositor is known to
     * reject, and fall back to the copy path instead. */
    if (!xwl_dmabuf_is_advertised(state, format, wl_modifier)) {
        if (xwl_dmabuf_debug())
            ErrorF("xwayland-kbase: get_wl_buffer: pixmap %p (%ux%u) "
                   "format 0x%x modifier 0x%llx not advertised by "
                   "compositor, falling back to copy\n",
                   (void *) pixmap,
                   pixmap->drawable.width, pixmap->drawable.height,
                   format, (unsigned long long) wl_modifier);
        return NULL;
    }

    params = zwp_linux_dmabuf_v1_create_params(state->dmabuf);
    if (!params)
        return NULL;

    zwp_linux_buffer_params_v1_add_listener(params,
                                            &xwl_dmabuf_params_listener,
                                            pixmap);
    zwp_linux_buffer_params_v1_add(params, priv->fd, 0,
                                   priv->offset, priv->stride,
                                   wl_modifier >> 32,
                                   wl_modifier & 0xffffffff);
    priv->buffer = zwp_linux_buffer_params_v1_create_immed(
        params,
        pixmap->drawable.width, pixmap->drawable.height,
        format, 0);

    /* Keep the params proxy alive instead of destroying it right away: when
     * the compositor rejects the dma-buf it reports that with a 'failed'
     * event on this object, and an immediate destroy() throws that event
     * away. Without it priv->buffer_failed would never be set, the invalid
     * wl_buffer would keep being handed out, and the client would stall with
     * nothing in the log. It is destroyed with the pixmap (see
     * xwl_dmabuf_destroy_pixmap).
     */
    priv->params = params;

    if (priv->buffer)
        wl_buffer_add_listener(priv->buffer,
                               &xwl_dmabuf_buffer_listener, pixmap);

    if (xwl_dmabuf_debug())
        ErrorF("xwayland-kbase: get_wl_buffer: pixmap %p (%ux%u) "
               "format 0x%x modifier 0x%llx stride %u -> buffer %p\n",
               (void *) pixmap,
               pixmap->drawable.width, pixmap->drawable.height,
               format, (unsigned long long) priv->modifier,
               priv->stride, (void *) priv->buffer);

    return priv->buffer;
}

static int
xwl_dmabuf_open_client(ClientPtr client, ScreenPtr screen,
                       RRProviderPtr provider, int *pfd)
{
    int fd;

    (void) client;
    (void) screen;
    (void) provider;

    if (!xwl_dmabuf_getenv("XWL_KBASE_OPEN_DEVICE")) {
        /* Default: refuse, like Lorie (Termux:X11), which registers
         * no open hook at all. The forked Mesa raw path is built for
         * exactly that: clients get their device from
         * PANVK_KBASE_DEVICE, not from the server. Answering Open
         * successfully makes the EGL dri2 loader take its standard
         * branch, which then fails to create a screen from the
         * non-DRM mali fd and silently degrades to offscreen
         * rendering (black windows on device, 2026-12-06).
         * XWL_KBASE_OPEN_DEVICE=1 opts back into handing out the
         * device fd, for clients that use the standard DRI3 path.
         */
        if (xwl_dmabuf_debug())
            ErrorF("xwayland-kbase: open_client -> BadMatch "
                   "(default; XWL_KBASE_OPEN_DEVICE not set)\n");
        return BadMatch;
    }

    fd = open(xwl_dmabuf_device_path(), O_RDWR | O_CLOEXEC);

    if (xwl_dmabuf_debug())
        ErrorF("xwayland-kbase: open_client -> fd %d\n", fd);

    if (fd < 0)
        return BadAlloc;

    *pfd = fd;
    return Success;
}

static PixmapPtr
xwl_dmabuf_pixmap_from_fds(ScreenPtr screen, CARD8 num_fds, const int *fds,
                           CARD16 width, CARD16 height,
                           const CARD32 *strides, const CARD32 *offsets,
                           CARD8 depth, CARD8 bpp, CARD64 modifier)
{
    struct xwl_dmabuf_pixmap *priv;
    PixmapPtr pixmap;
    int fd;
    off_t size;

    /* Single-plane only; that is all the kbase WSI ever exports. */
    if (num_fds != 1 || fds[0] < 0) {
        if (xwl_dmabuf_debug())
            ErrorF("xwayland-kbase: pixmap_from_fds REJECT: num_fds %u\n",
                   num_fds);
        return NULL;
    }
    if (!width || !height || bpp != 32 || (depth != 24 && depth != 32)) {
        if (xwl_dmabuf_debug())
            ErrorF("xwayland-kbase: pixmap_from_fds REJECT: %ux%u "
                   "depth %u bpp %u\n", width, height, depth, bpp);
        return NULL;
    }
    if (modifier != DRM_FORMAT_MOD_INVALID &&
        modifier != DRM_FORMAT_MOD_LINEAR &&
        modifier != XWL_DMABUF_RAW_FD_MODIFIER &&
        !xwl_dmabuf_is_afbc_modifier(modifier)) {
        if (xwl_dmabuf_debug())
            ErrorF("xwayland-kbase: pixmap_from_fds REJECT: modifier "
                   "0x%llx (%ux%u)\n",
                   (unsigned long long) modifier, width, height);
        return NULL;
    }
    if (strides[0] < (CARD32) width * 4) {
        if (xwl_dmabuf_debug())
            ErrorF("xwayland-kbase: pixmap_from_fds REJECT: stride %u "
                   "for width %u\n", strides[0], width);
        return NULL;
    }

    /* The dri3 core closes the transport fds as soon as this hook
     * returns (see proc_dri3_pixmap_from_buffer(s) in dri3_request.c),
     * so the fd must be duplicated here to outlive the request.
     */
    fd = fcntl(fds[0], F_DUPFD_CLOEXEC, 0);
    if (fd < 0)
        return NULL;

    /* Query the dma-buf size up front: the bounds check below and
     * the mmap further down both need it. The geometry the client
     * claims must fit inside the buffer -- offsets[0] plus the last
     * row's pixels -- otherwise the pixmap's pixel pointer would run
     * past the end of the mapping and any read/write through it
     * segfaults the server. Any X client controls offsets/strides,
     * so this is not trusted input. A dma-buf that cannot report
     * its size (size <= 0) keeps the previous flip-only behaviour
     * instead of being rejected.
     */
    size = lseek(fd, 0, SEEK_END);
    if (size > 0) {
        uint64_t needed = (uint64_t) offsets[0] +
            (uint64_t) strides[0] * (height - 1) +
            (uint64_t) width * 4;

        if (needed > (uint64_t) size) {
            if (xwl_dmabuf_debug())
                ErrorF("xwayland-kbase: pixmap_from_fds REJECT: geometry "
                       "needs %llu bytes, dma-buf is %lld\n",
                       (unsigned long long) needed, (long long) size);
            close(fd);
            return NULL;
        }
    }

    /* Create the pixmap with plain fb storage, bypassing the shm
     * CreatePixmap hook: an shm-backed pixmap would hand the present
     * code a second, always-empty wl_buffer in the flip check. The
     * fb allocation (header + pixels in one block) is freed by
     * FreePixmap regardless of where devPrivate.ptr points, so the
     * pixel pointer can be safely repointed at the dma-buf mapping
     * below.
     */
    pixmap = fbCreatePixmap(screen, width, height, depth, 0);
    if (!pixmap) {
        close(fd);
        return NULL;
    }

    priv = calloc(1, sizeof(*priv));
    if (!priv) {
        screen->DestroyPixmap(pixmap);
        close(fd);
        return NULL;
    }

    priv->fd = fd;
    priv->stride = strides[0];
    priv->offset = offsets[0];
    priv->modifier = modifier;

    /* Map the dma-buf into the pixmap so the regular fb read paths
     * (GetImage, and the Present copy path that runs when the
     * compositor will not cycle flipped buffers) see the real GPU
     * pixels. Raw-mode dma-bufs are directly mmap-able by design
     * (that is what the 1274 marker promises); if a buffer is not,
     * keep the pixmap flip-only instead of failing it.
     *
     * AFBC dma-bufs are never mapped: the mapping would hold
     * compressed AFBC data, and the Present copy path reads the
     * pixmap as LINEAR pixels, which would show garbage. An AFBC
     * pixmap is flip-only by construction (the compositor imports
     * the AFBC buffer directly, direction #5 B1); if flip is
     * unavailable the pixmap simply has no CPU pixels to copy.
     */
    {
        if (size > 0 && !xwl_dmabuf_is_afbc_modifier(modifier)) {
            void *map = mmap(NULL, (size_t) size,
                             PROT_READ | PROT_WRITE, MAP_SHARED,
                             fd, 0);

            if (map != MAP_FAILED &&
                screen->ModifyPixmapHeader(pixmap, width, height,
                                           depth, bpp, strides[0],
                                           (char *) map + offsets[0])) {
                priv->map = map;
                priv->map_size = (size_t) size;
                if (xwl_dmabuf_debug())
                    ErrorF("xwayland-kbase: pixmap %p mapped %lld bytes\n",
                           (void *) pixmap, (long long) size);
            } else if (map != MAP_FAILED) {
                munmap(map, (size_t) size);
            }
        } else if (xwl_dmabuf_is_afbc_modifier(modifier)) {
            /* AFBC pixmaps are never mmap'd (compressed data), but the
             * pixmap header must still carry the DRI3 stride so that
             * DRI3 fence operations (FenceFromFD) and other paths that
             * inspect the header see a consistent pixmap. Keep the fb
             * allocation as the data pointer; the pixels are never
             * CPU-accessed for AFBC (flip-only), so the fb allocation
             * size is irrelevant.
             */
            screen->ModifyPixmapHeader(pixmap, width, height,
                                       depth, bpp, strides[0],
                                       pixmap->devPrivate.ptr);
        }
    }

    dixSetPrivate(&pixmap->devPrivates,
                  &xwl_dmabuf_pixmap_private_key, priv);

    if (xwl_dmabuf_debug())
        ErrorF("xwayland-kbase: pixmap_from_fds: pixmap %p (%ux%u) "
               "depth %u stride %u modifier 0x%llx fd %d\n",
               (void *) pixmap, width, height, depth, strides[0],
               (unsigned long long) modifier, fd);

    return pixmap;
}

static int
xwl_dmabuf_fds_from_pixmap(ScreenPtr screen, PixmapPtr pixmap,
                           int *fds, uint32_t *strides, uint32_t *offsets,
                           uint64_t *modifier)
{
    struct xwl_dmabuf_pixmap *priv = xwl_dmabuf_pixmap_get(pixmap);

    (void) screen;

    if (xwl_dmabuf_debug()) {
        static unsigned fds_log_count;

        if (fds_log_count < 5) {
            fds_log_count++;
            ErrorF("xwayland-kbase: fds_from_pixmap: pixmap %p priv %p\n",
                   (void *) pixmap, (void *) priv);
        }
    }

    if (!priv)
        return 0;

    fds[0] = fcntl(priv->fd, F_DUPFD_CLOEXEC, 0);
    if (fds[0] < 0)
        return 0;

    strides[0] = priv->stride;
    offsets[0] = priv->offset;
    *modifier = priv->modifier;
    return 1;
}

/* The three get_* hooks below hand memory to the DRI3 core, which takes
 * ownership of it: cache_formats_and_modifiers() free()s the format array
 * and proc_dri3_get_supported_modifiers() free()s the per-drawable
 * modifier array as soon as the reply has been written. Returning the
 * address of a static array therefore makes the core free() a pointer it
 * never malloc()ed, and glibc aborts the whole server with
 * "free(): invalid size". That is what happened on the first non-raw
 * client (Mesa's standard DRI3 WSI asks DRI3GetSupportedModifiers right
 * after DRI3Open, whereas the fork's raw mode skips the negotiation).
 * Always return a private allocation, exactly like the in-tree
 * glamor/GBM provider does in hw/xwayland/xwayland-dmabuf.c.
 */
static int
xwl_dmabuf_get_formats(ScreenPtr screen, CARD32 *num_formats,
                       CARD32 **formats)
{
    static const CARD32 supported_formats[] = {
        DRM_FORMAT_XRGB8888,
        DRM_FORMAT_ARGB8888,
    };
    CARD32 *copy;

    (void) screen;

    /* Zero the outputs first: the caller may ignore the return value. */
    *num_formats = 0;
    *formats = NULL;

    copy = calloc(ARRAY_SIZE(supported_formats), sizeof(*copy));
    if (!copy)
        return FALSE;

    memcpy(copy, supported_formats, sizeof(supported_formats));

    *num_formats = ARRAY_SIZE(supported_formats);
    *formats = copy;
    return TRUE;
}

static int
xwl_dmabuf_get_modifiers(ScreenPtr screen, uint32_t format,
                         uint32_t *num_modifiers, uint64_t **modifiers)
{
    uint64_t *copy;

    (void) screen;

    *num_modifiers = 0;
    *modifiers = NULL;

    if (format != DRM_FORMAT_XRGB8888 && format != DRM_FORMAT_ARGB8888)
        return TRUE;

    /* The core caches this pointer per format and does not free() it,
     * but it is part of the same ownership contract: keep it heap
     * allocated so the cache never references read-only data.
     */
    copy = calloc(ARRAY_SIZE(xwl_dmabuf_supported_modifiers),
                  sizeof(*copy));
    if (!copy)
        return FALSE;

    memcpy(copy, xwl_dmabuf_supported_modifiers,
           sizeof(xwl_dmabuf_supported_modifiers));

    *num_modifiers = ARRAY_SIZE(xwl_dmabuf_supported_modifiers);
    *modifiers = copy;
    return TRUE;
}

static int
xwl_dmabuf_get_drawable_modifiers(DrawablePtr draw, uint32_t format,
                                  uint32_t *num_modifiers,
                                  uint64_t **modifiers)
{
    /* Do NOT stub this out: stock loaders and Mesa's X11 WSI treat a
     * failure here as "server has no DRI3 modifiers support" and
     * silently fall back to a non-DRI3 present path, never calling
     * pixmap_from_fds at all. (Lorie gets away with a FalseNoop only
     * because its clients use the fork's raw mode, which skips this
     * negotiation.) Advertise the same set as get_modifiers.
     */
    uint64_t *copy;

    (void) draw;

    *num_modifiers = 0;
    *modifiers = NULL;

    if (format != DRM_FORMAT_XRGB8888 && format != DRM_FORMAT_ARGB8888)
        return TRUE;

    /* This array is free()d by the core after the reply is written
     * (proc_dri3_get_supported_modifiers), so it must be owned.
     */
    copy = calloc(ARRAY_SIZE(xwl_dmabuf_supported_modifiers),
                  sizeof(*copy));
    if (!copy)
        return FALSE;

    memcpy(copy, xwl_dmabuf_supported_modifiers,
           sizeof(xwl_dmabuf_supported_modifiers));

    *num_modifiers = ARRAY_SIZE(xwl_dmabuf_supported_modifiers);
    *modifiers = copy;
    return TRUE;
}

static Bool
xwl_dmabuf_destroy_pixmap(PixmapPtr pixmap)
{
    struct xwl_dmabuf_pixmap *priv = xwl_dmabuf_pixmap_get(pixmap);
    ScreenPtr screen = pixmap->drawable.pScreen;
    Bool last_ref = pixmap->refcnt <= 1;
    Bool ret;

    /* This hook runs on EVERY dixDestroyPixmap call, but the pixmap
     * only dies when the reference count reaches zero: the Present
     * code holds its own reference across queued flips/copies, and a
     * client may drop its handle right after presenting. Tearing the
     * dma-buf resources down early would kill the wl_buffer release
     * listener (no PresentIdleNotify, stalled swapchain) and unmap
     * the pixels out from under a pending copy (pixman segfault).
     * Chain first, then release our resources only on the last ref.
     */
    screen->DestroyPixmap = xwl_dmabuf_saved_destroy_pixmap;
    ret = screen->DestroyPixmap(pixmap);
    screen->DestroyPixmap = xwl_dmabuf_destroy_pixmap;

    if (priv && last_ref) {
        if (priv->buffer) {
            /* Detach our listener before destroying so a release that is
             * already queued cannot call back into a pixmap that is about
             * to be freed. */
            wl_proxy_set_user_data((struct wl_proxy *) priv->buffer, NULL);
            wl_buffer_destroy(priv->buffer);
        }
        if (priv->params) {
            wl_proxy_set_user_data((struct wl_proxy *) priv->params, NULL);
            zwp_linux_buffer_params_v1_destroy(priv->params);
        }
        if (priv->map)
            munmap(priv->map, priv->map_size);
        close(priv->fd);
        free(priv);
    }

    return ret;
}

/* Release the per-screen backend state on server teardown (or a Xwayland
 * reset). Without this the advertised (format,modifier) array and the
 * linux-dmabuf proxy leak, and a reset re-runs xwl_dmabuf_passthrough_init
 * which re-registers the same private keys -- dixRegisterPrivateKey would
 * then fail and the backend would silently not come up. Clear our private
 * and free the state BEFORE chaining, so the normal close path never sees
 * a dangling pointer.
 */
static Bool
xwl_dmabuf_close_screen(ScreenPtr screen)
{
    struct xwl_dmabuf_screen *state = xwl_dmabuf_screen_get(screen);

    screen->CloseScreen = xwl_dmabuf_saved_close_screen;

    if (state) {
        dixSetPrivate(&screen->devPrivates,
                      &xwl_dmabuf_screen_private_key, NULL);
        if (state->dmabuf)
            zwp_linux_dmabuf_v1_destroy(state->dmabuf);
        free(state->advertised);
        free(state);
    }

    return screen->CloseScreen(screen);
}

static dri3_screen_info_rec xwl_dmabuf_dri3_info = {
    .version = 2,
    .open_client = xwl_dmabuf_open_client,
    .pixmap_from_fds = xwl_dmabuf_pixmap_from_fds,
    .fds_from_pixmap = xwl_dmabuf_fds_from_pixmap,
    .get_formats = xwl_dmabuf_get_formats,
    .get_modifiers = xwl_dmabuf_get_modifiers,
    .get_drawable_modifiers = xwl_dmabuf_get_drawable_modifiers,
};

/* Direction #7: record what the compositor advertises, so
 * get_wl_buffer can pre-validate before create_immed. A bare format
 * event carries no modifier: record it as INVALID, which is what the
 * compositor means when it sends a format without modifier events.
 * Upstream leaves the format handler empty because it only binds
 * version 3+; this backend also supports version 2, where only
 * format events exist. */
static void
xwl_dmabuf_dmabuf_format(void *data,
                         struct zwp_linux_dmabuf_v1 *dmabuf,
                         uint32_t format)
{
    struct xwl_dmabuf_screen *state = data;

    (void) dmabuf;

    xwl_dmabuf_record_advertised(state, format, DRM_FORMAT_MOD_INVALID);
}

static void
xwl_dmabuf_dmabuf_modifier(void *data,
                           struct zwp_linux_dmabuf_v1 *dmabuf,
                           uint32_t format,
                           uint32_t modifier_hi,
                           uint32_t modifier_lo)
{
    struct xwl_dmabuf_screen *state = data;

    (void) dmabuf;

    xwl_dmabuf_record_advertised(state, format,
                                 ((uint64_t) modifier_hi << 32) |
                                 (uint64_t) modifier_lo);
}

static const struct zwp_linux_dmabuf_v1_listener
    xwl_dmabuf_dmabuf_listener = {
    .format = xwl_dmabuf_dmabuf_format,
    .modifier = xwl_dmabuf_dmabuf_modifier,
};

static void
xwl_dmabuf_registry_global(void *data, struct wl_registry *registry,
                           uint32_t id, const char *interface,
                           uint32_t version)
{
    struct xwl_dmabuf_screen *state = data;

    if (strcmp(interface, zwp_linux_dmabuf_v1_interface.name) == 0) {
        /* create_immed is method 3 of the params interface, added in
         * zwp_linux_dmabuf_v1 version 2. Binding version 1 makes
         * strict compositors (smithay) kill the connection with
         * "invalid method 3 (since 1 < 2)" on the first presented
         * frame, so do not bind below version 2 at all: leaving
         * state->dmabuf NULL makes get_wl_buffer fall back to shm
         * presentation. Every compositor in scope -- weston, smithay --
         * advertises at least version 2.
         *
         * Bind version 3 when the compositor offers it: version 3
         * adds the modifier event, which get_wl_buffer uses to
         * pre-validate (format, modifier) before create_immed
         * instead of sending a doomed import. Below version 3 only
         * format events arrive, so only the format can be checked.
         * create_immed itself is kept: switching to async create
         * would crash xwayland-satellite, whose dispatch has
         * Create {..} => todo!(). */
        uint32_t bind_version;

        if (version < 2)
            return;
        bind_version = version < 3 ? version : 3;
        state->dmabuf = wl_registry_bind(registry, id,
                                         &zwp_linux_dmabuf_v1_interface,
                                         bind_version);
        if (!state->dmabuf)
            return;
        state->dmabuf_version = bind_version;
        zwp_linux_dmabuf_v1_add_listener(state->dmabuf,
                                         &xwl_dmabuf_dmabuf_listener,
                                         state);
    }
}

static void
xwl_dmabuf_registry_global_remove(void *data, struct wl_registry *registry,
                                  uint32_t id)
{
    (void) data;
    (void) registry;
    (void) id;
}

static const struct wl_registry_listener xwl_dmabuf_registry_listener = {
    .global = xwl_dmabuf_registry_global,
    .global_remove = xwl_dmabuf_registry_global_remove,
};

Bool
xwl_dmabuf_passthrough_init(ScreenPtr screen)
{
    struct xwl_screen *xwl_screen = xwl_screen_get(screen);
    struct xwl_dmabuf_screen *state;
    struct wl_registry *registry;

    /* Register the private keys unconditionally: the dispatch in
     * xwayland-pixmap.c calls our getter even when the backend is
     * disabled, and looking up an unregistered key asserts in
     * assertion-enabled builds.
     */
    if (!dixRegisterPrivateKey(&xwl_dmabuf_pixmap_private_key,
                               PRIVATE_PIXMAP, 0))
        return FALSE;
    if (!dixRegisterPrivateKey(&xwl_dmabuf_screen_private_key,
                               PRIVATE_SCREEN, 0))
        return FALSE;

    /* Ensure the DRI3 shm-fence (Sync) screen private is set up: the
     * glamor sync init is supposed to call miSyncShmScreenInit, but on
     * this stack the fence private is NULL (FenceFromFD returns
     * BadMatch), so DRI3 fences can never be created. Calling it here
     * is idempotent -- miSyncFdScreenInit returns FALSE if the screen
     * was already initialized, and miSyncShmScreenInit propagates
     * that without disturbing the existing setup.
     */
    miSyncShmScreenInit(screen);

    if (!xwl_dmabuf_getenv("XWL_DMABUF_PASSTHROUGH"))
        return TRUE;

    state = calloc(1, sizeof(*state));
    if (!state)
        return FALSE;
    dixSetPrivate(&screen->devPrivates,
                  &xwl_dmabuf_screen_private_key, state);

    /* Find the compositor's linux-dmabuf global with our own registry
     * roundtrip: the stock binding lives in the glamor-only dmabuf
     * feedback code and never runs in this configuration.
     */
    registry = wl_display_get_registry(xwl_screen->display);
    if (registry) {
        wl_registry_add_listener(registry,
                                 &xwl_dmabuf_registry_listener, state);
        wl_display_roundtrip(xwl_screen->display);
        wl_registry_destroy(registry);
    }
    if (!state->dmabuf)
        ErrorF("xwayland-kbase: compositor offers no linux-dmabuf, "
               "DRI3 pixmaps will use shm presentation\n");

    xwl_dmabuf_saved_destroy_pixmap = screen->DestroyPixmap;
    screen->DestroyPixmap = xwl_dmabuf_destroy_pixmap;
    xwl_dmabuf_saved_close_screen = screen->CloseScreen;
    screen->CloseScreen = xwl_dmabuf_close_screen;

    if (!dri3_screen_init(screen, &xwl_dmabuf_dri3_info)) {
        screen->DestroyPixmap = xwl_dmabuf_saved_destroy_pixmap;
        screen->CloseScreen = xwl_dmabuf_saved_close_screen;
        dixSetPrivate(&screen->devPrivates,
                      &xwl_dmabuf_screen_private_key, NULL);
        free(state->advertised);
        free(state);
        ErrorF("xwayland-kbase: failed to register DRI3 passthrough\n");
        return FALSE;
    }

    ErrorF("xwayland-kbase: DRI3 dma-buf passthrough enabled (device %s)\n",
           xwl_dmabuf_device_path());
    return TRUE;
}
