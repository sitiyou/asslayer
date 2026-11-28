#include "core/app/Application.hpp"
#include "core/renderer/AssRenderer.hpp"
#include "core/renderer/HookRenderer.hpp"
#include "core/renderer/ShaderRenderer.hpp"
#include "core/utils/Logger.hpp"
#include "core/wayland/LayerShellProtocol.hpp"
#include "wlr-layer-shell-unstable-v1-cpp.h"

#include <wayland-client.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <linux/input-event-codes.h>
#include <poll.h>
#include <stdexcept>
#include <sys/eventfd.h>
#include <unistd.h>

static const wl_callback_listener frameListener = {Application::frameDone};

// CLOCK_MONOTONIC milliseconds, same clock source as wl_callback timestamps.
static int64_t nowMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

static double nowSeconds() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + ts.tv_nsec * 1e-9;
}

Application::Application(const std::string &surfaceNamespace)
    : m_namespace(surfaceNamespace) {
    if (m_namespace.empty() || m_namespace.find('\0') != std::string::npos) {
        throw std::invalid_argument(
            "namespace must be non-empty and contain no NUL bytes");
    }
    if (!initWayland()) {
        throw std::runtime_error("Failed to initialize Wayland");
    }
    if (!initInput()) {
        throw std::runtime_error("Failed to initialize input");
    }
    if (!initRenderer()) {
        throw std::runtime_error("Failed to initialize ASS renderer");
    }
    m_commandFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (m_commandFd < 0) {
        LAY_ERR("Command wakeup unavailable: %s", strerror(errno));
    }
    LAY_LOG("application initialized");
}

Application::~Application() {
    LAY_LOG("application shutting down");
    if (m_commandFd >= 0) {
        close(m_commandFd);
    }
    cancelFrameCallback();
    if (m_vk.device()) {
        vkDeviceWaitIdle(m_vk.device());
    }
}

void Application::run() {
    LAY_LOG("starting application");

    while (m_running) {
        if (!m_surface.isConfigured()) {
            LAY_LOG("layer surface re-initializing");
            cancelFrameCallback();
            if (!initWayland()) {
                LAY_ERR("failed to re-initialize layer surface");
                m_running = false;
                break;
            }
            if (m_state.locked || m_state.hidden) {
                m_regionMgr.clear(m_waylandCtx.compositor, m_surface.surface());
            }
        }

        mainLoop();
    }

    m_uiMgr.closeNow();
    setInputInteractive(false);
    clearDisplay();
    m_waylandCtx.flush();
    LAY_LOG("application stopped");
}

bool Application::initWayland() {
    const bool reinitialize = m_vk.device() != VK_NULL_HANDLE;
    if (reinitialize) {
        vkDeviceWaitIdle(m_vk.device());
        m_uiMgr.shutdown();
        m_renderMgr.shutdown();
        m_vk.shutdown();
    }
    wl_output *output = nullptr;
    if (!m_waylandCtx.outputs.empty()) {
        output = m_waylandCtx.outputs[0].output;
    }

    LayerSurfaceConfig surfCfg;
    surfCfg.namespaceName = m_namespace;
    surfCfg.anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                     ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                     ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                     ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
    surfCfg.exclusiveZone = -1;
    surfCfg.keyboardInteractivity =
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE;

    if (!m_surface.initialize(m_waylandCtx, output,
                              ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, surfCfg)) {
        LAY_ERR("Failed to initialize layer surface");
        return false;
    }

    if (!initVulkan()) {
        LAY_ERR("Failed to initialize Vulkan");
        return false;
    }

    if (reinitialize) {
        if (!m_renderMgr.initialize(m_vk) || !m_uiMgr.initialize(m_vk)) {
            return false;
        }
        m_renderMgr.setSize(m_vk.width(), m_vk.height());
        m_renderMgr.reset();
    }
    m_damageGrid.setSurfaceSize(m_surface.width(), m_surface.height());

    m_surface.setConfigureCallback(
        [this](int width, int height) { onSurfaceConfigure(width, height); });

    return true;
}

bool Application::initVulkan() {
    return m_vk.initialize(m_waylandCtx.display, m_surface.surface(),
                           m_surface.width(), m_surface.height());
}

