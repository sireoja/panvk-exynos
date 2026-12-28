// Draws through libdr11 the way the game does (dynamic rendering, 4x MSAA colour
// and depth-stencil with resolves, a gap in the colour attachments) and reads
// the result back. Run with DR11_FORCE=1 and the validation layer.
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "vert.h"
#include "frag.h"
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define OK(x) CHECK((x) == VK_SUCCESS)

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkDevice device;
static VkPhysicalDevice phys;
#define I(n) auto n = (PFN_##n)gipa(inst, #n); CHECK(n)
static PFN_vkGetDeviceProcAddr gdpa;
#define D(n) auto n = (PFN_##n)gdpa(device, #n); CHECK(n)

static uint32_t memtype(uint32_t bits, VkMemoryPropertyFlags want) {
  I(vkGetPhysicalDeviceMemoryProperties);
  VkPhysicalDeviceMemoryProperties p; vkGetPhysicalDeviceMemoryProperties(phys, &p);
  for (uint32_t i = 0; i < p.memoryTypeCount; i++)
    if ((bits & (1u << i)) && (p.memoryTypes[i].propertyFlags & want) == want) return i;
  CHECK(0); return 0;
}

struct Img { VkImage image; VkImageView view; };
static Img make(VkFormat f, VkSampleCountFlagBits s, VkImageUsageFlags usage, VkImageAspectFlags aspect) {
  D(vkCreateImage); D(vkGetImageMemoryRequirements); D(vkAllocateMemory); D(vkBindImageMemory); D(vkCreateImageView);
  Img r;
  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = VK_IMAGE_TYPE_2D; ci.format = f; ci.extent = {64, 64, 1}; ci.mipLevels = 1;
  ci.arrayLayers = 1; ci.samples = s; ci.usage = usage;
  OK(vkCreateImage(device, &ci, nullptr, &r.image));
  VkMemoryRequirements m; vkGetImageMemoryRequirements(device, r.image, &m);
  VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, m.size, memtype(m.memoryTypeBits, 0)};
  VkDeviceMemory mem; OK(vkAllocateMemory(device, &a, nullptr, &mem)); OK(vkBindImageMemory(device, r.image, mem, 0));
  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = r.image; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = f;
  vi.subresourceRange = {aspect, 0, 1, 0, 1};
  OK(vkCreateImageView(device, &vi, nullptr, &r.view));
  return r;
}

