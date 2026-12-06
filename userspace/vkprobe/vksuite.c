/*
 * vksuite — Vulkan compute conformance-style suite for the PascalPost NVK
 * transport.  SPDX-License-Identifier: MIT
 *
 * 用法：vksuite <libvulkan_nouveau.dylib> <shader 目錄> [--lower-only] [測試名稱...]
 *
 * 每個測試都以一般應用程式的方式使用 Vulkan（各自配置記憶體、descriptor set、
 * UBO、push constant BDA、同一 command buffer 內多次派送與 copy/fill、
 * 大型緩衝區、shared memory/barrier、subgroup、重複提交），並以 CPU 參考值
 * 逐元素比對 GPU 寫回結果。--lower-only 用於 NVK_XNU_MOCK=1 離線模式：只驗證
 * 提交與 job 降階成功（不執行 shader，不比對結果）。
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef VkResult (VKAPI_PTR *PFN_negotiate)(uint32_t *);
typedef PFN_vkVoidFunction (VKAPI_PTR *PFN_icdGIPA)(VkInstance, const char *);

static PFN_icdGIPA gipa;
static VkInstance inst;
static VkPhysicalDevice pd;
static VkDevice dev;
static VkQueue queue;
static VkPhysicalDeviceMemoryProperties memprops;
static const char *shader_dir;
static int lower_only;

#define FN(n) static PFN_##n n
FN(vkCreateInstance); FN(vkEnumeratePhysicalDevices); FN(vkCreateDevice); FN(vkGetDeviceQueue);
FN(vkGetPhysicalDeviceMemoryProperties); FN(vkGetPhysicalDeviceProperties);
FN(vkCreateBuffer); FN(vkGetBufferMemoryRequirements); FN(vkAllocateMemory); FN(vkBindBufferMemory);
FN(vkMapMemory); FN(vkGetBufferDeviceAddress); FN(vkCreateShaderModule); FN(vkCreatePipelineLayout);
FN(vkCreateComputePipelines); FN(vkCreateCommandPool); FN(vkAllocateCommandBuffers);
FN(vkBeginCommandBuffer); FN(vkCmdBindPipeline); FN(vkCmdPushConstants); FN(vkCmdDispatch);
FN(vkEndCommandBuffer); FN(vkCreateFence); FN(vkCreateDescriptorSetLayout);
FN(vkCreateDescriptorPool); FN(vkAllocateDescriptorSets); FN(vkUpdateDescriptorSets);
FN(vkCmdBindDescriptorSets); FN(vkQueueSubmit); FN(vkWaitForFences); FN(vkDeviceWaitIdle);
FN(vkDestroyDevice); FN(vkDestroyInstance); FN(vkDestroyFence); FN(vkDestroyCommandPool);
FN(vkDestroyPipeline); FN(vkDestroyPipelineLayout); FN(vkDestroyShaderModule);
FN(vkDestroyBuffer); FN(vkFreeMemory); FN(vkDestroyDescriptorPool);
FN(vkDestroyDescriptorSetLayout); FN(vkCmdCopyBuffer); FN(vkCmdFillBuffer);
FN(vkCmdPipelineBarrier); FN(vkResetFences); FN(vkCmdUpdateBuffer);

#define CK(x) do { VkResult _r = (x); if (_r != VK_SUCCESS) { \
   printf("     FAIL %s -> %d\n", #x, _r); return _r; } } while (0)

/* ---- small helpers ----------------------------------------------------- */
struct buf { VkBuffer b; VkDeviceMemory m; void *p; VkDeviceSize size; VkDeviceAddress va; };

static VkResult
buf_create(struct buf *o, VkDeviceSize size, VkBufferUsageFlags usage)
{
   memset(o, 0, sizeof(*o));
   o->size = size;
   const VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
      .usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT };
   CK(vkCreateBuffer(dev, &bci, NULL, &o->b));
   VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, o->b, &mr);
   uint32_t mt = UINT32_MAX;
   const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   for (uint32_t i = 0; i < memprops.memoryTypeCount; i++)
      if ((mr.memoryTypeBits & (1u << i)) && (memprops.memoryTypes[i].propertyFlags & want) == want) { mt = i; break; }
   if (mt == UINT32_MAX) return VK_ERROR_FEATURE_NOT_PRESENT;
   const VkMemoryAllocateFlagsInfo fi = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                                          .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT };
   const VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fi, mr.size, mt };
   CK(vkAllocateMemory(dev, &mai, NULL, &o->m));
   CK(vkBindBufferMemory(dev, o->b, o->m, 0));
   CK(vkMapMemory(dev, o->m, 0, size, 0, &o->p));
   const VkBufferDeviceAddressInfo ai = { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, o->b };
   o->va = vkGetBufferDeviceAddress(dev, &ai);
   return VK_SUCCESS;
}