bool Application::initRenderer() {
    auto renderer = std::make_unique<AssRenderer>("");
    if (!renderer->initialize(m_vk)) {
        LAY_ERR("Failed to initialize ASS renderer");
        return false;
    }

    m_assRenderer = renderer.get();
    m_renderMgr.setSize(m_vk.width(), m_vk.height());
    m_renderMgr.addRenderer(std::move(renderer));

    if (!m_uiMgr.initialize(m_vk)) {
        LAY_ERR("Failed to initialize UI manager");
        return false;
    }
    m_uiMgr.setActionCallback(
        [this](const std::string &action) { onUiAction(action); });

    LAY_LOG("ASS renderer initialized");
    return true;
}

bool Application::initInput() {
    if (!m_inputMgr.initialize(m_waylandCtx.seat)) {
        LAY_ERR("Failed to initialize input manager");
        return false;
    }

    m_cursorMgr.initialize(m_waylandCtx.compositor, m_waylandCtx.shm);

    m_inputMgr.setMotionCallback(
        [this](double x, double y) { onPointerMotion(x, y); });

    m_inputMgr.setButtonCallback(
        [this](uint32_t button, uint32_t state, double x, double y) {
            onPointerButton(button, state, x, y);
        });

    m_inputMgr.setEnterCallback([this](uint32_t) {
        updateCursor();
        setInputInteractive(true);
    });

    m_inputMgr.setLeaveCallback([this]() {
        m_uiMgr.requestClose(); // pointer left the input region
        setInputInteractive(false);
    });

    m_keyboardMgr.initialize(m_waylandCtx.keyboard);
    m_keyboardMgr.setKeyCallback(
        [this](uint32_t key, uint32_t state, uint32_t mods) {
            onKey(key, state, mods);
        });

    LAY_LOG("input initialized");
    return true;
}

void Application::mainLoop() {
    while (m_running && m_surface.isConfigured()) {
        processState();

        while (!m_waylandCtx.prepareRead()) {
            if (m_waylandCtx.dispatchPending() < 0) {
                LAY_ERR("Wayland dispatch error");
                m_running = false;
                return;
            }
        }
        m_waylandCtx.flush();

        pollfd fds[] = {{m_waylandCtx.displayFd(), POLLIN, 0},
                        {m_commandFd, POLLIN, 0}};
        int ret = poll(fds, 2, 16);
        if (ret < 0) {
            if (errno == EINTR) {
                m_waylandCtx.cancelRead();
                continue;
            }
            LAY_ERR("poll failed: %s", strerror(errno));
            m_waylandCtx.cancelRead();
            m_running = false;
            break;
        }

        if (fds[1].revents & POLLIN) {
            eventfd_t count;
            while (eventfd_read(m_commandFd, &count) < 0 && errno == EINTR) {
            }
        }
        if (fds[0].revents & POLLIN) {
            if (m_waylandCtx.readEvents() < 0) {
                LAY_ERR("Wayland read events error");
                m_running = false;
                break;
            }
            if (m_waylandCtx.dispatchPending() < 0) {
                LAY_ERR("Wayland dispatch error");
                m_running = false;
                break;
            }
        } else if (fds[0].revents) {
            // POLLERR/POLLHUP/POLLNVAL: connection lost
            LAY_ERR("Wayland connection lost (revents=0x%x)", fds[0].revents);
            m_waylandCtx.cancelRead();
            m_running = false;
            break;
        } else {
            m_waylandCtx.cancelRead();
        }
    }
}

