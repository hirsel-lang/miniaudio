#!/usr/bin/env bash
# Linux x86-64. Keep the upstream checkout read-only and preserve the logs.
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
ref=${1:?pass a google/synthmark checkout}
dest=${2:?pass a new output directory}
revision=9f41b3fa054a54fc3fcc1343f3edbc552d01f7b7
mkdir -- "$dest"
work=$(cd -- "$dest" && pwd)
mkdir "$work/reference"
git -C "$ref" archive "$revision" source apps linux LICENSE > "$work/source.tar"
(
    cd "$work"
    echo 'b8a0c1cb4f2e98ea33528c60d491b937cc058ff2f0f0e61228490236f77f5363  source.tar' | sha256sum -c -
    tar xf source.tar -C reference
    cd reference
    # Recent glibc defines the same struct tag as the pinned Linux scheduler header.
    printf '#define sched_attr libc_sched_attr\n#include <sched.h>\n#undef sched_attr\n' > compat.h
    make -f linux/Makefile -j4 CXX='g++ -include compat.h -Wno-error=maybe-uninitialized' >../build.log 2>&1 || {
        tail -20 ../build.log
        exit 1
    }
    g++ -include compat.h -std=c++14 -Isource -O3 -ffp-contract=off "$here/oracle.cpp" \
        source/tools/HostTools.cpp source/tools/AdpfWrapper.cpp source/aaudio/AAudioHostThread.cpp \
        -lpthread -lm -o ../probe
)
(cd "$here/.." && "${HIRSEL:-hirsel}" build synthmark --release --frozen -o "$work/synth")
cd "$work"
"$here/pairs.sh"
