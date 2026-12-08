#!/bin/sh
# build.sh BUILD_DIR: builds vfptest and vinttest against the objects of a QEMU build
# (ppc-softmmu) of this tree, with the same compiler flags as int_helper.c.
# Object names come from compile_commands.json: they differ between hosts
# (.o or .obj, and a mangled absolute path when the build folder cannot reach
# the source by a relative path, e.g. another drive on Windows).
set -e
B=$(cd "${1:?usage: build.sh BUILD_DIR}" && pwd)
T=$(cd "$(dirname "$0")" && pwd)
INFO=$(python3 - "$B" <<'PY'
import json, shlex, sys
cmd, objs = None, {}
for e in json.load(open(sys.argv[1] + '/compile_commands.json')):
    f = e['file'].replace(chr(92), '/')
    a = shlex.split(e['command'])
    for key in ('target/ppc/int_helper.c', 'fpu/softfloat.c'):
        if f.endswith(key) and key not in objs:
            obj = a[a.index('-o') + 1]
            if key.startswith('fpu/') and not obj.startswith('libcommon'):
                continue
            if key.startswith('target/') and not obj.startswith('libqemu-ppc-softmmu'):
                continue
            objs[key] = obj
            if key.startswith('target/'):
                out, skip = [], False
                for x in a:
                    if skip:
                        skip = False
                        continue
                    if x in ('-o', '-MQ', '-MF', '-c'):
                        skip = True
                        continue
                    if x == '-MD':
                        continue
                    out.append(x)
                cmd = shlex.join(out)
print(objs['target/ppc/int_helper.c'])
print(objs['fpu/softfloat.c'])
print(cmd)
PY
)
INT_O=$(echo "$INFO" | sed -n 1p)
SF_O=$(echo "$INFO" | sed -n 2p)
CMD=$(echo "$INFO" | sed -n 3p)
ninja -C "$B" "$INT_O" "$SF_O" libqemuutil.a > /dev/null
cd "$B"
# Windows: libqemuutil's own system libraries (util/meson.build: winmm, pathcch,
# synchronization), which a static library does not carry
case "$(uname -s)" in
MINGW*|MSYS*) WINLIBS="-lwinmm -lpathcch -lsynchronization" ;;
*) WINLIBS= ;;
esac
for t in vfptest vinttest; do
    eval "$CMD" -c -o "$T/$t.o" "$T/$t.c"
    cc -o "$T/$t" "$T/$t.o" "$INT_O" "$SF_O" libqemuutil.a $(pkg-config --libs glib-2.0) -lm -pthread $WINLIBS
    rm -f "$T/$t.o"
    echo "built $T/$t"
done
