#include "core/renderer/ShaderRenderer.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace {
constexpr int kTileSize = 64;
constexpr size_t kHeaderSize = 7;

VkShaderModule makeModule(VkDevice device, const std::vector<uint32_t> &words) {
    VkShaderModuleCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = words.size() * sizeof(uint32_t),
        .pCode = words.data(),
    };
    VkShaderModule module = VK_NULL_HANDLE;
    vkCreateShaderModule(device, &info, nullptr, &module);
    return module;
}

bool makeSampler(VkDevice device, VkFilter filter, VkSampler &sampler) {
    VkSamplerCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = filter,
        .minFilter = filter,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    };
    return vkCreateSampler(device, &info, nullptr, &sampler) == VK_SUCCESS;
}
bool sameFloats(const std::vector<float> &left,
                const std::vector<float> &right) {
    return left.size() == right.size() &&
           (left.empty() || std::memcmp(left.data(), right.data(),
                                        left.size() * sizeof(float)) == 0);
}
} // namespace

ShaderRenderer::ShaderRenderer(ShaderScene scene) : m_scene(std::move(scene)) {
    const auto &data = m_scene.records;
    const size_t root = static_cast<size_t>(data[6]);
    const size_t cols = static_cast<size_t>(data[5]);
    const size_t rows =
        (static_cast<size_t>(data[4]) + kTileSize - 1) / kTileSize;
    m_tracks.resize(cols * rows);
    for (size_t i = 0; i < m_tracks.size(); ++i) {
        const float reference = data[root + i];
        if (!std::isfinite(reference) || reference < 0 ||
            reference >= static_cast<double>(data.size())) {
            continue;
        }
        const size_t start = static_cast<size_t>(reference);
        const float count = data[start];
        if (!std::isfinite(count) || count < 1 ||
            count > static_cast<double>((data.size() - start - 1) / 2)) {
            continue;
        }
        m_tracks[i] = {start + 1, static_cast<size_t>(count), 0};
    }
}

ShaderRenderer::~ShaderRenderer() { shutdown(); }

bool ShaderRenderer::initialize(VulkanContext &vk) {
    return initializeReplacing(vk, nullptr);
}

bool ShaderRenderer::updateResources(ShaderRenderer &replacement) {
    const auto &next = replacement.m_scene;
    if (!m_pipeline || m_scene.vertex != next.vertex ||
        m_scene.fragment != next.fragment ||
        m_scene.maskSize != next.maskSize ||
        m_scene.recordSize != next.recordSize ||
        !sameFloats(m_scene.materialInputs, next.materialInputs)) {
        return false;
    }
    m_maskDirty |= m_scene.mask != next.mask;
    m_recordsDirty |= !sameFloats(m_scene.records, next.records);
    m_scene = std::move(replacement.m_scene);
    m_tracks = std::move(replacement.m_tracks);
    m_preparedTime.reset();
    return true;
}

bool ShaderRenderer::initializeReplacing(VulkanContext &vk,
                                         ShaderRenderer *previous) {
    m_vk = &vk;
    m_preparedTime.reset();
    if (previous && previous->m_vk != &vk) {
        previous = nullptr;
    }
    const bool reusePipeline = previous && previous->m_pipeline &&
                               m_scene.vertex == previous->m_scene.vertex &&
                               m_scene.fragment == previous->m_scene.fragment &&
                               m_scene.materialInputs.empty() ==
                                   previous->m_scene.materialInputs.empty();
    const VkImageView mask =
        previous && m_scene.maskSize == previous->m_scene.maskSize &&
                m_scene.mask == previous->m_scene.mask
            ? previous->m_mask.view
            : VK_NULL_HANDLE;
    const VkImageView records =
        previous && m_scene.recordSize == previous->m_scene.recordSize &&
                sameFloats(m_scene.records, previous->m_scene.records)
            ? previous->m_records.view
            : VK_NULL_HANDLE;
    // Build the replacement descriptors first. A failed allocation must leave
    // the visible renderer owning its original pipeline and textures.
    if (!createResources(mask, records) ||
        (!reusePipeline && !createPipeline())) {
        shutdown();
        return false;
    }
    if (reusePipeline) {
        m_pipeline = std::exchange(previous->m_pipeline, VK_NULL_HANDLE);
        m_layout = std::exchange(previous->m_layout, VK_NULL_HANDLE);
    }
    if (mask) {
        m_mask = std::exchange(previous->m_mask, {});
        m_maskDirty = previous->m_maskDirty;
    }
    if (records) {
        m_records = std::exchange(previous->m_records, {});
        m_recordsDirty = previous->m_recordsDirty;
    }
    return true;
}

