#!/bin/sh
# Packs the Celeritas guest parts: amigaos/package/dist/Celeritas.lha and
# Celeritas.readme.
#   AMISSL_SDK_DIR=<dir> [RELEASES=<dir>] amigaos/package/make_lha.sh
# AMISSL_SDK_DIR: the unpacked AmiSSL 5.x SDK (the directory holding
# AmiSSL/Developer), needed by celeritasprobe; RELEASES: a folder the
# archive and readme are copied to (older copies there replaced).
set -e
P=$(cd "$(dirname "$0")" && pwd -P); A=$(dirname "$P"); R=$(dirname "$A") # no readlink -f (macOS)
B=$A/guest/build
LHA="${LHA:-lha}"
RELEASES="${RELEASES:-}"
SDK="${AMISSL_SDK_DIR:?set AMISSL_SDK_DIR to the AmiSSL SDK}"
mkdir -p "$B"
IMAGE=walkero/amigagccondocker:os4-gcc15-3.7.0
docker run --rm -u "$(id -u):$(id -g)" -v "$R:/r" -v "$SDK:/amissl-sdk:ro" -w /r/amigaos/guest "$IMAGE" \
  sh -c 'export PATH=/opt/ppc-amigaos/bin:$PATH; make build/bsdsocket.library build/celaccel.library build/celdt.library build/celxad.library build/CelProbe build/CelInstall build/celeritasprobe build/celfs-handler build/celclip' < /dev/null > "$B/make_lha.log" 2>&1 || { tail -30 "$B/make_lha.log" >&2; echo "build failed: $B/make_lha.log" >&2; exit 1; }
# every binary carries a legal $VER: name version.revision (date)
ver() { strings "$1" | sed -n 's/^\$VER: \([^ ]*\) \([0-9]*\.[0-9]*\) (\([0-9.]*\)).*/\2/p' | head -1; }
for f in bsdsocket.library celaccel.library celdt.library celxad.library CelProbe CelInstall celeritasprobe celfs-handler celclip; do
  v=$(ver "$B/$f"); [ -n "$v" ] || { echo "$f has no legal \$VER" >&2; exit 1; }
  n=$(grep -a -c '\$VER:' "$B/$f"); [ "$n" = 1 ] || { echo "$f has $n version tags (must be 1)" >&2; exit 1; }
  eval "V_$(echo $f | tr -c 'a-zA-Z0-9\n' _)=$v"
  echo "  $f $v"
done
for f in Install Celeritas.guide; do
  grep -q '\$VER: [^ ]* [0-9]*\.[0-9]* ([0-9.]*)' "$P/Celeritas/$f" || { echo "$f has no legal \$VER" >&2; exit 1; }
done
DATE=$(date +%d.%m.%Y | sed 's/^0//; s/\.0/./') # D.M.YYYY without GNU's %-d
STAGE=$A/package/stage; OUT=$A/package/dist/Celeritas.lha
rm -rf "$STAGE"; D=$STAGE/Celeritas
mkdir -p "$D/Libs" "$D/C" "$D/Kickstart" "$A/package/dist"
cp "$B/bsdsocket.library" "$B/celaccel.library" "$B/celdt.library" "$B/celxad.library" "$D/Libs/"
cp "$B/CelProbe" "$B/celeritasprobe" "$B/celclip" "$D/C/"
cp "$B/CelInstall" "$D/"
cp "$B/celfs-handler" "$D/Kickstart/celfs.kmod"
cp "$P/Celeritas/Install" "$P/Celeritas/Celeritas.guide" "$D/"
cp "$P/icons/Install.info" "$P/icons/Celeritas.guide.info" "$D/"
cp "$P/icons/Celeritas.info" "$STAGE/"
sed -e "s/@DATE@/$DATE/g" -e "s/@BSD@/$V_bsdsocket_library/" -e "s/@ACC@/$V_celaccel_library/" \
    -e "s/@DT@/$V_celdt_library/" -e "s/@XAD@/$V_celxad_library/" -e "s/@PROBE@/$V_CelProbe/" -e "s/@CP@/$V_celeritasprobe/" \
    -e "s/@INST@/$V_CelInstall/" -e "s/@FS@/$V_celfs_handler/" -e "s/@CLIP@/$V_celclip/" "$P/Celeritas.readme" > "$STAGE/Celeritas.readme"
rm -f "$OUT"
(cd "$STAGE" && "$LHA" aq2o5 "$OUT" Celeritas.info Celeritas.readme Celeritas)
"$LHA" l "$OUT"
if [ -n "$RELEASES" ] && [ -d "$RELEASES" ]; then
  rm -f "$RELEASES"/Celeritas.lha "$RELEASES"/Celeritas.readme
  cp "$OUT" "$STAGE/Celeritas.readme" "$RELEASES/"
  echo "copied Celeritas.lha and Celeritas.readme to $RELEASES"
fi
