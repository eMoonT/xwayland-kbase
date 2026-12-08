#!/bin/sh
# Runtime probe for the passthrough backend: start a headless weston,
# run the patched Xwayland under it, and exercise DRI3Open /
# PixmapFromBuffer / BufferFromPixmap / PresentPixmap with
# tests/dri3-probe.c. Runs twice: weston's pixman renderer (no
# linux-dmabuf global: fallback path) and its GL renderer (linux-dmabuf
# offered; the probe's memfd is not a real dma-buf, so the compositor
# rejects it and the params-failed fallback must engage).
#
# Usage: tests/run-probe.sh [path-to-Xwayland]
# Expects the deps prefix from build.sh for LD_LIBRARY_PATH.
set -u

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
XWL=${1:-$ROOT/work/xserver/build/hw/xwayland/Xwayland}
DEPS=$ROOT/work/deps

export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/tmp/xwl-probe-xdg}
mkdir -p "$XDG_RUNTIME_DIR" && chmod 700 "$XDG_RUNTIME_DIR"

gcc -o /tmp/dri3-probe "$ROOT/tests/dri3-probe.c" -lxcb -lxcb-dri3 -lxcb-present -lxcb-composite || exit 1

run_mode() { # renderer-name extra-weston-args...
    name=$1; shift
    echo "=== weston renderer: $name ==="
    weston --backend=headless --socket=wl-probe --no-config --idle-time=0 "$@" >/tmp/weston-probe.log 2>&1 &
    weston_pid=$!
    sleep 2
    # /dev/null stands in for /dev/mali0: DRI3Open only dups the node, and
    # the probe's "dma-buf" is a memfd, so the plumbing is exercised.
    LD_LIBRARY_PATH=$DEPS/lib \
    WAYLAND_DISPLAY=wl-probe XWL_DMABUF_PASSTHROUGH=1 XWL_KBASE_DEVICE=/dev/null \
        "$XWL" :99 -nolisten tcp -noreset >/tmp/xwayland-probe.log 2>&1 &
    xwayland_pid=$!
    sleep 2
    DISPLAY=:99 /tmp/dri3-probe
    rc=$?
    grep 'xwayland-kbase' /tmp/xwayland-probe.log || true
    kill $xwayland_pid 2>/dev/null
    kill $weston_pid 2>/dev/null
    sleep 1
    return $rc
}

rc1=0; rc2=0; rc3=0
run_mode pixman || rc1=$?
run_mode gl --renderer=gl || rc2=$?

# Flip engagement: with a GL-renderer compositor (linux-dmabuf offered)
# and a redirected window, Present must flip through the passthrough
# wl_buffer — observable as zwp_linux_buffer_params create_immed calls
# in the server's Wayland debug output.
echo "=== flip engagement (weston GL + WAYLAND_DEBUG) ==="
weston --backend=headless --socket=wl-probe --no-config --idle-time=0 --renderer=gl >/tmp/weston-probe.log 2>&1 &
weston_pid=$!
sleep 2
LD_LIBRARY_PATH=$DEPS/lib \
WAYLAND_DISPLAY=wl-probe XWL_DMABUF_PASSTHROUGH=1 XWL_KBASE_DEVICE=/dev/null \
WAYLAND_DEBUG=1 \
    "$XWL" :99 -nolisten tcp -noreset >/tmp/xwayland-flip.log 2>&1 &
xwayland_pid=$!
sleep 2
DISPLAY=:99 /tmp/dri3-probe flip || rc3=$?
if grep -q 'create_immed' /tmp/xwayland-flip.log; then
    echo "flip: passthrough wl_buffer created (create_immed seen)"
else
    echo "flip: NO passthrough wl_buffer created"
    rc3=1
fi
kill $xwayland_pid 2>/dev/null
kill $weston_pid 2>/dev/null
sleep 1

echo "pixman: $rc1, gl: $rc2, flip: $rc3"
[ $rc1 -eq 0 ] && [ $rc2 -eq 0 ] && [ $rc3 -eq 0 ]