static void
buf_destroy(struct buf *o)
{
   if (o->b) vkDestroyBuffer(dev, o->b, NULL);
   if (o->m) vkFreeMemory(dev, o->m, NULL);
   memset(o, 0, sizeof(*o));
}

struct pipe {
   VkShaderModule sm; VkDescriptorSetLayout dsl; VkPipelineLayout pl; VkPipeline p;
   VkDescriptorPool dp; VkDescriptorSet ds;
};

/* types: one VkDescriptorType per binding (0..n-1); n may be 0. */
static VkResult
pipe_create(struct pipe *o, const char *spv_name, uint32_t n, const VkDescriptorType *types,
            uint32_t push_size)
{
   memset(o, 0, sizeof(*o));
   char path[1024];
   snprintf(path, sizeof(path), "%s/%s", shader_dir, spv_name);
   FILE *f = fopen(path, "rb");
   if (!f) { perror(path); return VK_ERROR_INITIALIZATION_FAILED; }
   fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
   uint32_t *code = malloc(sz);
   if (!code || fread(code, 1, sz, f) != (size_t)sz) { fclose(f); free(code); return VK_ERROR_INITIALIZATION_FAILED; }
   fclose(f);
   const VkShaderModuleCreateInfo smci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, (size_t)sz, code };
   VkResult r = vkCreateShaderModule(dev, &smci, NULL, &o->sm);
   free(code);
   CK(r);
   if (n) {
      VkDescriptorSetLayoutBinding b[8];
      VkDescriptorPoolSize ps[8];
      for (uint32_t i = 0; i < n; i++) {
         b[i] = (VkDescriptorSetLayoutBinding) { i, types[i], 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
         ps[i] = (VkDescriptorPoolSize) { types[i], 1 };
      }
      const VkDescriptorSetLayoutCreateInfo dlci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, n, b };
      CK(vkCreateDescriptorSetLayout(dev, &dlci, NULL, &o->dsl));
      const VkDescriptorPoolCreateInfo dpci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, n, ps };
      CK(vkCreateDescriptorPool(dev, &dpci, NULL, &o->dp));
      const VkDescriptorSetAllocateInfo dsai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, o->dp, 1, &o->dsl };
      CK(vkAllocateDescriptorSets(dev, &dsai, &o->ds));
   }
   const VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, push_size };
   const VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = n ? 1u : 0u, .pSetLayouts = n ? &o->dsl : NULL,
      .pushConstantRangeCount = push_size ? 1u : 0u, .pPushConstantRanges = push_size ? &pcr : NULL };
   CK(vkCreatePipelineLayout(dev, &plci, NULL, &o->pl));
   const VkComputePipelineCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, o->sm, "main", NULL },
      .layout = o->pl };
   CK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &o->p));
   return VK_SUCCESS;
}

static void
pipe_bind_buffer(struct pipe *o, uint32_t binding, VkDescriptorType t, VkBuffer b,
                 VkDeviceSize off, VkDeviceSize range)
{
   const VkDescriptorBufferInfo bi = { b, off, range };
   const VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, o->ds, binding, 0, 1, t, NULL, &bi, NULL };
   vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
}

static void
pipe_destroy(struct pipe *o)
{
   if (o->p) vkDestroyPipeline(dev, o->p, NULL);
   if (o->pl) vkDestroyPipelineLayout(dev, o->pl, NULL);
   if (o->dp) vkDestroyDescriptorPool(dev, o->dp, NULL);
   if (o->dsl) vkDestroyDescriptorSetLayout(dev, o->dsl, NULL);
   if (o->sm) vkDestroyShaderModule(dev, o->sm, NULL);
}

static VkCommandPool pool;

static VkResult
cmd_begin(VkCommandBuffer *cb)
{
   const VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
                                            VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
   CK(vkAllocateCommandBuffers(dev, &ai, cb));
   const VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, 0, NULL };
   CK(vkBeginCommandBuffer(*cb, &bi));
   return VK_SUCCESS;
}

static void
barrier(VkCommandBuffer cb)
{
   const VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
      VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT };
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        0, 1, &mb, 0, NULL, 0, NULL);
}