void Application::processState() {
    // Fire first-time transition side effects here, not on frame timing.
    bool prevPaused = m_state.paused;
    bool prevHidden = m_state.hidden;
    bool prevLocked = m_state.locked;

    if (m_processCommands) {
        m_processCommands();
    }

    if (m_openMenuRequested) {
        m_openMenuRequested = false;
        m_uiMgr.openAt(m_openMenuX, m_openMenuY);
    }

    if (m_state.hidden != prevHidden) {
        if (m_state.hidden) {
            m_uiMgr.closeNow();
            setInputInteractive(false);
            m_regionMgr.clear(m_waylandCtx.compositor, m_surface.surface());
        } else {
            m_renderMgr.reset();
        }
        m_transition.start(!m_state.hidden, nowMs());
        m_hideFinalized = false;
        m_introPlayed = true;
    }
    const double currentSeconds = nowSeconds();
    if (m_state.paused && !prevPaused) {
        m_freezeTimestampMs = nowMs() - m_state.startTimeMs;
        m_shaderFreeze = currentSeconds -
                         m_shaderEpoch.value_or(m_state.startTimeMs / 1000.0);
    }
    if (!m_state.paused && prevPaused && (m_shaderEpoch || m_hookRenderer) &&
        !m_pendingShaderTime) {
        m_shaderEpoch = currentSeconds - m_shaderFreeze;
    }
    if (m_pendingShaderTime) {
        m_shaderFreeze = *m_pendingShaderTime;
        m_shaderEpoch = currentSeconds - *m_pendingShaderTime;
        m_pendingShaderTime.reset();
    }
    if (m_state.locked != prevLocked) {
        m_renderMgr.reset();
        if (m_state.locked) {
            m_uiMgr.closeNow();
        }
        updateCursor();
        if (m_state.locked && m_surface.isConfigured()) {
            m_regionMgr.clear(m_waylandCtx.compositor, m_surface.surface());
            setInputInteractive(false);
        }
    }

    // Swapchain recreation on layer configure (safe here, outside dispatch).
    if (m_vk.isDirty() && m_surface.isConfigured()) {
        cancelFrameCallback();
        m_vk.resize(m_surface.width(), m_surface.height());
        m_renderMgr.setSize(m_vk.width(), m_vk.height());
        m_renderMgr.reset();
    }

    m_transition.update(nowMs());
    if (m_state.hidden && !m_hideFinalized && !m_transition.isActive() &&
        !m_uiMgr.isActive()) {
        m_hideFinalized = clearDisplay();
    }

    if (!m_frameCallback) {
        int64_t ts = m_state.paused ? m_freezeTimestampMs
                                    : nowMs() - m_state.startTimeMs;
        produceFrame(ts);
    }
}

void Application::frameDone(void *data, wl_callback *, uint32_t time) {
    auto *self = static_cast<Application *>(data);
    self->cancelFrameCallback();
    self->onFrame(time);
}

void Application::onFrame(uint32_t time) {
    int64_t timestampMs =
        m_state.paused ? m_freezeTimestampMs
                       : static_cast<int64_t>(time) - m_state.startTimeMs;

    produceFrame(timestampMs);
}

bool Application::isFrameNeeded() const {
    return m_running && m_surface.isConfigured() && m_vk.isReady() &&
           (!m_state.hidden || m_transition.isActive() || m_uiMgr.isActive()) &&
           (!m_state.paused || !m_renderMgr.hasRendered() ||
            (!m_state.hidden && m_shaderRenderer &&
             m_shaderRenderer->needsUpload()) ||
            m_dragMgr.isDragging() || m_renderMgr.hasOffsetChanged() ||
            m_uiMgr.isActive() || m_transition.isActive());
}

