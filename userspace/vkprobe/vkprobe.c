/*
 * vkprobe — load an ICD directly (no Vulkan loader on macOS) and exercise
 * instance / physical-device / device creation.
 * SPDX-License-Identifier: MIT
 *
 * Usage: vkprobe /path/to/libvulkan_nouveau.dylib
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

typedef VkResult (VKAPI_PTR *PFN_negotiate)(uint32_t *);
typedef PFN_vkVoidFunction (VKAPI_PTR *PFN_icdGIPA)(VkInstance, const char *);

#define CHECK_VK(x) do { VkResult _r = (x); if (_r != VK_SUCCESS) { \
   printf("FAIL %s -> %d\n", #x, _r); return 1; } } while (0)

int
main(int argc, char **argv)
{
   if (argc != 2) { fprintf(stderr, "usage: %s libvulkan_nouveau.dylib\n", argv[0]); return 64; }
   void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!lib) { printf("dlopen failed: %s\n", dlerror()); return 1; }

   PFN_negotiate negotiate = (PFN_negotiate)dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
   PFN_icdGIPA gipa = (PFN_icdGIPA)dlsym(lib, "vk_icdGetInstanceProcAddr");
   if (!negotiate || !gipa) { printf("ICD entrypoints missing\n"); return 1; }
   uint32_t ver = 5;
   CHECK_VK(negotiate(&ver));
   printf("ICD interface version %u\n", ver);

   PFN_vkCreateInstance vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   const VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                   .pApplicationName = "vkprobe", .apiVersion = VK_API_VERSION_1_3 };
   const VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                      .pApplicationInfo = &app };
   VkInstance inst;
   CHECK_VK(vkCreateInstance(&ici, NULL, &inst));
   printf("vkCreateInstance OK\n");

#define GET(name) PFN_##name name = (PFN_##name)gipa(inst, #name)
   GET(vkEnumeratePhysicalDevices); GET(vkGetPhysicalDeviceProperties);
   GET(vkGetPhysicalDeviceQueueFamilyProperties); GET(vkGetPhysicalDeviceMemoryProperties);
   GET(vkCreateDevice); GET(vkDestroyDevice); GET(vkDestroyInstance); GET(vkGetDeviceQueue);

   uint32_t n = 0;
   CHECK_VK(vkEnumeratePhysicalDevices(inst, &n, NULL));
   printf("physical devices: %u\n", n);
   if (n == 0) { vkDestroyInstance(inst, NULL); return 0; }

   VkPhysicalDevice pd;
   n = 1;
   VkResult er = vkEnumeratePhysicalDevices(inst, &n, &pd);
   if (er != VK_SUCCESS && er != VK_INCOMPLETE) { printf("enumerate -> %d\n", er); return 1; }
   VkPhysicalDeviceProperties p;
   vkGetPhysicalDeviceProperties(pd, &p);
   printf("deviceName    = %s\n", p.deviceName);
   printf("apiVersion    = %u.%u.%u\n", VK_API_VERSION_MAJOR(p.apiVersion),
          VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion));
   printf("vendor/device = 0x%04x / 0x%04x  type=%d\n", p.vendorID, p.deviceID, p.deviceType);
   printf("maxComputeWorkGroupInvocations = %u, maxComputeSharedMemorySize = %u\n",
          p.limits.maxComputeWorkGroupInvocations, p.limits.maxComputeSharedMemorySize);

   uint32_t qn = 0;
   vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, NULL);
   VkQueueFamilyProperties qf[8];
   if (qn > 8) qn = 8;
   vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qf);
   for (uint32_t i = 0; i < qn; i++)
      printf("queue family %u: flags 0x%x count %u\n", i, qf[i].queueFlags, qf[i].queueCount);

   VkPhysicalDeviceMemoryProperties mp;
   vkGetPhysicalDeviceMemoryProperties(pd, &mp);
   for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
      printf("heap %u: %llu MiB flags 0x%x\n", i,
             (unsigned long long)(mp.memoryHeaps[i].size >> 20), mp.memoryHeaps[i].flags);

   const float prio = 1.0f;
   const VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                         .queueFamilyIndex = 0, .queueCount = 1,
                                         .pQueuePriorities = &prio };
   const VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                    .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci };
   VkDevice dev;
   CHECK_VK(vkCreateDevice(pd, &dci, NULL, &dev));
   printf("vkCreateDevice OK\n");
   PFN_vkGetDeviceQueue getq = vkGetDeviceQueue;
   VkQueue q = VK_NULL_HANDLE;
   getq(dev, 0, 0, &q);
   printf("queue %s\n", q ? "OK" : "NULL");

   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(inst, NULL);
   printf("teardown OK\n");
   return 0;
}
