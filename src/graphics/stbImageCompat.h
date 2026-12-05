#pragma once

// This fork replaces stb_image with Wuffs on stb_image's recommendation.
//
// This header is a subset of the stb_image API, implemented by Wuffs'
// drop-in replacement (WUFFS_CONFIG__ENABLE_DROP_IN_REPLACEMENT__STB)
// in case we need to revert to stb_image down the road. Spun
// declarations out here to leave wuffsStbImage.cpp as the sole parser
// of the Wuffs lib.

#if !defined(SP_STB_IMAGE_COMPAT_IMPLEMENTATION)

#ifdef __cplusplus
extern "C" {
#endif

typedef unsigned char stbi_uc;

typedef struct
{
    int (*read)(void* user, char* data, int size);
    void (*skip)(void* user, int n);
    int (*eof)(void* user);
} stbi_io_callbacks;

stbi_uc* stbi_load_from_memory(
    const stbi_uc* buffer,
    int len,
    int* x,
    int* y,
    int* channels_in_file,
    int desired_channels);

stbi_uc* stbi_load_from_callbacks(
    const stbi_io_callbacks* clbk,
    void* user,
    int* x,
    int* y,
    int* channels_in_file,
    int desired_channels);

void stbi_image_free(void* retval_from_stbi_load);

const char* stbi_failure_reason(void);

#ifdef __cplusplus
}
#endif

#endif//SP_STB_IMAGE_COMPAT_IMPLEMENTATION
