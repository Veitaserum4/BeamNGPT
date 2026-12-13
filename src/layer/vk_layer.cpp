// VK_LAYER_BEAMPT_openremix: an explicit Vulkan layer for BeamNG.drive's
// Vulkan renderer (-gfx vk), the counterpart of SourcePT's shaderapidx9 proxy.
//  - The game's surface is made on a hidden window, so the game window's
//    swapchain belongs to OpenRemix (as SourcePT redirects D3D9's device window).
//  - The game's draws and dispatches are dropped (BEAMPT_GAME_DRAWS=1 keeps
//    them): render passes, barriers, copies and presents still run, so the
//    game's synchronisation and frame pacing are untouched.
//  - After each game present, OpenRemix renders a frame (host/remix_host.cpp).
// The runtime's own Vulkan instance ("Remix Shell") passes through untouched.
#include <windows.h>

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "host/bridge_udp.h"
#include "host/log.h"
#include "host/remix_host.h"
#include "layer/ui_capture.h"

namespace beampt::layer {
namespace {

using Key = void *;
template <class T> Key key(T handle) { return *reinterpret_cast<void **>(handle); }

struct InstanceData {
  VkInstance instance = VK_NULL_HANDLE;
  PFN_vkGetInstanceProcAddr gipa = nullptr;
  PFN_vkDestroyInstance destroyInstance = nullptr;
  PFN_vkCreateWin32SurfaceKHR createWin32Surface = nullptr;
  PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR surfaceCaps = nullptr;
  PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR surfaceCaps2 = nullptr;
  bool remix = false; // the runtime's instance: pass-through
};

struct DeviceData {
  VkDevice device = VK_NULL_HANDLE;
  PFN_vkGetDeviceProcAddr gdpa = nullptr;
  PFN_vkDestroyDevice destroyDevice = nullptr;
  PFN_vkQueuePresentKHR queuePresent = nullptr;
  PFN_vkCreateImage createImage = nullptr;
  PFN_vkAllocateMemory allocateMemory = nullptr;
  PFN_vkCmdCopyBufferToImage copyBufferToImage = nullptr;
  PFN_vkCmdCopyBufferToImage2 copyBufferToImage2 = nullptr;
  PFN_vkDestroyImage destroyImage = nullptr;
  PFN_vkCmdCopyImage copyImage = nullptr;
  PFN_vkCmdBlitImage blitImage = nullptr;
  PFN_vkCmdCopyImage2 copyImage2 = nullptr;
  PFN_vkCmdBlitImage2 blitImage2 = nullptr;
  PFN_vkBindImageMemory bindImageMemory = nullptr;
  PFN_vkBindImageMemory2 bindImageMemory2 = nullptr;
  PFN_vkGetImageSubresourceLayout subresourceLayout = nullptr;
  PFN_vkMapMemory mapMemory = nullptr;
  PFN_vkMapMemory2KHR mapMemory2 = nullptr;
  PFN_vkUnmapMemory unmapMemory = nullptr;
  PFN_vkFreeMemory freeMemory = nullptr;
  bool game = false;
};

std::shared_mutex g_lock;
std::unordered_map<Key, InstanceData> g_instances;
std::unordered_map<Key, DeviceData> g_devices;
std::atomic<uint64_t> g_droppedDraws{0}, g_droppedDispatches{0}, g_presents{0};

bool dropDraws() {
  static const bool drop = !envFlag("BEAMPT_GAME_DRAWS", false);
  return drop;
}

// Compute stays on by default: BeamNG deforms its vehicles (GPU flexbodies)
// in compute passes, and the vehicle meshes BeamPT reads are their output.
bool dropDispatches() {
  static const bool drop = dropDraws() && envFlag("BEAMPT_DROP_DISPATCHES", false);
  return drop;
}

InstanceData *instanceData(Key k) {
  std::shared_lock<std::shared_mutex> guard(g_lock);
  auto it = g_instances.find(k);
  return it == g_instances.end() ? nullptr : &it->second;
}

DeviceData *deviceData(Key k) {
  std::shared_lock<std::shared_mutex> guard(g_lock);
  auto it = g_devices.find(k);
  return it == g_devices.end() ? nullptr : &it->second;
}

// The hidden windows the game's surfaces are made on, one per game window
// (BeamNG makes its first surface on a loading window, then one on the game
// window: a window may hold only one swapchain). Each is owned by a thread
// that pumps its messages, so cross-thread SetWindowPos cannot deadlock.
class HiddenWindows {
public:
  HWND get(HWND real) {
    std::unique_lock<std::mutex> lock(m_lock);
    auto &entry = m_windows[real];
    if (!entry.started) {
      entry.started = true;
      std::thread([this, real] { run(real); }).detach();
    }
    m_ready.wait(lock, [&] { return entry.hidden != nullptr; });
    return entry.hidden;
  }
  bool owns(HWND window) {
    std::lock_guard<std::mutex> lock(m_lock);
    for (const auto &kv : m_windows)
      if (kv.second.hidden == window)
        return true;
    return false;
  }
  // Each hidden window matches its game window's client size (the game sizes
  // its swapchain from the surface it sees).
  void sync() {
    std::vector<std::pair<HWND, HWND>> pairs;
    {
      std::lock_guard<std::mutex> lock(m_lock);
      for (const auto &kv : m_windows)
        if (kv.second.hidden)
          pairs.emplace_back(kv.first, kv.second.hidden);
    }
    for (const auto &[real, hidden] : pairs) {
      RECT r = {};
      if (!IsWindow(real) || !GetClientRect(real, &r) || r.right <= r.left || r.bottom <= r.top)
        continue;
      RECT h = {};
      GetClientRect(hidden, &h);
      if (h.right != r.right - r.left || h.bottom != r.bottom - r.top)
        SetWindowPos(hidden, nullptr, 0, 0, r.right - r.left, r.bottom - r.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
  }

private:
  struct Entry {
    bool started = false;
    HWND hidden = nullptr;
  };
  void run(HWND real) {
    static std::once_flag registered;
    std::call_once(registered, [] {
      WNDCLASSW wc = {};
      wc.lpfnWndProc = DefWindowProcW;
      wc.hInstance = GetModuleHandleW(nullptr);
      wc.lpszClassName = L"beampt_hidden_game_surface";
      RegisterClassW(&wc);
    });
    RECT r = {0, 0, 1280, 720};
    GetClientRect(real, &r);
    HWND w = CreateWindowExW(WS_EX_TOOLWINDOW, L"beampt_hidden_game_surface", L"", WS_POPUP, 0, 0,
                             std::max<LONG>(r.right - r.left, 64), std::max<LONG>(r.bottom - r.top, 64), nullptr,
                             nullptr, GetModuleHandleW(nullptr), nullptr);
    {
      std::lock_guard<std::mutex> lock(m_lock);
      m_windows[real].hidden = w;
    }
    m_ready.notify_all();
    log("layer: hidden surface window %p for game window %p", static_cast<void *>(w), static_cast<void *>(real));
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }
  std::mutex m_lock;
  std::condition_variable m_ready;
  std::unordered_map<HWND, Entry> m_windows;
};
HiddenWindows g_hidden;

// ---- instance -------------------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *alloc,
                                              VkInstance *out) {
  auto *link = static_cast<VkLayerInstanceCreateInfo *>(const_cast<void *>(info->pNext));
  while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO))
    link = static_cast<VkLayerInstanceCreateInfo *>(const_cast<void *>(link->pNext));
  if (!link)
    return VK_ERROR_INITIALIZATION_FAILED;
  const PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  link->u.pLayerInfo = link->u.pLayerInfo->pNext;
  auto create = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
  const VkResult result = create(info, alloc, out);
  if (result != VK_SUCCESS)
    return result;
  InstanceData d;
  d.instance = *out;
  d.gipa = gipa;
  d.destroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(gipa(*out, "vkDestroyInstance"));
  d.createWin32Surface = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(gipa(*out, "vkCreateWin32SurfaceKHR"));
  d.surfaceCaps = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(
      gipa(*out, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
  d.surfaceCaps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR>(
      gipa(*out, "vkGetPhysicalDeviceSurfaceCapabilities2KHR"));
  const char *engine = info->pApplicationInfo && info->pApplicationInfo->pEngineName
                           ? info->pApplicationInfo->pEngineName
                           : "";
  const char *app = info->pApplicationInfo && info->pApplicationInfo->pApplicationName
                        ? info->pApplicationInfo->pApplicationName
                        : "";
  d.remix = host::creatingRemix() || std::strcmp(engine, "Remix Shell") == 0;
  log("layer: instance %p (app \"%s\", engine \"%s\"): %s", static_cast<void *>(*out), app, engine,
      d.remix ? "OpenRemix, pass-through" : "game");
  std::unique_lock<std::shared_mutex> guard(g_lock);
  g_instances[key(*out)] = d;
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL DestroyInstance(VkInstance instance, const VkAllocationCallbacks *alloc) {
  InstanceData d;
  {
    std::unique_lock<std::shared_mutex> guard(g_lock);
    auto it = g_instances.find(key(instance));
    if (it == g_instances.end())
      return;
    d = it->second;
    g_instances.erase(it);
  }
  d.destroyInstance(instance, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateWin32SurfaceKHR(VkInstance instance, const VkWin32SurfaceCreateInfoKHR *info,
                                                     const VkAllocationCallbacks *alloc, VkSurfaceKHR *out) {
  InstanceData *d = instanceData(key(instance));
  if (!d)
    return VK_ERROR_INITIALIZATION_FAILED;
  if (d->remix || host::creatingRemix() || g_hidden.owns(info->hwnd))
    return d->createWin32Surface(instance, info, alloc, out);
  // The game's window: its surface goes on the hidden window instead.
  host::setGameWindow(info->hwnd);
  bridge::start();
  VkWin32SurfaceCreateInfoKHR swapped = *info;
  swapped.hwnd = g_hidden.get(info->hwnd);
  log("layer: game surface for window %p moved to hidden window %p", static_cast<void *>(info->hwnd),
      static_cast<void *>(swapped.hwnd));
  return d->createWin32Surface(instance, &swapped, alloc, out);
}

VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice gpu, VkSurfaceKHR surface,
                                                                       VkSurfaceCapabilitiesKHR *caps) {
  InstanceData *d = instanceData(key(gpu));
  if (!d)
    return VK_ERROR_INITIALIZATION_FAILED;
  if (!d->remix)
    g_hidden.sync();
  return d->surfaceCaps(gpu, surface, caps);
}

VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceSurfaceCapabilities2KHR(VkPhysicalDevice gpu,
                                                                        const VkPhysicalDeviceSurfaceInfo2KHR *info,
                                                                        VkSurfaceCapabilities2KHR *caps) {
  InstanceData *d = instanceData(key(gpu));
  if (!d || !d->surfaceCaps2)
    return VK_ERROR_INITIALIZATION_FAILED;
  if (!d->remix)
    g_hidden.sync();
  return d->surfaceCaps2(gpu, info, caps);
}

// ---- device ---------------------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice gpu, const VkDeviceCreateInfo *info,
                                            const VkAllocationCallbacks *alloc, VkDevice *out) {
  auto *link = static_cast<VkLayerDeviceCreateInfo *>(const_cast<void *>(info->pNext));
  while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO))
    link = static_cast<VkLayerDeviceCreateInfo *>(const_cast<void *>(link->pNext));
  if (!link)
    return VK_ERROR_INITIALIZATION_FAILED;
  const PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  const PFN_vkGetDeviceProcAddr gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
  link->u.pLayerInfo = link->u.pLayerInfo->pNext;
  InstanceData *inst = instanceData(key(gpu));
  auto create = reinterpret_cast<PFN_vkCreateDevice>(gipa(inst ? inst->instance : VK_NULL_HANDLE, "vkCreateDevice"));
  const VkResult result = create(gpu, info, alloc, out);
  if (result != VK_SUCCESS)
    return result;
  DeviceData d;
  d.device = *out;
  d.gdpa = gdpa;
  d.destroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(gdpa(*out, "vkDestroyDevice"));
  d.queuePresent = reinterpret_cast<PFN_vkQueuePresentKHR>(gdpa(*out, "vkQueuePresentKHR"));
  d.createImage = reinterpret_cast<PFN_vkCreateImage>(gdpa(*out, "vkCreateImage"));
  d.allocateMemory = reinterpret_cast<PFN_vkAllocateMemory>(gdpa(*out, "vkAllocateMemory"));
  d.copyBufferToImage = reinterpret_cast<PFN_vkCmdCopyBufferToImage>(gdpa(*out, "vkCmdCopyBufferToImage"));
  d.copyBufferToImage2 = reinterpret_cast<PFN_vkCmdCopyBufferToImage2>(gdpa(*out, "vkCmdCopyBufferToImage2"));
  if (!d.copyBufferToImage2)
    d.copyBufferToImage2 = reinterpret_cast<PFN_vkCmdCopyBufferToImage2>(gdpa(*out, "vkCmdCopyBufferToImage2KHR"));
  d.destroyImage = reinterpret_cast<PFN_vkDestroyImage>(gdpa(*out, "vkDestroyImage"));
  d.copyImage = reinterpret_cast<PFN_vkCmdCopyImage>(gdpa(*out, "vkCmdCopyImage"));
  d.blitImage = reinterpret_cast<PFN_vkCmdBlitImage>(gdpa(*out, "vkCmdBlitImage"));
  d.copyImage2 = reinterpret_cast<PFN_vkCmdCopyImage2>(gdpa(*out, "vkCmdCopyImage2"));
  if (!d.copyImage2)
    d.copyImage2 = reinterpret_cast<PFN_vkCmdCopyImage2>(gdpa(*out, "vkCmdCopyImage2KHR"));
  d.blitImage2 = reinterpret_cast<PFN_vkCmdBlitImage2>(gdpa(*out, "vkCmdBlitImage2"));
  if (!d.blitImage2)
    d.blitImage2 = reinterpret_cast<PFN_vkCmdBlitImage2>(gdpa(*out, "vkCmdBlitImage2KHR"));
  d.bindImageMemory = reinterpret_cast<PFN_vkBindImageMemory>(gdpa(*out, "vkBindImageMemory"));
  d.bindImageMemory2 = reinterpret_cast<PFN_vkBindImageMemory2>(gdpa(*out, "vkBindImageMemory2"));
  if (!d.bindImageMemory2)
    d.bindImageMemory2 = reinterpret_cast<PFN_vkBindImageMemory2>(gdpa(*out, "vkBindImageMemory2KHR"));
  d.subresourceLayout = reinterpret_cast<PFN_vkGetImageSubresourceLayout>(gdpa(*out, "vkGetImageSubresourceLayout"));
  d.mapMemory = reinterpret_cast<PFN_vkMapMemory>(gdpa(*out, "vkMapMemory"));
  d.mapMemory2 = reinterpret_cast<PFN_vkMapMemory2KHR>(gdpa(*out, "vkMapMemory2"));
  if (!d.mapMemory2)
    d.mapMemory2 = reinterpret_cast<PFN_vkMapMemory2KHR>(gdpa(*out, "vkMapMemory2KHR"));
  d.unmapMemory = reinterpret_cast<PFN_vkUnmapMemory>(gdpa(*out, "vkUnmapMemory"));
  d.freeMemory = reinterpret_cast<PFN_vkFreeMemory>(gdpa(*out, "vkFreeMemory"));
  d.game = inst && !inst->remix && !host::creatingRemix();
  log("layer: device %p: %s%s", static_cast<void *>(*out), d.game ? "game" : "OpenRemix, pass-through",
      d.game && dropDraws() ? (dropDispatches() ? " (draws and dispatches dropped)" : " (draws dropped, compute kept)") : "");
  std::unique_lock<std::shared_mutex> guard(g_lock);
  g_devices[key(*out)] = d;
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL DestroyDevice(VkDevice device, const VkAllocationCallbacks *alloc) {
  DeviceData d;
  {
    std::unique_lock<std::shared_mutex> guard(g_lock);
    auto it = g_devices.find(key(device));
    if (it == g_devices.end())
      return;
    d = it->second;
    g_devices.erase(it);
  }
  if (d.game)
    host::shutdown();
  d.destroyDevice(device, alloc);
}

bool traceUi();
void reportUploads();

VKAPI_ATTR VkResult VKAPI_CALL QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *info) {
  DeviceData *d = deviceData(key(queue));
  if (!d)
    return VK_ERROR_DEVICE_LOST;
  const VkResult result = d->queuePresent(queue, info);
  if (d->game) {
    const uint64_t n = ++g_presents;
    if (n == 1 || n % 600 == 0)
      log("layer: game present %llu (dropped %llu draws, %llu dispatches so far)", static_cast<unsigned long long>(n),
          static_cast<unsigned long long>(g_droppedDraws.load()),
          static_cast<unsigned long long>(g_droppedDispatches.load()));
    if (traceUi() && n % 600 == 0)
      reportUploads();
    host::onGamePresent();
  }
  return result;
}


// ---- UI diagnostics (BEAMPT_TRACE_UI=1): how the CEF UI reaches the GPU ----
bool traceUi() {
  static const bool on = envFlag("BEAMPT_TRACE_UI", false);
  return on;
}
struct ImageInfo {
  VkExtent3D extent;
  VkFormat format;
  VkImageUsageFlags usage;
  uint64_t uploads = 0, uploadBytes = 0;
  uint64_t copiesIn = 0, blitsIn = 0; // image-to-image copies and blits into it
  uint64_t copiesOut = 0;             // copies and blits from it
};
std::mutex g_traceLock;
std::unordered_map<VkImage, ImageInfo> g_traceImages;

VKAPI_ATTR VkResult VKAPI_CALL CreateImage(VkDevice device, const VkImageCreateInfo *info,
                                           const VkAllocationCallbacks *alloc, VkImage *out) {
  DeviceData *d = deviceData(key(device));
  const VkResult r = d->createImage(device, info, alloc, out);
  if (r == VK_SUCCESS)
    ui::imageCreated(*out, *info);
  if (r == VK_SUCCESS && traceUi()) {
    std::lock_guard<std::mutex> g(g_traceLock);
    g_traceImages[*out] = {info->extent, info->format, info->usage};
    static int logged = 0;
    bool external = false;
    for (auto *p = static_cast<const VkBaseInStructure *>(info->pNext); p; p = p->pNext)
      external |= p->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    if (info->extent.width >= 1024 && logged++ < 300)
      log("ui-trace: image %p %ux%u format %d usage 0x%x mips %u layers %u%s", static_cast<void *>(*out),
          info->extent.width, info->extent.height, int(info->format), info->usage, info->mipLevels, info->arrayLayers,
          external ? " EXTERNAL" : "");
  }
  return r;
}

VKAPI_ATTR VkResult VKAPI_CALL AllocateMemory(VkDevice device, const VkMemoryAllocateInfo *info,
                                              const VkAllocationCallbacks *alloc, VkDeviceMemory *out) {
  DeviceData *d = deviceData(key(device));
  for (auto *p = static_cast<const VkBaseInStructure *>(info->pNext); p; p = p->pNext) {
    if (p->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR) {
      const auto *imp = reinterpret_cast<const VkImportMemoryWin32HandleInfoKHR *>(p);
      log("ui-trace: memory import, handle type 0x%x, %llu bytes", imp->handleType,
          static_cast<unsigned long long>(info->allocationSize));
    } else if (p->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT) {
      log("ui-trace: host pointer import, %llu bytes", static_cast<unsigned long long>(info->allocationSize));
    } else if (p->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO) {
      // dedicated allocations are ordinary
    }
  }
  return d->allocateMemory(device, info, alloc, out);
}

void noteImageOp(VkImage src, VkImage dst, bool blit) {
  std::lock_guard<std::mutex> g(g_traceLock);
  if (auto it = g_traceImages.find(dst); it != g_traceImages.end())
    ++(blit ? it->second.blitsIn : it->second.copiesIn);
  if (auto it = g_traceImages.find(src); it != g_traceImages.end())
    ++it->second.copiesOut;
}

void noteUpload(VkImage image, uint64_t bytes) {
  std::lock_guard<std::mutex> g(g_traceLock);
  auto it = g_traceImages.find(image);
  if (it != g_traceImages.end()) {
    ++it->second.uploads;
    it->second.uploadBytes += bytes;
  }
}

VKAPI_ATTR void VKAPI_CALL CmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer buffer, VkImage image, VkImageLayout layout,
                                                uint32_t count, const VkBufferImageCopy *regions) {
  DeviceData *d = deviceData(key(cb));
  uint64_t bytes = 0;
  for (uint32_t i = 0; i < count; ++i)
    bytes += uint64_t(regions[i].imageExtent.width) * regions[i].imageExtent.height * 4;
  if (traceUi())
    noteUpload(image, bytes);
  d->copyBufferToImage(cb, buffer, image, layout, count, regions);
}

VKAPI_ATTR void VKAPI_CALL CmdCopyBufferToImage2(VkCommandBuffer cb, const VkCopyBufferToImageInfo2 *info) {
  DeviceData *d = deviceData(key(cb));
  uint64_t bytes = 0;
  for (uint32_t i = 0; i < info->regionCount; ++i)
    bytes += uint64_t(info->pRegions[i].imageExtent.width) * info->pRegions[i].imageExtent.height * 4;
  if (traceUi())
    noteUpload(info->dstImage, bytes);
  d->copyBufferToImage2(cb, info);
}

VKAPI_ATTR void VKAPI_CALL CmdCopyImage(VkCommandBuffer cb, VkImage src, VkImageLayout srcLayout, VkImage dst,
                                        VkImageLayout dstLayout, uint32_t count, const VkImageCopy *regions) {
  DeviceData *d = deviceData(key(cb));
  if (traceUi())
    noteImageOp(src, dst, false);
  if (ui::isUiCopy(src, dst)) {
    const VkImageSubresource sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout layout = {};
    d->subresourceLayout(d->device, src, &sub, &layout);
    ui::copyFromImage(src, dst, layout, count, regions);
  }
  d->copyImage(cb, src, srcLayout, dst, dstLayout, count, regions);
}

VKAPI_ATTR void VKAPI_CALL CmdBlitImage(VkCommandBuffer cb, VkImage src, VkImageLayout srcLayout, VkImage dst,
                                        VkImageLayout dstLayout, uint32_t count, const VkImageBlit *regions,
                                        VkFilter filter) {
  noteImageOp(src, dst, true);
  deviceData(key(cb))->blitImage(cb, src, srcLayout, dst, dstLayout, count, regions, filter);
}

VKAPI_ATTR void VKAPI_CALL CmdCopyImage2(VkCommandBuffer cb, const VkCopyImageInfo2 *info) {
  DeviceData *d = deviceData(key(cb));
  if (traceUi())
    noteImageOp(info->srcImage, info->dstImage, false);
  if (ui::isUiCopy(info->srcImage, info->dstImage)) {
    const VkImageSubresource sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout layout = {};
    d->subresourceLayout(d->device, info->srcImage, &sub, &layout);
    ui::copyFromImage(info->srcImage, info->dstImage, layout, info->regionCount, info->pRegions);
  }
  d->copyImage2(cb, info);
}

VKAPI_ATTR void VKAPI_CALL CmdBlitImage2(VkCommandBuffer cb, const VkBlitImageInfo2 *info) {
  noteImageOp(info->srcImage, info->dstImage, true);
  deviceData(key(cb))->blitImage2(cb, info);
}

VKAPI_ATTR void VKAPI_CALL DestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks *alloc) {
  ui::imageDestroyed(image);
  if (traceUi()) {
    std::lock_guard<std::mutex> g(g_traceLock);
    g_traceImages.erase(image);
  }
  deviceData(key(device))->destroyImage(device, image, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL BindImageMemory(VkDevice device, VkImage image, VkDeviceMemory memory,
                                               VkDeviceSize offset) {
  const VkResult r = deviceData(key(device))->bindImageMemory(device, image, memory, offset);
  if (r == VK_SUCCESS)
    ui::imageBound(image, memory, offset);
  return r;
}

VKAPI_ATTR VkResult VKAPI_CALL BindImageMemory2(VkDevice device, uint32_t count, const VkBindImageMemoryInfo *infos) {
  const VkResult r = deviceData(key(device))->bindImageMemory2(device, count, infos);
  if (r == VK_SUCCESS)
    for (uint32_t i = 0; i < count; ++i)
      ui::imageBound(infos[i].image, infos[i].memory, infos[i].memoryOffset);
  return r;
}

VKAPI_ATTR VkResult VKAPI_CALL MapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size,
                                         VkMemoryMapFlags flags, void **data) {
  const VkResult r = deviceData(key(device))->mapMemory(device, memory, offset, size, flags, data);
  if (r == VK_SUCCESS && data)
    ui::memoryMapped(memory, offset, *data);
  return r;
}

VKAPI_ATTR VkResult VKAPI_CALL MapMemory2(VkDevice device, const VkMemoryMapInfoKHR *info, void **data) {
  const VkResult r = deviceData(key(device))->mapMemory2(device, info, data);
  if (r == VK_SUCCESS && data)
    ui::memoryMapped(info->memory, info->offset, *data);
  return r;
}

VKAPI_ATTR void VKAPI_CALL UnmapMemory(VkDevice device, VkDeviceMemory memory) {
  ui::memoryUnmapped(memory);
  deviceData(key(device))->unmapMemory(device, memory);
}

VKAPI_ATTR void VKAPI_CALL FreeMemory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks *alloc) {
  ui::memoryUnmapped(memory);
  deviceData(key(device))->freeMemory(device, memory, alloc);
}

