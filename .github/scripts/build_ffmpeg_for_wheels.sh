#!/usr/bin/env bash
# Build the FFmpeg runtime used by Linux and macOS Python wheels.
#
# The resulting libraries are installed below $LMFLOW_FFMPEG_PREFIX
# (Linux: /opt/lmflow-ffmpeg, macOS: $HOME/.lmflow-ffmpeg). They are linked
# into _lmflow by scikit-build-core and auditwheel/delocate repair the wheel
# so end users do not need a system FFmpeg installation.
set -euo pipefail
trap 'echo "FFmpeg dependency build failed at: $BASH_COMMAND" >&2' ERR

if [[ "$(uname -s)" == Darwin ]]; then
  DEFAULT_PREFIX="$HOME/.lmflow-ffmpeg"
else
  DEFAULT_PREFIX="/opt/lmflow-ffmpeg"
fi
PREFIX="${LMFLOW_FFMPEG_PREFIX:-$DEFAULT_PREFIX}"
WORK_DIR="${LMFLOW_FFMPEG_BUILD_DIR:-/tmp/lmflow-ffmpeg-build}"
SOURCE_ARCHIVE="${LMFLOW_FFMPEG_SOURCE_ARCHIVE:-$WORK_DIR/lmflow-ffmpeg-sources.tar.gz}"
SOURCE_ONLY=false
if [[ "${1:-}" == "--source-only" ]]; then
  SOURCE_ONLY=true
fi
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

X264_REV=b35605ace3ddf7c1a5d67a2eb553f034aef41d55
X265_REV=aa7f602f7592eddb9d87749be7466da005b556ee
LAME_VERSION=3.100
FFMPEG_VERSION=7.1.1
ALSA_VERSION=1.2.10
X264_SHA256=cd71a7515b0e9a012e1ac9b1f8415bebcaf6fc97d4db32286642ac4c0fbe24f9
X265_SHA256=b20dba5fd0d5ac24618f71d2b698a6ac5d28895bcaaa84e3ad8ced4652368b57
LAME_SHA256=ddfe36cab873794038ae2c1210557ad34857a4b6bdc515785d1da9e175b1da1e
FFMPEG_SHA256=733984395e0dbbe5c046abda2dc49a5544e7e0e1e2366bba849222ae9e3a03b1
ALSA_SHA256=c86a45a846331b1b0aa6e6be100be2a7aef92efd405cf6bac7eef8174baa920e

OS="$(uname -s)"
# manylinux may leave these unset; keep an empty baseline for -fPIC below.
export CFLAGS="${CFLAGS:-}"
export CXXFLAGS="${CXXFLAGS:-}"
export LDFLAGS="${LDFLAGS:-}"
if [[ "$SOURCE_ONLY" == false ]]; then
case "$OS" in
  Linux)
    JOBS="${LMFLOW_FFMPEG_JOBS:-$(nproc)}"
    if ! command -v dnf >/dev/null 2>&1; then
      echo "Linux wheel dependencies must be built in a manylinux/AlmaLinux container." >&2
      exit 1
    fi
    dnf install -y --setopt=install_weak_deps=False \
      alsa-lib-devel \
      gcc \
      gcc-c++ \
      make \
      nasm \
      patch \
      perl \
      pkgconf-pkg-config \
      tar \
      xz
    ;;
  Darwin)
    JOBS="${LMFLOW_FFMPEG_JOBS:-$(sysctl -n hw.ncpu)}"
    command -v cmake >/dev/null 2>&1 || brew install cmake
    command -v pkg-config >/dev/null 2>&1 || brew install pkg-config
    command -v nasm >/dev/null 2>&1 || brew install nasm
    export MACOSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-11.0}"
    export CFLAGS="-mmacosx-version-min=$MACOSX_DEPLOYMENT_TARGET ${CFLAGS:-}"
    export CXXFLAGS="-mmacosx-version-min=$MACOSX_DEPLOYMENT_TARGET ${CXXFLAGS:-}"
    export LDFLAGS="-mmacosx-version-min=$MACOSX_DEPLOYMENT_TARGET ${LDFLAGS:-}"
    ;;
  *)
    echo "Unsupported wheel dependency platform: $OS" >&2
    exit 1
    ;;
esac
fi

mkdir -p "$WORK_DIR"
if [[ "$SOURCE_ONLY" == false ]]; then
  mkdir -p "$PREFIX"
fi
cd "$WORK_DIR"

