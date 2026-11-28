#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <variant>

#include "core/app/Application.hpp"
#include "core/renderer/ShaderRenderer.hpp"

struct PendingUpdate {
    bool paused = false;
    bool hidden = false;
    bool locked = false;
    int64_t startTimeMs = 0;
    int targetFps = -1;
    TransitionEffect transitionEffect = TransitionEffect::Fade;
    int transitionDurationMs = 0;
    int transitionAmplitude = 0;
    uint8_t mask = 0;

    enum Mask : uint8_t {
        PAUSED = 1 << 0,
        HIDDEN = 1 << 1,
        LOCKED = 1 << 2,
        START_TIME = 1 << 3,
        TARGET_FPS = 1 << 4,
        TRANSITION = 1 << 5,
    };
};

class ApplicationController {
  public:
    explicit ApplicationController(
        const std::string &surfaceNamespace = "asslayer")
        : m_app(surfaceNamespace) {}
    ~ApplicationController();

    ApplicationController(const ApplicationController &) = delete;
    ApplicationController &operator=(const ApplicationController &) = delete;

    void start();
    void stop();
    void join();

    void clearInput();
    void setAssInput(const std::string &content);
    void setHookInput(std::string content, std::optional<double> playbackTime);
    void setShaderInput(ShaderScene scene,
                        std::optional<double> playbackTime = std::nullopt);
    void setPlaybackTime(double seconds);
    void setStatus(const PendingUpdate &update);

    // Show/hide animation; applies on the render thread via the pending
    // command chain.
    void setTransition(TransitionEffect effect, int durationMs, int amplitude);
    const AppState &state() const { return m_app.state(); }

    // Menu content from Python; applied on the render thread via the pending
    // command chain (replaces the open menu's items on the next frame).
    void setUiMenu(std::vector<UiMenuItem> items);

    // Open the menu at surface coordinates, e.g. from the tray's ContextMenu.
    void openUiMenu(double x, double y);

    // Reset the drag offset back to the origin.
    void resetDrag();

    // Keyboard events captured on the render thread, drained from Python.
    void pushKeyEvent(const KeyEvent &event);
    std::vector<KeyEvent> pollKeyEvents();

    // UI (menu) actions captured on the render thread, drained from Python.
    void pushUiEvent(const std::string &event);
    std::vector<std::string> pollUiEvents();

  private:
    void queueShader(std::variant<ShaderScene, std::string> source,
                     std::optional<double> playbackTime);
    void processPendingCommands();

    Application m_app;
    std::thread m_thread;

    std::mutex m_mutex;
    PendingUpdate m_pending;
    bool m_pendingClear = false;
    std::optional<std::string> m_pendingAssContent;
    struct PendingShader {
        std::variant<ShaderScene, std::string> scene;
        std::optional<double> playbackTime;
    };
    std::optional<PendingShader> m_pendingShader;
    std::optional<double> m_pendingPlaybackTime;
    std::vector<UiMenuItem> m_pendingUiMenu;
    bool m_hasPendingUiMenu = false;

    double m_pendingMenuX = 0.0;
    double m_pendingMenuY = 0.0;
    bool m_hasPendingOpenMenu = false;
    bool m_hasPendingResetDrag = false;

    std::deque<KeyEvent> m_keyEvents;
    static constexpr size_t kMaxKeyEvents = 128;

    std::deque<std::string> m_uiEvents;
    static constexpr size_t kMaxUiEvents = 64;
};
