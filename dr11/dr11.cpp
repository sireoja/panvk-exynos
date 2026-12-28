// libdr11: VK_KHR_dynamic_rendering on top of render passes, for Vulkan 1.1
// drivers that lack it (Arm Mali r38p1 on Exynos 990).
//
// It stands where the system loader stands: the app's Vulkan proxy dlopens this
// library instead of /system/lib64/libvulkan.so. Everything is forwarded to the
// real loader except the few entry points dynamic rendering touches.
//
// Scope (what the game uses): one layer mask, no suspend/resume, no secondary
// command buffers inside rendering, one device at a time.

#include <vulkan/vulkan.h>

#include <dlfcn.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

#ifdef __ANDROID__
#include <android/log.h>
#define LOG(...) __android_log_print(ANDROID_LOG_WARN, "dr11", __VA_ARGS__)
#define REAL_LOADER "/system/lib64/libvulkan.so"
#else
#define LOG(...) (fprintf(stderr, "dr11: " __VA_ARGS__), fputc('\n', stderr))
#define REAL_LOADER "libvulkan.so.1"
#endif

#define EXPORT extern "C" __attribute__((visibility("default")))

namespace {

constexpr uint32_t kMaxColor = 8;

PFN_vkGetInstanceProcAddr real_gipa;
PFN_vkGetDeviceProcAddr real_gdpa;
VkInstance g_instance;  // any live instance, for instance-level lookups
std::vector<VkInstance> g_instances;
std::mutex g_instance_lock;

struct Device {
  VkDevice handle = VK_NULL_HANDLE;
  bool emulate = false;
#define FN(n) PFN_##n n = nullptr
  FN(vkDestroyDevice);
  FN(vkCreateImage);
  FN(vkDestroyImage);
  FN(vkCreateImageView);
  FN(vkDestroyImageView);
  FN(vkCreateGraphicsPipelines);
  FN(vkCreateRenderPass2KHR);
  FN(vkDestroyRenderPass);
  FN(vkCreateFramebuffer);
  FN(vkDestroyFramebuffer);
  FN(vkCmdBeginRenderPass);
  FN(vkCmdEndRenderPass);
#undef FN
} dev;

// ---------------------------------------------------------------- state

struct ViewInfo {
  VkFormat format;
  VkImage image;
};

// Render pass description. Zero-initialised and compared bytewise.
struct Attachment {
  VkFormat format;
  VkAttachmentLoadOp load, stencil_load;
  VkAttachmentStoreOp store, stencil_store;
  VkImageLayout layout;
  VkImageLayout resolve_layout;  // UNDEFINED: no resolve
};

struct PassKey {
  uint32_t color_count;
  VkSampleCountFlagBits samples;
  Attachment color[kMaxColor];
  Attachment depth;  // format UNDEFINED: none
  VkResolveModeFlagBits depth_mode, stencil_mode;
  bool operator<(const PassKey& o) const { return memcmp(this, &o, sizeof(*this)) < 0; }
};

struct FbKey {
  VkRenderPass pass;
  uint32_t width, height, layers, count;
  VkImageView views[2 * kMaxColor + 2];
  bool operator<(const FbKey& o) const { return memcmp(this, &o, sizeof(*this)) < 0; }
};

std::mutex lock;
std::unordered_map<VkImage, VkSampleCountFlagBits> images;
std::unordered_map<VkImageView, ViewInfo> views;
std::map<PassKey, VkRenderPass> passes;
std::map<FbKey, VkFramebuffer> framebuffers;

bool has_stencil(VkFormat f) {
  return f == VK_FORMAT_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT ||
         f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

// ---------------------------------------------------------------- render passes

// Called with `lock` held.
VkRenderPass get_pass(const PassKey& key) {
  auto it = passes.find(key);
  if (it != passes.end()) return it->second;

  std::vector<VkAttachmentDescription2> atts;
  auto add = [&](const Attachment& a, VkSampleCountFlagBits samples, bool resolve) {
    VkAttachmentDescription2 d{VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2};
    d.format = a.format;
    d.samples = resolve ? VK_SAMPLE_COUNT_1_BIT : samples;
    d.loadOp = resolve ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : a.load;
    d.storeOp = resolve ? VK_ATTACHMENT_STORE_OP_STORE : a.store;
    d.stencilLoadOp = resolve ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : a.stencil_load;
    d.stencilStoreOp = resolve ? VK_ATTACHMENT_STORE_OP_STORE : a.stencil_store;
    d.initialLayout = d.finalLayout = resolve ? a.resolve_layout : a.layout;
    atts.push_back(d);
    return uint32_t(atts.size() - 1);
  };
  auto ref = [](uint32_t index, VkImageLayout layout, VkImageAspectFlags aspect) {
    VkAttachmentReference2 r{VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2};
    r.attachment = index;
    r.layout = index == VK_ATTACHMENT_UNUSED ? VK_IMAGE_LAYOUT_UNDEFINED : layout;
    r.aspectMask = aspect;
    return r;
  };

  VkAttachmentReference2 color[kMaxColor], resolve[kMaxColor], depth, depth_resolve;
  bool any_resolve = false;
  for (uint32_t i = 0; i < key.color_count; i++) {
    const Attachment& a = key.color[i];
    color[i] = ref(VK_ATTACHMENT_UNUSED, a.layout, VK_IMAGE_ASPECT_COLOR_BIT);
    resolve[i] = color[i];
    if (a.format == VK_FORMAT_UNDEFINED) continue;
    color[i] = ref(add(a, key.samples, false), a.layout, VK_IMAGE_ASPECT_COLOR_BIT);
    if (a.resolve_layout != VK_IMAGE_LAYOUT_UNDEFINED) {
      resolve[i] = ref(add(a, key.samples, true), a.resolve_layout, VK_IMAGE_ASPECT_COLOR_BIT);
      any_resolve = true;
    }
  }

  VkSubpassDescription2 sub{VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2};
  sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  sub.colorAttachmentCount = key.color_count;
  sub.pColorAttachments = color;
  sub.pResolveAttachments = any_resolve ? resolve : nullptr;

  VkSubpassDescriptionDepthStencilResolve ds_resolve{
      VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE};
  if (key.depth.format != VK_FORMAT_UNDEFINED) {
    const VkImageAspectFlags aspect =
        VK_IMAGE_ASPECT_DEPTH_BIT | (has_stencil(key.depth.format) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    depth = ref(add(key.depth, key.samples, false), key.depth.layout, aspect);
    sub.pDepthStencilAttachment = &depth;
    if (key.depth.resolve_layout != VK_IMAGE_LAYOUT_UNDEFINED) {
      depth_resolve = ref(add(key.depth, key.samples, true), key.depth.resolve_layout, aspect);
      ds_resolve.depthResolveMode = key.depth_mode;
      ds_resolve.stencilResolveMode = key.stencil_mode;
      ds_resolve.pDepthStencilResolveAttachment = &depth_resolve;
      sub.pNext = &ds_resolve;
    }
  }

  VkRenderPassCreateInfo2 info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2};
  info.attachmentCount = uint32_t(atts.size());
  info.pAttachments = atts.data();
  info.subpassCount = 1;
  info.pSubpasses = &sub;

  VkRenderPass pass = VK_NULL_HANDLE;
  VkResult r = dev.vkCreateRenderPass2KHR(dev.handle, &info, nullptr, &pass);
  if (r != VK_SUCCESS) {
    LOG("vkCreateRenderPass2 failed: %d", r);
    return VK_NULL_HANDLE;
  }
  passes.emplace(key, pass);
  return pass;
}

// ---------------------------------------------------------------- commands

VKAPI_ATTR void VKAPI_CALL CmdBeginRendering(VkCommandBuffer cmd, const VkRenderingInfo* info) {
  PassKey key;
  memset(&key, 0, sizeof(key));
  FbKey fb;
  memset(&fb, 0, sizeof(fb));
  VkClearValue clears[2 * kMaxColor + 2] = {};

  std::unique_lock<std::mutex> guard(lock);
  key.samples = VK_SAMPLE_COUNT_1_BIT;
  key.color_count = std::min(info->colorAttachmentCount, kMaxColor);

  auto view_info = [&](VkImageView v) {
    auto it = views.find(v);
    return it == views.end() ? ViewInfo{VK_FORMAT_UNDEFINED, VK_NULL_HANDLE} : it->second;
  };
  auto note_samples = [&](VkImage image) {
    auto it = images.find(image);
    if (it != images.end()) key.samples = it->second;
  };
  auto push = [&](VkImageView v, const VkClearValue& c) {
    clears[fb.count] = c;
    fb.views[fb.count++] = v;
  };
  auto store_op = [](VkAttachmentStoreOp op) {
    return op == VK_ATTACHMENT_STORE_OP_DONT_CARE ? op : VK_ATTACHMENT_STORE_OP_STORE;
  };

  for (uint32_t i = 0; i < key.color_count; i++) {
    const VkRenderingAttachmentInfo& in = info->pColorAttachments[i];
    if (!in.imageView) continue;
    const ViewInfo v = view_info(in.imageView);
    note_samples(v.image);
    Attachment& a = key.color[i];
    a.format = v.format;
    a.load = in.loadOp;
    a.store = store_op(in.storeOp);
    a.stencil_load = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.stencil_store = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a.layout = in.imageLayout;
    push(in.imageView, in.clearValue);
    if (in.resolveMode != VK_RESOLVE_MODE_NONE && in.resolveImageView) {
      a.resolve_layout = in.resolveImageLayout;
      push(in.resolveImageView, VkClearValue{});
    }
  }

  const VkRenderingAttachmentInfo* d = info->pDepthAttachment;
  const VkRenderingAttachmentInfo* s = info->pStencilAttachment;
  if (d && !d->imageView) d = nullptr;
  if (s && !s->imageView) s = nullptr;
  if (const VkRenderingAttachmentInfo* any = d ? d : s) {
    const ViewInfo v = view_info(any->imageView);
    note_samples(v.image);
    Attachment& a = key.depth;
    a.format = v.format;
    // An aspect that is not attached must survive the pass untouched.
    a.load = d ? d->loadOp : VK_ATTACHMENT_LOAD_OP_LOAD;
    a.store = d ? store_op(d->storeOp) : VK_ATTACHMENT_STORE_OP_STORE;
    a.stencil_load = s ? s->loadOp : VK_ATTACHMENT_LOAD_OP_LOAD;
    a.stencil_store = s ? store_op(s->storeOp) : VK_ATTACHMENT_STORE_OP_STORE;
    a.layout = any->imageLayout;
    VkClearValue clear{};
    if (d) clear.depthStencil.depth = d->clearValue.depthStencil.depth;
    if (s) clear.depthStencil.stencil = s->clearValue.depthStencil.stencil;
    push(any->imageView, clear);

    const bool rd = d && d->resolveMode != VK_RESOLVE_MODE_NONE && d->resolveImageView;
    const bool rs = s && s->resolveMode != VK_RESOLVE_MODE_NONE && s->resolveImageView;
    if (rd || rs) {
      a.resolve_layout = rd ? d->resolveImageLayout : s->resolveImageLayout;
      key.depth_mode = rd ? d->resolveMode : VK_RESOLVE_MODE_NONE;
      key.stencil_mode = rs ? s->resolveMode : VK_RESOLVE_MODE_NONE;
      push(rd ? d->resolveImageView : s->resolveImageView, VkClearValue{});
    }
  }

  fb.pass = get_pass(key);
  fb.width = uint32_t(info->renderArea.offset.x) + info->renderArea.extent.width;
  fb.height = uint32_t(info->renderArea.offset.y) + info->renderArea.extent.height;
  fb.layers = info->layerCount;

  VkFramebuffer framebuffer = VK_NULL_HANDLE;
  auto it = framebuffers.find(fb);
  if (it != framebuffers.end()) {
    framebuffer = it->second;
  } else if (fb.pass) {
    VkFramebufferCreateInfo ci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    ci.renderPass = fb.pass;
    ci.attachmentCount = fb.count;
    ci.pAttachments = fb.views;
    ci.width = fb.width;
    ci.height = fb.height;
    ci.layers = fb.layers;
    VkResult r = dev.vkCreateFramebuffer(dev.handle, &ci, nullptr, &framebuffer);
    if (r == VK_SUCCESS)
      framebuffers.emplace(fb, framebuffer);
    else
      LOG("vkCreateFramebuffer failed: %d", r);
  }
  guard.unlock();

  VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  begin.renderPass = fb.pass;
  begin.framebuffer = framebuffer;
  begin.renderArea = info->renderArea;
  begin.clearValueCount = fb.count;
  begin.pClearValues = clears;
  dev.vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
}

VKAPI_ATTR void VKAPI_CALL CmdEndRendering(VkCommandBuffer cmd) { dev.vkCmdEndRenderPass(cmd); }

// ---------------------------------------------------------------- objects

VKAPI_ATTR VkResult VKAPI_CALL CreateImage(VkDevice device, const VkImageCreateInfo* info,
                                           const VkAllocationCallbacks* alloc, VkImage* image) {
  VkResult r = dev.vkCreateImage(device, info, alloc, image);
  if (r == VK_SUCCESS) {
    std::lock_guard<std::mutex> guard(lock);
    images[*image] = info->samples;
  }
  return r;
}

VKAPI_ATTR void VKAPI_CALL DestroyImage(VkDevice device, VkImage image,
                                        const VkAllocationCallbacks* alloc) {
  {
    std::lock_guard<std::mutex> guard(lock);
    images.erase(image);
  }
  dev.vkDestroyImage(device, image, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateImageView(VkDevice device, const VkImageViewCreateInfo* info,
                                               const VkAllocationCallbacks* alloc,
                                               VkImageView* view) {
  VkResult r = dev.vkCreateImageView(device, info, alloc, view);
  if (r == VK_SUCCESS) {
    std::lock_guard<std::mutex> guard(lock);
    views[*view] = {info->format, info->image};
  }
  return r;
}

VKAPI_ATTR void VKAPI_CALL DestroyImageView(VkDevice device, VkImageView view,
                                            const VkAllocationCallbacks* alloc) {
  {
    std::lock_guard<std::mutex> guard(lock);
    views.erase(view);
    for (auto it = framebuffers.begin(); it != framebuffers.end();) {
      const FbKey& k = it->first;
      if (std::find(k.views, k.views + k.count, view) != k.views + k.count) {
        dev.vkDestroyFramebuffer(device, it->second, nullptr);
        it = framebuffers.erase(it);
      } else {
        ++it;
      }
    }
  }
  dev.vkDestroyImageView(device, view, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache,
                                                       uint32_t count,
                                                       const VkGraphicsPipelineCreateInfo* infos,
                                                       const VkAllocationCallbacks* alloc,
                                                       VkPipeline* pipelines) {
  std::vector<VkGraphicsPipelineCreateInfo> copy(infos, infos + count);
  // Links taken out of a chain for the duration of the call.
  std::vector<std::pair<VkBaseOutStructure*, const void*>> unlinked;
  for (auto& ci : copy) {
    if (ci.renderPass) continue;
    const VkPipelineRenderingCreateInfo* rendering = nullptr;
    for (auto* p = static_cast<const VkBaseInStructure*>(ci.pNext); p; p = p->pNext)
      if (p->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO)
        rendering = reinterpret_cast<const VkPipelineRenderingCreateInfo*>(p);

    PassKey key;
    memset(&key, 0, sizeof(key));
    key.samples = ci.pMultisampleState ? ci.pMultisampleState->rasterizationSamples
                                       : VK_SAMPLE_COUNT_1_BIT;
    auto fill = [](Attachment& a, VkFormat format, VkImageLayout layout) {
      a.format = format;
      a.load = a.stencil_load = VK_ATTACHMENT_LOAD_OP_LOAD;
      a.store = a.stencil_store = VK_ATTACHMENT_STORE_OP_STORE;
      a.layout = layout;
    };
    if (rendering) {
      key.color_count = std::min(rendering->colorAttachmentCount, kMaxColor);
      for (uint32_t i = 0; i < key.color_count; i++)
        if (rendering->pColorAttachmentFormats[i] != VK_FORMAT_UNDEFINED)
          fill(key.color[i], rendering->pColorAttachmentFormats[i],
               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      const VkFormat ds = rendering->depthAttachmentFormat ? rendering->depthAttachmentFormat
                                                           : rendering->stencilAttachmentFormat;
      if (ds != VK_FORMAT_UNDEFINED)
        fill(key.depth, ds, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    }
    // The driver does not know VkPipelineRenderingCreateInfo: drop it.
    if (rendering) {
      if (ci.pNext == rendering) {
        ci.pNext = rendering->pNext;
      } else {
        for (auto* p = static_cast<VkBaseOutStructure*>(const_cast<void*>(ci.pNext)); p;
             p = p->pNext) {
          if (static_cast<const void*>(p->pNext) != rendering) continue;
          unlinked.emplace_back(p, rendering);
          p->pNext = static_cast<VkBaseOutStructure*>(const_cast<void*>(rendering->pNext));
          break;
        }
      }
    }
    std::lock_guard<std::mutex> guard(lock);
    ci.renderPass = get_pass(key);
    ci.subpass = 0;
  }
  VkResult r = dev.vkCreateGraphicsPipelines(device, cache, count, copy.data(), alloc, pipelines);
  for (auto it = unlinked.rbegin(); it != unlinked.rend(); ++it)
    it->first->pNext = static_cast<VkBaseOutStructure*>(const_cast<void*>(it->second));
  return r;
}

VKAPI_ATTR void VKAPI_CALL DestroyDevice(VkDevice device, const VkAllocationCallbacks* alloc) {
  {
    std::lock_guard<std::mutex> guard(lock);
    for (auto& f : framebuffers) dev.vkDestroyFramebuffer(device, f.second, nullptr);
    for (auto& p : passes) dev.vkDestroyRenderPass(device, p.second, nullptr);
    framebuffers.clear();
    passes.clear();
    views.clear();
    images.clear();
  }
  auto destroy = dev.vkDestroyDevice;
  dev = Device{};
  destroy(device, alloc);
}

// ---------------------------------------------------------------- queries

bool driver_has(VkPhysicalDevice phys, const char* name) {
  auto enumerate = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
      real_gipa(g_instance, "vkEnumerateDeviceExtensionProperties"));
  uint32_t n = 0;
  enumerate(phys, nullptr, &n, nullptr);
  std::vector<VkExtensionProperties> list(n);
  enumerate(phys, nullptr, &n, list.data());
  for (uint32_t i = 0; i < n; i++)
    if (!strcmp(list[i].extensionName, name)) return true;
  return false;
}

bool needs_emulation(VkPhysicalDevice phys) {
  if (getenv("DR11_FORCE")) return true;  // for testing on capable drivers
  return !driver_has(phys, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
}

VKAPI_ATTR VkResult VKAPI_CALL EnumerateDeviceExtensionProperties(VkPhysicalDevice phys,
                                                                  const char* layer,
                                                                  uint32_t* count,
                                                                  VkExtensionProperties* props) {
  auto real = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
      real_gipa(g_instance, "vkEnumerateDeviceExtensionProperties"));
  if (layer || !needs_emulation(phys)) return real(phys, layer, count, props);

  uint32_t n = 0;
  VkResult r = real(phys, nullptr, &n, nullptr);
  if (r != VK_SUCCESS) return r;
  std::vector<VkExtensionProperties> list(n);
  r = real(phys, nullptr, &n, list.data());
  if (r != VK_SUCCESS) return r;
  list.resize(n);
  if (!driver_has(phys, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME)) {
    VkExtensionProperties e{};
    strcpy(e.extensionName, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
    e.specVersion = 1;
    list.push_back(e);
  }
  if (!props) {
    *count = uint32_t(list.size());
    return VK_SUCCESS;
  }
  const uint32_t copied = std::min(*count, uint32_t(list.size()));
  std::copy_n(list.begin(), copied, props);
  *count = copied;
  return copied < list.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

void features2(const char* name, VkPhysicalDevice phys, VkPhysicalDeviceFeatures2* features) {
  auto real = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(real_gipa(g_instance, name));
  real(phys, features);
  if (!needs_emulation(phys)) return;
  for (auto* p = static_cast<VkBaseOutStructure*>(features->pNext); p; p = p->pNext)
    if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES)
      reinterpret_cast<VkPhysicalDeviceDynamicRenderingFeatures*>(p)->dynamicRendering = VK_TRUE;
}
VKAPI_ATTR void VKAPI_CALL GetFeatures2(VkPhysicalDevice p, VkPhysicalDeviceFeatures2* f) {
  features2("vkGetPhysicalDeviceFeatures2", p, f);
}
VKAPI_ATTR void VKAPI_CALL GetFeatures2KHR(VkPhysicalDevice p, VkPhysicalDeviceFeatures2* f) {
  features2("vkGetPhysicalDeviceFeatures2KHR", p, f);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo* info,
                                            const VkAllocationCallbacks* alloc, VkDevice* device) {
  auto real = reinterpret_cast<PFN_vkCreateDevice>(real_gipa(g_instance, "vkCreateDevice"));
  const bool emulate = needs_emulation(phys);

  VkDeviceCreateInfo ci = *info;
  std::vector<const char*> exts;
  std::vector<std::pair<VkBaseOutStructure*, VkBaseOutStructure*>> unlinked;
  if (emulate) {
    for (uint32_t i = 0; i < info->enabledExtensionCount; i++)
      if (strcmp(info->ppEnabledExtensionNames[i], VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME))
        exts.push_back(info->ppEnabledExtensionNames[i]);
    for (const char* need : {VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME,
                             VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME}) {
      bool present = std::any_of(exts.begin(), exts.end(),
                                 [&](const char* e) { return !strcmp(e, need); });
      if (!present && driver_has(phys, need)) exts.push_back(need);
    }
    ci.enabledExtensionCount = uint32_t(exts.size());
    ci.ppEnabledExtensionNames = exts.data();

    // Take the dynamic rendering feature structure out of the chain for the
    // duration of the call.
    auto* prev = reinterpret_cast<VkBaseOutStructure*>(&ci);
    while (prev->pNext) {
      VkBaseOutStructure* next = prev->pNext;
      if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES) {
        unlinked.emplace_back(prev, next);
        prev->pNext = next->pNext;
      } else {
        prev = next;
      }
    }
  }

  VkResult r = real(phys, &ci, alloc, device);
  for (auto it = unlinked.rbegin(); it != unlinked.rend(); ++it) it->first->pNext = it->second;
  if (r != VK_SUCCESS) {
    LOG("vkCreateDevice failed: %d", r);
    return r;
  }

  dev = Device{};
  dev.handle = *device;
  dev.emulate = emulate;
#define FN(n) dev.n = reinterpret_cast<PFN_##n>(real_gdpa(*device, #n))
  FN(vkDestroyDevice);
  FN(vkCreateImage);
  FN(vkDestroyImage);
  FN(vkCreateImageView);
  FN(vkDestroyImageView);
  FN(vkCreateGraphicsPipelines);
  FN(vkCreateRenderPass2KHR);
  FN(vkDestroyRenderPass);
  FN(vkCreateFramebuffer);
  FN(vkDestroyFramebuffer);
  FN(vkCmdBeginRenderPass);
  FN(vkCmdEndRenderPass);
#undef FN
  if (!dev.vkCreateRenderPass2KHR)
    dev.vkCreateRenderPass2KHR = reinterpret_cast<PFN_vkCreateRenderPass2KHR>(
        real_gdpa(*device, "vkCreateRenderPass2"));
  if (emulate && !dev.vkCreateRenderPass2KHR) {
    LOG("driver has no create_renderpass2; cannot emulate");
    dev.vkDestroyDevice(*device, alloc);
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  LOG("device created, dynamic rendering %s", emulate ? "emulated" : "native");
  return r;
}

// ---------------------------------------------------------------- dispatch

#define IS(n) (!strcmp(name, n))

// Device-level replacements; null when `name` is not intercepted.
PFN_vkVoidFunction device_hook(const char* name) {
#define HOOK(n, f) \
  if (IS(n)) return reinterpret_cast<PFN_vkVoidFunction>(&f)
  HOOK("vkDestroyDevice", DestroyDevice);
  if (!dev.emulate) return nullptr;
  HOOK("vkCmdBeginRendering", CmdBeginRendering);
  HOOK("vkCmdBeginRenderingKHR", CmdBeginRendering);
  HOOK("vkCmdEndRendering", CmdEndRendering);
  HOOK("vkCmdEndRenderingKHR", CmdEndRendering);
  HOOK("vkCreateImage", CreateImage);
  HOOK("vkDestroyImage", DestroyImage);
  HOOK("vkCreateImageView", CreateImageView);
  HOOK("vkDestroyImageView", DestroyImageView);
  HOOK("vkCreateGraphicsPipelines", CreateGraphicsPipelines);
  return nullptr;
}

bool load_real() {
  static const bool ok = [] {
    void* h = dlopen(REAL_LOADER, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
      LOG("cannot open %s: %s", REAL_LOADER, dlerror());
      return false;
    }
    real_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(h, "vkGetInstanceProcAddr"));
    real_gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(dlsym(h, "vkGetDeviceProcAddr"));
    return real_gipa && real_gdpa;
  }();
  return ok;
}

}  // namespace

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device,
                                                                    const char* name) {
  if (!load_real() || !name) return nullptr;
  if (IS("vkGetDeviceProcAddr"))
    return reinterpret_cast<PFN_vkVoidFunction>(&vkGetDeviceProcAddr);
  if (device == dev.handle)
    if (auto hook = device_hook(name)) return hook;
  return real_gdpa(device, name);
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance,
                                                                      const char* name) {
  if (!load_real() || !name) return nullptr;
  if (instance) {
    std::lock_guard<std::mutex> guard(g_instance_lock);
    if (std::find(g_instances.begin(), g_instances.end(), instance) == g_instances.end())
      g_instances.push_back(instance);
    g_instance = instance;
  }
  if (IS("vkGetInstanceProcAddr"))
    return reinterpret_cast<PFN_vkVoidFunction>(&vkGetInstanceProcAddr);
  auto real = real_gipa(instance, name);
  if (instance) {
    if (IS("vkGetDeviceProcAddr"))
      return reinterpret_cast<PFN_vkVoidFunction>(&vkGetDeviceProcAddr);
    HOOK("vkCreateDevice", CreateDevice);
    HOOK("vkEnumerateDeviceExtensionProperties", EnumerateDeviceExtensionProperties);
    if (real) {
      HOOK("vkGetPhysicalDeviceFeatures2", GetFeatures2);
      HOOK("vkGetPhysicalDeviceFeatures2KHR", GetFeatures2KHR);
    }
    if (auto hook = device_hook(name)) return hook;
  }
  return real;
}

// The app's proxy resolves this one with dlsym on the "loader".
EXPORT VKAPI_ATTR void VKAPI_CALL vkDestroyInstance(VkInstance instance,
                                                    const VkAllocationCallbacks* alloc) {
  if (!load_real() || !instance) return;
  auto real = reinterpret_cast<PFN_vkDestroyInstance>(real_gipa(instance, "vkDestroyInstance"));
  if (real) real(instance, alloc);
  std::lock_guard<std::mutex> guard(g_instance_lock);
  g_instances.erase(std::remove(g_instances.begin(), g_instances.end(), instance),
                    g_instances.end());
  g_instance = g_instances.empty() ? VkInstance(VK_NULL_HANDLE) : g_instances.back();
}