void Application::produceFrame(int64_t timestampMs) {
    auto dragState = m_dragMgr.state();
    m_state.dragOffsetX = dragState.offsetX;
    m_state.dragOffsetY = dragState.offsetY;
    m_renderMgr.setOffset(dragState.offsetX, dragState.offsetY);

    if (!isFrameNeeded()) {
        return;
    }

    bool showLyrics = !m_state.hidden || m_transition.isActive();
    if (showLyrics) {
        if (m_shaderRenderer || m_hookRenderer) {
            const double seconds =
                m_state.paused
                    ? m_shaderFreeze
                    : nowSeconds() -
                          m_shaderEpoch.value_or(m_state.startTimeMs / 1000.0);
            if (m_hookRenderer) {
                m_hookRenderer->setHitTesting(!m_state.locked && !m_state.hidden);
                m_hookRenderer->setPlaybackTime(seconds);
            } else
                m_shaderRenderer->setPlaybackTime(seconds);
        }
        m_renderMgr.prepare(timestampMs);
    }
    // Glyphs appearing for the first time animate in; this must be decided
    // after prepare() so it sees this frame's real content.
    if (!m_introPlayed && !m_state.hidden && !m_transition.isActive() &&
        !m_renderMgr.regions().empty()) {
        m_introPlayed = true;
        m_transition.reveal(nowMs());
    }
    m_renderMgr.setTransition({m_transition.effect(), m_transition.progress(),
                               m_transition.amplitude()});
    // Menu state (open/close) is updated here, so this must run before the
    // early-return checks below.
    m_uiMgr.newFrame();

    // Switch between the default cursor (menu open) and the hover cursor.
    if (m_uiMenuWasOpen != m_uiMgr.isMenuOpen()) {
        m_uiMenuWasOpen = m_uiMgr.isMenuOpen();
        updateCursor();
    }

    if (!m_renderMgr.hasContentChanged() && !m_dragMgr.isDragging() &&
        !m_renderMgr.hasOffsetChanged() && !m_uiMgr.isActive() &&
        m_renderMgr.hasRendered() && !m_transition.isActive()) {
        return;
    }

    // wl_surface_frame must precede the present commit (WSI attaches inside
    // vkQueuePresentKHR).
    requestFrame();

    if (!m_vk.beginFrame()) {
        cancelFrameCallback();
        m_renderMgr.reset();
        return;
    }

    if (showLyrics) {
        m_renderMgr.recordUploads(m_vk.commandBuffer());
    }
    m_vk.beginRenderPass();
    if (showLyrics) {
        m_renderMgr.recordDraws(m_vk.commandBuffer());
    }
    // Menu is drawn in surface coordinates (no drag offset), so it stays put
    // while the subtitles are dragged.
    m_uiMgr.render(m_vk.commandBuffer());

    // Damage grid (current+previous cells) so moved-away content is
    // re-composited too.
    m_damageGrid.beginFrame();
    if (showLyrics) {
        for (const auto &rect : m_renderMgr.regions()) {
            m_damageGrid.addRegion(rect.x, rect.y, rect.w, rect.h);
        }
    }
    if (m_uiMgr.isMenuOpen()) {
        m_damageGrid.addRegion(m_uiMgr.menuRect().x, m_uiMgr.menuRect().y,
                               m_uiMgr.menuRect().w, m_uiMgr.menuRect().h);
    }
    updateInputRegion();
    // Glyphs move outside their resting regions while animating, which the
    // damage grid does not cover; present full-surface damage until settled.
    bool presented =
        m_vk.endFrame(m_transition.isActive() ? std::vector<RenderRect>{}
                                              : m_damageGrid.buildDamage());

    if (!presented || m_vk.isDirty()) {
        cancelFrameCallback();
        m_renderMgr.reset();
    }

    m_frameRateLimiter.wait();
}

void Application::updateInputRegion() {
    if (!m_surface.isConfigured()) {
        return;
    }
    // Locked makes the overlay click-through; an open menu (e.g. opened from
    // the tray) is the only area that stays interactive, so the region is
    // cleared once it is gone.
    if (m_state.locked && !m_uiMgr.isMenuOpen()) {
        m_regionMgr.clear(m_waylandCtx.compositor, m_surface.surface());
        return;
    }
    if (m_transition.isActive()) {
        // Glyphs are in motion, so any region would only approximate them;
        // stay click-through until the overlay settles (the last animation
        // frame runs with an identity transform and restores the region).
        m_regionMgr.clear(m_waylandCtx.compositor, m_surface.surface());
        return;
    }

    std::vector<RenderRect> regions;
    if (!m_state.locked && !m_state.hidden) {
        if (m_hookRenderer) {
            for (auto rect : m_hookRenderer->hitRegions()) {
                rect.x += static_cast<int>(m_state.dragOffsetX);
                rect.y += static_cast<int>(m_state.dragOffsetY);
                regions.push_back(rect);
            }
        } else if (m_renderMgr.hasContentChanged()) {
            // Grid cells were populated in produceFrame (before the present).
            regions = m_damageGrid.buildRegions();
        } else {
            regions = m_renderMgr.regions();
        }
    }
    // The menu must stay interactive: merge its rect into the input region.
    if (m_uiMgr.isMenuOpen()) {
        regions.push_back(m_uiMgr.menuRect());
    }
    m_regionMgr.update(m_waylandCtx.compositor, m_surface.surface(), regions,
                       m_surface.width(), m_surface.height());
}

