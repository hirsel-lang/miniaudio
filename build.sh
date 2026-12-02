#!/bin/sh
set -eu

darwin_kit=
if [ "${1:-}" = --darwin ]; then
    darwin_kit=$(cd "$2" && pwd)
    mkdir -p -- "$3"
    darwin_scratch=$(cd "$3" && pwd)
    shift 3
fi

cd "$(dirname "$0")"
root=$PWD
compiler=${HIRSEL:-hirsel}
if [ -n "$darwin_kit" ]; then
    . "$darwin_kit/foreign-env.sh"
    darwin_setup "$darwin_scratch"
    target=aarch64-apple-darwin
else
    llvm=${LLVM_SYS_231_PREFIX:?set LLVM_SYS_231_PREFIX to the pinned LLVM tree}
    stage=$(mktemp -d "${TMPDIR:-/tmp}/hma-build.XXXXXX")
    target=x86_64-unknown-linux-gnu
fi
trap 'rm -rf "$stage"' EXIT

"$compiler" inspect . --foreign-header hirsel.ai/miniaudio@1/native "$@" > "$stage/native.h"

archive="$stage/libhirsel_miniaudio.a"
if [ -n "$darwin_kit" ]; then
    sdk=${DARWIN_SDKROOT:?set DARWIN_SDKROOT to the macOS SDK}
    "$llvm/bin/clang" --target="$darwin_triple" -isysroot "$sdk" \
        -std=c11 -O2 -flto -fPIC -fno-autolink -fno-ident -DNDEBUG \
        -Wall -Wextra -Werror -Wno-unterminated-string-initialization \
        -ffile-prefix-map="$root=." -ffile-prefix-map="$stage=stage" -I"$stage" \
        -c c/device.c -o "$stage/hma.o"
    "$darwin_kit/foreign-archive.sh" "$archive" hma_ "$stage/hma.o"
else
    pcm_headers=${PIPEWIRE_CFLAGS:-$(pkg-config --cflags libpipewire-0.3)}
    # PipeWire's SPA headers use GNU C11 extensions.
    # shellcheck disable=SC2086
    "$llvm/bin/clang" --target="$target" -std=gnu11 -O2 -fPIC -fno-ident -DNDEBUG \
        -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -Wall -Wextra -Werror \
        -Wno-unterminated-string-initialization -ffile-prefix-map="$root=." \
        -ffile-prefix-map="$stage=stage" -I"$stage" $pcm_headers \
        -c c/device.c -o "$stage/hma.o"
    "$llvm/bin/llvm-ar" rcsD "$archive" "$stage/hma.o"
fi
mkdir -p "native/$target"
cp "$archive" "native/$target/libhirsel_miniaudio.a"
