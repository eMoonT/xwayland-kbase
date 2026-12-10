#!/bin/sh
# Build the patched Xwayland (DRI3 dma-buf passthrough) from pinned sources.
#
# Layout produced next to this script:
#   work/xserver/   upstream xserver at $XSERVER_COMMIT, with src/ copied in
#                   and patches/*.patch applied
#   work/deps/      locally built xorgproto / wayland / wayland-protocols,
#                   only built when the system copies are too old
#   work/xserver/build/hw/xwayland/Xwayland   the resulting binary
#
# System build deps beyond the basics: mesa-common-dev (dri.pc -- without
# it the GLX DRI provider is silently skipped and GLX clients such as
# Blender fail with "GLX_ARB_create_context not available"). GL/gl.h for
# the glx module comes from libgl-dev (Debian) / libglvnd (Arch) — the
# PanVK fork does not install it (it is not built as a glvnd vendor);
# without it the build stops with "GL/gl.h: No such file or directory".
# At runtime the server also needs the distro Mesa DRI drivers (swrast)
# for its server-side GLX provider.
#
# Usage: ./build.sh [--clean] [--install]
#   --clean    drop the xserver tree and rebuild from the pristine tarball
#   --install  after building, copy the Xwayland binary to the system
#              install dir (default /usr/lib/anland/xwayland-kbase/bin,
#              override with XWL_INSTALL_DIR); uses sudo when the dir is
#              not writable. Refuses to install while Xwayland is running:
#              exit niri first, then re-run ./build.sh --install, then
#              start niri again to run the new binary.
set -eu

XSERVER_COMMIT=8e980b3dfd9de7c2a4a5425558478ae223d826e8
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
WORK=$ROOT/work
DEPS=$WORK/deps
# Deps are installed with -Dlibdir=lib so paths are arch-independent.
export PKG_CONFIG_PATH=$DEPS/lib/pkgconfig:$DEPS/share/pkgconfig:${PKG_CONFIG_PATH:-}

# Fail fast when the GL headers are missing: the xserver glx module needs
# GL/gl.h, and the error otherwise only shows up deep in the ninja build.
if [ ! -f /usr/include/GL/gl.h ]; then
    echo "missing /usr/include/GL/gl.h — install the GL headers first:" >&2
    echo "  Debian: sudo apt install -y libgl-dev" >&2
    echo "  Arch:   sudo pacman -S libglvnd" >&2
    echo "          (fork installed: add the --overwrite set from anland-mali install.sh xwayland_deps)" >&2
    exit 1
fi

need() { ! pkg-config --atleast-version="$2" "$1" 2>/dev/null; }

build_dep() { # name url [extra meson args...]
    name=$1; url=$2; shift 2
    dir=$WORK/src-$name
    if [ ! -d "$dir" ]; then
        n=0
        until git clone -q --depth 1 "$url" "$dir"; do
            rm -rf "$dir"
            n=$((n+1))
            [ $n -ge 3 ] && { echo "clone failed: $url" >&2; exit 1; }
            echo "clone interrupted, retrying ($n/3)..." >&2
            sleep 2
        done
    fi
    if [ ! -d "$dir/build" ]; then
        meson setup "$dir/build" "$dir" -Dprefix="$DEPS" -Dlibdir=lib "$@" >/dev/null
    fi
    ninja -C "$dir/build" install >/dev/null
    echo "built dep: $name"
}

mkdir -p "$WORK" "$DEPS"

# Upstream master moves fast and raises its minimum versions regularly;
# build the small support libraries into a private prefix when needed.
if need xproto 7.0.34; then
    build_dep xorgproto https://gitlab.freedesktop.org/xorg/proto/xorgproto.git
fi
if need wayland-client 1.26.0; then
    build_dep wayland https://gitlab.freedesktop.org/wayland/wayland.git \
        -Ddocumentation=false -Dtests=false
