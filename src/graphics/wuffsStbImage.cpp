// This fork replaces stb_image with Wuffs on stb_image's recommendation.
//
// This implements Wuffs' drop-in stb_image replacement
// (WUFFS_CONFIG__ENABLE_DROP_IN_REPLACEMENT__STB) instead of the raw
// Wuffs API in case we need to revert to stb_image down the road. Use
// graphics/stbImageCompat.h to declare interfaces so this can stay
// isolated in the build.
//
// Vendored library: libs/wuffs/wuffs-v0.4.c
//   version: 0.4.0-alpha.12+4048.20261020
//   sha256:  458066457347bd6d9bc3c906aa8292bea4488577727569ddd9436fdd89d5f04d
// Wuffs is dual-licensed MIT / Apache-2.0; see libs/wuffs/LICENSE*.

#define SP_STB_IMAGE_COMPAT_IMPLEMENTATION
#include "graphics/stbImageCompat.h"

#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__ENABLE_DROP_IN_REPLACEMENT__STB

// We use only the memory and callback entry points, not the FILE* ones.
#define STBI_NO_STDIO

// Restrict the generated library to the modules needed for image decoding.
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__BASE
#define WUFFS_CONFIG__MODULE__ADLER32
#define WUFFS_CONFIG__MODULE__CRC32
#define WUFFS_CONFIG__MODULE__DEFLATE
#define WUFFS_CONFIG__MODULE__ZLIB
#define WUFFS_CONFIG__MODULE__PNG
#define WUFFS_CONFIG__MODULE__JPEG
#define WUFFS_CONFIG__MODULE__GIF
#define WUFFS_CONFIG__MODULE__BMP
#define WUFFS_CONFIG__MODULE__TARGA
#define WUFFS_CONFIG__MODULE__NETPBM
#define WUFFS_CONFIG__MODULE__QOI
#define WUFFS_CONFIG__MODULE__WBMP
#define WUFFS_CONFIG__MODULE__WEBP
#define WUFFS_CONFIG__MODULE__VP8

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wdouble-promotion"
#pragma GCC diagnostic ignored "-Wshadow-compatible-local"
#pragma GCC diagnostic ignored "-Wsuggest-override"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#endif
#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif

#include "wuffs-v0.4.c"

#if defined(_MSC_VER)
#pragma warning(pop)
#endif
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
