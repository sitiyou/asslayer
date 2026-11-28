#pragma once

#include "core/renderer/IRenderer.hpp"
#include "core/renderer/VulkanContext.hpp"
#include <array>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>
#include <optional>
#include <string>

// Runs an mpv user shader on transparent black and composites its RGBA result.
class HookRenderer final : public IRenderer {
  public:
    explicit HookRenderer(std::string source) : m_source(std::move(source)) {}
    ~HookRenderer() override { shutdown(); }
    bool initialize(VulkanContext &vk) override;
    void shutdown() override;
    void setSize(int width, int height) override;
    void setPlaybackTime(double seconds) {
        m_seconds = static_cast<float>(seconds);
    }
    const std::vector<RenderRect> &hitRegions() const { return m_hitRegions; }
    void setHitTesting(bool enabled) {
        if (enabled && !m_hitTesting)
            m_rendered.reset();
        m_hitTesting = enabled;
    }
    void prepare(int64_t) override;
    void recordUploads(VkCommandBuffer) override;
    void recordDraws(VkCommandBuffer cmd, float offsetX, float offsetY,
                     int screenW, int screenH,
                     const RenderTransition &transition) override;

  private:
    void updateViewport();
    bool createFrames();
    void destroyFrames();
    bool updateHitRegions();
    pl_dispatch m_dispatch = nullptr;
    pl_tex m_hitMask = nullptr;
    std::vector<uint8_t> m_cells;
    std::vector<RenderRect> m_hitRegions;
    bool m_hitTesting = true;
    std::string m_source;
    VulkanContext *m_vk = nullptr;
    pl_gpu m_gpu = nullptr;
    pl_renderer m_renderer = nullptr;
    const pl_hook *m_hook = nullptr;
    pl_var_data *m_pts = nullptr;
    pl_tex m_background = nullptr, m_target = nullptr;
    VulkanContext::Texture m_color;
    VulkanContext::DynamicBuffer m_quad;
    VkSemaphore m_ready = VK_NULL_HANDLE;
    int m_width = 0, m_height = 0;
    RenderRect m_viewport{};
    std::array<const pl_hook_par *, 6> m_viewParams{};
    float m_seconds = 0;
    std::optional<float> m_rendered;
    bool m_held = true, m_valid = false;
};
