#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The Mac's Vulkan driver (Mesa's KosmicKrisp) as Direct3D 10 and 11 need it, into
# build/kk/libvulkan_kosmickrisp.dylib (docs/gpu.md): Mesa's main branch with merge request !44928, neither in a
# release yet, and gpu/kosmickrisp/*.patch. Without it liberoxs takes Homebrew's (brew install mesa).
# Needs what Brewfile lists.
set -e
cd "$(dirname "$0")/.."
here=$PWD commit=dd0f82f401241871b4be2ef4d83e4b1797df7e77
sum=8450a49f182c5b7755a7fa57a57ccf35de715a3639704d0de0ac8fdab72c4a1b
k=$here/build/kk
mkdir -p "$k"
[ -f "$k/mesa.tar.gz" ] || curl -fL -o "$k/mesa.tar.gz" "https://gitlab.freedesktop.org/mesa/mesa/-/archive/$commit/mesa-$commit.tar.gz"
[ "$(shasum -a 256 "$k/mesa.tar.gz" | cut -d' ' -f1)" = $sum ] || { echo "build/kk/mesa.tar.gz is not what it should be" >&2; exit 1; }
if [ ! -x "$k/venv/bin/python3" ]; then
	/opt/homebrew/opt/python@3.15/bin/python3.15 -m venv "$k/venv"
	"$k/venv/bin/python3" -m pip install -q meson mako pyyaml packaging
fi
rm -rf "$here/build/kk/src" "$here/build/kk/obj"
mkdir -p "$k/src"
tar xzf "$k/mesa.tar.gz" -C "$k/src" --strip-components 1
for p in "$here"/gpu/kosmickrisp/*.patch; do patch -s -p1 -d "$k/src" < "$p"; done
b=/opt/homebrew/opt
export PATH="$k/venv/bin:$b/llvm/bin:$b/bison/bin:$b/flex/bin:$b/ninja/bin:$b/pkgconf/bin:/opt/homebrew/bin:$PATH"
export SDKROOT="$(xcrun --show-sdk-path)" CC=/usr/bin/clang CXX=/usr/bin/clang++ OBJC=/usr/bin/clang
cd "$k"
python3 -m mesonbuild.mesonmain setup obj src --buildtype=release -Db_ndebug=true -Dplatforms=macos \
	-Dvulkan-drivers=kosmickrisp -Dgallium-drivers= -Dopengl=false -Dzstd=disabled > build.log 2>&1 &&
	ninja -C obj src/kosmickrisp/vulkan/libvulkan_kosmickrisp.dylib >> build.log 2>&1 || { tail -30 build.log; exit 1; }
cp obj/src/kosmickrisp/vulkan/libvulkan_kosmickrisp.dylib new.dylib
mv new.dylib libvulkan_kosmickrisp.dylib
echo "$k/libvulkan_kosmickrisp.dylib"
