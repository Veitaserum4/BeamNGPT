#pragma once
#include <cstddef>
#include <cstdint>

namespace beampt {
// Raw deflate (zip method 8) into a buffer of the exact uncompressed size.
bool inflateRaw(const uint8_t *src, size_t srcSize, uint8_t *dst, size_t dstSize);
} // namespace beampt
