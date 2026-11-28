#pragma once

#include <array>
#include <optional>
#include <string>
#include <vector>

#include "core/renderer/IRenderer.hpp"
#include "core/renderer/VulkanContext.hpp"

struct ShaderScene {
    std::vector<uint32_t> vertex;
    std::vector<uint32_t> fragment;
    std::string mask;
    std::array<int, 2> maskSize;
    std::vector<float> records;
    std::array<int, 2> recordSize;
    std::vector<float> materialInputs;
};

// Continuous-time scene ABI v1. The two textures and pipeline persist across
// draws and seeks. The caller only changes the song clock and overlay pose.
class ShaderRenderer final : public IRenderer {
  public:
    explicit ShaderRenderer(ShaderScene scene);
    ~ShaderRenderer() override;

    bool initialize(VulkanContext &vk) override;
    bool updateResources(ShaderRenderer &replacement);
    bool initializeReplacing(VulkanContext &vk, ShaderRenderer *previous);
    void shutdown() override;
    void setSize(int width, int height) override;
    void setPlaybackTime(double seconds);
    bool needsUpload() const;
    void prepare(int64_t timestampMs) override;
    void recordUploads(VkCommandBuffer cmd) override;
    void recordDraws(VkCommandBuffer cmd, float offsetX, float offsetY,
                     int screenW, int screenH,
                     const RenderTransition &transition) override;

  private:
    bool createResources(VkImageView existingMask, VkImageView existingRecords);
    bool createPipeline();
    struct TileTrack {
        size_t start = 0;
        size_t count = 0;
        size_t current = 0;
    };
    bool tileVisible(TileTrack &track, float seconds, bool sequential) const;

    ShaderScene m_scene;
    std::vector<TileTrack> m_tracks;
    VulkanContext *m_vk = nullptr;
    VulkanContext::Texture m_mask, m_records;
    bool m_maskDirty = false;
    bool m_recordsDirty = false;
    VulkanContext::DynamicBuffer m_material;
    VkSampler m_maskSampler = VK_NULL_HANDLE;
    VkSampler m_recordSampler = VK_NULL_HANDLE;
    VkDescriptorPool m_pool = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_setLayout = VK_NULL_HANDLE;
    VkDescriptorSet m_set = VK_NULL_HANDLE;
    VkPipelineLayout m_layout = VK_NULL_HANDLE;
    VkPipeline m_pipeline = VK_NULL_HANDLE;
    int m_width = 0;
    int m_height = 0;
    std::optional<float> m_seconds;
    std::optional<float> m_preparedTime;
};
