#!/bin/sh
# build.sh BUILD_DIR: builds vfptest and vinttest against the objects of a QEMU build
# (ppc-softmmu) of this tree, with the same compiler flags as int_helper.c.
set -e
B=$(cd "${1:?usage: build.sh BUILD_DIR}" && pwd)
T=$(cd "$(dirname "$0")" && pwd)
ninja -C "$B" libqemu-ppc-softmmu.a.p/target_ppc_int_helper.c.o \
    libcommon.a.p/fpu_softfloat.c.o libsystem.a.p/accel_tcg_tcg-runtime-gvec.c.o \
    libqemuutil.a > /dev/null
CMD=$(python3 - "$B" <<'PY'
import json, shlex, sys
for e in json.load(open(sys.argv[1] + '/compile_commands.json')):
    if e['file'].endswith('target/ppc/int_helper.c'):
        a = shlex.split(e['command'])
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
        print(shlex.join(out))
        break
PY
)
cd "$B"
for t in vfptest vinttest; do
    eval "$CMD" -c -o "$T/$t.o" "$T/$t.c"
    cc -o "$T/$t" "$T/$t.o" libqemu-ppc-softmmu.a.p/target_ppc_int_helper.c.o \
        libcommon.a.p/fpu_softfloat.c.o libsystem.a.p/accel_tcg_tcg-runtime-gvec.c.o \
        libqemuutil.a $(pkg-config --libs glib-2.0) -lm -pthread
    rm -f "$T/$t.o"
    echo "built $T/$t"
done