void ShaderRenderer::shutdown() {
    if (!m_vk) {
        return;
    }
    VkDevice device = m_vk->device();
    if (m_pipeline) {
        vkDestroyPipeline(device, m_pipeline, nullptr);
    }
    if (m_layout) {
        vkDestroyPipelineLayout(device, m_layout, nullptr);
    }
    if (m_pool) {
        vkDestroyDescriptorPool(device, m_pool, nullptr);
    }
    if (m_setLayout) {
        vkDestroyDescriptorSetLayout(device, m_setLayout, nullptr);
    }
    if (m_maskSampler) {
        vkDestroySampler(device, m_maskSampler, nullptr);
    }
    if (m_recordSampler) {
        vkDestroySampler(device, m_recordSampler, nullptr);
    }
    m_vk->destroyTexture(m_mask);
    m_vk->destroyTexture(m_records);
    m_vk->destroyDynamicBuffer(m_material);
    m_pipeline = VK_NULL_HANDLE;
    m_layout = VK_NULL_HANDLE;
    m_pool = VK_NULL_HANDLE;
    m_setLayout = VK_NULL_HANDLE;
    m_maskSampler = m_recordSampler = VK_NULL_HANDLE;
    m_set = VK_NULL_HANDLE;
    m_vk = nullptr;
}

bool ShaderRenderer::createResources(VkImageView existingMask,
                                     VkImageView existingRecords) {
    VkPhysicalDeviceProperties limits;
    vkGetPhysicalDeviceProperties(m_vk->physicalDevice(), &limits);
    const uint32_t maxTexture = limits.limits.maxImageDimension2D;
    for (const auto &size : {m_scene.maskSize, m_scene.recordSize}) {
        if (size[0] <= 0 || size[1] <= 0 ||
            static_cast<uint32_t>(std::max(size[0], size[1])) > maxTexture) {
            return false;
        }
    }
    const size_t uniformBytes = m_scene.materialInputs.size() * sizeof(float);
    if (uniformBytes > limits.limits.maxUniformBufferRange) {
        return false;
    }
    if (!existingMask) {
        m_mask = m_vk->createTexture(m_scene.maskSize[0], m_scene.maskSize[1],
                                     VK_FORMAT_R8_UNORM, false);
        existingMask = m_mask.view;
    }
    if (!existingRecords) {
        m_records =
            m_vk->createTexture(m_scene.recordSize[0], m_scene.recordSize[1],
                                VK_FORMAT_R32G32B32A32_SFLOAT, false);
        existingRecords = m_records.view;
    }
    VkDevice device = m_vk->device();
    if (!existingMask || !existingRecords ||
        !makeSampler(device, VK_FILTER_LINEAR, m_maskSampler) ||
        !makeSampler(device, VK_FILTER_NEAREST, m_recordSampler)) {
        return false;
    }

    const bool hasMaterial = uniformBytes != 0;
    const VkDescriptorSetLayoutBinding bindings[] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
         VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
         VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
         nullptr},
    };
    const VkDescriptorSetLayoutCreateInfo layout{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = hasMaterial ? 3u : 2u,
        .pBindings = bindings,
    };
    const VkDescriptorPoolSize poolSizes[] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
    };
    const VkDescriptorPoolCreateInfo pool{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = hasMaterial ? 2u : 1u,
        .pPoolSizes = poolSizes,
    };
    if (vkCreateDescriptorSetLayout(device, &layout, nullptr, &m_setLayout) !=
            VK_SUCCESS ||
        vkCreateDescriptorPool(device, &pool, nullptr, &m_pool) != VK_SUCCESS) {
        return false;
    }
    const VkDescriptorSetAllocateInfo allocate{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = m_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &m_setLayout,
    };
    if (vkAllocateDescriptorSets(device, &allocate, &m_set) != VK_SUCCESS) {
        return false;
    }
    if (hasMaterial) {
        if (!m_vk->ensureDynamicBuffer(m_material, uniformBytes,
                                       VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)) {
            return false;
        }
        std::memcpy(m_material.mapped, m_scene.materialInputs.data(),
                    uniformBytes);
    }
    const VkDescriptorImageInfo images[] = {
        {m_maskSampler, existingMask, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {m_recordSampler, existingRecords,
         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
    };
    const VkDescriptorBufferInfo material{m_material.buffer, 0, uniformBytes};
    const VkWriteDescriptorSet writes[] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = m_set,
         .dstBinding = 0,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
         .pImageInfo = &images[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = m_set,
         .dstBinding = 1,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
         .pImageInfo = &images[1]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = m_set,
         .dstBinding = 2,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
         .pBufferInfo = &material},
    };
    vkUpdateDescriptorSets(device, hasMaterial ? 3u : 2u, writes, 0, nullptr);
    return true;
}

