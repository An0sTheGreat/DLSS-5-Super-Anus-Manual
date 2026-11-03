// Range compression around the Vulkan neural pass (see src/vulkan_nr_range.hlsl and
// tools/vulkan_nr_range_spirv.py). Shared by the add-on and tests/vulkan_nr_range.cpp so the test
// exercises the exact pipeline code that ships. Needs <vulkan/vulkan.h>; no CRT use.
#pragma once
#include <type_traits>
#include "../vulkan_nr_range_shader.hpp"

namespace vulkan_range
{
constexpr unsigned set_count = 256;   // descriptor-set ring: one set per dispatch, reused long after its frame retired

struct Api
{
    PFN_vkCreateShaderModule create_module; PFN_vkDestroyShaderModule destroy_module;
    PFN_vkCreateDescriptorSetLayout create_set_layout; PFN_vkDestroyDescriptorSetLayout destroy_set_layout;
    PFN_vkCreatePipelineLayout create_layout; PFN_vkDestroyPipelineLayout destroy_layout;
    PFN_vkCreateComputePipelines create_pipelines; PFN_vkDestroyPipeline destroy_pipeline;
    PFN_vkCreateDescriptorPool create_pool; PFN_vkDestroyDescriptorPool destroy_pool;
    PFN_vkAllocateDescriptorSets allocate_sets; PFN_vkUpdateDescriptorSets update_sets;
    PFN_vkCmdBindPipeline bind_pipeline; PFN_vkCmdBindDescriptorSets bind_sets;
    PFN_vkCmdPushConstants push_constants; PFN_vkCmdDispatch dispatch;
};

// `get` maps an entry-point name to its address (loader export or vkGetDeviceProcAddr).
template <class Get> bool load(Api &api, Get get)
{
    Api a = {};
    const auto fetch = [&get](auto &out, const char *name) { out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(get(name)); return out != nullptr; };
    const bool ok = fetch(a.create_module, "vkCreateShaderModule") && fetch(a.destroy_module, "vkDestroyShaderModule") &&
        fetch(a.create_set_layout, "vkCreateDescriptorSetLayout") && fetch(a.destroy_set_layout, "vkDestroyDescriptorSetLayout") &&
        fetch(a.create_layout, "vkCreatePipelineLayout") && fetch(a.destroy_layout, "vkDestroyPipelineLayout") &&
        fetch(a.create_pipelines, "vkCreateComputePipelines") && fetch(a.destroy_pipeline, "vkDestroyPipeline") &&
        fetch(a.create_pool, "vkCreateDescriptorPool") && fetch(a.destroy_pool, "vkDestroyDescriptorPool") &&
        fetch(a.allocate_sets, "vkAllocateDescriptorSets") && fetch(a.update_sets, "vkUpdateDescriptorSets") &&
        fetch(a.bind_pipeline, "vkCmdBindPipeline") && fetch(a.bind_sets, "vkCmdBindDescriptorSets") &&
        fetch(a.push_constants, "vkCmdPushConstants") && fetch(a.dispatch, "vkCmdDispatch");
    if (ok) api = a;
    return ok;
}

struct Pipeline
{
    VkShaderModule module = VK_NULL_HANDLE; VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE; VkPipeline pipeline = VK_NULL_HANDLE; VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet sets[set_count] = {}; unsigned next = 0;
    bool ready() const { return pipeline != VK_NULL_HANDLE; }
};

// Mirrors the push-constant block in src/vulkan_nr_range.hlsl. Mode 0 compress Src->Dst, 1 expand Dst in place,
// 2 resolve (transfer/sharpness of the neural result in Dst against the native snapshot in Src).
struct Push { uint32_t width, height; float knee; uint32_t mode; float transfer, sharpness; uint32_t encoding; float diffuse_white; };
static_assert(sizeof(Push) == 32, "push constant block layout");

inline void destroy(const Api &api, VkDevice device, Pipeline &p)
{
    if (p.pool) api.destroy_pool(device, p.pool, nullptr);          // frees its sets
    if (p.pipeline) api.destroy_pipeline(device, p.pipeline, nullptr);
    if (p.layout) api.destroy_layout(device, p.layout, nullptr);
    if (p.set_layout) api.destroy_set_layout(device, p.set_layout, nullptr);
    if (p.module) api.destroy_module(device, p.module, nullptr);
    p = {};
}

// Builds in place: a Pipeline is ~2 KB, and the add-on has no CRT (__chkstk) so frames must stay under a page.
inline bool create(const Api &api, VkDevice device, Pipeline &p)
{
    p = {};
    VkShaderModuleCreateInfo module_info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    module_info.codeSize = g_vulkan_nr_range_shader_size; module_info.pCode = g_vulkan_nr_range_shader;
    VkDescriptorSetLayoutBinding bindings[2] = {};
    for (uint32_t b = 0; b < 2; ++b) { bindings[b].binding = b; bindings[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bindings[b].descriptorCount = 1; bindings[b].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT; }
    VkDescriptorSetLayoutCreateInfo set_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set_info.bindingCount = 2; set_info.pBindings = bindings;
    VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    bool ok = api.create_module(device, &module_info, nullptr, &p.module) == VK_SUCCESS &&
        api.create_set_layout(device, &set_info, nullptr, &p.set_layout) == VK_SUCCESS;
    if (ok)
    {
        VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layout_info.setLayoutCount = 1; layout_info.pSetLayouts = &p.set_layout;
        layout_info.pushConstantRangeCount = 1; layout_info.pPushConstantRanges = &range;
        ok = api.create_layout(device, &layout_info, nullptr, &p.layout) == VK_SUCCESS;
    }
    if (ok)
    {
        VkComputePipelineCreateInfo pipeline_info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipeline_info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, p.module, "main", nullptr};
        pipeline_info.layout = p.layout;
        ok = api.create_pipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &p.pipeline) == VK_SUCCESS;
    }
    if (ok)
    {
        VkDescriptorPoolSize size = {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * set_count};
        VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool_info.maxSets = set_count; pool_info.poolSizeCount = 1; pool_info.pPoolSizes = &size;
        ok = api.create_pool(device, &pool_info, nullptr, &p.pool) == VK_SUCCESS;
    }
    if (ok)
    {
        constexpr unsigned chunk = 16;
        VkDescriptorSetLayout layouts[chunk];
        for (auto &layout : layouts) layout = p.set_layout;
        VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocate.descriptorPool = p.pool; allocate.descriptorSetCount = chunk; allocate.pSetLayouts = layouts;
        for (unsigned base = 0; ok && base < set_count; base += chunk) ok = api.allocate_sets(device, &allocate, p.sets + base) == VK_SUCCESS;
    }
    if (!ok) destroy(api, device, p);
    return ok;
}

// Record one pass. Both views must be 2D rgba16f storage-capable images in VK_IMAGE_LAYOUT_GENERAL; the caller
// owns the barriers around it. Mode 1 reads and writes `dst` only (`src` is bound but unused); mode 2 reads `src`
// and reads/writes `dst`.
inline void record(const Api &api, VkDevice device, Pipeline &p, VkCommandBuffer commands, VkImageView src, VkImageView dst,
    const Push &push)
{
    VkDescriptorSet set = p.sets[p.next++ % set_count];
    VkDescriptorImageInfo images[2] = {{VK_NULL_HANDLE, src, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, dst, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet writes[2] = {};
    for (uint32_t b = 0; b < 2; ++b) { writes[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; writes[b].dstSet = set; writes[b].dstBinding = b;
        writes[b].descriptorCount = 1; writes[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; writes[b].pImageInfo = &images[b]; }
    api.update_sets(device, 2, writes, 0, nullptr);
    api.bind_pipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, p.pipeline);
    api.bind_sets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, p.layout, 0, 1, &set, 0, nullptr);
    api.push_constants(commands, p.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    api.dispatch(commands, (push.width + 7) / 8, (push.height + 7) / 8, 1);
}
}
