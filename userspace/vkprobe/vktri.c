/*
 * vktri — first 3D test for the PascalPost NVK native path.  SPDX-License-Identifier: MIT
 *
 * Usage: vktri <libvulkan_nouveau.dylib> <shader-dir> [out.ppm]
 *   clear     render pass that only clears a 64x64 RGBA8 image, read back
 *   triangle  same pass plus one draw (tri.vert/tri.frag), read back
 * VKTRI_LINEAR=1 renders to a linear (pitch, PTE kind 0) image instead of an optimal one.
 * Pixels are compared with CPU expectations; the triangle image is written as PPM.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef VkResult (VKAPI_PTR *PFN_negotiate)(uint32_t *);
typedef PFN_vkVoidFunction (VKAPI_PTR *PFN_icdGIPA)(VkInstance, const char *);

#define W 64
#define H 64
static PFN_icdGIPA gipa;
static VkInstance inst;
static VkPhysicalDevice pd;
static VkDevice dev;
static VkQueue queue;
static VkPhysicalDeviceMemoryProperties memprops;
static const char *shader_dir;

#define FN(n) static PFN_##n n
FN(vkCreateInstance); FN(vkEnumeratePhysicalDevices); FN(vkCreateDevice); FN(vkGetDeviceQueue);
FN(vkGetPhysicalDeviceMemoryProperties); FN(vkGetPhysicalDeviceProperties);
FN(vkGetPhysicalDeviceQueueFamilyProperties);
FN(vkCreateBuffer); FN(vkGetBufferMemoryRequirements); FN(vkAllocateMemory); FN(vkBindBufferMemory);
FN(vkMapMemory); FN(vkCreateImage); FN(vkGetImageMemoryRequirements); FN(vkBindImageMemory);
FN(vkCreateImageView); FN(vkCreateRenderPass); FN(vkCreateFramebuffer); FN(vkCreateShaderModule);
FN(vkCreatePipelineLayout); FN(vkCreateGraphicsPipelines); FN(vkCreateCommandPool);
FN(vkAllocateCommandBuffers); FN(vkBeginCommandBuffer); FN(vkEndCommandBuffer);
FN(vkCmdBeginRenderPass); FN(vkCmdEndRenderPass); FN(vkCmdBindPipeline); FN(vkCmdDraw);
FN(vkCmdCopyImageToBuffer); FN(vkCmdPipelineBarrier); FN(vkCreateFence); FN(vkQueueSubmit);
FN(vkWaitForFences); FN(vkDeviceWaitIdle); FN(vkDestroyDevice); FN(vkDestroyInstance);
FN(vkDestroyPipeline); FN(vkDestroyPipelineLayout); FN(vkDestroyShaderModule);

#define CK(x) do { VkResult _r = (x); if (_r != VK_SUCCESS) { \
   printf("     FAIL %s -> %d\n", #x, _r); return _r; } } while (0)

static uint32_t
mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
   for (uint32_t i = 0; i < memprops.memoryTypeCount; i++)
      if ((bits & (1u << i)) && (memprops.memoryTypes[i].propertyFlags & want) == want)
         return i;
   return UINT32_MAX;
}

static VkResult
load_module(const char *name, VkShaderModule *sm)
{
   char path[1024];
   snprintf(path, sizeof(path), "%s/%s", shader_dir, name);
   FILE *f = fopen(path, "rb");
   if (!f) { perror(path); return VK_ERROR_INITIALIZATION_FAILED; }
   fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
   uint32_t *code = malloc(sz);
   size_t got = code ? fread(code, 1, sz, f) : 0;
   fclose(f);
   if (got != (size_t)sz) { free(code); return VK_ERROR_INITIALIZATION_FAILED; }
   const VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, (size_t)sz, code };
   VkResult r = vkCreateShaderModule(dev, &ci, NULL, sm);
   free(code);
   return r;
}

static VkImage img;
static VkImageView view;
static VkRenderPass rp;
static VkFramebuffer fb;
static VkPipeline pipe;
static VkPipelineLayout pl;
static VkShaderModule vs, fs;
static VkBuffer rb;
static uint8_t *rbp;
static VkCommandPool pool;

static VkResult
setup(void)
{
   const VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
      .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = { W, H, 1 }, .mipLevels = 1, .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = getenv("VKTRI_LINEAR") ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
   CK(vkCreateImage(dev, &ici, NULL, &img));
   VkMemoryRequirements mr; vkGetImageMemoryRequirements(dev, img, &mr);
   uint32_t mt = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   if (mt == UINT32_MAX) mt = mem_type(mr.memoryTypeBits, 0);
   VkDeviceMemory im;
   const VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mt };
   CK(vkAllocateMemory(dev, &mai, NULL, &im));
   CK(vkBindImageMemory(dev, img, im, 0));
   printf("image: %llu B, memory type %u\n", (unsigned long long)mr.size, mt);
   const VkImageViewCreateInfo vci = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img,
      .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
      .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
   CK(vkCreateImageView(dev, &vci, NULL, &view));

   const VkAttachmentDescription ad = { 0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT,
      VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL };
   const VkAttachmentReference ar = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
   const VkSubpassDescription sd = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                     .colorAttachmentCount = 1, .pColorAttachments = &ar };
   const VkSubpassDependency dep = { 0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
      VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0 };
   const VkRenderPassCreateInfo rpci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &ad, .subpassCount = 1, .pSubpasses = &sd,
      .dependencyCount = 1, .pDependencies = &dep };
   CK(vkCreateRenderPass(dev, &rpci, NULL, &rp));
   const VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = rp,
      .attachmentCount = 1, .pAttachments = &view, .width = W, .height = H, .layers = 1 };
   CK(vkCreateFramebuffer(dev, &fci, NULL, &fb));

   CK(load_module("tri.vert.spv", &vs));
   CK(load_module("tri.frag.spv", &fs));
   const VkPipelineShaderStageCreateInfo st[2] = {
      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", NULL },
      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL } };
   const VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
   const VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE };
   const VkViewport vp = { 0, 0, W, H, 0, 1 };
   const VkRect2D sc = { { 0, 0 }, { W, H } };
   const VkPipelineViewportStateCreateInfo vps = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      NULL, 0, 1, &vp, 1, &sc };
   const VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
      .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
   const VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
   const VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xf };
   const VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &cba };
   const VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
   CK(vkCreatePipelineLayout(dev, &plci, NULL, &pl));
   const VkGraphicsPipelineCreateInfo gp = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
      .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms,
      .pColorBlendState = &cb, .layout = pl, .renderPass = rp, .subpass = 0 };
   CK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &pipe));

   const VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = W * H * 4,
                                    .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
   CK(vkCreateBuffer(dev, &bci, NULL, &rb));
   vkGetBufferMemoryRequirements(dev, rb, &mr);
   mt = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   VkDeviceMemory bm;
   const VkMemoryAllocateInfo bai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mt };
   CK(vkAllocateMemory(dev, &bai, NULL, &bm));
   CK(vkBindBufferMemory(dev, rb, bm, 0));
   CK(vkMapMemory(dev, bm, 0, W * H * 4, 0, (void **)&rbp));
   const VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, 0 };
   CK(vkCreateCommandPool(dev, &cpi, NULL, &pool));
   return VK_SUCCESS;
}

static VkResult
render(int draw, const float clear[4])
{
   memset(rbp, 0xcd, W * H * 4);
   VkCommandBuffer cmd;
   const VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
                                            VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
   CK(vkAllocateCommandBuffers(dev, &ai, &cmd));
   const VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
   CK(vkBeginCommandBuffer(cmd, &bi));
   VkClearValue cv; memcpy(cv.color.float32, clear, sizeof(cv.color.float32));
   const VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp, fb,
                                       { { 0, 0 }, { W, H } }, 1, &cv };
   vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
   if (draw) {
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
      vkCmdDraw(cmd, 3, 1, 0, 0);
   }
   vkCmdEndRenderPass(cmd);
   const VkBufferImageCopy reg = { 0, 0, 0, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { 0, 0, 0 }, { W, H, 1 } };
   vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &reg);
   const VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT };
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
   CK(vkEndCommandBuffer(cmd));
   const VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
   VkFence fence; CK(vkCreateFence(dev, &fci, NULL, &fence));
   const VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd };
   CK(vkQueueSubmit(queue, 1, &si, fence));
   CK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 10000000000ull));
   return VK_SUCCESS;
}

static int
near(const uint8_t *p, const uint8_t *e)
{
   for (int c = 0; c < 4; c++) if (abs((int)p[c] - (int)e[c]) > 1) return 0;
   return 1;
}

int
main(int argc, char **argv)
{
   if (argc < 3) { fprintf(stderr, "usage: %s icd.dylib shader-dir [out.ppm]\n", argv[0]); return 64; }
   shader_dir = argv[2];
   void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!lib) { printf("dlopen: %s\n", dlerror()); return 1; }
   PFN_negotiate neg = (PFN_negotiate)dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
   gipa = (PFN_icdGIPA)dlsym(lib, "vk_icdGetInstanceProcAddr");
   uint32_t ver = 5; neg(&ver);
   vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   const VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vktri", 0, NULL, 0, VK_API_VERSION_1_3 };
   const VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL };
   if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS) { printf("FAIL vkCreateInstance\n"); return 1; }
#define G(n) n = (PFN_##n)gipa(inst, #n)
   G(vkEnumeratePhysicalDevices); G(vkCreateDevice); G(vkGetDeviceQueue); G(vkGetPhysicalDeviceMemoryProperties);
   G(vkGetPhysicalDeviceProperties); G(vkGetPhysicalDeviceQueueFamilyProperties);
   G(vkCreateBuffer); G(vkGetBufferMemoryRequirements); G(vkAllocateMemory); G(vkBindBufferMemory);
   G(vkMapMemory); G(vkCreateImage); G(vkGetImageMemoryRequirements); G(vkBindImageMemory);
   G(vkCreateImageView); G(vkCreateRenderPass); G(vkCreateFramebuffer); G(vkCreateShaderModule);
   G(vkCreatePipelineLayout); G(vkCreateGraphicsPipelines); G(vkCreateCommandPool);
   G(vkAllocateCommandBuffers); G(vkBeginCommandBuffer); G(vkEndCommandBuffer);
   G(vkCmdBeginRenderPass); G(vkCmdEndRenderPass); G(vkCmdBindPipeline); G(vkCmdDraw);
   G(vkCmdCopyImageToBuffer); G(vkCmdPipelineBarrier); G(vkCreateFence); G(vkQueueSubmit);
   G(vkWaitForFences); G(vkDeviceWaitIdle); G(vkDestroyDevice); G(vkDestroyInstance);
   G(vkDestroyPipeline); G(vkDestroyPipelineLayout); G(vkDestroyShaderModule);

   uint32_t n = 1;
   VkResult er = vkEnumeratePhysicalDevices(inst, &n, &pd);
   if ((er != VK_SUCCESS && er != VK_INCOMPLETE) || n == 0) { printf("FAIL no physical device\n"); return 2; }
   VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(pd, &props);
   printf("device: %s\n", props.deviceName);
   VkQueueFamilyProperties qf[8]; uint32_t nq = 8;
   vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
   uint32_t fam = UINT32_MAX;
   for (uint32_t i = 0; i < nq && fam == UINT32_MAX; i++) if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) fam = i;
   if (fam == UINT32_MAX) { printf("FAIL no graphics queue\n"); return 2; }
   vkGetPhysicalDeviceMemoryProperties(pd, &memprops);
   const float prio = 1.0f;
   const VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, fam, 1, &prio };
   const VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                                    .pQueueCreateInfos = &qci };
   if (vkCreateDevice(pd, &dci, NULL, &dev) != VK_SUCCESS) { printf("FAIL vkCreateDevice\n"); return 3; }
   vkGetDeviceQueue(dev, fam, 0, &queue);
   if (setup() != VK_SUCCESS) { printf("FAIL setup\n"); return 3; }

   int fails = 0;
   const float clear[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
   const uint8_t ec[4] = { 0, 0, 255, 255 }, eg[4] = { 0, 255, 0, 255 };
   /* clear */
   int ok = 0;
   if (render(0, clear) == VK_SUCCESS)
      for (int i = 0; i < W * H; i++) ok += near(rbp + 4 * i, ec);
   printf("%s clear     %d/%d pixels = (0,0,255,255); first %02x%02x%02x%02x\n",
          ok == W * H ? "PASS" : "FAIL", ok, W * H, rbp[0], rbp[1], rbp[2], rbp[3]);
   fails += ok != W * H;
   /* triangle */
   int green = 0, blue = 0, other = 0;
   if (render(1, clear) == VK_SUCCESS)
      for (int i = 0; i < W * H; i++) {
         if (near(rbp + 4 * i, eg)) green++; else if (near(rbp + 4 * i, ec)) blue++; else other++;
      }
   const uint8_t *ctr = rbp + 4 * (H / 2 * W + W / 2);
   const int tri_ok = near(ctr, eg) && near(rbp, ec) && near(rbp + 4 * (W * H - 1), ec) &&
                      green >= 400 && green <= 620 && other == 0;
   printf("%s triangle  green %d (expect ~512), clear %d, other %d; centre %02x%02x%02x%02x\n",
          tri_ok ? "PASS" : "FAIL", green, blue, other, ctr[0], ctr[1], ctr[2], ctr[3]);
   fails += !tri_ok;
   if (argc > 3) {
      FILE *f = fopen(argv[3], "wb");
      if (f) {
         fprintf(f, "P6\n%d %d\n255\n", W, H);
         for (int i = 0; i < W * H; i++) fwrite(rbp + 4 * i, 1, 3, f);
         fclose(f);
      }
   }
   vkDeviceWaitIdle(dev);
   /* NVK's pipeline cache asserts that no pipeline outlives the device. */
   vkDestroyPipeline(dev, pipe, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyShaderModule(dev, vs, NULL);
   vkDestroyShaderModule(dev, fs, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(inst, NULL);
   printf("summary: %s\n", fails ? "FAILED" : "PASSED");
   return fails ? 1 : 0;
}