int main() {
  void* lib = dlopen("./libdr11.so", RTLD_NOW); CHECK(lib);
  gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr"); CHECK(gipa);
  auto vkCreateInstance = (PFN_vkCreateInstance)gipa(nullptr, "vkCreateInstance");
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = VK_API_VERSION_1_1;
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &app;
  OK(vkCreateInstance(&ici, nullptr, &inst));
  I(vkEnumeratePhysicalDevices); I(vkEnumerateDeviceExtensionProperties); I(vkGetPhysicalDeviceFeatures2); I(vkCreateDevice);
  uint32_t n = 1; vkEnumeratePhysicalDevices(inst, &n, &phys); CHECK(n == 1);
  uint32_t ne = 0; OK(vkEnumerateDeviceExtensionProperties(phys, nullptr, &ne, nullptr));
  std::vector<VkExtensionProperties> ex(ne); OK(vkEnumerateDeviceExtensionProperties(phys, nullptr, &ne, ex.data()));
  int found = 0; for (auto& e : ex) found += !strcmp(e.extensionName, "VK_KHR_dynamic_rendering"); CHECK(found == 1);
  VkPhysicalDeviceDynamicRenderingFeatures dr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
  VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &dr};
  vkGetPhysicalDeviceFeatures2(phys, &f2); CHECK(dr.dynamicRendering);
  f2.features = {};
  float prio = 1; VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &prio};
  const char* names[] = {"VK_KHR_dynamic_rendering", "VK_KHR_depth_stencil_resolve", "VK_KHR_create_renderpass2"};
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2};
  dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &q; dci.enabledExtensionCount = 3; dci.ppEnabledExtensionNames = names;
  OK(vkCreateDevice(phys, &dci, nullptr, &device));
  CHECK(f2.pNext == &dr);  // chain restored
  gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
  D(vkGetDeviceQueue); D(vkCreateShaderModule); D(vkCreatePipelineLayout); D(vkCreateGraphicsPipelines);
  D(vkCreateCommandPool); D(vkAllocateCommandBuffers); D(vkBeginCommandBuffer); D(vkEndCommandBuffer);
  D(vkCmdPipelineBarrier); D(vkCmdBeginRenderingKHR); D(vkCmdEndRenderingKHR); D(vkCmdBindPipeline); D(vkCmdDraw);
  D(vkCmdCopyImageToBuffer); D(vkQueueSubmit); D(vkQueueWaitIdle); D(vkCreateBuffer); D(vkGetBufferMemoryRequirements);
  D(vkAllocateMemory); D(vkBindBufferMemory); D(vkMapMemory); D(vkDestroyImageView); D(vkDestroyDevice);

  const auto s4 = VK_SAMPLE_COUNT_4_BIT, s1 = VK_SAMPLE_COUNT_1_BIT;
  const VkFormat cf = VK_FORMAT_R8G8B8A8_UNORM, df = VK_FORMAT_D32_SFLOAT_S8_UINT;
  const VkImageAspectFlags ds = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
  Img msaa = make(cf, s4, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
  Img out = make(cf, s1, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
  Img depth = make(df, s4, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, ds);
  Img dres = make(df, s1, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, ds);

  VkShaderModuleCreateInfo vm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(vert_spv), vert_spv};
  VkShaderModuleCreateInfo fm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(frag_spv), frag_spv};
  VkShaderModule vs, fs; OK(vkCreateShaderModule(device, &vm, nullptr, &vs)); OK(vkCreateShaderModule(device, &fm, nullptr, &fs));
  VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO}; VkPipelineLayout layout;
  OK(vkCreatePipelineLayout(device, &li, nullptr, &layout));
  VkPipelineShaderStageCreateInfo st[2] = {
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main"},
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main"}};
  VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
  VkViewport vp{0, 0, 64, 64, 0, 1}; VkRect2D sc{{0, 0}, {64, 64}};
  VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, &vp, 1, &sc};
  VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO}; rs.lineWidth = 1;
  VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, nullptr, 0, s4};
  VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
  dss.depthTestEnable = dss.depthWriteEnable = 1; dss.depthCompareOp = VK_COMPARE_OP_ALWAYS;
  VkPipelineColorBlendAttachmentState ba[2] = {}; ba[1].colorWriteMask = 0xf;
  VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO}; cb.attachmentCount = 2; cb.pAttachments = ba;
  VkFormat formats[2] = {VK_FORMAT_UNDEFINED, cf};
  VkPipelineRenderingCreateInfo pr{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr, 0, 2, formats, df, df};
  // independentBlend is not enabled: both blend states must be identical.
  ba[0] = ba[1];
  VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pr};
  gp.stageCount = 2; gp.pStages = st; gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia; gp.pViewportState = &vps;
  gp.pRasterizationState = &rs; gp.pMultisampleState = &ms; gp.pDepthStencilState = &dss; gp.pColorBlendState = &cb; gp.layout = layout;
  VkPipeline pipe; OK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gp, nullptr, &pipe));

  VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; bi.size = 64 * 64 * 4; bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  VkBuffer buf; OK(vkCreateBuffer(device, &bi, nullptr, &buf));
  VkMemoryRequirements m; vkGetBufferMemoryRequirements(device, buf, &m);
  VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, m.size,
    memtype(m.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
  VkDeviceMemory mem; OK(vkAllocateMemory(device, &ma, nullptr, &mem)); OK(vkBindBufferMemory(device, buf, mem, 0));

  VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; VkCommandPool pool; OK(vkCreateCommandPool(device, &pi, nullptr, &pool));
  VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
  VkCommandBuffer cmd; OK(vkAllocateCommandBuffers(device, &ai, &cmd));
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; OK(vkBeginCommandBuffer(cmd, &begin));
  auto barrier = [&](VkImage img, VkImageAspectFlags asp, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from; b.newLayout = to; b.image = img; b.subresourceRange = {asp, 0, 1, 0, 1};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
  };
  const auto CL = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, DL = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
  barrier(msaa.image, 1, VK_IMAGE_LAYOUT_UNDEFINED, CL); barrier(out.image, 1, VK_IMAGE_LAYOUT_UNDEFINED, CL);
  barrier(depth.image, ds, VK_IMAGE_LAYOUT_UNDEFINED, DL); barrier(dres.image, ds, VK_IMAGE_LAYOUT_UNDEFINED, DL);

  VkRenderingAttachmentInfo ca[2] = {{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}};
  ca[1].imageView = msaa.view; ca[1].imageLayout = CL; ca[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  ca[1].clearValue.color = {{1, 0, 0, 1}};
  VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
  da.imageView = depth.view; da.imageLayout = DL; da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  da.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT; da.resolveImageView = dres.view; da.resolveImageLayout = DL;
  VkRenderingAttachmentInfo sa = da;
  VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
  ri.renderArea = sc; ri.layerCount = 1; ri.colorAttachmentCount = 2; ri.pColorAttachments = ca;
  ri.pDepthAttachment = &da; ri.pStencilAttachment = &sa;
  // pass 1: clear to red, keep the samples
  vkCmdBeginRenderingKHR(cmd, &ri); vkCmdEndRenderingKHR(cmd);
  // pass 2: load, draw green over everything, resolve
  ca[1].loadOp = da.loadOp = sa.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  ca[1].resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT; ca[1].resolveImageView = out.view; ca[1].resolveImageLayout = CL;
  barrier(msaa.image, 1, CL, CL);
  vkCmdBeginRenderingKHR(cmd, &ri); vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe); vkCmdDraw(cmd, 3, 1, 0, 0); vkCmdEndRenderingKHR(cmd);
  barrier(out.image, 1, CL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
  VkBufferImageCopy copy{}; copy.imageSubresource = {1, 0, 0, 1}; copy.imageExtent = {64, 64, 1};
  vkCmdCopyImageToBuffer(cmd, out.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &copy);
  OK(vkEndCommandBuffer(cmd));
  VkQueue queue; vkGetDeviceQueue(device, 0, 0, &queue);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
  OK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE)); OK(vkQueueWaitIdle(queue));
  unsigned char* px; OK(vkMapMemory(device, mem, 0, VK_WHOLE_SIZE, 0, (void**)&px));
  const unsigned char* c = px + (32 * 64 + 32) * 4;
  printf("centre pixel %d %d %d %d\n", c[0], c[1], c[2], c[3]);
  CHECK(c[0] == 0 && c[1] == 255 && c[2] == 0 && c[3] == 255);
  vkDestroyImageView(device, out.view, nullptr);  // drops its framebuffer
  vkDestroyDevice(device, nullptr);
  printf("PASS\n");
}