void reportUploads() {
  std::lock_guard<std::mutex> g(g_traceLock);
  for (auto &kv : g_traceImages) {
    ImageInfo &i = kv.second;
    if (i.uploads || i.copiesIn || i.blitsIn || i.copiesOut) {
      log("ui-trace: image %p %ux%u format %d usage 0x%x: %llu uploads (%llu KiB), %llu copies in, %llu blits in, "
          "%llu out",
          static_cast<void *>(kv.first), i.extent.width, i.extent.height, int(i.format), i.usage,
          static_cast<unsigned long long>(i.uploads), static_cast<unsigned long long>(i.uploadBytes / 1024),
          static_cast<unsigned long long>(i.copiesIn), static_cast<unsigned long long>(i.blitsIn),
          static_cast<unsigned long long>(i.copiesOut));
      i.uploads = i.uploadBytes = i.copiesIn = i.blitsIn = i.copiesOut = 0;
    }
  }
}

// Dropped commands: only ever returned for game devices while dropping.
#define BEAMPT_DROP_DRAW(name, ...)                                                                                    \
  VKAPI_ATTR void VKAPI_CALL name(__VA_ARGS__) { ++g_droppedDraws; }
#define BEAMPT_DROP_DISPATCH(name, ...)                                                                                \
  VKAPI_ATTR void VKAPI_CALL name(__VA_ARGS__) { ++g_droppedDispatches; }
