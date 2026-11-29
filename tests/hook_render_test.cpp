// Exercise the libplacebo-to-Vulkan handoff without a Wayland compositor.
// With Rewriter.hook, compare its 76.5 s subtitle to its empty opening frame.
#include "core/renderer/HookRenderer.hpp"
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string_view>

int main(int argc, char **argv) {
    std::string source = R"(//!PARAM PTS
//!TYPE DYNAMIC float
0

//!HOOK MAIN
//!BIND HOOKED
//!WHEN PTS 1.0 >
vec4 hook() {
    if (PTS > 3.0) {
        bool corner = all(equal(ivec2(HOOKED_pos * HOOKED_size),
                                ivec2(HOOKED_size) - 1));
        return vec4(0.0, 0.0, 0.0, corner ? 1.0 / 255.0 : 0.0);
    }
    if (HOOKED_pos.x < 0.5 || HOOKED_pos.y < 0.25)
        return HOOKED_tex(HOOKED_pos);
    return vec4(0.25, 0.0, 0.0, 0.5);
}
)";
    const bool cropped = argc > 1 && std::string_view(argv[1]) == "--cropped";
    const bool external = argc > 1 && !cropped;
    if (cropped) {
        std::string params;
        for (auto [name, initial] : {std::pair{"LEFT", "0.5"},
                                     {"TOP", "0.25"},
                                     {"RIGHT", "1"},
                                     {"BOTTOM", "1"},
                                     {"CANVAS_W", "0"},
                                     {"CANVAS_H", "0"}}) {
            params += std::string("//!PARAM OVERLAY_") + name +
                      "\n//!TYPE DYNAMIC float\n" + initial + "\n\n";
        }
        const auto condition = source.find("if (HOOKED_pos");
        const auto end = source.find(')', condition);
        source.replace(condition, end + 1 - condition, R"(
            vec2 canvas = vec2(OVERLAY_CANVAS_W, OVERLAY_CANVAS_H);
            vec2 uv = vec2(OVERLAY_LEFT, OVERLAY_TOP) + HOOKED_pos * HOOKED_size / canvas;
            if (uv.x < 0.5 || uv.y < 0.25))");
        source = params + source;
    }
    if (external) {
        std::ifstream input(argv[1], std::ios::binary);
        if (!input)
            return 1;
        source.assign(std::istreambuf_iterator<char>(input), {});
    }
    const int w = external ? 1920 : 96, h = external ? 1080 : 64;
    VulkanContext vk;
    if (!vk.initializeOffscreen(w, h))
        return 1;
    HookRenderer hook(std::move(source));
    if (!hook.initialize(vk))
        return 1;
    hook.setSize(w, h);
    auto render = [&](double t, int dx = 0, int dy = 0) {
        hook.setPlaybackTime(t);
        hook.prepare(0);
        if (!vk.beginOffscreenFrame())
            return std::vector<uint8_t>{};
        hook.recordUploads(vk.commandBuffer());
        vk.beginRenderPass();
        hook.recordDraws(vk.commandBuffer(), dx, dy, w, h, {});
        vk.endOffscreenFrame();
        return vk.readbackOffscreen();
    };
    const double t = external ? 76.5 : 2.0;
    const auto first = render(t);
    if (hook.hitRegions().empty())
        return 1;
    if (!external) {
        for (const auto &r : hook.hitRegions()) {
            if (r.x != w / 2 || r.w != w / 2 || r.y < h / 4)
                return 1;
        }
        if (hook.hitRegions().size() != 3)
            return 1;
    }
    const auto blank = render(0);
    if (!hook.hitRegions().empty())
        return 1;
    const auto seek = render(t), paused = render(t);
    if (first.empty() || first != seek || seek != paused || first == blank ||
        std::any_of(blank.begin(), blank.end(),
                    [](auto c) { return c != 0; })) {
        std::fprintf(stderr,
                     "Incorrect blank/active frame or nondeterministic seek\n");
        return 1;
    }
    if (!external) {
        auto i = 4 * ((h / 2) * w + 3 * w / 4);
        if (first[0] || first[3] || std::abs(first[i] - 64) > 1 ||
            std::abs(first[i + 3] - 128) > 1) {
            std::fprintf(stderr,
                         "Expected transparent and half-alpha red, got "
                         "(%d,%d), (%d,%d)\n",
                         first[0], first[3], first[i], first[i + 3]);
            return 1;
        }
    }
    const auto moved = render(t, 7, 5);
    if (moved.size() != paused.size() || moved == paused)
        return 1;
    for (int y = 5; y < h; ++y) {
        auto src = paused.begin() + 4 * (y - 5) * w;
        auto dst = moved.begin() + 4 * (y * w + 7);
        if (!std::equal(src, src + 4 * (w - 7), dst))
            return 1;
    }
    if (!external && !cropped) {
        // The single least-visible texel lands in a partial 16x16 edge tile.
        hook.setSize(w - 1, h - 1);
        render(4);
        const auto &hits = hook.hitRegions();
        if (hits.size() != 1 || hits[0].x != w - 16 || hits[0].y != h - 16 ||
            hits[0].w != 15 || hits[0].h != 15)
            return 1;
    }
    if (argc > 2)
        std::ofstream(argv[2], std::ios::binary)
            .write(reinterpret_cast<const char *>(first.data()), first.size());
    return 0;
}
