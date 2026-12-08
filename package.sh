#!/usr/bin/env bash
#
# package.sh — stage the built Xwayland into an install tree and,
# optionally, a native package.
#
# Usage:
#   ./package.sh           stage into ./stage (runs ./build.sh first
#                          if the binary is missing)
#   ./package.sh deb       also produce a .deb next to this script
#   ./package.sh arch      also produce a .pkg.tar.zst
#   ./package.sh all       both packages
#
# Install layout (identical to what anland-mali's producer expects):
#   usr/lib/anland/xwayland-kbase/Xwayland.bin   the patched server
#   usr/lib/anland/xwayland-kbase/deps/lib/      private libs built
#   usr/lib/anland/xwayland-kbase/bin/Xwayland   launcher (packaging/)
set -euo pipefail

HERE=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
BIN=$HERE/work/xserver/build/hw/xwayland/Xwayland
STAGE=$HERE/stage
ROOT=$STAGE/usr/lib/anland/xwayland-kbase
VERSION=${XWL_VERSION:-1.0.0}

if [[ ! -x $BIN ]]; then
    echo "package: no built binary; running ./build.sh first" >&2
    bash "$HERE/build.sh"
fi
[[ -x $BIN ]] || { echo "package: build did not produce $BIN" >&2; exit 1; }

rm -rf "$STAGE"
mkdir -p "$ROOT/bin" "$ROOT/deps/lib"
cp "$BIN" "$ROOT/Xwayland.bin"
if [[ -d $HERE/work/deps/lib ]]; then
    cp -a "$HERE"/work/deps/lib/*.so* "$ROOT/deps/lib/" 2>/dev/null || true
fi
cp "$HERE/packaging/Xwayland" "$ROOT/bin/Xwayland"
chmod +x "$ROOT/bin/Xwayland" "$ROOT/Xwayland.bin"
# meson writes its build-time rpath into the binary, which on CI is
# /home/runner/work/.../work/deps/lib -- a path that exists nowhere else.
# Make the tree relocatable: deps/lib sits next to Xwayland.bin.
if command -v patchelf >/dev/null 2>&1; then
    patchelf --set-rpath '$ORIGIN/deps/lib' "$ROOT/Xwayland.bin"
else
    echo "package: patchelf not found; RUNPATH keeps the build-time path" >&2
    echo "package: install patchelf (or ./build.sh) before shipping" >&2
fi
echo "package: staged into $STAGE"

make_deb() {
    command -v dpkg-deb >/dev/null 2>&1 || {
        echo "package: dpkg-deb not found" >&2; exit 1; }
    local arch
    arch=$(dpkg --print-architecture 2>/dev/null || echo arm64)
    local pkgroot=$HERE/pkg-deb
    rm -rf "$pkgroot"
    mkdir -p "$pkgroot/DEBIAN"
    cp -a "$STAGE"/. "$pkgroot"/
    cat >"$pkgroot/DEBIAN/control" <<EOF
Package: anland-xwayland-kbase
Version: $VERSION
Architecture: $arch
Maintainer: eMoonT
Section: x11
Priority: optional
Depends: libc6, libxkbfile1, libxfont2, libxcvt0, libxshmfence1, libxau6, libxdmcp6, libfontenc1, libpixman-1-0, libdrm2
Description: Xwayland with DRI3 dma-buf passthrough for Mali kbase
 Xwayland patched with a DRI3 provider that wraps client dma-bufs
 directly (no DRM render node), for Mali GPUs reachable only as
 /dev/mali0 (Dimensity / Mali-G925, Anland stack). Installed under
 /usr/lib/anland/xwayland-kbase; prepend its bin/ directory to PATH
 before starting the compositor so xwayland-satellite launches this
 server instead of the distro one.
EOF
    local out=$HERE/anland-xwayland-kbase_${VERSION}_${arch}.deb
    dpkg-deb --build "$pkgroot" "$out"
    echo "package: $out"
}

make_arch() {
    local pkgroot=$HERE/pkg-arch
    rm -rf "$pkgroot"
    mkdir -p "$pkgroot"
    cp -a "$STAGE"/. "$pkgroot"/
    local size
    size=$(du -sb "$pkgroot" | cut -f1)
    cat >"$pkgroot/.PKGINFO" <<EOF
pkgname = anland-xwayland-kbase
pkgbase = anland-xwayland-kbase
pkgver = $VERSION-1
pkgdesc = Xwayland with DRI3 dma-buf passthrough for Mali kbase (Anland, Dimensity/Mali-G925)
url = https://github.com/eMoonT/xwayland-kbase
builddate = $(date +%s)
packager = eMoonT
size = $size
arch = aarch64
license = MIT
depend = glibc
depend = libxkbfile
depend = libxfont2
depend = libxcvt
depend = libxshmfence
depend = libxau
depend = libxdmcp
depend = libfontenc
depend = pixman
depend = libdrm
depend = wayland
EOF
    local out=$HERE/anland-xwayland-kbase-${VERSION}-1-aarch64.pkg.tar.zst
    local members=(.PKGINFO usr)
    if command -v bsdtar >/dev/null 2>&1; then
        (cd "$pkgroot" && bsdtar -czf .MTREE --format=mtree \
            --options='!all,use-set,type,uid,gid,mode,time,size,md5,sha256,link' \
            .PKGINFO usr)
        members=(.PKGINFO .MTREE usr)
    fi
    if command -v zstd >/dev/null 2>&1; then
        (cd "$pkgroot" && tar --zstd -cf "$out" "${members[@]}")
    else
        (cd "$pkgroot" && tar -cf "${out%.zst}" "${members[@]}")
        out=${out%.zst}
    fi
    echo "package: $out"
}

case ${1:-} in
    '') ;;
    deb) make_deb ;;
    arch) make_arch ;;
    all) make_deb; make_arch ;;
    *) echo "package: unknown mode: $1 (deb|arch|all)" >&2; exit 1 ;;
esac
