# Maintainer: lindsboggs <https://github.com/lindsboggs/everything-linux>
# Builds directly from a local Git checkout via `makepkg -f`.
pkgname=everything-linux
pkgver=0.5.0
pkgrel=8
pkgdesc='Everything-style filename search for Linux, forked from Kerything'
arch=('x86_64')
url='https://github.com/lindsboggs/everything-linux'
license=('GPL-3.0-or-later' 'MIT')
depends=('qt6-base' 're2' 'onetbb' 'e2fsprogs' 'util-linux-libs' 'systemd-libs' 'glib2' 'polkit')
makedepends=('cmake' 'gcc' 'make' 'pkgconf' 'desktop-file-utils')
optdepends=('ffmpegthumbnailer: video thumbnails' 'glycin: image thumbnails')
# !buildflags keeps the GUI's own flags; CMakeLists.txt hardens the root daemon
# (_FORTIFY_SOURCE=3, _GLIBCXX_ASSERTIONS, stack-clash, CET, full RELRO) itself.
options=('!debug' '!buildflags' '!lto')
source=()
sha256sums=()
build() {
    cmake -S "$startdir" -B "$srcdir/build" \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ \
        -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_INSTALL_LIBDIR=lib \
        -DKERYTHING_WITH_KF6=OFF \
        -DEVERYTHING_PACKAGE_VERSION="$pkgver-$pkgrel"
    cmake --build "$srcdir/build" --parallel 8
}
check() {
    desktop-file-validate "$startdir/packaging/everything.desktop"
    # tests/CMakeLists.txt gives every test QT_QPA_PLATFORM=offscreen, build-tree
    # XDG dirs and (when available) a private D-Bus session bus.
    ctest --test-dir "$srcdir/build" --output-on-failure
}
package() {
    DESTDIR="$pkgdir" cmake --install "$srcdir/build"
}
