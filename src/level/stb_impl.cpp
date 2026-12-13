// The one translation unit that compiles stb_image and bcdec.
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_TGA
#include "stb_image.h"

#define BCDEC_IMPLEMENTATION
#include "bcdec.h"

#include "level/inflate.h"

namespace beampt {
bool inflateRaw(const uint8_t *src, size_t srcSize, uint8_t *dst, size_t dstSize) {
  if (srcSize > 0x7FFFFFFF || dstSize > 0x7FFFFFFF)
    return false;
  const int n = stbi_zlib_decode_noheader_buffer(reinterpret_cast<char *>(dst), int(dstSize),
                                                 reinterpret_cast<const char *>(src), int(srcSize));
  return n == int(dstSize);
}
} // namespace beampt
