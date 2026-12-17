#!/bin/bash
set -eu

sdk=${WEBOS_SDK:-$HOME/.cache/webos-toolchain/sdk/arm-webos-linux-gnueabi_sdk-buildroot}
cross=$sdk/bin/arm-linux-
deps=${DEPS_PREFIX:-}
jobs=$(nproc)

src=$(cd "$(dirname "$0")/../.." && pwd)
work=${WORK:-$src/webos-build}
dovi=$work/dovi
mkdir -p "$work" "$dovi"

if [ -z "$deps" ]; then
    WORK=$work/deps TIZEN_CROSS_SDK=$sdk "$src/ci/tizen/build.sh"
    deps=$work/deps/prefix
fi

arch_flags="-march=armv7-a -mfpu=neon -mfloat-abi=softfp -fPIC"

cat > "$work/cross.ini" <<CROSS
[binaries]
c = '${cross}gcc'
cpp = '${cross}g++'
ar = '${cross}ar'
strip = '${cross}strip'
pkg-config = 'pkg-config'

[built-in options]
c_args = ['-march=armv7-a', '-mfpu=neon', '-mfloat-abi=softfp', '-fPIC', '-D__NO_STRING_INLINES']
cpp_args = ['-march=armv7-a', '-mfpu=neon', '-mfloat-abi=softfp', '-fPIC']

[host_machine]
system = 'linux'
cpu_family = 'arm'
cpu = 'armv7'
endian = 'little'
CROSS

if [ ! -f "$dovi/.done" ]; then
    [ -d "$dovi/src" ] || {
        git init -q "$dovi/src"
        git -C "$dovi/src" fetch -q --depth 1 https://github.com/quietvoid/dovi_tool.git refs/tags/libdovi-3.3.2
        git -C "$dovi/src" checkout -q FETCH_HEAD
    }
    (cd "$dovi/src/dolby_vision" &&
        CARGO_TARGET_ARMV7_UNKNOWN_LINUX_GNUEABI_LINKER=${cross}gcc \
        CC_armv7_unknown_linux_gnueabi=${cross}gcc \
        RUSTFLAGS="-C target-cpu=cortex-a9" \
        cargo cinstall --release --target armv7-unknown-linux-gnueabi \
            --prefix "$dovi/prefix" --libdir lib --library-type staticlib)
    touch "$dovi/.done"
fi

ffmpeg=$work/ffmpeg
if [ ! -f "$ffmpeg/.done" ]; then
    if [ ! -d "$ffmpeg/src" ]; then
        git init -q "$ffmpeg/src"
        git -C "$ffmpeg/src" fetch -q --depth 1 https://github.com/FFmpeg/FFmpeg.git master
        git -C "$ffmpeg/src" checkout -q FETCH_HEAD
    fi
    mkdir -p "$ffmpeg/build"
    (cd "$ffmpeg/build" &&
        PKG_CONFIG_LIBDIR="$deps/lib/pkgconfig" PKG_CONFIG_PATH= \
        ../src/configure --prefix="$ffmpeg/prefix" --target-os=linux --arch=arm --cpu=armv7-a \
            --enable-cross-compile --cross-prefix="$cross" \
            --pkg-config=pkg-config --pkg-config-flags=--static \
            --extra-cflags="-I$deps/include $arch_flags" --extra-ldflags="-L$deps/lib" \
            --extra-libs="-Wl,--push-state,--no-as-needed -ldl -Wl,--pop-state" \
            --enable-static --disable-shared --enable-pic --enable-neon \
            --disable-programs --disable-doc --disable-autodetect --disable-devices \
            --enable-version3 --enable-network --enable-mbedtls --enable-libxml2 \
            --disable-encoders --enable-encoder=mjpeg,png,ac3,eac3 \
            --disable-muxers --enable-muxer=image2,mjpeg \
            --enable-swresample --enable-swscale --enable-avfilter &&
        make -j"$jobs" install)
    touch "$ffmpeg/.done"
fi

export PKG_CONFIG_LIBDIR="$ffmpeg/prefix/lib/pkgconfig:$dovi/prefix/lib/pkgconfig:$deps/lib/pkgconfig"
export PKG_CONFIG_PATH=

static="libxml2.a:libmbedtls.a:libmbedx509.a:libmbedcrypto.a:libstdc++.a"
build=$work/mpv
[ -f "$build/build.ninja" ] || meson setup "$build" "$src" \
    --cross-file "$work/cross.ini" --prefix "$work/prefix" --libdir lib \
    --buildtype release --default-library shared \
    -Dlibmpv=true -Dcplayer=false -Dgpl=true -Dbuild-date=false -Dtests=false \
    -Dlua=disabled -Djavascript=disabled -Dcplugins=disabled -Diconv=disabled \
    -Dlcms2=disabled -Dlibarchive=disabled -Dlibavdevice=disabled \
    -Dlibbluray=disabled -Ddvdnav=disabled -Ddvda=disabled -Dcdda=disabled -Dlibcurl=disabled \
    -Dlibdovi=enabled -Drubberband=disabled -Duchardet=disabled -Dvapoursynth=disabled \
    -Dzimg=disabled -Dzlib=disabled -Djpeg=disabled -Dsdl2-gamepad=disabled \
    -Dsdl2-audio=disabled -Dsdl2-video=disabled -Dalsa=disabled -Djack=disabled \
    -Dopenal=disabled -Dpipewire=disabled -Dpulse=disabled -Dsndio=disabled \
    -Doss-audio=disabled -Daaudio=disabled -Dopensles=disabled -Daudiotrack=disabled \
    -Dcaca=disabled -Ddrm=disabled -Degl=disabled -Degl-android=disabled -Dgl=enabled \
    -Dplain-gl=enabled -Dgl-x11=disabled -Dshaderc=disabled -Dsixel=disabled \
    -Dspirv-cross=disabled -Dvdpau=disabled -Dvaapi=disabled -Dvulkan=disabled \
    -Dwayland=disabled -Dx11=disabled -Dx11-clipboard=disabled \
    -Dandroid-media-ndk=disabled -Dtizen-esplus=disabled -Dwebos-starfish=enabled \
    -Dcuda-hwaccel=disabled -Dcuda-interop=disabled \
    -Dmanpage-build=disabled -Dhtml-build=disabled -Dpdf-build=disabled \
    "-Dc_link_args=-L$ffmpeg/prefix/lib -L$deps/lib -L$dovi/prefix/lib -Wl,--exclude-libs,$static -ldovi -lxml2 -lmbedtls -lmbedx509 -lmbedcrypto -l:libstdc++.a -lm"
meson compile -C "$build"

out=$work/out
mkdir -p "$out/include/mpv"
cp "$build/libmpv.so" "$out/"
${cross}strip "$out/libmpv.so"
cp "$src"/include/mpv/*.h "$out/include/mpv/"
echo "built $out/libmpv.so"