BEAMPT_DROP_DRAW(CmdDraw, VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t)
BEAMPT_DROP_DRAW(CmdDrawIndexed, VkCommandBuffer, uint32_t, uint32_t, uint32_t, int32_t, uint32_t)
BEAMPT_DROP_DRAW(CmdDrawIndirect, VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t)
BEAMPT_DROP_DRAW(CmdDrawIndexedIndirect, VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t)
BEAMPT_DROP_DRAW(CmdDrawIndirectCount, VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, uint32_t,
                 uint32_t)
BEAMPT_DROP_DRAW(CmdDrawIndexedIndirectCount, VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize,
                 uint32_t, uint32_t)
BEAMPT_DROP_DRAW(CmdDrawMeshTasksEXT, VkCommandBuffer, uint32_t, uint32_t, uint32_t)
BEAMPT_DROP_DRAW(CmdDrawMeshTasksIndirectEXT, VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t)
BEAMPT_DROP_DRAW(CmdDrawMeshTasksIndirectCountEXT, VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize,
                 uint32_t, uint32_t)
BEAMPT_DROP_DISPATCH(CmdDispatch, VkCommandBuffer, uint32_t, uint32_t, uint32_t)
BEAMPT_DROP_DISPATCH(CmdDispatchIndirect, VkCommandBuffer, VkBuffer, VkDeviceSize)
BEAMPT_DROP_DISPATCH(CmdDispatchBase, VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)

