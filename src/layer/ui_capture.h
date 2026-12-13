#pragma once
#include <cstdint>
#include <vector>

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

// BeamNG's CEF UI, captured on the CPU. CEF paints at the UI's own resolution
// (the window size divided by the UI scale) into a ring of linear-tiled 8-bit
// BGRA images that the CPU writes through mapped memory; BeamNG then copies
// each dirty rectangle into one optimal-tiled UI image (vkCmdCopyImage) and
// composites that. With the game's draws dropped the composite never happens,
// so the layer reads the same rectangles from the source image's mapped memory
// into a CPU copy of the UI, which the host hands to OpenRemix's UI compositor
// (premultiplied alpha, as CEF paints it).
namespace beampt::ui {

// Layer notifications (game devices only; any thread).
void imageCreated(VkImage image, const VkImageCreateInfo &info);
void imageDestroyed(VkImage image);
void imageBound(VkImage image, VkDeviceMemory memory, VkDeviceSize offset);
void memoryMapped(VkDeviceMemory memory, VkDeviceSize offset, void *pointer);
void memoryUnmapped(VkDeviceMemory memory);

// Whether a copy from `src` to `dst` carries UI pixels (dst: a sampled BGRA
// image; src: a linear BGRA image in mapped memory).
bool isUiCopy(VkImage src, VkImage dst);
// The copy's rectangles, read from `src` (whose colour subresource 0 starts
// at `layout.offset` with `layout.rowPitch` bytes per row).
template <class Region>
void copyFromImage(VkImage src, VkImage dst, const VkSubresourceLayout &layout, uint32_t count, const Region *regions);

// Host (present thread): the latest UI if it changed since the last call.
// Returns false when nothing changed; `hasUi` tells whether a UI exists at all.
bool takeFrame(std::vector<uint8_t> &bgra, uint32_t &width, uint32_t &height, bool &hasUi);

} // namespace beampt::ui
