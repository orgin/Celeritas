#!/bin/sh
# celeritas-run.sh BUILD_SCRIPT BUILD_DIR PROGRAM [ARGS]: builds a test that
# links QEMU objects (BUILD_SCRIPT BUILD_DIR), then runs it (meson test)
set -e
script=$1 build=$2 prog=$3
shift 3
sh "$script" "$build" > /dev/null
exec "$prog" "$@"
