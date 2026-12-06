/*
 * vkwin — present-path test for NVK on PascalPost (VK_EXT_metal_surface).  SPDX-License-Identifier: MIT
 *
 * Usage: vkwin <libvulkan_nouveau.dylib> <shader-dir> [frames] [out.png]
 * Opens a 512x512 window backed by a CAMetalLayer, creates a Vulkan swapchain on
 * it and renders `frames` frames (default 600): an animated clear colour plus the
 * tri.vert/tri.frag triangle.  The GTX 1050 renders; Mesa's metal WSI copies each
 * frame to a host buffer and the system Metal device blits it to the drawable.
 * After the last frame (fixed blue clear) the window is read back and checked:
 * ~512/4096 green samples (the triangle), the rest blue.  out.png saves the capture.
 * Build: clang -fobjc-arc -O2 -I<mesa>/include vkwin.m -framework Cocoa -framework QuartzCore -o vkwin
 */
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_METAL_EXT
#include <vulkan/vulkan.h>
#import <Cocoa/Cocoa.h>
#import <QuartzCore/CAMetalLayer.h>
#import <ImageIO/ImageIO.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

typedef VkResult (VKAPI_PTR *PFN_negotiate)(uint32_t *);
typedef PFN_vkVoidFunction (VKAPI_PTR *PFN_icdGIPA)(VkInstance, const char *);

#define W 512
#define H 512
#define NFLIGHT 2
#define MAXIMG 8

#define FN(n) static PFN_##n n
FN(vkCreateInstance); FN(vkEnumeratePhysicalDevices); FN(vkCreateDevice); FN(vkGetDeviceQueue);
FN(vkGetPhysicalDeviceProperties); FN(vkGetPhysicalDeviceQueueFamilyProperties);
FN(vkCreateMetalSurfaceEXT); FN(vkGetPhysicalDeviceSurfaceSupportKHR);
FN(vkGetPhysicalDeviceSurfaceCapabilitiesKHR); FN(vkGetPhysicalDeviceSurfaceFormatsKHR);
FN(vkCreateSwapchainKHR); FN(vkGetSwapchainImagesKHR); FN(vkAcquireNextImageKHR); FN(vkQueuePresentKHR);
FN(vkDestroySwapchainKHR); FN(vkDestroySurfaceKHR);
FN(vkCreateImageView); FN(vkCreateRenderPass); FN(vkCreateFramebuffer); FN(vkCreateShaderModule);
FN(vkCreatePipelineLayout); FN(vkCreateGraphicsPipelines); FN(vkCreateCommandPool);
FN(vkAllocateCommandBuffers); FN(vkBeginCommandBuffer); FN(vkEndCommandBuffer); FN(vkResetCommandBuffer);
FN(vkCmdBeginRenderPass); FN(vkCmdEndRenderPass); FN(vkCmdBindPipeline); FN(vkCmdDraw);
FN(vkCreateFence); FN(vkCreateSemaphore); FN(vkQueueSubmit); FN(vkWaitForFences); FN(vkResetFences);
FN(vkDeviceWaitIdle); FN(vkDestroyDevice); FN(vkDestroyInstance); FN(vkDestroyPipeline);
FN(vkDestroyPipelineLayout); FN(vkDestroyShaderModule); FN(vkDestroyFramebuffer); FN(vkDestroyImageView);
FN(vkDestroyRenderPass); FN(vkDestroyFence); FN(vkDestroySemaphore); FN(vkDestroyCommandPool);

#define CK(x) do { VkResult _r = (x); if (_r != VK_SUCCESS) { \
   printf("FAIL %s -> %d\n", #x, _r); exit(3); } } while (0)

static VkDevice dev;

static VkShaderModule
load_module(const char *dir, const char *name)
{
   char path[1024];
   snprintf(path, sizeof(path), "%s/%s", dir, name);
   FILE *f = fopen(path, "rb");
   if (!f) { perror(path); exit(2); }
   fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
   uint32_t *code = malloc(sz);
   if (!code || fread(code, 1, sz, f) != (size_t)sz) { fprintf(stderr, "read %s\n", path); exit(2); }
   fclose(f);
   const VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, (size_t)sz, code };
   VkShaderModule sm;
   CK(vkCreateShaderModule(dev, &ci, NULL, &sm));
   free(code);
   return sm;
}

