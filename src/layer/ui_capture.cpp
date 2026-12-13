#include "layer/ui_capture.h"
#include "host/log.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace beampt::ui {
namespace {

struct Image {
  uint32_t width = 0, height = 0;
  bool linear = false;  // CPU-written source
  bool sampled = false; // a possible UI image
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkDeviceSize offset = 0;
};

std::mutex g_lock;
std::unordered_map<VkImage, Image> g_images; // 8-bit BGRA images only
std::unordered_map<VkDeviceMemory, uint8_t *> g_mapped; // memory base address (map pointer - map offset)

// The captured UI.
VkImage g_uiImage = VK_NULL_HANDLE;
std::vector<uint8_t> g_frame; // BGRA, width * height * 4
uint32_t g_width = 0, g_height = 0;
bool g_dirty = false;

bool bgra8(VkFormat f) { return f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB; }

const uint8_t *sourceBase(const Image &src) {
  const auto mapped = g_mapped.find(src.memory);
  return mapped == g_mapped.end() ? nullptr : mapped->second + src.offset;
}

} // namespace

void imageCreated(VkImage image, const VkImageCreateInfo &info) {
  if (info.imageType != VK_IMAGE_TYPE_2D || !bgra8(info.format) || info.arrayLayers != 1 || info.extent.width < 64 ||
      info.extent.height < 64)
    return;
  Image img;
  img.width = info.extent.width;
  img.height = info.extent.height;
  img.linear = info.tiling == VK_IMAGE_TILING_LINEAR;
  img.sampled = !img.linear && (info.usage & VK_IMAGE_USAGE_SAMPLED_BIT) &&
                (info.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) && !(info.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
  if (!img.linear && !img.sampled)
    return;
  std::lock_guard<std::mutex> g(g_lock);
  g_images[image] = img;
}

void imageDestroyed(VkImage image) {
  std::lock_guard<std::mutex> g(g_lock);
  g_images.erase(image);
  if (image == g_uiImage)
    g_uiImage = VK_NULL_HANDLE; // the frame stays until a new UI image is written
}

void imageBound(VkImage image, VkDeviceMemory memory, VkDeviceSize offset) {
  std::lock_guard<std::mutex> g(g_lock);
  if (auto it = g_images.find(image); it != g_images.end()) {
    it->second.memory = memory;
    it->second.offset = offset;
  }
}

void memoryMapped(VkDeviceMemory memory, VkDeviceSize offset, void *pointer) {
  if (!pointer)
    return;
  std::lock_guard<std::mutex> g(g_lock);
  g_mapped[memory] = static_cast<uint8_t *>(pointer) - offset;
}

void memoryUnmapped(VkDeviceMemory memory) {
  std::lock_guard<std::mutex> g(g_lock);
  g_mapped.erase(memory);
}

bool isUiCopy(VkImage src, VkImage dst) {
  std::lock_guard<std::mutex> g(g_lock);
  const auto s = g_images.find(src), d = g_images.find(dst);
  return s != g_images.end() && d != g_images.end() && s->second.linear && d->second.sampled &&
         sourceBase(s->second) != nullptr;
}

template <class Region>
void copyFromImage(VkImage src, VkImage dst, const VkSubresourceLayout &layout, uint32_t count, const Region *regions) {
  std::lock_guard<std::mutex> g(g_lock);
  const auto s = g_images.find(src), d = g_images.find(dst);
  if (s == g_images.end() || d == g_images.end())
    return;
  const uint8_t *base = sourceBase(s->second);
  if (!base)
    return;
  // CEF also paints the vehicles' screens (dashboards) this way, into smaller
  // images: the screen UI is the largest one; others are ignored for now.
  if (g_uiImage != VK_NULL_HANDLE && dst != g_uiImage &&
      uint64_t(d->second.width) * d->second.height <= uint64_t(g_width) * g_height)
    return;
  if (g_uiImage != dst || g_width != d->second.width || g_height != d->second.height) {
    g_uiImage = dst;
    g_width = d->second.width;
    g_height = d->second.height;
    g_frame.assign(size_t(g_width) * g_height * 4, 0);
    log("ui: capturing UI image %p (%ux%u) from linear image %p", static_cast<void *>(dst), g_width, g_height,
        static_cast<void *>(src));
  }
  const uint8_t *pixels = base + layout.offset;
  const uint32_t srcW = s->second.width, srcH = s->second.height;
  for (uint32_t i = 0; i < count; ++i) {
    const Region &r = regions[i];
    if (r.srcSubresource.mipLevel || r.dstSubresource.mipLevel || r.srcSubresource.baseArrayLayer ||
        r.dstSubresource.baseArrayLayer)
      continue;
    const int32_t sx = std::max(0, r.srcOffset.x), sy = std::max(0, r.srcOffset.y);
    const int32_t dx = std::max(0, r.dstOffset.x), dy = std::max(0, r.dstOffset.y);
    if (uint32_t(sx) >= srcW || uint32_t(sy) >= srcH || uint32_t(dx) >= g_width || uint32_t(dy) >= g_height)
      continue;
    const uint32_t w = std::min({r.extent.width, srcW - uint32_t(sx), g_width - uint32_t(dx)});
    const uint32_t h = std::min({r.extent.height, srcH - uint32_t(sy), g_height - uint32_t(dy)});
    for (uint32_t y = 0; y < h; ++y)
      std::memcpy(&g_frame[(size_t(dy + y) * g_width + dx) * 4], pixels + size_t(sy + y) * layout.rowPitch + size_t(sx) * 4,
                  size_t(w) * 4);
  }
  g_dirty = true;
}

template void copyFromImage<VkImageCopy>(VkImage, VkImage, const VkSubresourceLayout &, uint32_t, const VkImageCopy *);
template void copyFromImage<VkImageCopy2>(VkImage, VkImage, const VkSubresourceLayout &, uint32_t, const VkImageCopy2 *);

bool takeFrame(std::vector<uint8_t> &bgra, uint32_t &width, uint32_t &height, bool &hasUi) {
  std::lock_guard<std::mutex> g(g_lock);
  hasUi = !g_frame.empty();
  if (!g_dirty)
    return false;
  g_dirty = false;
  bgra = g_frame;
  width = g_width;
  height = g_height;
  return true;
}

} // namespace beampt::ui
