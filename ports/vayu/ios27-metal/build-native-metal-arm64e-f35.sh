#!/bin/bash
set -euo pipefail
umask 077

build_root="$HOME/hakios-build"
out="$build_root/ios27-arm64e-metal-20261122"
cd "$out"

export PATH="$out/venv/bin:/opt/homebrew/bin:$PATH"
python3 -c "import mako, yaml, packaging"
sdk=$(xcrun --sdk iphoneos --show-sdk-path)
cc=$(xcrun --sdk iphoneos --find clang)
cxx=$(xcrun --sdk iphoneos --find clang++)
ar=$(xcrun --sdk iphoneos --find ar)
ranlib=$(xcrun --sdk iphoneos --find ranlib)
strip=$(xcrun --sdk iphoneos --find strip)
test -f "$out/mesa-25.0.7/meson.build"

cat >cross-f35-nopac.ini <<INI
[binaries]
c = ['$cc', '-arch', 'arm64e', '-miphoneos-version-min=16.5', '-isysroot', '$sdk']
cpp = ['$cxx', '-arch', 'arm64e', '-miphoneos-version-min=16.5', '-isysroot', '$sdk', '-stdlib=libc++']
objc = ['$cc', '-arch', 'arm64e', '-miphoneos-version-min=16.5', '-isysroot', '$sdk']

ar = '$ar'
ranlib = '$ranlib'
strip = '$strip'
pkg-config = 'false'

[built-in options]
c_args = ['-fno-ptrauth-returns']
cpp_args = ['-fno-ptrauth-returns']
objc_args = ['-fno-ptrauth-returns']

[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = 'arm64e'
endian = 'little'

[properties]
needs_exe_wrapper = true
INI

mesa="$out/build-softpipe-freedreno-nopac"
if [ ! -f "$mesa/build.ninja" ]; then
    meson setup "$mesa" "$out/mesa-25.0.7" --cross-file cross-f35-nopac.ini --wrap-mode=nofallback \
        --prefix=/redwood --libdir=lib --buildtype=release -Db_ndebug=true \
        -Dplatforms= -Dgallium-drivers=softpipe,freedreno -Dfreedreno-kmds=msm -Dvulkan-drivers= -Dglx=disabled -Degl=disabled -Dgbm=disabled \
        -Dosmesa=true -Dllvm=disabled -Dshared-glapi=enabled -Dgles1=disabled -Dgles2=enabled -Dopengl=true \
        -Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dshader-cache=disabled -Dvalgrind=disabled \
        -Dlibunwind=disabled -Dglvnd=disabled -Dvideo-codecs= -Dtools= -Dgallium-vdpau=disabled -Dgallium-va=disabled \
        -Dgallium-xa=disabled -Dlmsensors=disabled -Dbuild-tests=false >meson-setup-f35.log
fi

archives=(
    src/compiler/air/libair.a
    src/freedreno/ir3/libfreedreno_ir3.a
    src/freedreno/isa/libir3encode.a
    src/freedreno/isa/libir3decode.a
    src/compiler/isaspec/libisaspec.a
    src/compiler/nir/libnir.a
    src/compiler/libcompiler.a
    src/freedreno/fdl/libfreedreno_layout.a
    src/freedreno/common/libfreedreno_common.a
    src/util/libmesa_util.a
    src/util/libmesa_util_sse41.a
    src/util/blake3/libblake3.a
    src/c11/impl/libmesa_util_c11.a
)

echo "=== Building Mesa 25.0.7 (arm64e -fno-ptrauth-returns, -j4) ==="
ninja -C "$mesa" -j4 "${archives[@]}" >ninja-f35.log
echo "Mesa archives built cleanly."

echo "=== Building libhakios-metal.a (f35, -fno-ptrauth-returns, cache key preserved: eab2906ca0b22d3b7893ccac) ==="
rm -rf "$out/hakios-metal/out/ios-arm64e-f35"
make -C "$out/hakios-metal" -j4 MESA=1 IOS_ARCH=arm64e-f35 SDK="$sdk" \
    IOS_CACHE_BUILD=eab2906ca0b22d3b7893ccac \
    IOS_CXX="$cxx -arch arm64e -fno-ptrauth-returns -isysroot $sdk -miphoneos-version-min=16.5 -Wno-error=deprecated-declarations" \
    IOS_MESA_SRC="$out/mesa-25.0.7" IOS_MESA_BUILD="$mesa" IOS_AR="$ar rcs" \
    out/ios-arm64e-f35/libhakios-metal.a >core-f35.log 2>&1
echo "libhakios-metal.a built cleanly."

echo "=== Linking HakiosMetal.f35.arm64e (-O2 -fno-ptrauth-returns) ==="
plugin="$out/HakiosMetal.f35.bundle"
rm -rf "$plugin"
mkdir -p "$plugin"
install -m 0644 "$out/Info.plist" "$plugin/Info.plist"
for i in "${!archives[@]}"; do archives[$i]="$mesa/${archives[$i]}"; done
"$cc" -arch arm64e -fno-ptrauth-returns -miphoneos-version-min=16.5 -isysroot "$sdk" -O2 -bundle -fno-objc-arc \
    -Wl,-adhoc_codesign -Wno-deprecated-declarations -DHAKIOS_METAL_GPU -I"$out/hakios-metal/include" \
    -framework Foundation -framework Metal -framework IOKit -framework IOSurface -lobjc \
    -o "$plugin/HakiosMetal" "$out/HakiosMetalCA_f33.m" "$out/hakios-metal/out/ios-arm64e-f35/libhakios-metal.a" "${archives[@]}" -lc++ -lz -lm \
    -Wl,-U,_native_bridge_metal_open -Wl,-U,_native_bridge_metal_first_problem -Wl,-U,_native_bridge_metal_status \
    -Wl,-U,_native_bridge_metal_formats -Wl,-U,_native_bridge_metal_variant_hook >link-f35.log 2>&1
chmod 0755 "$plugin/HakiosMetal"
codesign --force --sign - "$plugin"
codesign --verify --strict -vv "$plugin"
cp -f "$plugin/HakiosMetal" "$out/HakiosMetal.f35.arm64e"
gzip -9 -c "$out/HakiosMetal.f35.arm64e" > "$out/HakiosMetal.f35.arm64e.gz"

echo "=== VERIFICATION ==="
otool -hv "$out/HakiosMetal.f35.arm64e" | tee metadata-f35.txt
grep -Eq "E USR00[[:space:]]+BUNDLE" metadata-f35.txt
pac_ret=$(otool -tv "$out/HakiosMetal.f35.arm64e" | grep -cE "\b(pacibsp|retab|autibsp)\b" || true)
pac_all=$(otool -tv "$out/HakiosMetal.f35.arm64e" | grep -cE "\b(pac|aut|retab|blra|braa|braaz|blraaz)\b" || true)
echo "Return-PAC count (pacibsp/retab/autibsp): $pac_ret (was 8406)"
echo "Total remaining PAC instructions (call/data ABI only): $pac_all (was 10444)"
test "$pac_ret" -eq 0
ls -la "$out/HakiosMetal.f35.arm64e" "$out/HakiosMetal.f35.arm64e.gz"
shasum -a 256 "$out/HakiosMetal.f35.arm64e" "$out/HakiosMetal.f35.arm64e.gz"