static double
now_s(void)
{
   struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void
pump_events(void)
{
   NSEvent *e;
   while ((e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:nil
                                     inMode:NSDefaultRunLoopMode dequeue:YES]))
      [NSApp sendEvent:e];
}

int
main(int argc, char **argv)
{
   @autoreleasepool {
   if (argc < 3) { fprintf(stderr, "usage: %s icd.dylib shader-dir [frames] [out.png]\n", argv[0]); return 64; }
   const int frames = argc > 3 ? atoi(argv[3]) : 600;

   /* ---- window + CAMetalLayer ---- */
   [NSApplication sharedApplication];
   [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
   NSWindow *win = [[NSWindow alloc] initWithContentRect:NSMakeRect(200, 200, W, H)
      styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
      backing:NSBackingStoreBuffered defer:NO];
   [win setTitle:@"vkwin — GTX 1050 (NVK) via Metal present"];
   [win setReleasedWhenClosed:NO];
   CAMetalLayer *layer = [CAMetalLayer layer];
   layer.contentsScale = 1.0;
   layer.framebufferOnly = NO;
   NSView *view = [win contentView];
   view.wantsLayer = YES;
   view.layer = layer;
   layer.frame = view.bounds;
   layer.drawableSize = CGSizeMake(W, H);
   [win makeKeyAndOrderFront:nil];
   [NSApp finishLaunching];
   [NSApp activateIgnoringOtherApps:YES];
   pump_events();

   /* ---- instance / device ---- */
   void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!lib) { printf("dlopen: %s\n", dlerror()); return 1; }
   PFN_negotiate neg = (PFN_negotiate)dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
   PFN_icdGIPA gipa = (PFN_icdGIPA)dlsym(lib, "vk_icdGetInstanceProcAddr");
   uint32_t ver = 5; neg(&ver);
   vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   const char *iext[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_METAL_SURFACE_EXTENSION_NAME };
   const VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkwin", 0, NULL, 0, VK_API_VERSION_1_3 };
   const VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 2, iext };
   VkInstance inst;
   CK(vkCreateInstance(&ici, NULL, &inst));
#define G(n) do { n = (PFN_##n)gipa(inst, #n); if (!n) { printf("FAIL missing %s\n", #n); return 1; } } while (0)
   G(vkEnumeratePhysicalDevices); G(vkCreateDevice); G(vkGetDeviceQueue);
   G(vkGetPhysicalDeviceProperties); G(vkGetPhysicalDeviceQueueFamilyProperties);
   G(vkCreateMetalSurfaceEXT); G(vkGetPhysicalDeviceSurfaceSupportKHR);
   G(vkGetPhysicalDeviceSurfaceCapabilitiesKHR); G(vkGetPhysicalDeviceSurfaceFormatsKHR);
   G(vkCreateSwapchainKHR); G(vkGetSwapchainImagesKHR); G(vkAcquireNextImageKHR); G(vkQueuePresentKHR);
   G(vkDestroySwapchainKHR); G(vkDestroySurfaceKHR);
   G(vkCreateImageView); G(vkCreateRenderPass); G(vkCreateFramebuffer); G(vkCreateShaderModule);
   G(vkCreatePipelineLayout); G(vkCreateGraphicsPipelines); G(vkCreateCommandPool);
   G(vkAllocateCommandBuffers); G(vkBeginCommandBuffer); G(vkEndCommandBuffer); G(vkResetCommandBuffer);
   G(vkCmdBeginRenderPass); G(vkCmdEndRenderPass); G(vkCmdBindPipeline); G(vkCmdDraw);
   G(vkCreateFence); G(vkCreateSemaphore); G(vkQueueSubmit); G(vkWaitForFences); G(vkResetFences);
   G(vkDeviceWaitIdle); G(vkDestroyDevice); G(vkDestroyInstance); G(vkDestroyPipeline);
   G(vkDestroyPipelineLayout); G(vkDestroyShaderModule); G(vkDestroyFramebuffer); G(vkDestroyImageView);
   G(vkDestroyRenderPass); G(vkDestroyFence); G(vkDestroySemaphore); G(vkDestroyCommandPool);

   VkPhysicalDevice pd; uint32_t n = 1;
   VkResult er = vkEnumeratePhysicalDevices(inst, &n, &pd);
   if ((er != VK_SUCCESS && er != VK_INCOMPLETE) || !n) { printf("FAIL no physical device\n"); return 2; }
   VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(pd, &props);
   printf("device: %s\n", props.deviceName);

   const VkMetalSurfaceCreateInfoEXT sci = { VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT, NULL, 0,
                                             layer };
   VkSurfaceKHR surf;
   CK(vkCreateMetalSurfaceEXT(inst, &sci, NULL, &surf));

   VkQueueFamilyProperties qf[8]; uint32_t nq = 8;
   vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
   uint32_t fam = UINT32_MAX;
   for (uint32_t i = 0; i < nq && fam == UINT32_MAX; i++) {
      VkBool32 sup = VK_FALSE;
      vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, surf, &sup);
      if ((qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && sup) fam = i;
   }
   if (fam == UINT32_MAX) { printf("FAIL no graphics queue that can present\n"); return 2; }
   const float prio = 1.0f;
   const VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, fam, 1, &prio };
   const char *dext[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
   const VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &qci, .enabledExtensionCount = 1, .ppEnabledExtensionNames = dext };
   CK(vkCreateDevice(pd, &dci, NULL, &dev));
   VkQueue queue; vkGetDeviceQueue(dev, fam, 0, &queue);

   /* ---- swapchain ---- */
   VkSurfaceCapabilitiesKHR caps;
   CK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surf, &caps));
   VkSurfaceFormatKHR fmts[32]; uint32_t nf = 32;
   CK(vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &nf, fmts));
   VkSurfaceFormatKHR fmt = fmts[0];
   for (uint32_t i = 0; i < nf; i++)
      if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) fmt = fmts[i];
   VkExtent2D ext = caps.currentExtent;
   if (ext.width == UINT32_MAX || ext.width == 0 || ext.height == 0) ext = (VkExtent2D){ W, H };
   uint32_t want = caps.minImageCount + 1;
   if (caps.maxImageCount && want > caps.maxImageCount) want = caps.maxImageCount;
   printf("surface: %ux%u, format %d, images %u (min %u)\n", ext.width, ext.height, fmt.format, want,
          caps.minImageCount);
   const VkSwapchainCreateInfoKHR swci = { .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
      .surface = surf, .minImageCount = want, .imageFormat = fmt.format, .imageColorSpace = fmt.colorSpace,
      .imageExtent = ext, .imageArrayLayers = 1, .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
      .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
      .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = VK_PRESENT_MODE_FIFO_KHR,
      .clipped = VK_TRUE };
   VkSwapchainKHR sw;
   CK(vkCreateSwapchainKHR(dev, &swci, NULL, &sw));
   VkImage imgs[MAXIMG]; uint32_t ni = MAXIMG;
   CK(vkGetSwapchainImagesKHR(dev, sw, &ni, imgs));

   const VkAttachmentDescription ad = { 0, fmt.format, VK_SAMPLE_COUNT_1_BIT,
      VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR };
   const VkAttachmentReference ar = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
   const VkSubpassDescription sd = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                     .colorAttachmentCount = 1, .pColorAttachments = &ar };
   const VkSubpassDependency dep = { VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0 };
   const VkRenderPassCreateInfo rpci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &ad, .subpassCount = 1, .pSubpasses = &sd,
      .dependencyCount = 1, .pDependencies = &dep };
   VkRenderPass rp;
   CK(vkCreateRenderPass(dev, &rpci, NULL, &rp));
   VkImageView views[MAXIMG]; VkFramebuffer fbs[MAXIMG];
   for (uint32_t i = 0; i < ni; i++) {
      const VkImageViewCreateInfo vci = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = imgs[i],
         .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt.format,
         .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
      CK(vkCreateImageView(dev, &vci, NULL, &views[i]));
      const VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = rp,
         .attachmentCount = 1, .pAttachments = &views[i], .width = ext.width, .height = ext.height, .layers = 1 };
      CK(vkCreateFramebuffer(dev, &fci, NULL, &fbs[i]));
   }

   /* ---- pipeline (same shaders as vktri) ---- */
   VkShaderModule vs = load_module(argv[2], "tri.vert.spv"), fs = load_module(argv[2], "tri.frag.spv");
   const VkPipelineShaderStageCreateInfo st[2] = {
      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", NULL },
      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL } };
   const VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
   const VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE };
   const VkViewport vp = { 0, 0, (float)ext.width, (float)ext.height, 0, 1 };
   const VkRect2D sc = { { 0, 0 }, ext };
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
   VkPipelineLayout pl; CK(vkCreatePipelineLayout(dev, &plci, NULL, &pl));
   const VkGraphicsPipelineCreateInfo gp = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
      .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms,
      .pColorBlendState = &cb, .layout = pl, .renderPass = rp, .subpass = 0 };
   VkPipeline pipe; CK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &pipe));

   /* ---- per-frame objects ---- */
   const VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
      VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, fam };
   VkCommandPool pool; CK(vkCreateCommandPool(dev, &cpi, NULL, &pool));
   VkCommandBuffer cmds[NFLIGHT];
   const VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
                                             VK_COMMAND_BUFFER_LEVEL_PRIMARY, NFLIGHT };
   CK(vkAllocateCommandBuffers(dev, &cai, cmds));
   VkSemaphore acq[NFLIGHT], done[MAXIMG]; VkFence fence[NFLIGHT];
   const VkSemaphoreCreateInfo semci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
   const VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT };
   for (int i = 0; i < NFLIGHT; i++) {
      CK(vkCreateSemaphore(dev, &semci, NULL, &acq[i]));
      CK(vkCreateFence(dev, &fci, NULL, &fence[i]));
   }
   for (uint32_t i = 0; i < ni; i++) CK(vkCreateSemaphore(dev, &semci, NULL, &done[i]));

   /* ---- render loop ---- */
   double t0 = now_s(), tlast = t0;
   int presented = 0, fails = 0;
   for (int f = 0; f < frames && [win isVisible]; f++) {
      const int s = f % NFLIGHT;
      CK(vkWaitForFences(dev, 1, &fence[s], VK_TRUE, 10000000000ull));
      uint32_t idx;
      VkResult ar2 = vkAcquireNextImageKHR(dev, sw, 10000000000ull, acq[s], VK_NULL_HANDLE, &idx);
      if (ar2 != VK_SUCCESS && ar2 != VK_SUBOPTIMAL_KHR) { printf("FAIL acquire -> %d\n", ar2); fails++; break; }
      CK(vkResetFences(dev, 1, &fence[s]));

      /* last frame uses a fixed colour so the capture can be checked */
      const float ph = f * 0.03f;
      VkClearValue cv = { .color.float32 = { 0.5f + 0.5f * sinf(ph), 0.2f, 0.5f + 0.5f * cosf(ph), 1.0f } };
      if (f == frames - 1) cv = (VkClearValue){ .color.float32 = { 0.0f, 0.0f, 1.0f, 1.0f } };

      VkCommandBuffer cmd = cmds[s];
      CK(vkResetCommandBuffer(cmd, 0));
      const VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                            VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
      CK(vkBeginCommandBuffer(cmd, &bi));
      const VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp, fbs[idx],
                                          { { 0, 0 }, ext }, 1, &cv };
      vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
      vkCmdDraw(cmd, 3, 1, 0, 0);
      vkCmdEndRenderPass(cmd);
      CK(vkEndCommandBuffer(cmd));
      const VkPipelineStageFlags ws = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
      const VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1,
         .pWaitSemaphores = &acq[s], .pWaitDstStageMask = &ws, .commandBufferCount = 1,
         .pCommandBuffers = &cmd, .signalSemaphoreCount = 1, .pSignalSemaphores = &done[idx] };
      CK(vkQueueSubmit(queue, 1, &si, fence[s]));
      const VkPresentInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1,
         .pWaitSemaphores = &done[idx], .swapchainCount = 1, .pSwapchains = &sw, .pImageIndices = &idx };
      VkResult pr = vkQueuePresentKHR(queue, &pi);
      if (pr != VK_SUCCESS && pr != VK_SUBOPTIMAL_KHR) { printf("FAIL present -> %d\n", pr); fails++; break; }
      presented++;
      pump_events();
      const double t = now_s();
      if (t - tlast >= 2.0) {
         printf("  %d frames, %.1f fps\n", presented, presented / (t - t0));
         fflush(stdout);
         tlast = t;
      }
   }
   CK(vkDeviceWaitIdle(dev));
   const double dt = now_s() - t0;
   printf("%s present  %d/%d frames in %.2f s (%.1f fps)\n", presented == frames && !fails ? "PASS" : "FAIL",
          presented, frames, dt, presented / dt);
   fails += presented != frames;

   /* let the compositor show the last frame, then optionally capture the window */
   for (int i = 0; i < 30; i++) { pump_events(); usleep(10000); }
   /* Read back our own window (no Screen Recording permission needed for the
    * calling process's windows).  CGWindowListCreateImage is obsoleted in the
    * macOS 15 SDK but still exported, so resolve it at run time. */
   {
      typedef CGImageRef (*PFN_cgwlci)(CGRect, uint32_t, uint32_t, uint32_t);
      PFN_cgwlci cgwlci = (PFN_cgwlci)dlsym(RTLD_DEFAULT, "CGWindowListCreateImage");
      CGImageRef cap = cgwlci ? cgwlci(CGRectNull, 1u << 3 /* IncludingWindow */,
                                       (uint32_t)[win windowNumber], 1u << 0 /* BoundsIgnoreFraming */) : NULL;
      if (!cap) {
         printf("SKIP capture   window image unavailable\n");
      } else {
         const size_t cw = CGImageGetWidth(cap), ch = CGImageGetHeight(cap);
         uint8_t *px = calloc(cw * ch, 4);
         CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
         CGContextRef ctx = CGBitmapContextCreate(px, cw, ch, 8, cw * 4, cs,
                                                  kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
         CGContextDrawImage(ctx, CGRectMake(0, 0, cw, ch), cap);
         /* content view = bottom W*scale x H*scale of the window image (top row first in px) */
         const double scale = (double)cw / W;
         const size_t top = ch - (size_t)(H * scale);
         int green = 0, blue = 0, other = 0;
         for (int y = 0; y < 64; y++)
            for (int x = 0; x < 64; x++) {
               const size_t sx = (size_t)((x * 8 + 4) * scale), sy = top + (size_t)((y * 8 + 4) * scale);
               const uint8_t *p = px + 4 * (sy * cw + sx);
               /* compositor colour management shifts pure sRGB primaries a little */
               if (p[1] > 200 && p[1] > p[0] + 100 && p[2] < 80) green++;
               else if (p[2] > 200 && p[2] > p[0] + 100 && p[1] < 80) blue++;
               else other++;
            }
         const uint8_t *c = px + 4 * ((top + (size_t)(H / 2 * scale)) * cw + (size_t)(W / 2 * scale));
         const int ok = green >= 400 && green <= 620 && blue >= 3300 && other <= 64;
         printf("%s capture   %zux%zu window, 64x64 samples: green %d, blue %d, other %d; centre %02x%02x%02x\n",
                ok ? "PASS" : "FAIL", cw, ch, green, blue, other, c[0], c[1], c[2]);
         fails += !ok;
         if (argc > 4) {
            CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)argv[4], strlen(argv[4]), false);
            CGImageDestinationRef d = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL);
            if (d) { CGImageDestinationAddImage(d, cap, NULL); CGImageDestinationFinalize(d); CFRelease(d); }
            CFRelease(url);
         }
         CGContextRelease(ctx); CGColorSpaceRelease(cs); free(px); CGImageRelease(cap);
      }
   }

   for (int i = 0; i < NFLIGHT; i++) { vkDestroySemaphore(dev, acq[i], NULL); vkDestroyFence(dev, fence[i], NULL); }
   for (uint32_t i = 0; i < ni; i++) {
      vkDestroySemaphore(dev, done[i], NULL);
      vkDestroyFramebuffer(dev, fbs[i], NULL);
      vkDestroyImageView(dev, views[i], NULL);
   }
   vkDestroyCommandPool(dev, pool, NULL);
   vkDestroyPipeline(dev, pipe, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyShaderModule(dev, vs, NULL);
   vkDestroyShaderModule(dev, fs, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   vkDestroySwapchainKHR(dev, sw, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroySurfaceKHR(inst, surf, NULL);
   vkDestroyInstance(inst, NULL);
   [win close];
   printf("summary: %s\n", fails ? "FAILED" : "PASSED");
   return fails ? 1 : 0;
   }
}