void Application::onPointerMotion(double x, double y) {
    m_uiMgr.onPointerMotion(x, y);
    m_dragMgr.onMotion(x, y);
}

void Application::onPointerButton(uint32_t button, uint32_t state, double x,
                                  double y) {
    const bool pressed = (state == WL_POINTER_BUTTON_STATE_PRESSED);
    if (m_uiMgr.isMenuOpen()) {
        // The menu owns the pointer: item clicks and outside-clicks are fed
        // to imgui (outside clicks close the popup); never start a drag here.
        m_uiMgr.onPointerButton(static_cast<int>(button), pressed);
        updateCursor();
        return;
    }
    if (button == BTN_RIGHT && pressed && !m_dragMgr.isDragging()) {
        // Open the cached menu instantly; ask Python to rebuild the content
        // with fresh state, which replaces the items on the next frame.
        m_uiMgr.openAt(x, y);
        if (m_uiEventSink) {
            m_uiEventSink("menu_requested");
        }
        updateCursor();
        return;
    }
    m_dragMgr.onButton(button, state, x, y);
    updateCursor();
}

void Application::onKey(uint32_t key, uint32_t state, uint32_t mods) {
    LAY_LOG("key: keycode=%u state=%s mods=0x%x", key,
            state == WL_KEYBOARD_KEY_STATE_PRESSED ? "pressed" : "released",
            mods);
    // ESC is consumed by the open menu (never forwarded to Python).
    if (m_uiMgr.isMenuOpen() && key == KEY_ESC &&
        state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        m_uiMgr.requestClose();
        return;
    }
    if (m_keyEventSink) {
        m_keyEventSink(KeyEvent{key, state, mods});
    }
}

