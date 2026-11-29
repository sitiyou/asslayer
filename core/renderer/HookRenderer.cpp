#include "core/renderer/HookRenderer.hpp"
#include "core/utils/Logger.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace {
constexpr int kTileSize = 16;
constexpr VkImageUsageFlags kTargetUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                           VK_IMAGE_USAGE_SAMPLED_BIT |
                                           VK_IMAGE_USAGE_TRANSFER_DST_BIT;

pl_frame rgbaFrame(pl_tex tex) {
    pl_frame frame{};
    frame.num_planes = 1;
    frame.planes[0] = {
        .texture = tex, .components = 4, .component_mapping = {0, 1, 2, 3}};
    frame.color = pl_color_space_srgb;
    frame.repr = pl_color_repr_rgb;
    frame.repr.alpha = PL_ALPHA_INDEPENDENT;
    return frame;
}
} // namespace

bool HookRenderer::initialize(VulkanContext &vk) {
    m_vk = &vk;
    m_gpu = vk.hookGpu();
    if (!m_gpu)
        return false;
    m_hook = pl_mpv_user_shader_parse(m_gpu, m_source.data(), m_source.size());
    if (!m_hook || !m_hook->stages)
        return false;
    constexpr std::array viewNames = {"OVERLAY_LEFT",     "OVERLAY_TOP",
                                      "OVERLAY_RIGHT",    "OVERLAY_BOTTOM",
                                      "OVERLAY_CANVAS_W", "OVERLAY_CANVAS_H"};
    for (int i = 0; i < m_hook->num_parameters; ++i) {
        const auto &p = m_hook->parameters[i];
        if (std::strcmp(p.name, "PTS") == 0 && p.type == PL_VAR_FLOAT)
            m_pts = p.data;
        for (size_t j = 0; j < viewNames.size(); ++j) {
            if (p.type == PL_VAR_FLOAT && p.data &&
                std::strcmp(p.name, viewNames[j]) == 0)
                m_viewParams[j] = &p;
        }
    }
    m_dispatch = pl_dispatch_create(m_gpu->log, m_gpu);
    updateViewport();
    m_renderer = pl_renderer_create(m_gpu->log, m_gpu);
    VkSemaphoreCreateInfo sem{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    return m_dispatch && m_renderer &&
           vkCreateSemaphore(vk.device(), &sem, nullptr, &m_ready) ==
               VK_SUCCESS;
}

void HookRenderer::destroyFrames() {
    pl_tex_destroy(m_gpu, &m_hitMask);
    m_hitRegions.clear();
    pl_tex_destroy(m_gpu, &m_target);
    pl_tex_destroy(m_gpu, &m_background);
    pl_gpu_finish(m_gpu);
    m_vk->destroyTexture(m_color);
    m_vk->destroyDynamicBuffer(m_quad);
    m_rendered.reset();
    m_held = true;
    m_valid = false;
}

void HookRenderer::shutdown() {
    if (!m_vk)
        return;
    if (m_gpu) {
        vkDeviceWaitIdle(m_vk->device());
        destroyFrames();
        pl_dispatch_destroy(&m_dispatch);
        pl_renderer_destroy(&m_renderer);
        pl_mpv_user_shader_destroy(&m_hook);
    }
    if (m_ready)
        vkDestroySemaphore(m_vk->device(), m_ready, nullptr);
    m_ready = VK_NULL_HANDLE;
    m_viewParams.fill(nullptr);
    m_pts = nullptr;
    m_vk = nullptr;
    m_gpu = nullptr;
}

void HookRenderer::setSize(int width, int height) {
    if (width == m_width && height == m_height)
        return;
    m_width = width;
    m_height = height;
    updateViewport();
    if (m_target && m_vk) {
        vkDeviceWaitIdle(m_vk->device());
        destroyFrames();
    }
}

// All six parameters opt in. Use the authored bounds for every resize,
// even after passing the rounded pixel origin back to the Hook.
void HookRenderer::updateViewport() {
    m_viewport = {0, 0, m_width, m_height};
    if (m_width <= 0 || m_height <= 0 ||
        std::ranges::any_of(m_viewParams, [](auto p) { return !p; }))
        return;
    const float l = m_viewParams[0]->initial.f, t = m_viewParams[1]->initial.f;
    const float r = m_viewParams[2]->initial.f, b = m_viewParams[3]->initial.f;
    if (!(0 <= l && l < r && r <= 1 && 0 <= t && t < b && b <= 1))
        return;
    // Preserve transparent neighbours for filtering, and keep hit-test tiles
    // anchored to the same pixels as the full-size surface.
    const int x =
        std::max(0, int(std::floor(l * m_width)) - 2) / kTileSize * kTileSize;
    const int y =
        std::max(0, int(std::floor(t * m_height)) - 2) / kTileSize * kTileSize;
    auto endTile = [](float edge, int size) {
        const int padded = int(std::ceil(edge * size)) + 2;
        return std::min(size, (padded + kTileSize - 1) / kTileSize * kTileSize);
    };
    const int right = endTile(r, m_width);
    const int bottom = endTile(b, m_height);
    m_viewport = {x, y, right - x, bottom - y};
    m_viewParams[0]->data->f = float(x) / m_width;
    m_viewParams[1]->data->f = float(y) / m_height;
    m_viewParams[4]->data->f = float(m_width);
    m_viewParams[5]->data->f = float(m_height);
    LAY_LOG("Hook drawing area: %dx%d at %d,%d on %dx%d", m_viewport.w,
            m_viewport.h, x, y, m_width, m_height);
}

bool HookRenderer::createFrames() {
    pl_tex_params in{};
    in.w = m_viewport.w;
    in.h = m_viewport.h;
    in.format = pl_find_named_fmt(m_gpu, "rgba8");
    in.sampleable = true;
    in.blit_dst = true;
    if (!in.format || !(m_background = pl_tex_create(m_gpu, &in)))
        return false;
    const float clear[4] = {};
    pl_tex_clear(m_gpu, m_background, clear);

    m_color = m_vk->createTexture(m_viewport.w, m_viewport.h,
                                  VK_FORMAT_R8G8B8A8_UNORM, true,
                                  VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    if (!m_color.set)
        return false;
    pl_vulkan_wrap_params wrap{};
    wrap.image = m_color.image;
    wrap.width = m_viewport.w;
    wrap.height = m_viewport.h;
    wrap.format = VK_FORMAT_R8G8B8A8_UNORM;
    wrap.usage = kTargetUsage;
    m_target = pl_vulkan_wrap(m_gpu, &wrap);
    if (!m_target)
        return false;
    // Same vertex layout as ASS quads; the RGBA texture is already
    // premultiplied.
    const float l = m_viewport.x, t = m_viewport.y;
    const float r = l + m_viewport.w, b = t + m_viewport.h;
    const float cx = m_width * .5f, cy = m_height * .5f;
    const float vertices[4][11] = {{l, t, 0, 0, 1, 1, 1, 1, cx, cy, .5f},
                                   {r, t, 1, 0, 1, 1, 1, 1, cx, cy, .5f},
                                   {l, b, 0, 1, 1, 1, 1, 1, cx, cy, .5f},
                                   {r, b, 1, 1, 1, 1, 1, 1, cx, cy, .5f}};
    if (!m_vk->ensureDynamicBuffer(m_quad, sizeof(vertices),
                                   VK_BUFFER_USAGE_VERTEX_BUFFER_BIT))
        return false;
    std::memcpy(m_quad.mapped, vertices, sizeof(vertices));
    return true;
}

// Damage covers the drawing area, but only tiles containing visible pixels
// should receive pointer events. Read one flag per tile, independently of Hook
// format.
bool HookRenderer::updateHitRegions() {
    const int cols = (m_viewport.w + kTileSize - 1) / kTileSize;
    const int rows = (m_viewport.h + kTileSize - 1) / kTileSize;
    if (!m_hitMask) {
        pl_tex_params mask{};
        mask.w = cols;
        mask.h = rows;
        mask.format =
            pl_find_fmt(m_gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_STORABLE);
        mask.storable = true;
        mask.host_readable = true;
        if (!mask.format || !(m_hitMask = pl_tex_create(m_gpu, &mask)))
            return false;
        m_cells.resize(static_cast<size_t>(cols) * rows);
    }
    pl_shader_desc images[2]{};
    images[0].desc = {.name = "overlay", .type = PL_DESC_SAMPLED_TEX};
    images[0].binding.object = m_target;
    images[1].desc = {.name = "hits",
                      .type = PL_DESC_STORAGE_IMG,
                      .access = PL_DESC_ACCESS_WRITEONLY};
    images[1].binding.object = m_hitMask;
    pl_custom_shader shader{};
    shader.description = "Overlay hit regions";
    // Each workgroup tests one tile. Each lane gathers the exact alpha
    // values of a 2x2 block; clamp-to-edge handles the last partial tile.
    shader.header = "shared uint tileHit;";
    shader.body = R"(
        if (gl_LocalInvocationIndex == 0u) tileHit = 0u;
        barrier();
        vec2 uv = (vec2(gl_GlobalInvocationID.xy) * 2.0 + 1.0)
                        / vec2(textureSize(overlay, 0));
        if (any(greaterThan(textureGather(overlay, uv, 3), vec4(0.0))))
            atomicOr(tileHit, 1u);
        barrier();
        if (gl_LocalInvocationIndex == 0u)
            imageStore(hits, ivec2(gl_WorkGroupID.xy), vec4(float(tileHit)));
    )";
    shader.compute = true;
    shader.compute_shmem = sizeof(uint32_t);
    shader.compute_group_size[0] = shader.compute_group_size[1] = kTileSize / 2;
    shader.descriptors = images;
    shader.num_descriptors = 2;
    auto pass = pl_dispatch_begin(m_dispatch);
    if (!pl_shader_custom(pass, &shader)) {
        pl_dispatch_abort(m_dispatch, &pass);
        return false;
    }
    pl_dispatch_compute_params draw{.shader = &pass,
                                    .dispatch_size = {cols, rows, 1}};
    pl_tex_transfer_params read{};
    read.tex = m_hitMask;
    read.ptr = m_cells.data();
    if (!pl_dispatch_compute(m_dispatch, &draw) ||
        !pl_tex_download(m_gpu, &read))
        return false;
    for (int y = 0; y < rows; ++y) {
        for (int x = 0; x < cols;) {
            if (!m_cells[y * cols + x]) {
                ++x;
                continue;
            }
            const int start = x++;
            while (x < cols && m_cells[y * cols + x])
                ++x;
            m_hitRegions.push_back(
                {m_viewport.x + start * kTileSize, m_viewport.y + y * kTileSize,
                 std::min(x * kTileSize, m_viewport.w) - start * kTileSize,
                 std::min(kTileSize, m_viewport.h - y * kTileSize)});
        }
    }
    return true;
}

void HookRenderer::prepare(int64_t) {
    contentChanged = !m_rendered || *m_rendered != m_seconds;
    lastRegions.clear();
    if (m_width > 0 && m_height > 0)
        lastRegions.push_back(m_viewport);
}

void HookRenderer::recordUploads(VkCommandBuffer) {
    if (!contentChanged || lastRegions.empty())
        return;
    m_hitRegions.clear();
    if (!m_target && !createFrames()) {
        LAY_ERR("Failed to allocate libplacebo Hook frames");
        destroyFrames();
        return;
    }
    // beginFrame has waited for the previous draw fence. Release this image
    // back to libplacebo, then order the new draw after its render submission.
    if (m_held) {
        pl_vulkan_release_params release{};
        release.tex = m_target;
        release.qf = m_vk->queueFamily();
        release.layout = m_valid ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                 : VK_IMAGE_LAYOUT_UNDEFINED;
        pl_vulkan_release_ex(m_gpu, &release);
        m_held = false;
    }
    m_valid = false;
    if (m_pts)
        m_pts->f = m_seconds;
    auto src = rgbaFrame(m_background), dst = rgbaFrame(m_target);
    dst.repr.alpha = PL_ALPHA_PREMULTIPLIED;
    auto params = pl_render_fast_params;
    params.hooks = &m_hook;
    params.num_hooks = 1;
    params.background_transparency = 1;
    if (!pl_render_image(m_renderer, &src, &dst, &params)) {
        LAY_ERR("Failed to render libplacebo Hook");
        return;
    }
    if (m_hitTesting && !updateHitRegions())
        LAY_ERR("Failed to read Hook hit regions");
    pl_vulkan_hold_params hold{};
    hold.tex = m_target;
    hold.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    hold.qf = m_vk->queueFamily();
    hold.semaphore.sem = m_ready;
    if (!pl_vulkan_hold_ex(m_gpu, &hold))
        return;
    m_held = true;
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    VkSubmitInfo wait{.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                      .waitSemaphoreCount = 1,
                      .pWaitSemaphores = &m_ready,
                      .pWaitDstStageMask = &stage};
    if (vkQueueSubmit(m_vk->queue(), 1, &wait, VK_NULL_HANDLE) != VK_SUCCESS)
        return;
    m_valid = true;
    m_rendered = m_seconds;
}

void HookRenderer::recordDraws(VkCommandBuffer cmd, float offsetX,
                               float offsetY, int screenW, int screenH,
                               const RenderTransition &transition) {
    if (!m_valid)
        return;
    float push[] = {offsetX,
                    offsetY,
                    static_cast<float>(screenW),
                    static_cast<float>(screenH),
                    transition.progress,
                    static_cast<float>(transition.effect),
                    transition.amplitude,
                    1.0f / m_viewport.h};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_vk->pipeline());
    vkCmdPushConstants(cmd, m_vk->pipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT,
                       0, sizeof(push), push);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            m_vk->pipelineLayout(), 0, 1, &m_color.set, 0,
                            nullptr);
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &m_quad.buffer, &offset);
    vkCmdDraw(cmd, 4, 1, 0, 0);
}