fetch() {
  local url="$1"
  local archive="$2"
  local expected_sha256="$3"
  if [[ ! -s "$archive" ]]; then
    curl --fail --location --retry 3 --output "$archive" "$url"
  fi
  if [[ "$OS" == Darwin ]]; then
    printf '%s  %s\n' "$expected_sha256" "$archive" | shasum -a 256 -c -
  else
    printf '%s  %s\n' "$expected_sha256" "$archive" | sha256sum -c -
  fi
}

fetch_sources() {
  fetch \
    "https://code.videolan.org/videolan/x264/-/archive/${X264_REV}/x264-${X264_REV}.tar.gz" \
    "x264-${X264_REV}.tar.gz" \
    "$X264_SHA256"
  fetch \
    "https://github.com/videolan/x265/archive/${X265_REV}.tar.gz" \
    "x265-3.6.tar.gz" \
    "$X265_SHA256"
  fetch \
    "https://downloads.sourceforge.net/project/lame/lame/${LAME_VERSION}/lame-${LAME_VERSION}.tar.gz" \
    "lame-${LAME_VERSION}.tar.gz" \
    "$LAME_SHA256"
  fetch \
    "https://ffmpeg.org/releases/ffmpeg-${FFMPEG_VERSION}.tar.xz" \
    "ffmpeg-${FFMPEG_VERSION}.tar.xz" \
    "$FFMPEG_SHA256"
}

fetch_sources

if [[ "$SOURCE_ONLY" == true ]]; then
  # auditwheel bundles the manylinux ALSA runtime used by Linux audio capture.
  fetch \
    "https://www.alsa-project.org/files/pub/lib/alsa-lib-${ALSA_VERSION}.tar.bz2" \
    "alsa-lib-${ALSA_VERSION}.tar.bz2" \
    "$ALSA_SHA256"
  mkdir -p "$(dirname "$SOURCE_ARCHIVE")"
  cp "$SCRIPT_DIR/build_ffmpeg_for_wheels.sh" "$WORK_DIR/"
  rm -rf "$WORK_DIR/ffmpeg-wheel"
  cp -R "$REPO_ROOT/third_party/ffmpeg-wheel" "$WORK_DIR/"
  tar -C "$WORK_DIR" -czf "$SOURCE_ARCHIVE" \
    "x264-${X264_REV}.tar.gz" \
    "x265-3.6.tar.gz" \
    "lame-${LAME_VERSION}.tar.gz" \
    "ffmpeg-${FFMPEG_VERSION}.tar.xz" \
    "alsa-lib-${ALSA_VERSION}.tar.bz2" \
    build_ffmpeg_for_wheels.sh \
    ffmpeg-wheel
  echo "FFmpeg corresponding source archive: $SOURCE_ARCHIVE"
  exit 0
fi

rm -rf "x264-${X264_REV}"
tar -xzf "x264-${X264_REV}.tar.gz"
cd "x264-${X264_REV}"
./configure \
  --prefix="$PREFIX" \
  --enable-pic \
  --enable-static \
  --disable-shared \
  --disable-cli \
  --disable-opencl
make -j"$JOBS"
make install
cd "$WORK_DIR"

X265_DIR="x265-${X265_REV}"
rm -rf "$X265_DIR"
tar -xzf x265-3.6.tar.gz
# x265 3.6 predates CMake 4 and still selects removed OLD policies.
perl -0pi -e \
  's/if\(POLICY CMP0025\)\n.*?endif\(\)\n//s; s/if\(POLICY CMP0054\)\n.*?endif\(\)\n//s; s/cmake_minimum_required \(VERSION 2\.8\.8\)/cmake_minimum_required (VERSION 3.5)/' \
  "$X265_DIR/source/CMakeLists.txt"
cmake -S "$X265_DIR/source" -B x265-build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$PREFIX" \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DENABLE_ASSEMBLY=ON \
  -DENABLE_CLI=OFF \
  -DENABLE_SHARED=OFF \
  -DENABLE_STATIC=ON
cmake --build x265-build --parallel "$JOBS"
cmake --install x265-build
cd "$WORK_DIR"

rm -rf "lame-${LAME_VERSION}"
tar -xzf "lame-${LAME_VERSION}.tar.gz"
cd "lame-${LAME_VERSION}"
CFLAGS="$CFLAGS -fPIC" ./configure \
  --prefix="$PREFIX" \
  --enable-static \
  --disable-shared \
  --disable-frontend