PFN_vkVoidFunction dropped(const char *name) {
  struct Entry {
    const char *name;
    PFN_vkVoidFunction fn;
  };
#define E(n, f) {n, reinterpret_cast<PFN_vkVoidFunction>(&f)}
  static const Entry table[] = {
      E("vkCmdDraw", CmdDraw),
      E("vkCmdDrawIndexed", CmdDrawIndexed),
      E("vkCmdDrawIndirect", CmdDrawIndirect),
      E("vkCmdDrawIndexedIndirect", CmdDrawIndexedIndirect),
      E("vkCmdDrawIndirectCount", CmdDrawIndirectCount),
      E("vkCmdDrawIndirectCountKHR", CmdDrawIndirectCount),
      E("vkCmdDrawIndirectCountAMD", CmdDrawIndirectCount),
      E("vkCmdDrawIndexedIndirectCount", CmdDrawIndexedIndirectCount),
      E("vkCmdDrawIndexedIndirectCountKHR", CmdDrawIndexedIndirectCount),
      E("vkCmdDrawIndexedIndirectCountAMD", CmdDrawIndexedIndirectCount),
      E("vkCmdDrawMeshTasksEXT", CmdDrawMeshTasksEXT),
      E("vkCmdDrawMeshTasksIndirectEXT", CmdDrawMeshTasksIndirectEXT),
      E("vkCmdDrawMeshTasksIndirectCountEXT", CmdDrawMeshTasksIndirectCountEXT),
      E("vkCmdDispatch", CmdDispatch),
      E("vkCmdDispatchIndirect", CmdDispatchIndirect),
      E("vkCmdDispatchBase", CmdDispatchBase),
      E("vkCmdDispatchBaseKHR", CmdDispatchBase),
  };
#undef E
  for (const auto &e : table)
    if (std::strcmp(e.name, name) == 0) {
      if (!dropDispatches() && !std::strncmp(name, "vkCmdDispatch", 13))
        return nullptr;
      return e.fn;
    }
  return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char *name);