fi
if need wayland-protocols 1.38; then
    build_dep wayland-protocols https://gitlab.freedesktop.org/wayland/wayland-protocols.git
fi

_clean=0
_install=0
for _arg in "$@"; do
    case $_arg in
        --clean) _clean=1 ;;
        --install) _install=1 ;;
        *) echo "unknown argument: $_arg" >&2; exit 1 ;;
    esac
done
unset _arg
if [ $_clean = 1 ]; then
    rm -rf "$WORK/xserver" "$WORK/xserver-pristine"
fi
# The xserver sources come from GitLab's archive tarball of the pinned
# commit (5.6 MB) instead of a git clone/fetch: some networks (proxies,
# phone tethering) mangle large git pack transfers, which shows up as
# "did not receive expected object" from fetch-pack. A plain HTTPS
# download with resume is far more robust there. A pristine copy is
# kept so reruns can undo the patch step without re-downloading.
XSERVER_TARBALL=$WORK/xserver-$XSERVER_COMMIT.tar.gz
if [ ! -d "$WORK/xserver-pristine" ]; then
    if [ ! -f "$XSERVER_TARBALL" ] || ! tar tzf "$XSERVER_TARBALL" >/dev/null 2>&1; then
        rm -f "$XSERVER_TARBALL"
        n=0
        until curl -fSL --retry 3 -C - -o "$XSERVER_TARBALL" \
                "https://gitlab.freedesktop.org/xorg/xserver/-/archive/$XSERVER_COMMIT/xserver-$XSERVER_COMMIT.tar.gz" \
              && tar tzf "$XSERVER_TARBALL" >/dev/null 2>&1; do
            n=$((n+1))
            [ $n -ge 5 ] && { echo "download failed: xserver tarball" >&2; exit 1; }
            echo "download interrupted, resuming ($n/5)..." >&2
            sleep 2
        done
    fi
    mkdir -p "$WORK/xserver-pristine"
    tar xzf "$XSERVER_TARBALL" -C "$WORK/xserver-pristine" --strip-components=1
fi
mkdir -p "$WORK/xserver"
if [ ! -f "$WORK/xserver/meson.build" ]; then
    cp -a "$WORK/xserver-pristine/." "$WORK/xserver/"
fi
# Restore the files the integration patch touches (and drop the copied
# backend sources) so the patch applies cleanly on every run, while
# keeping the meson build directory for incremental rebuilds.
for f in meson_options.txt include/meson.build \
         include/xwayland-config.h.meson.in hw/xwayland/meson.build \
         hw/xwayland/xwayland-screen.c hw/xwayland/xwayland-pixmap.c \
         hw/xwayland/xwayland.c hw/xwayland/xwayland-present.c \
         present/present.c present/present_vblank.c \
         miext/sync/misyncfd.c dri3/dri3_request.c; do
    cp "$WORK/xserver-pristine/$f" "$WORK/xserver/$f"
done
rm -f "$WORK/xserver/hw/xwayland/xwayland-dmabuf-pixmap.c" \
      "$WORK/xserver/hw/xwayland/xwayland-dmabuf-pixmap.h"
cd "$WORK/xserver"

cp "$ROOT"/src/xwayland-dmabuf-pixmap.c "$ROOT"/src/xwayland-dmabuf-pixmap.h \
    hw/xwayland/