bool ShaderRenderer::createPipeline() {
    VkDevice device = m_vk->device();
    const VkPushConstantRange clock{VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                                    6 * sizeof(float)};
    const VkPipelineLayoutCreateInfo layout{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &m_setLayout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &clock,
    };
    if (vkCreatePipelineLayout(device, &layout, nullptr, &m_layout) !=
        VK_SUCCESS) {
        return false;
    }
    VkShaderModule vert = makeModule(device, m_scene.vertex);
    VkShaderModule frag = makeModule(device, m_scene.fragment);
    if (vert && frag) {
        const VkPipelineVertexInputStateCreateInfo vertices{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        };
        m_pipeline = m_vk->createOverlayPipeline(
            vert, frag, vertices, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
            m_layout);
    }
    if (vert) {
        vkDestroyShaderModule(device, vert, nullptr);
    }
    if (frag) {
        vkDestroyShaderModule(device, frag, nullptr);
    }
    return m_pipeline != VK_NULL_HANDLE;
}

void ShaderRenderer::setSize(int width, int height) {
    if (width != m_width || height != m_height) {
        m_width = width;
        m_height = height;
        m_preparedTime.reset();
    }
}

void ShaderRenderer::setPlaybackTime(double seconds) {
    m_seconds = static_cast<float>(seconds);
}