bool captureUi() {
  static const bool on = envFlag("BEAMPT_UI", true);
  return on;
}

PFN_vkVoidFunction traced(const char *name) {
  struct Entry {
    const char *name;
    PFN_vkVoidFunction fn;
  };
#define E(n, f) {n, reinterpret_cast<PFN_vkVoidFunction>(&f)}
  static const Entry capture[] = {
      E("vkDestroyImage", DestroyImage),       E("vkBindImageMemory", BindImageMemory),
      E("vkBindImageMemory2", BindImageMemory2), E("vkBindImageMemory2KHR", BindImageMemory2),
      E("vkCmdCopyImage", CmdCopyImage),       E("vkCmdCopyImage2", CmdCopyImage2),
      E("vkCmdCopyImage2KHR", CmdCopyImage2),  E("vkMapMemory", MapMemory),
      E("vkMapMemory2", MapMemory2),           E("vkMapMemory2KHR", MapMemory2),
      E("vkUnmapMemory", UnmapMemory),         E("vkFreeMemory", FreeMemory),
  };
#undef E
  for (const auto &e : capture)
    if (!std::strcmp(e.name, name))
      return e.fn;
  if (!std::strcmp(name, "vkCreateImage"))
    return reinterpret_cast<PFN_vkVoidFunction>(&CreateImage);
  if (traceUi()) {
    if (!std::strcmp(name, "vkCmdBlitImage"))
      return reinterpret_cast<PFN_vkVoidFunction>(&CmdBlitImage);
    if (!std::strcmp(name, "vkCmdBlitImage2") || !std::strcmp(name, "vkCmdBlitImage2KHR"))
      return reinterpret_cast<PFN_vkVoidFunction>(&CmdBlitImage2);
  }
  if (!std::strcmp(name, "vkAllocateMemory"))
    return reinterpret_cast<PFN_vkVoidFunction>(&AllocateMemory);
  if (!std::strcmp(name, "vkCmdCopyBufferToImage"))
    return reinterpret_cast<PFN_vkVoidFunction>(&CmdCopyBufferToImage);
  if (!std::strcmp(name, "vkCmdCopyBufferToImage2") || !std::strcmp(name, "vkCmdCopyBufferToImage2KHR"))
    return reinterpret_cast<PFN_vkVoidFunction>(&CmdCopyBufferToImage2);
  return nullptr;
}

