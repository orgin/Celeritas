#!/bin/sh
# Packs the Celeritas guest parts: amigaos/package/dist/Celeritas.lha and
# Celeritas.readme.
#   AMISSL_SDK_DIR=<dir> [RELEASES=<dir>] amigaos/package/make_lha.sh
# AMISSL_SDK_DIR: the unpacked AmiSSL 5.x SDK (the directory holding
# AmiSSL/Developer), needed by celeritasprobe; RELEASES: a folder the
# archive and readme are copied to (older copies there replaced).
set -e
P=$(dirname "$(readlink -f "$0")"); A=$(dirname "$P"); R=$(dirname "$A")
B=$A/guest/build
LHA="${LHA:-lha}"
RELEASES="${RELEASES:-}"
SDK="${AMISSL_SDK_DIR:?set AMISSL_SDK_DIR to the AmiSSL SDK}"
IMAGE=walkero/amigagccondocker:os4-gcc15-3.7.0
docker run --rm -u "$(id -u):$(id -g)" -v "$R:/r" -v "$SDK:/amissl-sdk:ro" -w /r/amigaos/guest "$IMAGE" \
  sh -c 'export PATH=/opt/ppc-amigaos/bin:$PATH; make build/bsdsocket.library build/celaccel.library build/celdt.library build/CelProbe build/CelInstall build/celeritasprobe' < /dev/null > /dev/null
# every binary carries a legal $VER: name version.revision (date)
ver() { strings "$1" | sed -n 's/^\$VER: \([^ ]*\) \([0-9]*\.[0-9]*\) (\([0-9.]*\)).*/\2/p' | head -1; }
for f in bsdsocket.library celaccel.library celdt.library CelProbe CelInstall celeritasprobe; do
  v=$(ver "$B/$f"); [ -n "$v" ] || { echo "$f has no legal \$VER" >&2; exit 1; }
  eval "V_$(echo $f | tr -c 'a-zA-Z0-9\n' _)=$v"
done
DATE=$(date +%-d.%-m.%Y)
STAGE=$A/package/stage; OUT=$A/package/dist/Celeritas.lha
rm -rf "$STAGE"; mkdir -p "$STAGE/Celeritas/Libs" "$STAGE/Celeritas/C" "$A/package/dist"
cp "$B/bsdsocket.library" "$B/celaccel.library" "$B/celdt.library" "$STAGE/Celeritas/Libs/"
cp "$B/CelProbe" "$B/celeritasprobe" "$STAGE/Celeritas/C/"
cp "$B/CelInstall" "$STAGE/Celeritas/"
sed -e "s/@DATE@/$DATE/g" -e "s/@BSD@/$V_bsdsocket_library/" -e "s/@ACC@/$V_celaccel_library/" \
    -e "s/@DT@/$V_celdt_library/" -e "s/@PROBE@/$V_CelProbe/" -e "s/@CP@/$V_celeritasprobe/" \
    -e "s/@INST@/$V_CelInstall/" "$P/Celeritas.readme" > "$STAGE/Celeritas.readme"
cp "$STAGE/Celeritas.readme" "$STAGE/Celeritas/ReadMe"
rm -f "$OUT"
(cd "$STAGE" && "$LHA" aq2o5 "$OUT" Celeritas.readme Celeritas)
"$LHA" l "$OUT"
if [ -n "$RELEASES" ] && [ -d "$RELEASES" ]; then
  rm -f "$RELEASES"/Celeritas.lha "$RELEASES"/Celeritas.readme
  cp "$OUT" "$STAGE/Celeritas.readme" "$RELEASES/"
  echo "copied Celeritas.lha and Celeritas.readme to $RELEASES"
fi