make -j"$JOBS"
make install
cd "$WORK_DIR"

rm -rf "ffmpeg-${FFMPEG_VERSION}"
tar -xJf "ffmpeg-${FFMPEG_VERSION}.tar.xz"
cd "ffmpeg-${FFMPEG_VERSION}"

EXTRA_CFLAGS="-I$PREFIX/include"
EXTRA_LDFLAGS="-L$PREFIX/lib"
DEVICE_ARGS=()
if [[ "$OS" == Darwin ]]; then
  EXTRA_CFLAGS="$EXTRA_CFLAGS -mmacosx-version-min=$MACOSX_DEPLOYMENT_TARGET"
  EXTRA_LDFLAGS="$EXTRA_LDFLAGS -mmacosx-version-min=$MACOSX_DEPLOYMENT_TARGET"
  DEVICE_ARGS+=(--enable-indev=avfoundation)
else
  DEVICE_ARGS+=(--enable-alsa --enable-indev=alsa --enable-indev=v4l2)
fi

PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig:${PKG_CONFIG_PATH:-}" \
./configure \
  --prefix="$PREFIX" \
  --pkg-config-flags=--static \
  --extra-cflags="$EXTRA_CFLAGS" \
  --extra-ldflags="$EXTRA_LDFLAGS" \
  --extra-libs="-pthread" \
  --disable-everything \
  --disable-autodetect \
  --enable-gpl \
  --enable-version3 \
  --enable-shared \
  --disable-static \
  --enable-avcodec \
  --enable-avformat \
  --enable-avutil \
  --enable-avdevice \
  --enable-swscale \
  --enable-swresample \
  --enable-ffmpeg \
  --enable-ffprobe \
  --enable-libx264 \
  --enable-libx265 \
  --enable-libmp3lame \
  --enable-protocol=file \
  --enable-demuxer=mov,wav,mp3,pcm_s16le \
  --enable-muxer=mov,mp4,wav,mp3 \
  --enable-decoder=h264,hevc,mjpeg,rawvideo,mp3,mp3float,pcm_s16le \
  --enable-encoder=libx264,libx265,libmp3lame,pcm_s16le \
  --enable-parser=h264,hevc,mpegaudio \
  --enable-bsf=h264_mp4toannexb,hevc_mp4toannexb \
  "${DEVICE_ARGS[@]}"
make -j"$JOBS"
make install

if [[ "$OS" == Darwin ]]; then
  export DYLD_LIBRARY_PATH="$PREFIX/lib:${DYLD_LIBRARY_PATH:-}"
else
  export LD_LIBRARY_PATH="$PREFIX/lib:${LD_LIBRARY_PATH:-}"
fi
"$PREFIX/bin/ffmpeg" -hide_banner -encoders 2>/dev/null | grep 'libx264' >/dev/null
"$PREFIX/bin/ffmpeg" -hide_banner -encoders 2>/dev/null | grep 'libx265' >/dev/null
"$PREFIX/bin/ffmpeg" -hide_banner -encoders 2>/dev/null | grep 'libmp3lame' >/dev/null
"$PREFIX/bin/ffmpeg" -hide_banner -muxers 2>/dev/null | grep ' mp3 ' >/dev/null
"$PREFIX/bin/ffmpeg" -hide_banner -decoders 2>/dev/null | grep ' h264 ' >/dev/null
"$PREFIX/bin/ffmpeg" -hide_banner -decoders 2>/dev/null | grep ' hevc ' >/dev/null
"$PREFIX/bin/ffmpeg" -hide_banner -decoders 2>/dev/null | grep ' mjpeg ' >/dev/null
"$PREFIX/bin/ffmpeg" -hide_banner -decoders 2>/dev/null | grep ' rawvideo ' >/dev/null
"$PREFIX/bin/ffmpeg" -hide_banner -decoders 2>/dev/null | grep ' mp3 ' >/dev/null
# avcodec_find_decoder(AV_CODEC_ID_MP3) must select the float decoder used by
# the audio kernels; the integer-only minimal build returned silent frames.
"$PREFIX/bin/ffmpeg" -hide_banner -decoders 2>/dev/null | grep ' mp3float ' >/dev/null
"$PREFIX/bin/ffmpeg" -hide_banner -demuxers 2>/dev/null | grep ' s16le ' >/dev/null

echo "FFmpeg wheel dependencies installed in $PREFIX"
