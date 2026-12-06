/*
 * vkcompute — end-to-end compute dispatch through an ICD loaded directly.
 * SPDX-License-Identifier: MIT
 *
 * Usage: vkcompute libvulkan_nouveau.dylib shader.spv [submits]
 * Shader contract (double_gid.spv): push constant { uint* out } (BDA);
 * out[gid.x] = gid.x * 2, local size 64.
 *
 * The XNU backend submits this dispatch through the constrained PascalPost
 * transport.  The program reports the GPU writeback so the result is not
 * confused with device creation or a host-only mock.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef VkResult (VKAPI_PTR *PFN_negotiate)(uint32_t *);
typedef PFN_vkVoidFunction (VKAPI_PTR *PFN_icdGIPA)(VkInstance, const char *);
#define CK(x) do { VkResult _r = (x); if (_r != VK_SUCCESS) { printf("FAIL %s -> %d\n", #x, _r); return 1; } \
                   else printf("ok   %s\n", #x); } while (0)

int
main(int argc, char **argv)
{
   if (argc < 3 || argc > 4) {
      fprintf(stderr, "usage: %s icd.dylib shader.spv [submits]\n", argv[0]);
      return 64;
   }
   char *endp = NULL;
   long submit_count = argc == 4 ? strtol(argv[3], &endp, 10) : 1;
   if ((argc == 4 && (!endp || *endp != '\0')) || submit_count < 1 || submit_count > 10000) {
      fprintf(stderr, "submits must be in the range 1..10000\n");
      return 64;
   }
   void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!lib) { printf("dlopen: %s\n", dlerror()); return 1; }
   PFN_negotiate neg = (PFN_negotiate)dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
   PFN_icdGIPA gipa = (PFN_icdGIPA)dlsym(lib, "vk_icdGetInstanceProcAddr");
   uint32_t ver = 5; neg(&ver);

   FILE *f = fopen(argv[2], "rb");
   if (!f) { perror(argv[2]); return 1; }
   fseek(f, 0, SEEK_END); long spv_sz = ftell(f); fseek(f, 0, SEEK_SET);
   uint32_t *spv = malloc(spv_sz);
   if (fread(spv, 1, spv_sz, f) != (size_t)spv_sz) return 1;
   fclose(f);
   const int mt_shader = strstr(argv[2], "mt_compute") != NULL;
   const int fill_shader = strstr(argv[2], "descriptor_fill") != NULL;
   const int descriptor_shader = strstr(argv[2], "descriptor_saxpy") != NULL || fill_shader;

   PFN_vkCreateInstance vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   const VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkcompute", 0, NULL, 0, VK_API_VERSION_1_3 };
   const VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL };
   VkInstance inst; CK(vkCreateInstance(&ici, NULL, &inst));
#define G(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
   G(vkEnumeratePhysicalDevices); G(vkCreateDevice); G(vkGetDeviceQueue); G(vkGetPhysicalDeviceMemoryProperties);
   G(vkCreateBuffer); G(vkGetBufferMemoryRequirements); G(vkAllocateMemory); G(vkBindBufferMemory);
   G(vkMapMemory); G(vkGetBufferDeviceAddress); G(vkCreateShaderModule); G(vkCreatePipelineLayout);
   G(vkCreateComputePipelines); G(vkCreateCommandPool); G(vkAllocateCommandBuffers); G(vkBeginCommandBuffer);
   G(vkCmdBindPipeline); G(vkCmdPushConstants); G(vkCmdDispatch); G(vkEndCommandBuffer); G(vkCreateFence);
   G(vkCreateDescriptorSetLayout); G(vkCreateDescriptorPool); G(vkAllocateDescriptorSets);
   G(vkUpdateDescriptorSets); G(vkCmdBindDescriptorSets);
   G(vkQueueSubmit); G(vkWaitForFences); G(vkDeviceWaitIdle); G(vkDestroyDevice); G(vkDestroyInstance);
   G(vkDestroyFence); G(vkDestroyCommandPool); G(vkDestroyPipeline); G(vkDestroyPipelineLayout);
   G(vkDestroyShaderModule); G(vkDestroyBuffer); G(vkFreeMemory); G(vkDestroyDescriptorPool);
   G(vkDestroyDescriptorSetLayout);

   uint32_t n = 1; VkPhysicalDevice pd;
   VkResult er = vkEnumeratePhysicalDevices(inst, &n, &pd);
   if ((er != VK_SUCCESS && er != VK_INCOMPLETE) || n == 0) { printf("no physical device\n"); return 2; }

   const float prio = 1.0f;
   const VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio };
   VkPhysicalDeviceVulkan12Features f12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .bufferDeviceAddress = VK_TRUE };
   const VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f12,
                                    .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci };
   VkDevice dev; CK(vkCreateDevice(pd, &dci, NULL, &dev));
   VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);

   /* Output buffer: 256 uints, host visible, device address */
   const VkDeviceSize sz = (mt_shader || descriptor_shader) ? 3 * 0x1000 : 256 * 4;
   const VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sz,
      .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT };
   VkBuffer buf; CK(vkCreateBuffer(dev, &bci, NULL, &buf));
   VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, buf, &mr);
   VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
   uint32_t mt = UINT32_MAX;
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      if ((mr.memoryTypeBits & (1u << i)) &&
          (mp.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
          (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) { mt = i; break; }
   if (mt == UINT32_MAX) { printf("no host-visible coherent memory type\n"); return 1; }
   const VkMemoryAllocateFlagsInfo mafi = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                                            .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT };
   const VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &mafi, mr.size, mt };
   VkDeviceMemory mem; CK(vkAllocateMemory(dev, &mai, NULL, &mem));
   CK(vkBindBufferMemory(dev, buf, mem, 0));
   uint32_t *host; CK(vkMapMemory(dev, mem, 0, sz, 0, (void **)&host));
   if (mt_shader || descriptor_shader) {
      for (int i = 0; i < 256; i++) {
         host[i] = 0x40000000u;                 /* A = 2.0f */
         host[0x400 + i] = 0x40400000u;        /* B = 3.0f */
         host[0x800 + i] = 0xdeadbeefu;        /* R guard */
      }
   } else for (int i = 0; i < 256; i++) {
      host[i] = 0xdeadbeefu;
   }
   const VkBufferDeviceAddressInfo bdai = { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, buf };
   const VkDeviceAddress addr = vkGetBufferDeviceAddress(dev, &bdai);
   printf("     output buffer device address = 0x%llx (memory type %u)\n", (unsigned long long)addr, mt);

   /* Pipeline */
   const VkShaderModuleCreateInfo smci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, (size_t)spv_sz, spv };
   VkShaderModule sm; CK(vkCreateShaderModule(dev, &smci, NULL, &sm));
   VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
   VkDescriptorPool dp = VK_NULL_HANDLE;
   VkDescriptorSet ds = VK_NULL_HANDLE;
   if (descriptor_shader) {
      enum { DESC_COUNT = 260 };
      VkDescriptorSetLayoutBinding bindings[DESC_COUNT];
      for (uint32_t i = 0; i < DESC_COUNT; i++)
         bindings[i] = (VkDescriptorSetLayoutBinding) {
            i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL
         };
      const VkDescriptorSetLayoutCreateInfo dlci = {
         VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, DESC_COUNT, bindings
      };
      CK(vkCreateDescriptorSetLayout(dev, &dlci, NULL, &dsl));
      const VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, DESC_COUNT };
      const VkDescriptorPoolCreateInfo dpci = {
         VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps
      };
      CK(vkCreateDescriptorPool(dev, &dpci, NULL, &dp));
      const VkDescriptorSetAllocateInfo dsai = {
         VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &dsl
      };
      CK(vkAllocateDescriptorSets(dev, &dsai, &ds));
      const VkDescriptorBufferInfo bi[3] = {
         { buf, fill_shader ? 0x2000 : 0x0000, 0x1000 },
         { buf, 0x1000, 0x1000 }, { buf, 0x2000, 0x1000 }
      };
      const VkWriteDescriptorSet writes[3] = {
         { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[0], NULL },
         { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[1], NULL },
         { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, ds, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[2], NULL },
      };
      vkUpdateDescriptorSets(dev, 3, writes, 0, NULL);
   }
   const VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                     (mt_shader || descriptor_shader) ? 32u : 8u };
   const VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                             .setLayoutCount = descriptor_shader ? 1u : 0u,
                                             .pSetLayouts = descriptor_shader ? &dsl : NULL,
                                             .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
   VkPipelineLayout pl; CK(vkCreatePipelineLayout(dev, &plci, NULL, &pl));
   const VkComputePipelineCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", NULL },
      .layout = pl };
   VkPipeline pipe; CK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe));

   /* Record + submit: 4 workgroups x 64 = 256 invocations */
   const VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, 0 };
   VkCommandPool pool; CK(vkCreateCommandPool(dev, &cpi, NULL, &pool));
   const VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
                                           VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
   VkCommandBuffer cb; CK(vkAllocateCommandBuffers(dev, &cbai, &cb));
   const VkCommandBufferBeginInfo cbbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                           0, NULL };
   CK(vkBeginCommandBuffer(cb, &cbbi));
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
   if (descriptor_shader) {
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
      struct { uint32_t count; float scale; } push = { 256, 2.0f };
      vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
   } else if (mt_shader) {
      uint8_t push[32] = {};
      memcpy(push + 0, &addr, sizeof(addr));
      const VkDeviceAddress b_addr = addr + 0x1000;
      const VkDeviceAddress r_addr = addr + 0x2000;
      memcpy(push + 8, &b_addr, sizeof(b_addr));
      memcpy(push + 16, &r_addr, sizeof(r_addr));
      const uint32_t count = 256;
      memcpy(push + 24, &count, sizeof(count));
      vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
   } else {
      vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, &addr);
   }
   vkCmdDispatch(cb, 4, 1, 1);
   CK(vkEndCommandBuffer(cb));
   const VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
   const VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0 };
   for (long submit = 0; submit < submit_count; submit++) {
      VkFence fence;
      CK(vkCreateFence(dev, &fci, NULL, &fence));
      VkResult submit_result = vkQueueSubmit(q, 1, &si, fence);
      if (submit_result != VK_SUCCESS) {
         printf("FAIL vkQueueSubmit #%ld -> %d\n", submit + 1, submit_result);
         return 1;
      }
      printf("ok   vkQueueSubmit #%ld\n", submit + 1);
      CK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ull));
      vkDestroyFence(dev, fence, NULL);
   }

   int correct = 0, untouched = 0;
   const int triple_gid = strstr(argv[2], "triple_gid") != NULL;
   for (int i = 0; i < 256; i++) {
      uint32_t *result = (mt_shader || descriptor_shader) ? host + 0x800 : host;
      if (fill_shader)
         result = host + 0x800;
      const uint32_t observed = result[i];
      const uint32_t expected = fill_shader ? (uint32_t)i * 5u + 11u :
                                (mt_shader || descriptor_shader) ?
                                0x40e00000u :
                                triple_gid ? (uint32_t)i * 3u + 7u : (uint32_t)i * 2u;
      correct += observed == expected;
      untouched += observed == 0xdeadbeef;
   }
   printf("     result: %d/256 correct, %d/256 untouched (GTX 1050 GPU writeback)\n", correct, untouched);

   CK(vkDeviceWaitIdle(dev));
   /* Vulkan requires child objects to be destroyed before the device. */
   vkDestroyCommandPool(dev, pool, NULL);
   vkDestroyPipeline(dev, pipe, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyShaderModule(dev, sm, NULL);
   if (descriptor_shader) {
      vkDestroyDescriptorPool(dev, dp, NULL);
      vkDestroyDescriptorSetLayout(dev, dsl, NULL);
   }
   vkDestroyBuffer(dev, buf, NULL);
   vkFreeMemory(dev, mem, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(inst, NULL);
   printf("ok   teardown\n");
   return 0;
}
