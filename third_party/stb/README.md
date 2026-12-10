# stb single-header libraries

This directory vendors the image codec implementation used by LMFlow's bundled C++
image kernels. It is an implementation detail of `lmflow/cpp/kernels/cv/image_io.cc`; the
public LMFlow API does not expose stb types.

- Upstream: https://github.com/nothings/stb
- Pinned commit: `6b5799bae8a1fe3792691ef4b72ae26434c3e799`
- Files:
  - `stb_image.h`
  - `stb_image_write.h`
  - `LICENSE`

Both headers are compiled with `STB_IMAGE_STATIC` and `STB_IMAGE_WRITE_STATIC` so their
symbols remain private to the kernel archive. The files are otherwise unmodified.

License: MIT (see `LICENSE`) or public domain where permitted by the upstream license.
