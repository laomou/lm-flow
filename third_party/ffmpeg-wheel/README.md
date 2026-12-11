# FFmpeg runtime bundled in Linux/macOS wheels

The release wheel build runs [`../../.github/scripts/build_ffmpeg_for_wheels.sh`](../../.github/scripts/build_ffmpeg_for_wheels.sh)
to produce a minimal shared FFmpeg runtime. The build pins these sources:

| Component | Version / revision | Upstream source | License |
|---|---|---|---|
| FFmpeg | 7.1.1 | <https://ffmpeg.org/releases/ffmpeg-7.1.1.tar.xz> | LGPL-2.1-or-later; GPL-3.0-or-later with `--enable-gpl --enable-version3` and the GPL components below |
| x264 | `b35605ace3ddf7c1a5d67a2eb553f034aef41d55` | <https://code.videolan.org/videolan/x264/-/archive/b35605ace3ddf7c1a5d67a2eb553f034aef41d55/x264-b35605ace3ddf7c1a5d67a2eb553f034aef41d55.tar.gz> | GPL-2.0-or-later |
| x265 | `aa7f602f7592eddb9d87749be7466da005b556ee` | <https://github.com/videolan/x265/archive/aa7f602f7592eddb9d87749be7466da005b556ee.tar.gz> | GPL-2.0-or-later |
| LAME | 3.100 | <https://downloads.sourceforge.net/project/lame/lame/3.100/lame-3.100.tar.gz> | LGPL-2.0-or-later |
| ALSA lib | 1.2.10 (manylinux runtime) | <https://www.alsa-project.org/files/pub/lib/alsa-lib-1.2.10.tar.bz2> | LGPL-2.1-or-later |

On Linux, auditwheel also bundles the manylinux image's ALSA runtime because the
FFmpeg build enables ALSA audio capture. The corresponding ALSA source is included
in the release source archive.

The x264, x265, and LAME libraries are built as static libraries and linked into the
shared FFmpeg libraries. FFmpeg is configured with `--enable-gpl --enable-version3`;
consequently the bundled FFmpeg runtime and the wheel binary that links it include
GPL-3.0-or-later code. This is separate from the project's Apache-2.0 license. Review
the licensing requirements before redistributing or linking these binaries into
another product.

The corresponding source is available from the pinned upstream URLs above. The
repository's dependency-build script records the exact configuration, verifies each
archive against a pinned SHA-256 checksum, and applies the only source patch (an x265
CMake-policy compatibility fix during the build). The license texts shipped alongside
this notice are:

- `FFmpeg.COPYING.GPLv2` and `FFmpeg.COPYING.GPLv3`
- `FFmpeg.COPYING.LGPLv2.1` and `FFmpeg.COPYING.LGPLv3`
- `x264.COPYING`, `x265.COPYING`, `lame.COPYING`, and `alsa-lib.COPYING`

These files and the dependency-build script are copied into the wheel's `dist-info`
directory by scikit-build-core. Tagged releases also publish
`lmflow-ffmpeg-sources.tar.gz` as a GitHub Release asset; it contains the pinned source
archives, license texts, and exact build script for the bundled runtime.
