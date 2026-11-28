#include "core/app/ApplicationController.hpp"
#include "core/utils/Logger.hpp"

#include <cmath>
#include <stdexcept>
#include <utility>

ApplicationController::~ApplicationController() {
    stop();
    join();
}

void ApplicationController::start() {
    if (m_thread.joinable()) {
        if (m_app.m_running) {
            return;
        }
        join();
    }

    m_app.m_processCommands = [this]() { processPendingCommands(); };
    m_app.m_keyEventSink = [this](const KeyEvent &event) {
        pushKeyEvent(event);
    };
    m_app.m_uiEventSink = [this](const std::string &event) {
        pushUiEvent(event);
    };

    m_app.m_running = true;
    m_thread = std::thread([this]() {
        LAY_LOG("ApplicationController: thread started");
        m_app.run();
        LAY_LOG("ApplicationController: thread exited");
    });
}

void ApplicationController::stop() {
    LAY_LOG("ApplicationController: stop requested");
    m_app.requestStop();
}

void ApplicationController::join() {
    if (m_thread.joinable()) {
        m_thread.join();
    }
}

void ApplicationController::clearInput() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_pendingClear = true;
    m_pendingAssContent.reset();
    m_pendingShader.reset();
    m_app.wakeForCommands();
}

void ApplicationController::setAssInput(const std::string &content) {
    if (content.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_pendingAssContent = content;
    m_pendingShader.reset();
    LAY_DEBUG("ApplicationController: pending ASS content (%zu bytes)",
              content.size());
    m_app.wakeForCommands();
}

namespace {
void validatePlaybackTime(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0 || seconds > 10'000'000) {
        throw std::invalid_argument(
            "playback time must be within 0..10000000 seconds");
    }
}
} // namespace

void ApplicationController::setShaderInput(ShaderScene scene,
                                           std::optional<double> playbackTime) {
    queueShader(std::move(scene), playbackTime);
}
void ApplicationController::setHookInput(std::string content,
                                         std::optional<double> playbackTime) {
    if (content.empty() || content.find('\0') != std::string::npos)
        throw std::invalid_argument(
            "expected nonempty Hook source without NUL bytes");
    queueShader(std::move(content), playbackTime);
}
void ApplicationController::queueShader(
    std::variant<ShaderScene, std::string> scene,
    std::optional<double> playbackTime) {
    if (playbackTime) {
        validatePlaybackTime(*playbackTime);
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_pendingAssContent.reset();
    if (playbackTime) {
        m_pendingPlaybackTime.reset();
    }
    m_pendingShader.emplace(std::move(scene), playbackTime);
    m_app.wakeForCommands();
}

void ApplicationController::setPlaybackTime(double seconds) {
    validatePlaybackTime(seconds);
    std::lock_guard<std::mutex> lock(m_mutex);
    m_pendingPlaybackTime = seconds;
    m_app.wakeForCommands();
}

void ApplicationController::setUiMenu(std::vector<UiMenuItem> items) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_pendingUiMenu = std::move(items);
    m_hasPendingUiMenu = true;
    m_app.wakeForCommands();
}

void ApplicationController::openUiMenu(double x, double y) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_pendingMenuX = x;
    m_pendingMenuY = y;
    m_hasPendingOpenMenu = true;
    m_app.wakeForCommands();
}

void ApplicationController::resetDrag() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_hasPendingResetDrag = true;
    m_app.wakeForCommands();
}

void ApplicationController::setStatus(const PendingUpdate &update) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (update.mask & PendingUpdate::PAUSED)
        m_pending.paused = update.paused;
    if (update.mask & PendingUpdate::HIDDEN)
        m_pending.hidden = update.hidden;
    if (update.mask & PendingUpdate::LOCKED)
        m_pending.locked = update.locked;
    if (update.mask & PendingUpdate::START_TIME)
        m_pending.startTimeMs = update.startTimeMs;
    if (update.mask & PendingUpdate::TARGET_FPS)
        m_pending.targetFps = update.targetFps;
    if (update.mask & PendingUpdate::TRANSITION) {
        m_pending.transitionEffect = update.transitionEffect;
        m_pending.transitionDurationMs = update.transitionDurationMs;
        m_pending.transitionAmplitude = update.transitionAmplitude;
    }
    m_pending.mask |= update.mask;
    m_app.wakeForCommands();
}

