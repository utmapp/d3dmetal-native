#!/bin/sh
# The last command in each pair intentionally triggers API validation.
set -eu
cd "$(dirname "$0")"
case "${1-}" in
    ''|.|..|*/*) echo "Pass an unused folder name" >&2; exit 2 ;;
esac
runs=../../../../build-phase5-staging/5c/metal
mkdir -p "$runs"
out="$runs/$1"
mkdir "$out"
sed -e 's/desc.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;/desc.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;/' \
    -e 's/if (!b4only || fmt.metal == MTLPixelFormatABGR4Unorm)/if (!b4only)/' \
    -e '/    Color rgba\[count\]/i\
    fprintf(stderr,"ABGR4 GBAR shader probe source=%#lx destination=%#lx base=%#lx\\n",src.usage,dst.usage,tout.usage);
' control.mm > "$out/gbargpu.mm"
clang++ -std=c++17 -Wall -Wextra -Werror -arch arm64 -arch x86_64 -mmacosx-version-min=27.2 \
    -fobjc-arc -framework Foundation -framework Metal "$out/gbargpu.mm" -o "$out/gbargpu"
shasum -a 256 control.mm verify-view.sh "$out/gbargpu.mm" "$out/gbargpu" > "$out/sha256"
for cpu in x86_64 arm64; do
    for validation in 0 1; do
        log="$out/$cpu-$validation.log"
        rc=0
        MTL_DEBUG_LAYER="$validation" arch "-$cpu" "$out/gbargpu" --force-b4 > "$log" 2>&1 || rc=$?
        printf '%s exit %s\n' "$log" "$rc" | tee -a "$out/exit.log"
        shasum -a 256 "$log" >> "$out/sha256"
    done
done
