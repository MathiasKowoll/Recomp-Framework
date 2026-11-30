// Pipeline warm-up: record every Vulkan pipeline the game creates, and create them all again at the next start,
// before the game needs them.
//
// The driver (KosmicKrisp) compiles a pipeline the first time a draw needs it: 0.5-1 ms when Metal's shader cache
// already holds its functions, 150-700 ms when it does not, and that is a frame-time spike in play. Metal's cache
// (<user cache>/<bundle id>/com.apple.metal) lives per process identity, so the warm-up runs inside the game's
// own process, on its own VkDevice, on background threads: the pipelines are created and destroyed at once, which
// leaves their compiled functions in Metal's cache (and the driver's own caches) for the game's own creation.
//
// Records go to <data folder>/vk-pipelines.bin (append only; an app may also carry a list in
// Contents/Resources/vk-pipelines.bin, which is warmed first): samplers, descriptor set layouts, pipeline layouts,
// graphics and compute pipelines, each a relocatable copy of its create info (pointers stored as offsets, handles
// as the content hash of the object they name), deduplicated by content hash. A pipeline whose create info holds a
// structure this file does not know is not recorded (logged once per structure type).
//
// RT_VK_WARM=0 turns both off; RT_VK_WARM_THREADS=n (default 6) sets the warm-up threads; RT_VK_WARM_FILE=path
// reads (and records to) another list. RT_VK_WARM_ONLY=1: the warm-up runs at once, on every core, when the game
// creates its device, prints "RT-PROGRESS <done> <total>" lines on stdout, and the process exits when it is done
// (an installer's "compile shaders" step: start the game with -batchmode, which makes its device without a window).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include "rt.h"

// vulkan.c's loader lookup. A game that leaves vulkan.c out (its own renderer in place of Vulkan, e.g. on Metal)
// links this fallback instead; the warm-up is never started there (rt_vkwarm_start is called from vulkan.c).
__attribute__((weak)) PFN_vkVoidFunction rt_vk_proc(const char *name) { (void)name; return NULL; }
const char *rt_data_dir(void);

enum { R_SAMPLER = 1, R_DSL = 2, R_PLAYOUT = 3, R_GFX = 4, R_COMPUTE = 5 };
#define MAGIC 0x31574b56u   // "VKW1"

// ---------------- relocatable serializer ----------------
typedef struct { uint32_t off; uint64_t hash; } HRef;
typedef struct {
    uint8_t *b; size_t n, cap;
    uint32_t *rel; size_t nrel, crel;    // offsets of pointer fields (each holds the offset of its target)
    HRef *h; size_t nh, ch;              // offsets of handle fields and the hash of the object they name
    int bad;
} Ser;
static uint32_t s_put(Ser *s, const void *p, size_t n) {
    size_t o = (s->n + 7) & ~(size_t)7;
    if (o + n > s->cap) { s->cap = (o + n) * 2 + 256; s->b = realloc(s->b, s->cap); }
    memset(s->b + s->n, 0, o - s->n);
    if (p) memcpy(s->b + o, p, n); else memset(s->b + o, 0, n);
    s->n = o + n;
    return (uint32_t)o;
}
static void s_rel(Ser *s, uint32_t field, uint32_t target) {
    memcpy(s->b + field, &(uint64_t){ target }, 8);
    if (s->nrel == s->crel) { s->crel = s->crel * 2 + 16; s->rel = realloc(s->rel, s->crel * sizeof *s->rel); }
    s->rel[s->nrel++] = field;
}
// copy n bytes that `field` (an offset in s) points to, and point it at the copy; NULL stays NULL
static void s_arr(Ser *s, uint32_t field, const void *p, size_t n) {
    if (!p || !n) { memset(s->b + field, 0, 8); return; }
    uint32_t t = s_put(s, p, n); s_rel(s, field, t);
}
static void s_str(Ser *s, uint32_t field, const char *p) { if (p) s_arr(s, field, p, strlen(p) + 1); else memset(s->b + field, 0, 8); }
static void s_handle(Ser *s, uint32_t field, uint64_t hash) {
    memset(s->b + field, 0, 8);
    if (!hash) return;
    if (s->nh == s->ch) { s->ch = s->ch * 2 + 8; s->h = realloc(s->h, s->ch * sizeof *s->h); }
    s->h[s->nh++] = (HRef){ field, hash };
}

