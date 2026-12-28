#!/bin/bash
set -eu

jobs=$(nproc)
src=$(cd "$(dirname "$0")/../.." && pwd)
work=${WORK:-$src/linux-build}
prefix=$work/prefix
mkdir -p "$prefix"

export PKG_CONFIG_PATH="$prefix/lib/pkgconfig:$prefix/share/pkgconfig"

fetch() {
    [ -d "$work/$1" ] && return
    git init -q "$work/$1"
    git -C "$work/$1" fetch -q --depth 1 "$2" "$3"
    git -C "$work/$1" checkout -q FETCH_HEAD
    git -C "$work/$1" submodule -q update --init --depth 1
}

meson_dep() {
    name=$1; shift
    [ -f "$work/$name/.done" ] && return
    meson setup "$work/$name/build" "$work/$name" --prefix "$prefix" --libdir lib \
        --buildtype release --default-library static -Db_staticpic=true "$@"
    meson install -C "$work/$name/build"
    touch "$work/$name/.done"
}

cmake_dep() {
    name=$1; shift
    [ -f "$work/$name/.done" ] && return
    cmake -G Ninja -S "$work/$name" -B "$work/$name/build" -DCMAKE_INSTALL_PREFIX="$prefix" \
        -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_PREFIX_PATH="$prefix" -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON "$@"
    cmake --build "$work/$name/build" -j"$jobs"
    cmake --install "$work/$name/build"
    touch "$work/$name/.done"
}

fetch vulkan-headers https://github.com/KhronosGroup/Vulkan-Headers.git vulkan-sdk-1.4.363.0
cmake_dep vulkan-headers

fetch vulkan-loader https://github.com/KhronosGroup/Vulkan-Loader.git vulkan-sdk-1.4.363.0
cmake_dep vulkan-loader -DBUILD_WSI_WAYLAND_SUPPORT=OFF -DBUILD_WSI_XLIB_XRANDR_SUPPORT=OFF

fetch nv-codec-headers https://github.com/FFmpeg/nv-codec-headers.git n12.2.72.0
make -s -C "$work/nv-codec-headers" install PREFIX="$prefix"

fetch mbedtls https://github.com/Mbed-TLS/mbedtls.git v3.6.4
cmake_dep mbedtls -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF

fetch libxml2 https://gitlab.gnome.org/GNOME/libxml2.git v2.14.5
cmake_dep libxml2 -DBUILD_SHARED_LIBS=OFF -DLIBXML2_WITH_PYTHON=OFF \
    -DLIBXML2_WITH_ICONV=OFF -DLIBXML2_WITH_LZMA=OFF -DLIBXML2_WITH_ZLIB=OFF \
    -DLIBXML2_WITH_TESTS=OFF -DLIBXML2_WITH_PROGRAMS=OFF -DLIBXML2_WITH_ICU=OFF

fetch dav1d https://code.videolan.org/videolan/dav1d.git 1.5.1
meson_dep dav1d -Denable_tools=false -Denable_tests=false

fetch luajit https://github.com/LuaJIT/LuaJIT.git c6ffc141a8762b41703f9287d63d93622a13dd8f
if [ ! -f "$work/luajit/.done" ]; then
    make -C "$work/luajit" -j"$jobs" BUILDMODE=static XCFLAGS=-fPIC PREFIX="$prefix"
    make -C "$work/luajit" install PREFIX="$prefix"
    rm -f "$prefix"/lib/libluajit-5.1.so*
    touch "$work/luajit/.done"
fi

fetch ffmpeg https://github.com/FFmpeg/FFmpeg.git d65878e7c9faa64797dcbed7d0a9ba478ac559fe
if [ ! -f "$work/ffmpeg/.done" ]; then
    mkdir -p "$work/ffmpeg/build"
    (cd "$work/ffmpeg/build" &&
        ../configure --prefix="$prefix" --pkg-config-flags=--static \
            --extra-cflags="-I$prefix/include" --extra-ldflags="-L$prefix/lib" \
            --enable-static --disable-shared --enable-pic \
            --disable-programs --disable-doc --disable-autodetect --disable-devices \
            --enable-gpl --enable-version3 --enable-network --enable-zlib \
            --enable-mbedtls --enable-libxml2 --enable-libdav1d \
            --enable-libdrm --enable-vaapi --enable-vulkan \
            --enable-ffnvcodec --enable-cuda --enable-cuvid --enable-nvdec \
            --disable-encoders --enable-encoder=ac3,eac3,mjpeg,png \
            --disable-muxers --enable-muxer=spdif,image2,mjpeg,matroska,webm,mp4,mov,mpegts &&
        make -j"$jobs" install)
    touch "$work/ffmpeg/.done"
fi

fetch libplacebo https://github.com/haasn/libplacebo.git aaafef9d3f42daadb89511a04a83f6355443abae
meson_dep libplacebo -Dtests=false -Ddemos=false -Dbench=false -Dfuzz=false \
    -Dvulkan=enabled -Dopengl=enabled -Dd3d11=disabled -Dshaderc=enabled \
    -Dglslang=disabled -Dlcms=disabled -Dlibdovi=disabled -Dunwind=disabled

[ -f "$work/mpv/build.ninja" ] || meson setup "$work/mpv" "$src" \
    --prefix "$prefix" --libdir lib --buildtype release --auto-features disabled \
    -Dlibmpv=true -Dcplayer=false -Dgpl=false -Dbuild-date=false \
    -Dlua=luajit -Dcplugins=enabled -Diconv=enabled -Dzlib=enabled -Dvector=enabled \
    -Dalsa=enabled -Dpipewire=enabled -Dpulse=enabled \
    -Dgl=enabled -Dplain-gl=enabled -Degl=enabled -Dvulkan=enabled \
    -Dcuda-hwaccel=enabled -Dcuda-interop=enabled \
    "-Dc_link_args=-Wl,--exclude-libs,ALL -Wl,--gc-sections"
meson compile -C "$work/mpv"

out=$work/out
rm -rf "$out"
mkdir -p "$out"
strip --strip-unneeded -o "$out/libmpv.so.2" "$work/mpv/libmpv.so.2"
echo "built $out/libmpv.so.2"
