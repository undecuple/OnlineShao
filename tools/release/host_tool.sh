#!/bin/sh
# CMAKE_CROSSCOMPILING_EMULATOR for the Windows cross build: run the Linux build of a build-time tool
# (xbe_recomp) in place of its .exe. HOST_TOOLS_DIR holds the Linux binaries.
set -eu
tool=$(basename "$1" .exe)
shift
if [ -x "${HOST_TOOLS_DIR:?}/$tool" ]; then
    exec "$HOST_TOOLS_DIR/$tool" "$@"
fi
echo "host_tool.sh: no Linux build of $tool in $HOST_TOOLS_DIR" >&2
exit 1