PFN_vkVoidFunction deviceHook(const char *name) {
  if (!std::strcmp(name, "vkGetDeviceProcAddr"))
    return reinterpret_cast<PFN_vkVoidFunction>(&GetDeviceProcAddr);
  if (!std::strcmp(name, "vkDestroyDevice"))
    return reinterpret_cast<PFN_vkVoidFunction>(&DestroyDevice);
  if (!std::strcmp(name, "vkQueuePresentKHR"))
    return reinterpret_cast<PFN_vkVoidFunction>(&QueuePresentKHR);
  return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char *name) {
  DeviceData *d = deviceData(key(device));
  if (!d)
    return nullptr;
  if (PFN_vkVoidFunction hook = deviceHook(name))
    return hook;
  if (d->game && dropDraws())
    if (PFN_vkVoidFunction fn = dropped(name))
      return d->gdpa(device, name) ? fn : nullptr;
  if (d->game && (captureUi() || traceUi()))
    if (PFN_vkVoidFunction fn = traced(name))
      return d->gdpa(device, name) ? fn : nullptr;
  return d->gdpa(device, name);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance instance, const char *name) {
  struct Entry {
    const char *name;
    PFN_vkVoidFunction fn;
  };
#define E(n, f) {n, reinterpret_cast<PFN_vkVoidFunction>(&f)}
  static const Entry table[] = {
      E("vkGetInstanceProcAddr", GetInstanceProcAddr),
      E("vkCreateInstance", CreateInstance),
      E("vkDestroyInstance", DestroyInstance),
      E("vkCreateDevice", CreateDevice),
      E("vkCreateWin32SurfaceKHR", CreateWin32SurfaceKHR),
      E("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", GetPhysicalDeviceSurfaceCapabilitiesKHR),
      E("vkGetPhysicalDeviceSurfaceCapabilities2KHR", GetPhysicalDeviceSurfaceCapabilities2KHR),
  };
#undef E
  for (const auto &e : table)
    if (std::strcmp(e.name, name) == 0)
      return e.fn;
  if (PFN_vkVoidFunction hook = deviceHook(name))
    return hook;
  if (!instance)
    return nullptr;
  InstanceData *d = instanceData(key(instance));
  if (!d)
    return nullptr;
  // Device commands fetched through the instance: the dropped draws apply to
  // every device of a game instance (its devices are all the game's).
  if (!d->remix && dropDraws())
    if (PFN_vkVoidFunction fn = dropped(name))
      return d->gipa(instance, name) ? fn : nullptr;
  if (!d->remix && (captureUi() || traceUi()))
    if (PFN_vkVoidFunction fn = traced(name))
      return d->gipa(instance, name) ? fn : nullptr;
  return d->gipa(instance, name);
}

} // namespace
} // namespace beampt::layer

extern "C" VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *version) {
  if (!version || version->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT)
    return VK_ERROR_INITIALIZATION_FAILED;
  if (version->loaderLayerInterfaceVersion > 2)
    version->loaderLayerInterfaceVersion = 2;
  version->pfnGetInstanceProcAddr = &beampt::layer::GetInstanceProcAddr;
  version->pfnGetDeviceProcAddr = &beampt::layer::GetDeviceProcAddr;
  version->pfnGetPhysicalDeviceProcAddr = nullptr;
  return VK_SUCCESS;
}
