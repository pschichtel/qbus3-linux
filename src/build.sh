#!/bin/sh
# Builds qbuszipshim.dll (32-bit, the one Qbus needs) and qbuszipshim-x86_64.dll
# (64-bit, handy for testing with 64-bit cscript) into the repository root.
# Requires mingw-w64-gcc (i686 + x86_64).
set -e
cd "$(dirname "$0")"
build() {
  "$1-w64-mingw32-gcc" -O2 -Wall -Wno-unused-function -shared -static-libgcc \
    -DMINIZ_NO_STDIO -DMINIZ_NO_ZLIB_COMPATIBLE_NAMES \
    -o "$2" zipshim.c miniz.c zipshim.def \
    -lole32 -loleaut32 -luuid -lshell32 -ladvapi32 -Wl,--enable-stdcall-fixup -s
}
build i686   ../qbuszipshim.dll
build x86_64 ../qbuszipshim-x86_64.dll
ls -l ../qbuszipshim*.dll
