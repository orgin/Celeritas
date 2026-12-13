#!/bin/sh
# builds cimtest (host datatypes decoder test) and cimleak (damaged pictures
# do not leak) next to this script; CFLAGS adds options (-fsanitize=address)
D=$(dirname "$(readlink -f "$0")"); R=$(dirname "$(dirname "$D")")
for t in cimtest cimleak; do
  gcc -O2 -Wall $CFLAGS -I"$D/shim" -I"$R/include" -DCELERITAS_HAVE_LIBJPEG -DCELERITAS_HAVE_LIBPNG \
    $(pkg-config --cflags glib-2.0 libpng libjpeg) -o "$D/$t" "$D/$t.c" "$R/hw/misc/celeritas_image.c" \
    $(pkg-config --libs glib-2.0 libpng libjpeg) || exit 1
done