for p in "$ROOT"/patches/*.patch; do
    # Not git apply: when this tree sits inside the xwayland-kbase clone,
    # git resolves patch paths against the enclosing repository and
    # silently applies nothing. patch(1) is path-based and immune.
    patch -p1 -s --batch < "$p"
done

# kbase version baked into the binary (shown by `Xwayland -version`):
# an explicit XWL_VERSION wins; otherwise the nearest git tag; else
# 1.0.0. A short commit is appended when git can provide one, so a dev
# build from main is distinguishable from the release it follows.
# The string has no spaces, so it is safe inside XSERVER_OPTS below.
if [ -n "${XWL_VERSION:-}" ]; then
    _kbase_ver=${XWL_VERSION#v}
elif command -v git >/dev/null 2>&1 && \
     _kbase_tag=$(git -C "$ROOT" describe --tags --abbrev=0 2>/dev/null); then
    _kbase_ver=${_kbase_tag#v}
else
    _kbase_ver=1.0.0
fi
if command -v git >/dev/null 2>&1 && \
   _kbase_commit=$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null); then
    _kbase_ver="$_kbase_ver-$_kbase_commit"
fi
unset _kbase_tag _kbase_commit
XSERVER_OPTS="-Dxwayland=true -Dxorg=false -Dxnest=false -Dxephyr=false
-Dxvfb=false -Dglamor=false -Dxwayland_dmabuf_passthrough=true
-Dglx=true -Dsystemd_logind=false -Ddpms=false
-Dxwayland_kbase_version=$_kbase_ver"
unset _kbase_ver
# Bake in the *target's* XKB layout instead of meson's prefix defaults
# (/usr/local/share/X11/xkb, /usr/local/bin/xkbcomp). With the defaults the
# server aborts at startup on any distro that keeps xkeyboard-config under
# /usr/share and xkbcomp under /usr/bin, which is every mainstream one:
#   XKB: Failed to compile keymap
#   (EE) Failed to activate virtual core keyboard: 2
# and, once -xkbdir is passed by hand:
#   sh: 1: /usr/local/bin/xkbcomp: not found
# Override XKB_DIR / XKB_BIN_DIR to cross-build for a different layout.
XSERVER_OPTS="$XSERVER_OPTS -Dxkb_dir=${XKB_DIR:-/usr/share/X11/xkb}
-Dxkb_bin_dir=${XKB_BIN_DIR:-/usr/bin}"
if [ -d build ]; then
    # shellcheck disable=SC2086
    meson configure build $XSERVER_OPTS >/dev/null
else
    # shellcheck disable=SC2086
    meson setup build $XSERVER_OPTS
fi
ninja -C build hw/xwayland/Xwayland

echo
echo "Built: $WORK/xserver/build/hw/xwayland/Xwayland"
echo "Run with: LD_LIBRARY_PATH=$DEPS/lib XWL_DMABUF_PASSTHROUGH=1 XWL_KBASE_DEVICE=/dev/mali0"
if [ $_install = 1 ]; then
    # Do not replace the binary while the X server is running from it:
    # exit niri first, then install, then start niri again.
    if command -v pgrep >/dev/null 2>&1; then
        # the server runs as Xwayland.bin (the wrapper exec -a Xwayland ...),
        # so match both the comm name and the full command line.
        _xwl_pids=$(pgrep -f '[X]wayland(\.bin)?( |$)' || true)
    elif command -v pidof >/dev/null 2>&1; then
        _xwl_pids=$(pidof Xwayland.bin Xwayland 2>/dev/null || true)
    else
        _xwl_pids=
    fi
    if [ -n "$_xwl_pids" ]; then
        echo "Xwayland is still running (PID: $_xwl_pids)." >&2
        echo "Exit niri first, then re-run ./build.sh --install." >&2
        exit 1
    fi
    unset _xwl_pids
    _install_dir=${XWL_INSTALL_DIR:-/usr/lib/anland/xwayland-kbase/bin}
    _built=$WORK/xserver/build/hw/xwayland/Xwayland
    if [ -w "$_install_dir" ] || [ "$(id -u)" = 0 ]; then
        mkdir -p "$_install_dir"
        install -m 0755 "$_built" "$_install_dir/Xwayland"
    else
        sudo mkdir -p "$_install_dir"
        sudo install -m 0755 "$_built" "$_install_dir/Xwayland"
    fi
    echo "Installed: $_install_dir/Xwayland"
    echo "Start niri to run the new X server."
    unset _install_dir _built
fi