static VkResult
cmd_submit(VkCommandBuffer cb, int submits, double *avg_us)
{
   CK(vkEndCommandBuffer(cb));
   const VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0 };
   VkFence fence; CK(vkCreateFence(dev, &fci, NULL, &fence));
   const VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
   struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
   VkResult r = VK_SUCCESS;
   for (int i = 0; i < submits && r == VK_SUCCESS; i++) {
      r = vkQueueSubmit(queue, 1, &si, fence);
      if (r == VK_SUCCESS) r = vkWaitForFences(dev, 1, &fence, VK_TRUE, 10000000000ull);
      if (r == VK_SUCCESS) r = vkResetFences(dev, 1, &fence);
   }
   clock_gettime(CLOCK_MONOTONIC, &t1);
   if (avg_us)
      *avg_us = ((t1.tv_sec - t0.tv_sec) * 1e6 + (t1.tv_nsec - t0.tv_nsec) / 1e3) / submits;
   vkDestroyFence(dev, fence, NULL);
   if (r != VK_SUCCESS) printf("     FAIL submit -> %d\n", r);
   return r;
}

/* ---- result bookkeeping ------------------------------------------------ */
static int n_pass, n_fail, n_skip;

static int
report(const char *name, VkResult r, uint64_t bad, uint64_t total, const char *extra)
{
   if (r == VK_ERROR_FEATURE_NOT_PRESENT) {
      printf("SKIP %-22s (feature not present in this transport/kernel)\n", name); n_skip++; return 0;
   }
   if (r != VK_SUCCESS) { printf("FAIL %-22s VkResult %d\n", name, r); n_fail++; return 1; }
   if (lower_only) { printf("LOWR %-22s submitted+lowered (not executed) %s\n", name, extra ? extra : ""); n_pass++; return 0; }
   if (bad) { printf("FAIL %-22s %llu/%llu mismatches %s\n", name, (unsigned long long)bad, (unsigned long long)total, extra ? extra : ""); n_fail++; return 1; }
   printf("PASS %-22s %llu/%llu correct %s\n", name, (unsigned long long)total, (unsigned long long)total, extra ? extra : "");
   n_pass++; return 0;
}

static int
feq(float a, float b) { return fabsf(a - b) <= 1e-5f * fmaxf(1.0f, fabsf(b)); }

/* ---- tests ------------------------------------------------------------- */

/* T1: single BDA in push constants. */
static int
t_bda_double(void)
{
   struct buf o; struct pipe p; VkCommandBuffer cb; VkResult r;
   if ((r = buf_create(&o, 256 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT))) return report("bda_double", r, 0, 0, NULL);
   memset(o.p, 0xef, o.size);
   if ((r = pipe_create(&p, "double_gid.spv", 0, NULL, 8)) || (r = cmd_begin(&cb))) return report("bda_double", r, 0, 0, NULL);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p.p);
   vkCmdPushConstants(cb, p.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, &o.va);
   vkCmdDispatch(cb, 4, 1, 1);
   r = cmd_submit(cb, 1, NULL);
   uint64_t bad = 0; const uint32_t *v = o.p;
   for (uint32_t i = 0; i < 256; i++) bad += v[i] != i * 2u;
   pipe_destroy(&p); buf_destroy(&o);
   return report("bda_double", r, bad, 256, NULL);
}

