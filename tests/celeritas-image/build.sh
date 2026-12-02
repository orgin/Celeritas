#!/bin/sh
# builds cimtest (host datatypes decoder test) next to this script
D=$(dirname "$(readlink -f "$0")"); R=$(dirname "$(dirname "$D")")
gcc -O2 -Wall -I"$D/shim" -I"$R/include" -DCELERITAS_HAVE_LIBJPEG -DCELERITAS_HAVE_LIBPNG \
  $(pkg-config --cflags glib-2.0 libpng libjpeg) -o "$D/cimtest" "$D/cimtest.c" "$R/hw/misc/celeritas_image.c" \
  $(pkg-config --libs glib-2.0 libpng libjpeg)