// handle -> content hash of the recorded object
static pthread_mutex_t hmu = PTHREAD_MUTEX_INITIALIZER;
static struct { uint64_t handle, hash; } *hmap; static size_t hcap, hcount;
static void hmap_set(uint64_t handle, uint64_t hash) {
    pthread_mutex_lock(&hmu);
    if ((hcount + 1) * 2 > hcap) {
        size_t oc = hcap; void *old = hmap; hcap = hcap ? hcap * 2 : 4096;
        hmap = calloc(hcap, sizeof *hmap); hcount = 0;
        for (size_t i = 0; i < oc; i++) {
            uint64_t k = ((typeof(hmap))old)[i].handle; if (!k) continue;
            size_t j = (k * 0x9E3779B97F4A7C15ull) >> 20 & (hcap - 1);
            while (hmap[j].handle) j = (j + 1) & (hcap - 1);
            hmap[j] = ((typeof(hmap))old)[i]; hcount++;
        }
        free(old);
    }
    size_t j = (handle * 0x9E3779B97F4A7C15ull) >> 20 & (hcap - 1);
    while (hmap[j].handle && hmap[j].handle != handle) j = (j + 1) & (hcap - 1);
    if (!hmap[j].handle) hcount++;
    hmap[j].handle = handle; hmap[j].hash = hash;
    pthread_mutex_unlock(&hmu);
}
static uint64_t hmap_get(uint64_t handle) {
    if (!handle) return 0;
    pthread_mutex_lock(&hmu);
    uint64_t r = 0;
    if (hcap) {
        size_t j = (handle * 0x9E3779B97F4A7C15ull) >> 20 & (hcap - 1);
        while (hmap[j].handle) { if (hmap[j].handle == handle) { r = hmap[j].hash; break; } j = (j + 1) & (hcap - 1); }
    }
    pthread_mutex_unlock(&hmu);
    return r;
}
// a handle field naming an object this file has no record of: the record is incomplete
static void s_ref(Ser *s, uint32_t field, uint64_t handle) {
    if (!handle) { memset(s->b + field, 0, 8); return; }
    uint64_t h = hmap_get(handle);
    if (!h) { s->bad = 1; return; }
    s_handle(s, field, h);
}