/* T2/T3: storage buffers through a descriptor set, separate allocations. */
static int
t_desc_saxpy(const char *name, uint32_t count)
{
   struct buf a, b, rr; struct pipe p; VkCommandBuffer cb; VkResult r;
   const VkDeviceSize sz = (VkDeviceSize)count * 4;
   if ((r = buf_create(&a, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) ||
       (r = buf_create(&b, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) ||
       (r = buf_create(&rr, sz + 4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)))
      return report(name, r, 0, 0, NULL);
   float *fa = a.p, *fb = b.p; uint32_t *fr = rr.p;
   for (uint32_t i = 0; i < count; i++) { fa[i] = (float)(i % 1000) * 0.5f; fb[i] = 1.0f + (float)(i % 7); }
   for (uint32_t i = 0; i < count + 1024; i++) fr[i] = 0xdeadbeefu;     /* guard after count */
   const VkDescriptorType t[3] = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER };
   if ((r = pipe_create(&p, "descriptor_saxpy.spv", 3, t, 8))) return report(name, r, 0, 0, NULL);
   pipe_bind_buffer(&p, 0, t[0], a.b, 0, VK_WHOLE_SIZE);
   pipe_bind_buffer(&p, 1, t[1], b.b, 0, VK_WHOLE_SIZE);
   pipe_bind_buffer(&p, 2, t[2], rr.b, 0, VK_WHOLE_SIZE);
   if ((r = cmd_begin(&cb))) return report(name, r, 0, 0, NULL);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p.p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p.pl, 0, 1, &p.ds, 0, NULL);
   struct { uint32_t count; float scale; } pc = { count, 2.0f };
   vkCmdPushConstants(cb, p.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
   vkCmdDispatch(cb, (count + 63) / 64, 1, 1);
   double us = 0;
   r = cmd_submit(cb, 1, &us);
   uint64_t bad = 0; const float *res = rr.p;
   for (uint32_t i = 0; i < count; i++) bad += !feq(res[i], fa[i] * 2.0f + fb[i]);
   for (uint32_t i = count; i < count + 1024; i++) bad += fr[i] != 0xdeadbeefu;
   char extra[64]; snprintf(extra, sizeof(extra), "(+1024 guard, %.0f us)", us);
   pipe_destroy(&p); buf_destroy(&a); buf_destroy(&b); buf_destroy(&rr);
   return report(name, r, bad, count + 1024ull, extra);
}

/* T4: dispatch -> copy -> dispatch -> fill -> update, all in one command buffer. */
static int
t_multi_dispatch_copy(void)
{
   struct buf x, y, z, w; struct pipe p2, p3; VkCommandBuffer cb; VkResult r;
   if ((r = buf_create(&x, 1024, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) ||
       (r = buf_create(&y, 1024, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) ||
       (r = buf_create(&z, 1024, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) ||
       (r = buf_create(&w, 1024, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)))
      return report("multi_dispatch_copy", r, 0, 0, NULL);
   memset(x.p, 0, 1024); memset(y.p, 0, 1024); memset(z.p, 0, 1024); memset(w.p, 0, 1024);
   if ((r = pipe_create(&p2, "double_gid.spv", 0, NULL, 8)) ||
       (r = pipe_create(&p3, "triple_gid.spv", 0, NULL, 8)) || (r = cmd_begin(&cb)))
      return report("multi_dispatch_copy", r, 0, 0, NULL);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p2.p);
   vkCmdPushConstants(cb, p2.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, &x.va);
   vkCmdDispatch(cb, 4, 1, 1);
   barrier(cb);
   const VkBufferCopy c = { 0, 0, 1024 };
   vkCmdCopyBuffer(cb, x.b, y.b, 1, &c);                 /* must see the dispatch result */
   barrier(cb);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p3.p);
   vkCmdPushConstants(cb, p3.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, &z.va);
   vkCmdDispatch(cb, 4, 1, 1);
   barrier(cb);
   vkCmdFillBuffer(cb, w.b, 0, 512, 0x12345678u);
   const uint32_t upd[4] = { 1, 2, 3, 4 };
   vkCmdUpdateBuffer(cb, w.b, 512, sizeof(upd), upd);
   r = cmd_submit(cb, 1, NULL);
   uint64_t bad = 0;
   const uint32_t *vx = x.p, *vy = y.p, *vz = z.p, *vw = w.p;
   for (uint32_t i = 0; i < 256; i++) {
      bad += vx[i] != i * 2u; bad += vy[i] != i * 2u; bad += vz[i] != i * 3u + 7u;
      bad += vw[i] != (i < 128 ? 0x12345678u : i < 132 ? upd[i - 128] : 0u);
   }
   pipe_destroy(&p2); pipe_destroy(&p3);
   buf_destroy(&x); buf_destroy(&y); buf_destroy(&z); buf_destroy(&w);
   return report("multi_dispatch_copy", r, bad, 1024, NULL);
}

/* T4b: 8 dependent dispatches in one command buffer, no CE op in between.
 * Exercises the resident window's deferred download: intermediate results
 * must stay in VRAM and only the final state is brought back. */
static int
t_chain_deferred(void)
{
   const uint32_t n = 4096, steps = 8;
   struct buf x, b, y; struct pipe pe, po; VkCommandBuffer cb; VkResult r;
   const VkDeviceSize sz = (VkDeviceSize)n * 4;
   if ((r = buf_create(&x, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) ||
       (r = buf_create(&b, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) ||
       (r = buf_create(&y, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)))
      return report("chain_deferred_8", r, 0, 0, NULL);
   float *fx = x.p, *fb = b.p, *fy = y.p, *ref = malloc(sz);
   for (uint32_t i = 0; i < n; i++) { fx[i] = ref[i] = (float)(i % 1000) * 0.5f; fb[i] = 1.0f + (float)(i % 7); fy[i] = -1.0f; }
   const VkDescriptorType t[3] = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER };
   if ((r = pipe_create(&pe, "descriptor_saxpy.spv", 3, t, 8)) ||
       (r = pipe_create(&po, "descriptor_saxpy.spv", 3, t, 8)))
      return report("chain_deferred_8", r, 0, 0, NULL);
   pipe_bind_buffer(&pe, 0, t[0], x.b, 0, VK_WHOLE_SIZE);   /* y = 2x + b */
   pipe_bind_buffer(&pe, 1, t[1], b.b, 0, VK_WHOLE_SIZE);
   pipe_bind_buffer(&pe, 2, t[2], y.b, 0, VK_WHOLE_SIZE);
   pipe_bind_buffer(&po, 0, t[0], y.b, 0, VK_WHOLE_SIZE);   /* x = 2y + b */
   pipe_bind_buffer(&po, 1, t[1], b.b, 0, VK_WHOLE_SIZE);
   pipe_bind_buffer(&po, 2, t[2], x.b, 0, VK_WHOLE_SIZE);
   if ((r = cmd_begin(&cb))) return report("chain_deferred_8", r, 0, 0, NULL);
   struct { uint32_t count; float scale; } pc = { n, 2.0f };
   for (uint32_t s2 = 0; s2 < steps; s2++) {
      struct pipe *p = (s2 & 1) ? &po : &pe;
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->p);
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->pl, 0, 1, &p->ds, 0, NULL);
      vkCmdPushConstants(cb, p->pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
      vkCmdDispatch(cb, (n + 63) / 64, 1, 1);
      barrier(cb);
   }
   double us = 0;
   r = cmd_submit(cb, 1, &us);
   float *last = malloc(sz);
   for (uint32_t s2 = 0; s2 < steps; s2++)
      for (uint32_t i = 0; i < n; i++) { last[i] = ref[i]; ref[i] = ref[i] * 2.0f + fb[i]; }
   uint64_t bad = 0;   /* x holds step 8, y holds step 7 */
   for (uint32_t i = 0; i < n; i++) { bad += !feq(fx[i], ref[i]); bad += !feq(fy[i], last[i]); }
   char extra[64]; snprintf(extra, sizeof(extra), "(%u dispatches, %.0f us)", steps, us);
   free(ref); free(last);
   pipe_destroy(&pe); pipe_destroy(&po); buf_destroy(&x); buf_destroy(&b); buf_destroy(&y);
   return report("chain_deferred_8", r, bad, 2ull * n, extra);
}

/* T4c: deferred dispatch followed by a dispatch that writes a buffer the
 * device has never seen (forces an upload while GPU-dirty data is pending:
 * exercises the resident flush job). */
static int
t_chain_newbuf(void)
{
   const uint32_t n = 2048;
   struct buf x, b, y, z; struct pipe p1, p2; VkCommandBuffer cb; VkResult r;
   const VkDeviceSize sz = (VkDeviceSize)n * 4;
   if ((r = buf_create(&x, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) ||
       (r = buf_create(&b, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) ||
       (r = buf_create(&y, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) ||
       (r = buf_create(&z, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)))
      return report("chain_newbuf", r, 0, 0, NULL);
   float *fx = x.p, *fb = b.p, *fy = y.p, *fz = z.p;
   for (uint32_t i = 0; i < n; i++) { fx[i] = (float)(i % 100); fb[i] = 3.0f; fy[i] = -1.0f; fz[i] = 7.0f + (float)(i % 5); }
   const VkDescriptorType t[3] = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER };
   if ((r = pipe_create(&p1, "descriptor_saxpy.spv", 3, t, 8)) ||
       (r = pipe_create(&p2, "descriptor_saxpy.spv", 3, t, 8)))
      return report("chain_newbuf", r, 0, 0, NULL);
   pipe_bind_buffer(&p1, 0, t[0], x.b, 0, VK_WHOLE_SIZE);   /* y = 2x + b */
   pipe_bind_buffer(&p1, 1, t[1], b.b, 0, VK_WHOLE_SIZE);
   pipe_bind_buffer(&p1, 2, t[2], y.b, 0, VK_WHOLE_SIZE);
   pipe_bind_buffer(&p2, 0, t[0], y.b, 0, VK_WHOLE_SIZE);   /* z = 2y + b, z never seen before */
   pipe_bind_buffer(&p2, 1, t[1], b.b, 0, VK_WHOLE_SIZE);
   pipe_bind_buffer(&p2, 2, t[2], z.b, 0, VK_WHOLE_SIZE);
   if ((r = cmd_begin(&cb))) return report("chain_newbuf", r, 0, 0, NULL);
   struct { uint32_t count; float scale; } pc = { n, 2.0f };
   struct pipe *ps[2] = { &p1, &p2 };
   for (int k = 0; k < 2; k++) {
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, ps[k]->p);
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, ps[k]->pl, 0, 1, &ps[k]->ds, 0, NULL);
      vkCmdPushConstants(cb, ps[k]->pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
      vkCmdDispatch(cb, (n + 63) / 64, 1, 1);
      barrier(cb);
   }
   r = cmd_submit(cb, 1, NULL);
   uint64_t bad = 0;
   for (uint32_t i = 0; i < n; i++) {
      const float yy = (float)(i % 100) * 2.0f + 3.0f;
      bad += !feq(fy[i], yy); bad += !feq(fz[i], yy * 2.0f + 3.0f);
   }
   pipe_destroy(&p1); pipe_destroy(&p2); buf_destroy(&x); buf_destroy(&b); buf_destroy(&y); buf_destroy(&z);
   return report("chain_newbuf", r, bad, 2ull * n, NULL);
}

/* T5: shared memory + barrier + global atomics. */
static int
t_reduce_sum(void)
{
   const uint32_t n = 65536;
   struct buf s, d; struct pipe p; VkCommandBuffer cb; VkResult r;
   if ((r = buf_create(&s, n * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) ||
       (r = buf_create(&d, 64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)))
      return report("reduce_sum_shared", r, 0, 0, NULL);
   float *fs = s.p; for (uint32_t i = 0; i < n; i++) fs[i] = (float)(i % 4);   /* sum = 1.5 n */
   memset(d.p, 0, 64);
   if ((r = pipe_create(&p, "reduce_sum.spv", 0, NULL, 24)) || (r = cmd_begin(&cb)))
      return report("reduce_sum_shared", r, 0, 0, NULL);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p.p);
   struct { uint64_t src, dst; uint32_t n, pad; } pc = { s.va, d.va, n, 0 };
   vkCmdPushConstants(cb, p.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 24, &pc);
   vkCmdDispatch(cb, n / 256, 1, 1);
   r = cmd_submit(cb, 1, NULL);
   const uint32_t got = ((uint32_t *)d.p)[0], want = n / 4 * 6;
   char extra[64]; snprintf(extra, sizeof(extra), "(sum %u, expected %u)", got, want);
   pipe_destroy(&p); buf_destroy(&s); buf_destroy(&d);
   return report("reduce_sum_shared", r, got != want, 1, extra);
}

/* T6: subgroup arithmetic + elect + atomics. */
static int
t_subgroup_sum(void)
{
   const uint32_t n = 4096;
   struct buf s, d; struct pipe p; VkCommandBuffer cb; VkResult r;
   if ((r = buf_create(&s, n * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) ||
       (r = buf_create(&d, 64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)))
      return report("subgroup_sum", r, 0, 0, NULL);
   uint32_t *us = s.p; for (uint32_t i = 0; i < n; i++) us[i] = i;
   memset(d.p, 0, 64);
   if ((r = pipe_create(&p, "subgroup_sum.spv", 0, NULL, 16)) || (r = cmd_begin(&cb)))
      return report("subgroup_sum", r, 0, 0, NULL);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p.p);
   const uint64_t pc[2] = { s.va, d.va };
   vkCmdPushConstants(cb, p.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc);
   vkCmdDispatch(cb, n / 64, 1, 1);
   r = cmd_submit(cb, 1, NULL);
   const uint32_t got = ((uint32_t *)d.p)[0], want = n * (n - 1) / 2;
   char extra[64]; snprintf(extra, sizeof(extra), "(sum %u, expected %u)", got, want);
   pipe_destroy(&p); buf_destroy(&s); buf_destroy(&d);
   return report("subgroup_sum", r, got != want, 1, extra);
}

/* T7: UBO + storage descriptors + 2D dispatch. */
static int
t_ubo_2d(void)
{
   const uint32_t W = 64, H = 48;
   struct buf u, s, d; struct pipe p; VkCommandBuffer cb; VkResult r;
   if ((r = buf_create(&u, 256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)) ||
       (r = buf_create(&s, W * H * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) ||
       (r = buf_create(&d, W * H * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)))
      return report("ubo_2d", r, 0, 0, NULL);
   struct { float scale, bias; uint32_t w, h; } params = { 3.0f, -1.0f, W, H };
   memcpy(u.p, &params, sizeof(params));
   float *fs = s.p; for (uint32_t i = 0; i < W * H; i++) fs[i] = (float)i * 0.25f;
   memset(d.p, 0, W * H * 4);
   const VkDescriptorType t[3] = { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER };
   if ((r = pipe_create(&p, "ubo_2d.spv", 3, t, 0))) return report("ubo_2d", r, 0, 0, NULL);
   pipe_bind_buffer(&p, 0, t[0], u.b, 0, VK_WHOLE_SIZE);
   pipe_bind_buffer(&p, 1, t[1], s.b, 0, VK_WHOLE_SIZE);
   pipe_bind_buffer(&p, 2, t[2], d.b, 0, VK_WHOLE_SIZE);
   if ((r = cmd_begin(&cb))) return report("ubo_2d", r, 0, 0, NULL);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p.p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p.pl, 0, 1, &p.ds, 0, NULL);
   vkCmdDispatch(cb, W / 8, H / 8, 1);
   r = cmd_submit(cb, 1, NULL);
   uint64_t bad = 0; const float *fd = d.p;
   for (uint32_t y = 0; y < H; y++)
      for (uint32_t x = 0; x < W; x++) {
         uint32_t i = y * W + x;
         bad += !feq(fd[i], fs[i] * 3.0f - 1.0f + (float)y);
      }
   pipe_destroy(&p); buf_destroy(&u); buf_destroy(&s); buf_destroy(&d);
   return report("ubo_2d", r, bad, W * H, NULL);
}

/* T8: dynamic storage-buffer offset (root dynamic_buffers). */
static int
t_dyn_offset(void)
{
   struct buf o; struct pipe p; VkCommandBuffer cb; VkResult r;
   if ((r = buf_create(&o, 8192, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT))) return report("dynamic_offset", r, 0, 0, NULL);
   memset(o.p, 0, 8192);
   const VkDescriptorType t[1] = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC };
   if ((r = pipe_create(&p, "dyn_offset.spv", 1, t, 0))) return report("dynamic_offset", r, 0, 0, NULL);
   pipe_bind_buffer(&p, 0, t[0], o.b, 0, 1024);
   if ((r = cmd_begin(&cb))) return report("dynamic_offset", r, 0, 0, NULL);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p.p);
   const uint32_t dyn = 4096;
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p.pl, 0, 1, &p.ds, 1, &dyn);
   vkCmdDispatch(cb, 4, 1, 1);
   r = cmd_submit(cb, 1, NULL);
   uint64_t bad = 0; const uint32_t *v = o.p;
   for (uint32_t i = 0; i < 2048; i++) {
      const uint32_t want = (i >= 1024 && i < 1280) ? (i - 1024) + 1000u : 0u;
      bad += v[i] != want;
   }
   pipe_destroy(&p); buf_destroy(&o);
   return report("dynamic_offset", r, bad, 2048, NULL);
}