void Application::setInputInteractive(bool on) {
    if (m_keyboardInteractive == on) {
        return;
    }
    m_keyboardInteractive = on;
    // ON_DEMAND keeps pointer focus region-bound: EXCLUSIVE forces full-screen
    // focus in Hyprland, bypassing the input region.
    m_surface.setKeyboardInteractivity(
        on ? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND
           : ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    LAY_DEBUG("keyboard interactivity -> %s", on ? "ON_DEMAND" : "NONE");
}

void Application::removeOverlay() {
    if (m_hookRenderer || m_shaderRenderer) {
        vkDeviceWaitIdle(m_vk.device());
        if (m_hookRenderer)
            m_renderMgr.removeRenderer(m_hookRenderer);
        if (m_shaderRenderer)
            m_renderMgr.removeRenderer(m_shaderRenderer);
        m_hookRenderer = nullptr;
        m_shaderRenderer = nullptr;
    }
}

bool Application::loadHookContent(std::string content) {
    auto hook = std::make_unique<HookRenderer>(std::move(content));
    if (!hook->initialize(m_vk)) {
        LAY_ERR("Failed to load libplacebo Hook; check shader syntax and "
                "Vulkan device features");
        return false;
    }
    removeOverlay();
    m_assRenderer->loadContent("");
    if (!m_shaderEpoch && !m_state.startTimeMs && !m_pendingShaderTime)
        setPlaybackTime(0.0);
    m_hookRenderer = hook.get();
    m_renderMgr.addRenderer(std::move(hook));
    m_renderMgr.reset();
    LAY_LOG("Loaded libplacebo Hook");
    return true;
}

void Application::clearInput() {
    // Present before retiring GPU resources or preparing the next input.
    cancelFrameCallback();
    if (!m_state.hidden && !m_uiMgr.isActive())
        clearDisplay();
    removeOverlay();
    m_assRenderer->loadContent("");
    m_renderMgr.reset();
}

void Application::loadAssContent(const std::string &content) {
    removeOverlay();
    m_assRenderer->loadContent(content);
    m_renderMgr.reset();
    LAY_LOG("Loaded ASS content (%zu bytes)", content.size());
}

bool Application::loadShaderContent(ShaderScene scene) {
    auto renderer = std::make_unique<ShaderRenderer>(std::move(scene));
    if (m_shaderRenderer && m_shaderRenderer->updateResources(*renderer)) {
        m_renderMgr.reset();
        return true;
    }
    if (!renderer->initializeReplacing(m_vk, m_shaderRenderer)) {
        LAY_ERR("Failed to initialize shader overlay scene");
        return false;
    }
    removeOverlay();
    m_assRenderer->loadContent("");
    m_shaderRenderer = renderer.get();
    m_renderMgr.addRenderer(std::move(renderer));
    m_renderMgr.reset();
    return true;
}

void Application::setStartTime(int64_t value) {
    m_state.startTimeMs = value;
    m_shaderEpoch.reset();
    m_shaderFreeze = nowSeconds() - value / 1000.0;
    if (m_shaderRenderer || m_hookRenderer) {
        m_renderMgr.reset();
    }
}

void Application::setPlaybackTime(double value) {
    m_pendingShaderTime = value;
    if (m_shaderRenderer || m_hookRenderer) {
        m_renderMgr.reset();
    }
}

void Application::setUiMenuItems(std::vector<UiMenuItem> items) {
    m_uiMgr.setMenuItems(std::move(items));
    LAY_DEBUG("UI menu items updated");
}

void Application::openUiMenu(double x, double y) {
    m_openMenuX = x;
    m_openMenuY = y;
    m_openMenuRequested = true;
}

void Application::onUiAction(const std::string &action) {
    if (m_uiEventSink) {
        m_uiEventSink(action);
    }
}

void Application::resetDrag() {
    m_dragMgr.reset();
    m_renderMgr.setOffset(0.0, 0.0);
    LAY_DEBUG("drag offset reset");
}

void Application::wakeForCommands() const {
    // A single read drains all notifications. A full counter is already
    // readable.
    if (m_commandFd >= 0) {
        while (eventfd_write(m_commandFd, 1) < 0 && errno == EINTR) {
        }
    }
}

void Application::requestStop() {
    m_running = false;
    wakeForCommands();
}

void Application::setTargetFps(int fps) {
    m_state.targetFps = fps;
    m_frameRateLimiter.setTargetFps(fps);
    LAY_LOG("target FPS set to %d", fps);
}

void Application::setTransitionConfig(TransitionEffect effect, int durationMs,
                                      int amplitude) {
    m_transition.configure(effect, durationMs, amplitude);
    LAY_LOG("transition: effect=%s duration=%dms amplitude=%d",
            Transition::nameOf(effect), durationMs, amplitude);
}

void Application::requestFrame() {
    cancelFrameCallback();
    m_frameCallback = wl_surface_frame(m_surface.surface());
    wl_callback_add_listener(m_frameCallback, &frameListener, this);
}

void Application::cancelFrameCallback() {
    if (m_frameCallback) {
        wl_callback_destroy(m_frameCallback);
        m_frameCallback = nullptr;
    }
}

bool Application::clearDisplay() {
    cancelFrameCallback();
    if (!m_surface.isConfigured()) {
        return false;
    }
    m_regionMgr.clear(m_waylandCtx.compositor, m_surface.surface());
    if (!m_vk.presentTransparent()) {
        return false;
    }
    m_renderMgr.reset();
    return true;
}

void Application::updateCursor() {
    if (!m_inputMgr.hasSurface()) {
        return;
    }

    wl_pointer *pointer = m_inputMgr.pointer();
    uint32_t serial = m_inputMgr.enterSerial();
    if (!pointer || !serial) {
        return;
    }

    if (m_uiMgr.isMenuOpen()) {
        // Menu open: show the default arrow instead of the hover hand (also
        // while locked, otherwise the menu would be unusable).
        m_cursorMgr.setDefaultCursor(pointer, serial);
    } else if (m_state.locked) {
        m_cursorMgr.restoreCursor(pointer, serial); // locked: hidden cursor
    } else if (m_dragMgr.isDragging()) {
        m_cursorMgr.setGrabbingCursor(pointer, serial);
    } else {
        m_cursorMgr.setHoverCursor(pointer, serial);
    }
}

void Application::onSurfaceConfigure(int width, int height) {
    LAY_LOG("surface resized: %dx%d", width, height);
    m_damageGrid.setSurfaceSize(width, height);
    m_vk.markDirty();
}