bool ShaderRenderer::tileVisible(TileTrack &track, float seconds,
                                 bool sequential) const {
    if (track.count == 0) {
        return false;
    }
    const auto &data = m_scene.records;
    if (sequential) {
        while (track.current + 1 < track.count &&
               data[track.start + 2 * (track.current + 1)] <= seconds) {
            ++track.current;
        }
    } else {
        size_t lo = 0, hi = track.count;
        while (lo + 1 < hi) {
            const size_t mid = (lo + hi) / 2;
            if (data[track.start + 2 * mid] <= seconds) {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        track.current = lo;
    }
    return data[track.start + 2 * track.current + 1] >= 0.0f;
}

bool ShaderRenderer::needsUpload() const {
    return !lastRegions.empty() && (!m_mask.uploaded || !m_records.uploaded ||
                                    m_maskDirty || m_recordsDirty);
}

void ShaderRenderer::prepare(int64_t timestampMs) {
    const float seconds = m_seconds.value_or(timestampMs / 1000.0);
    if (m_preparedTime == seconds && !needsUpload()) {
        contentChanged = false;
        return;
    }
    const bool previouslyVisible = !lastRegions.empty();
    const bool sequential = m_preparedTime && seconds >= *m_preparedTime &&
                            seconds - *m_preparedTime <= 0.25f &&
                            m_scene.records[1] <= *m_preparedTime &&
                            *m_preparedTime < m_scene.records[2];
    m_preparedTime = seconds;
    lastRegions.clear();
    const auto &data = m_scene.records;
    if (data.size() >= kHeaderSize && data[1] <= seconds && seconds < data[2] &&
        m_width > 0 && m_height > 0) {
        const int scriptWidth = static_cast<int>(data[3]);
        const int scriptHeight = static_cast<int>(data[4]);
        const int cols = static_cast<int>(data[5]);
        const int rows = (scriptHeight + kTileSize - 1) / kTileSize;
        const double sx = static_cast<double>(m_width) / scriptWidth;
        const double sy = static_cast<double>(m_height) / scriptHeight;
        for (int row = 0; row < rows; row++) {
            int run = -1;
            for (int col = 0; col <= cols; col++) {
                if (col < cols && tileVisible(m_tracks[row * cols + col],
                                              seconds, sequential)) {
                    if (run < 0) {
                        run = col;
                    }
                } else if (run >= 0) {
                    const int x = std::floor(run * kTileSize * sx);
                    const int y = std::floor(row * kTileSize * sy);
                    const int right =
                        std::ceil(std::min(col * kTileSize, scriptWidth) * sx);
                    const int bottom = std::ceil(
                        std::min((row + 1) * kTileSize, scriptHeight) * sy);
                    lastRegions.push_back({x, y, right - x, bottom - y});
                    run = -1;
                }
            }
        }
    }
    contentChanged = previouslyVisible || !lastRegions.empty();
}

void ShaderRenderer::recordUploads(VkCommandBuffer cmd) {
    if (lastRegions.empty()) {
        return;
    }
    if (!m_mask.uploaded || m_maskDirty) {
        m_maskDirty = !m_vk->recordUploadTexture(
            cmd, m_mask, m_scene.maskSize[0], m_scene.maskSize[1],
            m_scene.mask.data(), m_scene.maskSize[0]);
    }
    if (!m_records.uploaded || m_recordsDirty) {
        m_recordsDirty = !m_vk->recordUploadTexture(
            cmd, m_records, m_scene.recordSize[0], m_scene.recordSize[1],
            m_scene.records.data(), m_scene.recordSize[0] * 16);
    }
}

void ShaderRenderer::recordDraws(VkCommandBuffer cmd, float offsetX,
                                 float offsetY, int screenW, int screenH,
                                 const RenderTransition &transition) {
    if (lastRegions.empty() || !m_preparedTime || needsUpload()) {
        return;
    }
    const float opacity = std::clamp(transition.progress, 0.0f, 1.0f);
    if (transition.effect == TransitionEffect::Rise) {
        const float phase = 1.0f - opacity;
        offsetY += phase * phase * phase * transition.amplitude;
    }
    int left = screenW, top = screenH, right = 0, bottom = 0;
    for (const auto &region : lastRegions) {
        left = std::min(left, static_cast<int>(std::floor(region.x + offsetX)));
        top = std::min(top, static_cast<int>(std::floor(region.y + offsetY)));
        right = std::max(
            right, static_cast<int>(std::ceil(region.x + region.w + offsetX)));
        bottom = std::max(
            bottom, static_cast<int>(std::ceil(region.y + region.h + offsetY)));
    }
    left = std::max(left, 0);
    top = std::max(top, 0);
    right = std::min(right, screenW);
    bottom = std::min(bottom, screenH);
    if (left >= right || top >= bottom || opacity == 0.0f) {
        return;
    }
    const VkRect2D region{{left, top},
                          {static_cast<uint32_t>(right - left),
                           static_cast<uint32_t>(bottom - top)}};
    const float push[] = {static_cast<float>(screenW),
                          static_cast<float>(screenH),
                          offsetX,
                          offsetY,
                          *m_preparedTime,
                          opacity};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_layout, 0,
                            1, &m_set, 0, nullptr);
    vkCmdPushConstants(cmd, m_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                       sizeof(push), push);
    vkCmdSetScissor(cmd, 0, 1, &region);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    const VkRect2D full{
        {0, 0},
        {static_cast<uint32_t>(screenW), static_cast<uint32_t>(screenH)}};
    vkCmdSetScissor(cmd, 0, 1, &full);
}
