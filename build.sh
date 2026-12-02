#!/bin/sh
set -eu
darwin_kit=
device_backends=0
while [ "$#" -gt 0 ]; do
    case "$1" in
        --darwin)
            if [ "$#" -lt 3 ]; then
                echo 'usage: build.sh [--device-backends] [--darwin KIT SCRATCH] [hirsel inspect options]' >&2
                exit 2
            fi
            darwin_kit=$(cd "$2" && pwd)
            mkdir -p -- "$3"
            darwin_scratch=$(cd "$3" && pwd)
            shift 3
            ;;
        --device-backends)
            device_backends=1
            shift
            ;;
        *)
            break
            ;;
    esac
done
cd "$(dirname "$0")"
root=$PWD
compiler=${HIRSEL:-hirsel}
if [ -n "$darwin_kit" ]; then
    . "$darwin_kit/foreign-env.sh"
    darwin_setup "$darwin_scratch"
else
    llvm=${LLVM_SYS_231_PREFIX:?set LLVM_SYS_231_PREFIX to the pinned LLVM tree}
    stage=$(mktemp -d "${TMPDIR:-/tmp}/hma-build.XXXXXX")
fi
trap 'rm -rf "$stage"' EXIT

"$compiler" inspect . --foreign-header hirsel.ai/miniaudio@1/native "$@" > "$stage/native.h"

extra_defs=
if [ "$device_backends" -eq 1 ]; then
    extra_defs="-DHMA_ENABLE_DEVICE_BACKENDS=1"
fi

mkdir -p "$stage/obj"
objs_list="$stage/objs.txt"
: > "$objs_list"

if [ -n "$darwin_kit" ]; then
    cc_cmd="$darwin_kit/darwin-cc"
    base_flags="-std=c11 -O2 -flto -fPIC -fno-math-errno -fno-builtin-sinf -fno-builtin-cosf -ffile-prefix-map=$root=. -ffile-prefix-map=$stage=stage -I$stage -I$root/c -I$root/vendor/miniaudio $extra_defs"
else
    cc_cmd="$llvm/bin/clang"
    base_flags="--target=x86_64-unknown-linux-gnu -std=c11 -O2 -fPIC -fno-ident -fno-math-errno -ffile-prefix-map=$root=. -ffile-prefix-map=$stage=stage -I$stage -I$root/c -I$root/vendor/miniaudio $extra_defs"
fi

# 1. miniaudio implementation TU (compiled without -Werror due to upstream warnings)
# shellcheck disable=SC2086
"$cc_cmd" $base_flags -c "$root/c/hma_miniaudio_impl.c" -o "$stage/obj/hma_miniaudio_impl.o"
printf '%s\n' "$stage/obj/hma_miniaudio_impl.o" >> "$objs_list"

# 2. Modular C99 DSP, HRTF, and FFI adapter TUs (strict warnings)
for name in hma_dsp hma_hrtf hirsel_miniaudio; do
    # shellcheck disable=SC2086
    "$cc_cmd" $base_flags -Wall -Wextra -Werror -Wno-unterminated-string-initialization \
        -c "$root/c/$name.c" -o "$stage/obj/$name.o"
    printf '%s\n' "$stage/obj/$name.o" >> "$objs_list"
done

# 3. Darwin pure-C math helpers (for libm symbols omitted from libSystem.symbols)
if [ -n "$darwin_kit" ] && [ -f "$root/c/hma_darwin_math.c" ]; then
    # shellcheck disable=SC2086
    "$cc_cmd" $base_flags -fno-builtin -Wall -Wextra -Werror \
        -c "$root/c/hma_darwin_math.c" -o "$stage/obj/hma_darwin_math.o"
    printf '%s\n' "$stage/obj/hma_darwin_math.o" >> "$objs_list"
fi

if [ -n "$darwin_kit" ]; then
    mkdir -p "$root/native/aarch64-apple-darwin"
    archive="$stage/libhirsel_miniaudio.a"
    # shellcheck disable=SC2046
    "$darwin_kit/foreign-archive.sh" "$archive" hma_ $(cat "$objs_list")
    cp "$archive" "$root/native/aarch64-apple-darwin/libhirsel_miniaudio.a"
    exit 0
fi

mkdir -p "$root/native/x86_64-unknown-linux-gnu"
# shellcheck disable=SC2046
"$llvm/bin/ld.lld" -r $(cat "$objs_list") -o "$stage/hma.o"
"$llvm/bin/llvm-objcopy" --wildcard --keep-global-symbol='hma_*' "$stage/hma.o"
"$llvm/bin/llvm-objdump" --section-headers "$stage/hma.o" > "$stage/sections"
"$llvm/bin/llvm-readelf" --symbols --relocations "$stage/hma.o" > "$stage/symbols"
if grep -Eq '[[:space:]]\.(init|fini|ctors|dtors|init_array|fini_array|preinit_array)(\.|[[:space:]])' "$stage/sections" ||
   grep -Eq '[[:space:]](IFUNC|UNIQUE|R_X86_64_IRELATIVE|dlopen|dlmopen)(@|[[:space:]]|$)' "$stage/symbols"; then
    echo 'miniaudio archive contains an inadmissible ELF feature' >&2
    exit 1
fi
"$llvm/bin/llvm-ar" rcsD "$stage/libhirsel_miniaudio.a" "$stage/hma.o"
cp "$stage/libhirsel_miniaudio.a" "$root/native/x86_64-unknown-linux-gnu/libhirsel_miniaudio.a"