/* T9: repeated submission of a recorded command buffer. */
static int
t_repeat(int submits)
{
   struct buf o; struct pipe p; VkCommandBuffer cb; VkResult r;
   char name[32]; snprintf(name, sizeof(name), "repeat_%d", submits);
   if ((r = buf_create(&o, 256 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT))) return report(name, r, 0, 0, NULL);
   memset(o.p, 0, o.size);
   if ((r = pipe_create(&p, "triple_gid.spv", 0, NULL, 8)) || (r = cmd_begin(&cb))) return report(name, r, 0, 0, NULL);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p.p);
   vkCmdPushConstants(cb, p.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, &o.va);
   vkCmdDispatch(cb, 4, 1, 1);
   double us = 0;
   r = cmd_submit(cb, submits, &us);
   uint64_t bad = 0; const uint32_t *v = o.p;
   for (uint32_t i = 0; i < 256; i++) bad += v[i] != i * 3u + 7u;
   char extra[64]; snprintf(extra, sizeof(extra), "(avg %.0f us per submit+wait)", us);
   pipe_destroy(&p); buf_destroy(&o);
   return report(name, r, bad, 256, extra);
}

static int
want(int argc, char **argv, int first, const char *name)
{
   if (first >= argc) return 1;
   for (int i = first; i < argc; i++) if (!strcmp(argv[i], name)) return 1;
   return 0;
}