void ApplicationController::setTransition(TransitionEffect effect,
                                          int durationMs, int amplitude) {
    PendingUpdate update;
    update.transitionEffect = effect;
    update.transitionDurationMs = durationMs;
    update.transitionAmplitude = amplitude;
    update.mask = PendingUpdate::TRANSITION;
    setStatus(update);
}

void ApplicationController::processPendingCommands() {
    PendingUpdate pending;
    std::optional<std::string> assContent;
    std::optional<PendingShader> shader;
    std::optional<double> playbackTime;
    std::vector<UiMenuItem> uiMenu;
    bool clear;
    bool hasUiMenu = false;
    double menuX = 0.0;
    double menuY = 0.0;
    bool hasOpenMenu = false;
    bool hasResetDrag = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        clear = std::exchange(m_pendingClear, false);
        pending = m_pending;
        m_pending = {};
        assContent = std::exchange(m_pendingAssContent, std::nullopt);
        shader = std::exchange(m_pendingShader, std::nullopt);
        playbackTime = std::exchange(m_pendingPlaybackTime, std::nullopt);
        hasUiMenu = m_hasPendingUiMenu;
        m_hasPendingUiMenu = false;
        uiMenu = std::move(m_pendingUiMenu);
        hasOpenMenu = m_hasPendingOpenMenu;
        m_hasPendingOpenMenu = false;
        menuX = m_pendingMenuX;
        menuY = m_pendingMenuY;
        hasResetDrag = m_hasPendingResetDrag;
        m_hasPendingResetDrag = false;
    }

    if (pending.mask & PendingUpdate::PAUSED)
        m_app.setPaused(pending.paused);
    if (pending.mask & PendingUpdate::HIDDEN)
        m_app.setHidden(pending.hidden);
    if (pending.mask & PendingUpdate::LOCKED)
        m_app.setLocked(pending.locked);
    if (pending.mask & PendingUpdate::START_TIME)
        m_app.setStartTime(pending.startTimeMs);
    if (pending.mask & PendingUpdate::TARGET_FPS)
        m_app.setTargetFps(pending.targetFps);
    if (pending.mask & PendingUpdate::TRANSITION)
        m_app.setTransitionConfig(pending.transitionEffect,
                                  pending.transitionDurationMs,
                                  pending.transitionAmplitude);
    if (clear)
        m_app.clearInput();
    if (assContent && !assContent->empty())
        m_app.loadAssContent(*assContent);
    if (shader) {
        auto *hook = std::get_if<std::string>(&shader->scene);
        bool loaded = hook ? m_app.loadHookContent(std::move(*hook))
                           : m_app.loadShaderContent(std::move(
                                 std::get<ShaderScene>(shader->scene)));
        if (loaded && shader->playbackTime)
            m_app.setPlaybackTime(*shader->playbackTime);
    }
    if (playbackTime)
        m_app.setPlaybackTime(*playbackTime);
    if (hasUiMenu)
        m_app.setUiMenuItems(std::move(uiMenu));
    if (hasOpenMenu)
        m_app.openUiMenu(menuX, menuY);
    if (hasResetDrag)
        m_app.resetDrag();
}

void ApplicationController::pushKeyEvent(const KeyEvent &event) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_keyEvents.size() >= kMaxKeyEvents) {
        m_keyEvents.pop_front();
    }
    m_keyEvents.push_back(event);
}

std::vector<KeyEvent> ApplicationController::pollKeyEvents() {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<KeyEvent> events;
    events.reserve(m_keyEvents.size());
    while (!m_keyEvents.empty()) {
        events.push_back(m_keyEvents.front());
        m_keyEvents.pop_front();
    }
    return events;
}

void ApplicationController::pushUiEvent(const std::string &event) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_uiEvents.size() >= kMaxUiEvents) {
        m_uiEvents.pop_front();
    }
    m_uiEvents.push_back(event);
}

std::vector<std::string> ApplicationController::pollUiEvents() {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<std::string> events;
    events.reserve(m_uiEvents.size());
    while (!m_uiEvents.empty()) {
        events.push_back(m_uiEvents.front());
        m_uiEvents.pop_front();
    }
    return events;
}
