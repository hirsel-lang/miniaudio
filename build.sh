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
os=$(uname -s)
if [ -n "$darwin_kit" ]; then
    . "$darwin_kit/foreign-env.sh"
    darwin_setup "$darwin_scratch"
    target=aarch64-apple-darwin
elif [ "$os" = Darwin ]; then
    stage=$(mktemp -d "${TMPDIR:-/tmp}/hma-build.XXXXXX")
    target=aarch64-apple-darwin
else
    llvm=${LLVM_SYS_231_PREFIX:?set LLVM_SYS_231_PREFIX to the pinned LLVM tree}
    stage=$(mktemp -d "${TMPDIR:-/tmp}/hma-build.XXXXXX")
    target=x86_64-unknown-linux-gnu
fi
trap 'rm -rf "$stage"' EXIT

if [ -n "${FOREIGN_HEADER:-}" ]; then
    cp "$FOREIGN_HEADER" "$stage/native.h"
else
    "$compiler" inspect . --foreign-header hirsel.ai/miniaudio@1/native "$@" > "$stage/native.h"
fi

archive="$stage/libhirsel_miniaudio.a"
if [ -n "$darwin_kit" ]; then
    sdk=${DARWIN_SDKROOT:?set DARWIN_SDKROOT to the macOS SDK}
    "$llvm/bin/clang" --target="$darwin_triple" -isysroot "$sdk" \
        -std=c11 -O2 -flto -fPIC -fblocks -fno-autolink -fno-ident -DNDEBUG \
        -Wall -Wextra -Werror -Wno-unterminated-string-initialization \
        -ffile-prefix-map="$root=." -ffile-prefix-map="$stage=stage" -I"$stage" \
        -c c/device.c -o "$stage/hma.o"
    "$darwin_kit/foreign-archive.sh" "$archive" hma_ "$stage/hma.o"
elif [ "$os" = Darwin ]; then
    export MACOSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-15.0}"
    sdk_version=$(xcrun --sdk macosx --show-sdk-version)
    clang -std=c11 -O2 -fPIC -fblocks -fno-autolink -fno-ident -DNDEBUG \
        -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 \
        -Wall -Wextra -Werror \
        -ffile-prefix-map="$root=." -ffile-prefix-map="$stage=stage" -I"$stage" \
        -c c/device.c -o "$stage/hma_raw.o"
    cat > "$stage/hma_exports.txt" <<'EOF'
_hma_backend_availability
_hma_device_create
_hma_device_create_on
_hma_device_destroy
_hma_device_pull_capture
_hma_device_pull_null_consumed
_hma_device_push_playback
_hma_device_start
_hma_device_state
_hma_device_stats
_hma_device_stop
_hma_enumerate_devices
EOF
    ld -r -platform_version macos "$MACOSX_DEPLOYMENT_TARGET" "$sdk_version" \
        -exported_symbols_list "$stage/hma_exports.txt" \
        "$stage/hma_raw.o" -o "$stage/hma.o"
    ar rcs "$archive" "$stage/hma.o"
    exports=$(nm -g -j --defined-only "$stage/hma.o" | sort -u)
    non_hma=$(printf '%s\n' "$exports" | grep -v '^_hma_' || true)
    if [ -n "$non_hma" ]; then
        echo "FFI-3 VIOLATION: non-_hma_ exports: $non_hma" >&2
        exit 1
    fi
    if otool -l "$stage/hma.o" | grep -E '__objc_classlist|__mod_init_func|__mod_term_func|LC_LINKER_OPTION' >/dev/null; then
        echo "FFI-3 VIOLATION: forbidden Mach-O section or load command" >&2
        exit 1
    fi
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