int
main(int argc, char **argv)
{
   if (argc < 3) {
      fprintf(stderr, "usage: %s icd.dylib shader-dir [--lower-only] [test...]\n", argv[0]);
      return 64;
   }
   shader_dir = argv[2];
   int first = 3;
   if (argc > 3 && !strcmp(argv[3], "--lower-only")) { lower_only = 1; first = 4; }
   void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!lib) { printf("dlopen: %s\n", dlerror()); return 1; }
   PFN_negotiate neg = (PFN_negotiate)dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
   gipa = (PFN_icdGIPA)dlsym(lib, "vk_icdGetInstanceProcAddr");
   uint32_t ver = 5; neg(&ver);
   vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   const VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vksuite", 0, NULL, 0, VK_API_VERSION_1_3 };
   const VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL };
   if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS) { printf("FAIL vkCreateInstance\n"); return 1; }
#define G(n) n = (PFN_##n)gipa(inst, #n)
   G(vkEnumeratePhysicalDevices); G(vkCreateDevice); G(vkGetDeviceQueue); G(vkGetPhysicalDeviceMemoryProperties);
   G(vkGetPhysicalDeviceProperties);
   G(vkCreateBuffer); G(vkGetBufferMemoryRequirements); G(vkAllocateMemory); G(vkBindBufferMemory);
   G(vkMapMemory); G(vkGetBufferDeviceAddress); G(vkCreateShaderModule); G(vkCreatePipelineLayout);
   G(vkCreateComputePipelines); G(vkCreateCommandPool); G(vkAllocateCommandBuffers); G(vkBeginCommandBuffer);
   G(vkCmdBindPipeline); G(vkCmdPushConstants); G(vkCmdDispatch); G(vkEndCommandBuffer); G(vkCreateFence);
   G(vkCreateDescriptorSetLayout); G(vkCreateDescriptorPool); G(vkAllocateDescriptorSets);
   G(vkUpdateDescriptorSets); G(vkCmdBindDescriptorSets); G(vkQueueSubmit); G(vkWaitForFences);
   G(vkDeviceWaitIdle); G(vkDestroyDevice); G(vkDestroyInstance); G(vkDestroyFence); G(vkDestroyCommandPool);
   G(vkDestroyPipeline); G(vkDestroyPipelineLayout); G(vkDestroyShaderModule); G(vkDestroyBuffer);
   G(vkFreeMemory); G(vkDestroyDescriptorPool); G(vkDestroyDescriptorSetLayout); G(vkCmdCopyBuffer);
   G(vkCmdFillBuffer); G(vkCmdPipelineBarrier); G(vkResetFences); G(vkCmdUpdateBuffer);

   uint32_t n = 1;
   VkResult er = vkEnumeratePhysicalDevices(inst, &n, &pd);
   if ((er != VK_SUCCESS && er != VK_INCOMPLETE) || n == 0) { printf("FAIL no physical device\n"); return 2; }
   VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(pd, &props);
   printf("device: %s (Vulkan %u.%u.%u)%s\n", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion),
          VK_API_VERSION_MINOR(props.apiVersion), VK_API_VERSION_PATCH(props.apiVersion),
          lower_only ? " [lower-only]" : "");
   vkGetPhysicalDeviceMemoryProperties(pd, &memprops);
   const float prio = 1.0f;
   const VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio };
   VkPhysicalDeviceVulkan12Features f12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .bufferDeviceAddress = VK_TRUE };
   const VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f12,
                                    .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci };
   VkResult dr = vkCreateDevice(pd, &dci, NULL, &dev);
   if (dr != VK_SUCCESS) { printf("FAIL vkCreateDevice -> %d\n", dr); return 3; }
   vkGetDeviceQueue(dev, 0, 0, &queue);
   const VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, 0 };
   if (vkCreateCommandPool(dev, &cpi, NULL, &pool) != VK_SUCCESS) { printf("FAIL command pool\n"); return 3; }

   if (want(argc, argv, first, "bda_double")) t_bda_double();
   if (want(argc, argv, first, "desc_saxpy")) t_desc_saxpy("desc_saxpy", 1000);
   if (want(argc, argv, first, "big_saxpy")) t_desc_saxpy("big_saxpy_1MiB", 262144);
   if (want(argc, argv, first, "multi_dispatch_copy")) t_multi_dispatch_copy();
   if (want(argc, argv, first, "chain_deferred_8")) t_chain_deferred();
   if (want(argc, argv, first, "chain_newbuf")) t_chain_newbuf();
   if (want(argc, argv, first, "ubo_2d")) t_ubo_2d();
   if (want(argc, argv, first, "dynamic_offset")) t_dyn_offset();
   if (want(argc, argv, first, "subgroup_sum")) t_subgroup_sum();
   if (want(argc, argv, first, "reduce_sum")) t_reduce_sum();
   if (want(argc, argv, first, "repeat")) t_repeat(100);

   vkDeviceWaitIdle(dev);
   vkDestroyCommandPool(dev, pool, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(inst, NULL);
   printf("summary: %d pass, %d fail, %d skip\n", n_pass, n_fail, n_skip);
   return n_fail ? 1 : 0;
}