static void unknown_stype(Ser *s, VkStructureType t, const char *where) {
    s->bad = 1;
    static int seen[64], nseen; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    int dup = 0; for (int i = 0; i < nseen; i++) dup |= seen[i] == (int)t;
    if (!dup && nseen < 64) seen[nseen++] = (int)t;
    pthread_mutex_unlock(&mu);
    if (!dup) rt_log("[vkwarm] structure type %d in %s is not known: such pipelines are not recorded\n", (int)t, where);
}
// Structures without pointers besides pNext, copied whole.
static size_t plain_size(VkStructureType t) {
    switch (t) {
    case VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO: return sizeof(VkPipelineCreateFlags2CreateInfo);
    case VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO: return sizeof(VkPipelineRobustnessCreateInfo);
    case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT: return sizeof(VkPipelineRasterizationDepthClipStateCreateInfoEXT);
    case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_STREAM_CREATE_INFO_EXT: return sizeof(VkPipelineRasterizationStateStreamCreateInfoEXT);
    case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT: return sizeof(VkPipelineRasterizationProvokingVertexStateCreateInfoEXT);
    case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO: return sizeof(VkPipelineRasterizationLineStateCreateInfo);
    case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT: return sizeof(VkPipelineRasterizationConservativeStateCreateInfoEXT);
    case VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT: return sizeof(VkDepthBiasRepresentationInfoEXT);
    case VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT: return sizeof(VkPipelineViewportDepthClipControlCreateInfoEXT);
    case VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO: return sizeof(VkPipelineShaderStageRequiredSubgroupSizeCreateInfo);
    case VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT: return sizeof(VkSamplerCustomBorderColorCreateInfoEXT);
    case VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO: return sizeof(VkSamplerReductionModeCreateInfo);
    case VK_STRUCTURE_TYPE_SAMPLER_BORDER_COLOR_COMPONENT_MAPPING_CREATE_INFO_EXT: return sizeof(VkSamplerBorderColorComponentMappingCreateInfoEXT);
    default: return 0;
    }
}
// Copy the pNext chain of the structure at `owner` (an offset in s).
static void s_chain(Ser *s, uint32_t owner, const void *next, const char *where) {
    for (const VkBaseInStructure *p = next; p; p = p->pNext) {
        uint32_t o; size_t sz = plain_size(p->sType);
        if (sz) o = s_put(s, p, sz);
        else switch (p->sType) {
        case VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO: {
            const VkShaderModuleCreateInfo *m = (const void *)p;
            o = s_put(s, m, sizeof *m); s_arr(s, o + offsetof(VkShaderModuleCreateInfo, pCode), m->pCode, m->codeSize);
            break;
        }
        case VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO: {
            const VkPipelineRenderingCreateInfo *r = (const void *)p;
            o = s_put(s, r, sizeof *r);
            s_arr(s, o + offsetof(VkPipelineRenderingCreateInfo, pColorAttachmentFormats), r->pColorAttachmentFormats, r->colorAttachmentCount * sizeof(VkFormat));
            break;
        }
        case VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO: {
            const VkPipelineVertexInputDivisorStateCreateInfo *d = (const void *)p;
            o = s_put(s, d, sizeof *d);
            s_arr(s, o + offsetof(VkPipelineVertexInputDivisorStateCreateInfo, pVertexBindingDivisors), d->pVertexBindingDivisors, d->vertexBindingDivisorCount * sizeof *d->pVertexBindingDivisors);
            break;
        }
        case VK_STRUCTURE_TYPE_PIPELINE_COLOR_WRITE_CREATE_INFO_EXT: {
            const VkPipelineColorWriteCreateInfoEXT *w = (const void *)p;
            o = s_put(s, w, sizeof *w);
            s_arr(s, o + offsetof(VkPipelineColorWriteCreateInfoEXT, pColorWriteEnables), w->pColorWriteEnables, w->attachmentCount * sizeof(VkBool32));
            break;
        }
        case VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO: {
            const VkDescriptorSetLayoutBindingFlagsCreateInfo *f = (const void *)p;
            o = s_put(s, f, sizeof *f);
            s_arr(s, o + offsetof(VkDescriptorSetLayoutBindingFlagsCreateInfo, pBindingFlags), f->pBindingFlags, f->bindingCount * sizeof(VkDescriptorBindingFlags));
            break;
        }
        default: unknown_stype(s, p->sType, where); return;
        }
        memset(s->b + o + offsetof(VkBaseInStructure, pNext), 0, 8);
        s_rel(s, owner + offsetof(VkBaseInStructure, pNext), o);
        owner = o;
    }
}
// copy a (non-chained) structure pointed to by `field` of the structure at `owner`, then its chain
#define S_SUB(s, owner, T, member, src, where) ({ uint32_t o_ = 0; const T *v_ = (src); \
    if (v_) { o_ = s_put(s, v_, sizeof(T)); s_rel(s, (owner) + offsetof(__typeof__(*(owner##_src)), member), o_); \
              memset((s)->b + o_ + offsetof(T, pNext), 0, 8); s_chain(s, o_, v_->pNext, where); } \
    else memset((s)->b + (owner) + offsetof(__typeof__(*(owner##_src)), member), 0, 8); o_; })

static void ser_stage(Ser *s, uint32_t o, const VkPipelineShaderStageCreateInfo *st) {
    memset(s->b + o + offsetof(VkPipelineShaderStageCreateInfo, pNext), 0, 8);
    if (st->module) { s->bad = 1; return; }   // DXVK passes SPIR-V inline (a VkShaderModuleCreateInfo in the chain)
    s_str(s, o + offsetof(VkPipelineShaderStageCreateInfo, pName), st->pName);
    if (st->pSpecializationInfo) {
        const VkSpecializationInfo *sp = st->pSpecializationInfo;
        uint32_t so = s_put(s, sp, sizeof *sp);
        s_rel(s, o + offsetof(VkPipelineShaderStageCreateInfo, pSpecializationInfo), so);
        s_arr(s, so + offsetof(VkSpecializationInfo, pMapEntries), sp->pMapEntries, sp->mapEntryCount * sizeof *sp->pMapEntries);
        s_arr(s, so + offsetof(VkSpecializationInfo, pData), sp->pData, sp->dataSize);
    }
    s_chain(s, o, st->pNext, "a shader stage");
}
static void ser_gfx(Ser *s, const VkGraphicsPipelineCreateInfo *ci) {
    const VkGraphicsPipelineCreateInfo *r_src = ci; uint32_t r = s_put(s, ci, sizeof *ci);
    memset(s->b + r + offsetof(VkGraphicsPipelineCreateInfo, pNext), 0, 8);
    if (ci->renderPass || (ci->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR)) { s->bad = 1; return; }   // DXVK renders without render passes
    if (ci->stageCount) {
        uint32_t so = s_put(s, ci->pStages, ci->stageCount * sizeof *ci->pStages);
        s_rel(s, r + offsetof(VkGraphicsPipelineCreateInfo, pStages), so);
        for (uint32_t i = 0; i < ci->stageCount; i++) ser_stage(s, so + i * (uint32_t)sizeof *ci->pStages, &ci->pStages[i]);
    }
    uint32_t vi = S_SUB(s, r, VkPipelineVertexInputStateCreateInfo, pVertexInputState, ci->pVertexInputState, "vertex input");
    if (vi) {
        const VkPipelineVertexInputStateCreateInfo *v = ci->pVertexInputState;
        s_arr(s, vi + offsetof(VkPipelineVertexInputStateCreateInfo, pVertexBindingDescriptions), v->pVertexBindingDescriptions, v->vertexBindingDescriptionCount * sizeof *v->pVertexBindingDescriptions);
        s_arr(s, vi + offsetof(VkPipelineVertexInputStateCreateInfo, pVertexAttributeDescriptions), v->pVertexAttributeDescriptions, v->vertexAttributeDescriptionCount * sizeof *v->pVertexAttributeDescriptions);
    }
    S_SUB(s, r, VkPipelineInputAssemblyStateCreateInfo, pInputAssemblyState, ci->pInputAssemblyState, "input assembly");
    S_SUB(s, r, VkPipelineTessellationStateCreateInfo, pTessellationState, ci->pTessellationState, "tessellation");
    uint32_t vp = S_SUB(s, r, VkPipelineViewportStateCreateInfo, pViewportState, ci->pViewportState, "viewport");
    if (vp) {
        const VkPipelineViewportStateCreateInfo *v = ci->pViewportState;
        s_arr(s, vp + offsetof(VkPipelineViewportStateCreateInfo, pViewports), v->pViewports, v->pViewports ? v->viewportCount * sizeof(VkViewport) : 0);
        s_arr(s, vp + offsetof(VkPipelineViewportStateCreateInfo, pScissors), v->pScissors, v->pScissors ? v->scissorCount * sizeof(VkRect2D) : 0);
    }
    S_SUB(s, r, VkPipelineRasterizationStateCreateInfo, pRasterizationState, ci->pRasterizationState, "rasterization");
    uint32_t ms = S_SUB(s, r, VkPipelineMultisampleStateCreateInfo, pMultisampleState, ci->pMultisampleState, "multisample");
    if (ms) {
        const VkPipelineMultisampleStateCreateInfo *m = ci->pMultisampleState;
        s_arr(s, ms + offsetof(VkPipelineMultisampleStateCreateInfo, pSampleMask), m->pSampleMask, m->pSampleMask ? ((m->rasterizationSamples + 31) / 32) * sizeof(VkSampleMask) : 0);
    }
    S_SUB(s, r, VkPipelineDepthStencilStateCreateInfo, pDepthStencilState, ci->pDepthStencilState, "depth/stencil");
    uint32_t cb = S_SUB(s, r, VkPipelineColorBlendStateCreateInfo, pColorBlendState, ci->pColorBlendState, "color blend");
    if (cb) {
        const VkPipelineColorBlendStateCreateInfo *c = ci->pColorBlendState;
        s_arr(s, cb + offsetof(VkPipelineColorBlendStateCreateInfo, pAttachments), c->pAttachments, c->pAttachments ? c->attachmentCount * sizeof *c->pAttachments : 0);
    }
    uint32_t dy = S_SUB(s, r, VkPipelineDynamicStateCreateInfo, pDynamicState, ci->pDynamicState, "dynamic state");
    if (dy) {
        const VkPipelineDynamicStateCreateInfo *d = ci->pDynamicState;
        s_arr(s, dy + offsetof(VkPipelineDynamicStateCreateInfo, pDynamicStates), d->pDynamicStates, d->dynamicStateCount * sizeof(VkDynamicState));
    }
    s_ref(s, r + offsetof(VkGraphicsPipelineCreateInfo, layout), (uint64_t)ci->layout);
    memset(s->b + r + offsetof(VkGraphicsPipelineCreateInfo, basePipelineHandle), 0, 8);
    s_chain(s, r, ci->pNext, "a graphics pipeline");
}
static void ser_compute(Ser *s, const VkComputePipelineCreateInfo *ci) {
    uint32_t r = s_put(s, ci, sizeof *ci);
    memset(s->b + r + offsetof(VkComputePipelineCreateInfo, pNext), 0, 8);
    ser_stage(s, r + offsetof(VkComputePipelineCreateInfo, stage), &ci->stage);
    s_ref(s, r + offsetof(VkComputePipelineCreateInfo, layout), (uint64_t)ci->layout);
    memset(s->b + r + offsetof(VkComputePipelineCreateInfo, basePipelineHandle), 0, 8);
    s_chain(s, r, ci->pNext, "a compute pipeline");
}
static void ser_sampler(Ser *s, const VkSamplerCreateInfo *ci) {
    uint32_t r = s_put(s, ci, sizeof *ci);
    memset(s->b + r + offsetof(VkSamplerCreateInfo, pNext), 0, 8);
    s_chain(s, r, ci->pNext, "a sampler");
}
static void ser_dsl(Ser *s, const VkDescriptorSetLayoutCreateInfo *ci) {
    uint32_t r = s_put(s, ci, sizeof *ci);
    memset(s->b + r + offsetof(VkDescriptorSetLayoutCreateInfo, pNext), 0, 8);
    if (ci->bindingCount) {
        uint32_t bo = s_put(s, ci->pBindings, ci->bindingCount * sizeof *ci->pBindings);
        s_rel(s, r + offsetof(VkDescriptorSetLayoutCreateInfo, pBindings), bo);
        for (uint32_t i = 0; i < ci->bindingCount; i++) {
            const VkDescriptorSetLayoutBinding *b = &ci->pBindings[i];
            uint32_t f = bo + i * (uint32_t)sizeof *b + offsetof(VkDescriptorSetLayoutBinding, pImmutableSamplers);
            memset(s->b + f, 0, 8);
            if (b->pImmutableSamplers && b->descriptorCount) {
                uint32_t a = s_put(s, NULL, b->descriptorCount * sizeof(VkSampler));
                s_rel(s, f, a);
                for (uint32_t k = 0; k < b->descriptorCount; k++) s_ref(s, a + k * 8, (uint64_t)b->pImmutableSamplers[k]);
            }
        }
    }
    s_chain(s, r, ci->pNext, "a descriptor set layout");
}
static void ser_playout(Ser *s, const VkPipelineLayoutCreateInfo *ci) {
    uint32_t r = s_put(s, ci, sizeof *ci);
    memset(s->b + r + offsetof(VkPipelineLayoutCreateInfo, pNext), 0, 8);
    if (ci->setLayoutCount) {
        uint32_t a = s_put(s, NULL, ci->setLayoutCount * sizeof(VkDescriptorSetLayout));
        s_rel(s, r + offsetof(VkPipelineLayoutCreateInfo, pSetLayouts), a);
        for (uint32_t k = 0; k < ci->setLayoutCount; k++) s_ref(s, a + k * 8, (uint64_t)ci->pSetLayouts[k]);
    }
    s_arr(s, r + offsetof(VkPipelineLayoutCreateInfo, pPushConstantRanges), ci->pPushConstantRanges, ci->pushConstantRangeCount * sizeof(VkPushConstantRange));
    s_chain(s, r, ci->pNext, "a pipeline layout");
}

// ---------------- records ----------------
static uint64_t fnv(uint64_t h, const void *p, size_t n) { const uint8_t *b = p; for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001b3ull; } return h; }
static uint64_t ser_hash(const Ser *s, uint32_t type) {
    uint64_t h = fnv(0xcbf29ce484222325ull, &type, 4);
    h = fnv(h, s->b, s->n);
    for (size_t i = 0; i < s->nh; i++) h = fnv(h, &s->h[i], sizeof s->h[i]);
    return h ? h : 1;
}
// record set: content hashes already in the file (loaded at start) or written since
static pthread_mutex_t fmu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t *rset; static size_t rcap, rcount;
static int rset_add(uint64_t h) {   // 1 if new
    if ((rcount + 1) * 2 > rcap) {
        size_t oc = rcap; uint64_t *old = rset; rcap = rcap ? rcap * 2 : 8192;
        rset = calloc(rcap, 8); rcount = 0;
        for (size_t i = 0; i < oc; i++) if (old[i]) rset_add(old[i]);
        free(old);
    }
    size_t j = (h * 0x9E3779B97F4A7C15ull) >> 20 & (rcap - 1);
    while (rset[j]) { if (rset[j] == h) return 0; j = (j + 1) & (rcap - 1); }
    rset[j] = h; rcount++; return 1;
}
static FILE *rec_file; static int warm_on = -1; static char list_path[1024];
static int enabled(void) {
    if (warm_on < 0) {
        const char *e = getenv("RT_VK_WARM"); warm_on = !(e && !strcmp(e, "0"));
        const char *f = getenv("RT_VK_WARM_FILE");
        if (f && *f) snprintf(list_path, sizeof list_path, "%s", f);
        else snprintf(list_path, sizeof list_path, "%s/vk-pipelines.bin", rt_data_dir());
    }
    return warm_on;
}
static uint64_t rec_new(uint32_t type, Ser *s) {   // write the record if new; returns its hash (0 when incomplete)
    if (s->bad) return 0;
    uint64_t h = ser_hash(s, type);
    pthread_mutex_lock(&fmu);
    if (rset_add(h)) {
        if (!rec_file) rec_file = fopen(list_path, "ab");
        if (rec_file) {
            uint32_t hd[4] = { MAGIC, type, (uint32_t)s->n, (uint32_t)s->nrel };
            uint32_t nh = (uint32_t)s->nh;
            fwrite(hd, 4, 4, rec_file); fwrite(&h, 8, 1, rec_file); fwrite(s->b, 1, s->n, rec_file);
            fwrite(s->rel, 4, s->nrel, rec_file); fwrite(&nh, 4, 1, rec_file); fwrite(s->h, sizeof *s->h, s->nh, rec_file);
            if (type >= R_GFX) fflush(rec_file);
        }
    }
    pthread_mutex_unlock(&fmu);
    return h;
}
static void ser_free(Ser *s) { free(s->b); free(s->rel); free(s->h); }

void rt_vkwarm_sampler(const VkSamplerCreateInfo *ci, VkSampler out) {
    if (!enabled() || !out) return;
    Ser s = { 0 }; ser_sampler(&s, ci); uint64_t h = rec_new(R_SAMPLER, &s); if (h) hmap_set((uint64_t)out, h); ser_free(&s);
}
void rt_vkwarm_dsl(const VkDescriptorSetLayoutCreateInfo *ci, VkDescriptorSetLayout out) {
    if (!enabled() || !out) return;
    Ser s = { 0 }; ser_dsl(&s, ci); uint64_t h = rec_new(R_DSL, &s); if (h) hmap_set((uint64_t)out, h); ser_free(&s);
}
void rt_vkwarm_playout(const VkPipelineLayoutCreateInfo *ci, VkPipelineLayout out) {
    if (!enabled() || !out) return;
    Ser s = { 0 }; ser_playout(&s, ci); uint64_t h = rec_new(R_PLAYOUT, &s); if (h) hmap_set((uint64_t)out, h); ser_free(&s);
}
void rt_vkwarm_gfx(const VkGraphicsPipelineCreateInfo *ci) {
    if (!enabled()) return;
    Ser s = { 0 }; ser_gfx(&s, ci); rec_new(R_GFX, &s); ser_free(&s);
}
void rt_vkwarm_compute(const VkComputePipelineCreateInfo *ci) {
    if (!enabled()) return;
    Ser s = { 0 }; ser_compute(&s, ci); rec_new(R_COMPUTE, &s); ser_free(&s);
}

// ---------------- warm-up ----------------
typedef struct { uint32_t type; uint64_t hash; uint8_t *b; uint32_t n, nrel, nh; uint32_t *rel; HRef *h; } Rec;
static Rec *recs; static size_t nrecs;
static size_t rcap_list;
static void load_file(const char *path);
static void load_list(void) {   // the app's list (Resources/vk-pipelines.bin, if any), then this player's
    const char *res = rt_app_resources();
    if (res && !getenv("RT_VK_WARM_FILE")) { char p[1024]; snprintf(p, sizeof p, "%s/vk-pipelines.bin", res); load_file(p); }
    load_file(list_path);
}
static void load_file(const char *path) {   // all records of the file (and their hashes into the record set)
    FILE *f = fopen(path, "rb"); if (!f) return;
    size_t cap = rcap_list;
    for (;;) {
        uint32_t hd[4]; uint64_t h; uint32_t nh;
        if (fread(hd, 4, 4, f) != 4 || hd[0] != MAGIC || fread(&h, 8, 1, f) != 1) break;
        Rec r = { hd[1], h, malloc(hd[2] ? hd[2] : 1), hd[2], hd[3], 0, malloc((hd[3] + 1) * 4u), NULL };
        if (fread(r.b, 1, r.n, f) != r.n || fread(r.rel, 4, r.nrel, f) != r.nrel || fread(&nh, 4, 1, f) != 1) { free(r.b); free(r.rel); break; }
        r.nh = nh; r.h = malloc((nh + 1) * sizeof *r.h);
        if (fread(r.h, sizeof *r.h, nh, f) != nh) { free(r.b); free(r.rel); free(r.h); break; }
        if (!rset_add(h)) { free(r.b); free(r.rel); free(r.h); continue; }   // already in the other list
        if (nrecs == cap) { cap = cap * 2 + 1024; recs = realloc(recs, cap * sizeof *recs); }
        recs[nrecs++] = r;
    }
    rcap_list = cap;
    fclose(f);
}
// hash -> handle created by the warm-up (samplers and layouts)
static struct { uint64_t hash, handle; } *made; static size_t nmade, cmade;
static uint64_t made_get(uint64_t h) { for (size_t i = nmade; i-- > 0;) if (made[i].hash == h) return made[i].handle; return 0; }
// a copy of the record with pointers made absolute and handles resolved; NULL if a handle is missing
static uint8_t *materialize(const Rec *r) {
    uint8_t *b = malloc(r->n + 8); memcpy(b, r->b, r->n);
    for (uint32_t i = 0; i < r->nrel; i++) { uint64_t t; memcpy(&t, b + r->rel[i], 8); t = (uint64_t)(uintptr_t)(b + t); memcpy(b + r->rel[i], &t, 8); }
    for (uint32_t i = 0; i < r->nh; i++) {
        uint64_t hd = made_get(r->h[i].hash);
        if (!hd) { free(b); return NULL; }
        memcpy(b + r->h[i].off, &hd, 8);
    }
    return b;
}
static VkDevice wdev;
static PFN_vkCreateGraphicsPipelines w_gfx; static PFN_vkCreateComputePipelines w_comp; static PFN_vkDestroyPipeline w_destroy;
static _Atomic size_t next_rec; static _Atomic uint64_t w_done, w_failed, w_skipped; static size_t w_total;
static int warm_only;
static void *warm_worker(void *arg) {
    pthread_set_qos_class_self_np(warm_only ? QOS_CLASS_USER_INITIATED : QOS_CLASS_UTILITY, 0);
    for (;;) {
        size_t i = next_rec++;
        if (i >= nrecs) break;
        Rec *r = &recs[i];
        if (r->type != R_GFX && r->type != R_COMPUTE) continue;
        uint8_t *b = materialize(r);
        if (!b) { w_skipped++; continue; }
        VkPipeline p = VK_NULL_HANDLE; VkResult res;
        if (r->type == R_GFX) res = w_gfx(wdev, VK_NULL_HANDLE, 1, (const VkGraphicsPipelineCreateInfo *)b, NULL, &p);
        else res = w_comp(wdev, VK_NULL_HANDLE, 1, (const VkComputePipelineCreateInfo *)b, NULL, &p);
        if (res == VK_SUCCESS && p) { w_destroy(wdev, p, NULL); w_done++; } else w_failed++;
        free(b);
        if (warm_only) {
            static pthread_mutex_t pmu = PTHREAD_MUTEX_INITIALIZER; static uint64_t last;
            uint64_t d = w_done + w_failed + w_skipped;
            pthread_mutex_lock(&pmu);
            if (d > last) { last = d; printf("RT-PROGRESS %llu %zu\n", (unsigned long long)d, w_total); fflush(stdout); }
            pthread_mutex_unlock(&pmu);
        }
    }
    return NULL;
}
static void *warm_main(void *arg) {
    pthread_set_qos_class_self_np(warm_only ? QOS_CLASS_USER_INITIATED : QOS_CLASS_UTILITY, 0);
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    pthread_mutex_lock(&fmu); load_list(); pthread_mutex_unlock(&fmu);
    if (!nrecs) { rt_log("[vkwarm] no pipeline list yet (%s): this session records one\n", list_path); if (warm_only) { printf("RT-PROGRESS 0 0\n"); fflush(stdout); } return NULL; }
    PFN_vkCreateSampler cs = (PFN_vkCreateSampler)rt_vk_proc("vkCreateSampler");
    PFN_vkCreateDescriptorSetLayout cd = (PFN_vkCreateDescriptorSetLayout)rt_vk_proc("vkCreateDescriptorSetLayout");
    PFN_vkCreatePipelineLayout cp = (PFN_vkCreatePipelineLayout)rt_vk_proc("vkCreatePipelineLayout");
    w_gfx = (PFN_vkCreateGraphicsPipelines)rt_vk_proc("vkCreateGraphicsPipelines");
    w_comp = (PFN_vkCreateComputePipelines)rt_vk_proc("vkCreateComputePipelines");
    w_destroy = (PFN_vkDestroyPipeline)rt_vk_proc("vkDestroyPipeline");
    if (!cs || !cd || !cp || !w_gfx || !w_comp || !w_destroy) { rt_log("[vkwarm] Vulkan entry points missing\n"); return NULL; }
    size_t npipes = 0;
    for (size_t i = 0; i < nrecs; i++) {   // dependencies first, in file order (a record follows what it names)
        Rec *r = &recs[i];
        if (r->type >= R_GFX) { npipes++; continue; }
        uint8_t *b = materialize(r); if (!b) continue;
        uint64_t h = 0; VkResult res = VK_ERROR_UNKNOWN;
        if (r->type == R_SAMPLER) { VkSampler o; res = cs(wdev, (const void *)b, NULL, &o); h = (uint64_t)o; }
        if (r->type == R_DSL) { VkDescriptorSetLayout o; res = cd(wdev, (const void *)b, NULL, &o); h = (uint64_t)o; }
        if (r->type == R_PLAYOUT) { VkPipelineLayout o; res = cp(wdev, (const void *)b, NULL, &o); h = (uint64_t)o; }
        free(b);
        if (res == VK_SUCCESS && h) {
            if (nmade == cmade) { cmade = cmade * 2 + 256; made = realloc(made, cmade * sizeof *made); }
            made[nmade].hash = r->hash; made[nmade].handle = h; nmade++;
        }
    }
    w_total = npipes;
    int nt = warm_only ? (int)sysconf(_SC_NPROCESSORS_ONLN) : 6;
    const char *e = getenv("RT_VK_WARM_THREADS"); if (e && atoi(e) > 0) nt = atoi(e);
    rt_log("[vkwarm] warming %zu pipelines from %s on %d threads\n", npipes, list_path, nt);
    pthread_t t[64]; if (nt > 64) nt = 64;
    for (int i = 0; i < nt; i++) pthread_create(&t[i], NULL, warm_worker, NULL);
    for (int i = 0; i < nt; i++) pthread_join(t[i], NULL);
    // the samplers and layouts made here stay alive (a few hundred small objects) so as not to race the game's use
    rt_log("[vkwarm] warm-up done in %.1f s: %llu pipelines created, %llu failed, %llu skipped (a layout missing)\n",
           (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e9, (unsigned long long)w_done, (unsigned long long)w_failed, (unsigned long long)w_skipped);
    return NULL;
}
// at vkCreateDevice: start the warm-up on the game's device
void rt_vkwarm_start(VkDevice dev) {
    if (!enabled() || wdev) return;
    wdev = dev;
    const char *wo = getenv("RT_VK_WARM_ONLY"); warm_only = wo && *wo && strcmp(wo, "0");
    if (warm_only) {   // the game waits (its device creation does not return): compile, then leave
        warm_main(NULL);
        rt_log("[vkwarm] warm-up only: exiting\n");
        fflush(stdout); _exit(w_failed ? 2 : 0);
    }
    pthread_t t; pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_create(&t, &a, warm_main, NULL);
}
