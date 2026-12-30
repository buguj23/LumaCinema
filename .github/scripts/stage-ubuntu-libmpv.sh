#!/usr/bin/env bash
set -euo pipefail

# Use Ubuntu's public headers with the system libmpv2. The development
# package's static/private dependency metadata is unused by this CI build.
if [[ $# != 2 ]]; then
    echo 'Usage: stage-ubuntu-libmpv.sh LIBMPV_DEV_DEB STAGING_DIR' >&2
    exit 2
fi

archive=$1
stage=$(realpath -m "$2")
architecture=$(dpkg --print-architecture)
version=$(dpkg-query -W -f='${Version}' "libmpv2:$architecture")
if [[ $(dpkg-deb -f "$archive" Package) != libmpv-dev ||
      $(dpkg-deb -f "$archive" Architecture) != "$architecture" ||
      $(dpkg-deb -f "$archive" Version) != "$version" ]]; then
    echo "Expected Ubuntu libmpv-dev $version for $architecture" >&2
    exit 1
fi

multiarch=$(gcc -print-multiarch)
runtime="/usr/lib/$multiarch/libmpv.so.2"
case "$(dpkg-query -L "libmpv2:$architecture")" in
    *$'\n'"$runtime"|*$'\n'"$runtime"$'\n'*) ;;
    *) echo "libmpv2 does not own $runtime" >&2; exit 1 ;;
esac
test -f "$runtime"

mkdir -p "$stage"
dpkg-deb -x "$archive" "$stage"
libdir="$stage/usr/lib/$multiarch"
pc="$libdir/pkgconfig/mpv.pc"
test -s "$stage/usr/include/mpv/client.h"
test -L "$libdir/libmpv.so"
test -f "$pc"
ln -sfn "$runtime" "$libdir/libmpv.so.2"
sed -i -e 's|^prefix=/usr$|prefix=${pcfiledir}/../../..|' \
    -e '/^Requires\.private:/d' -e '/^Libs\.private:/d' "$pc"
PKG_CONFIG_PATH="$libdir/pkgconfig" pkg-config --print-errors --exists 'mpv >= 2.0'
printf 'Staged libmpv-dev %s (%s) for shared linking against %s\n' "$version" "$architecture" "$runtime"
