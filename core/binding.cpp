#include <pybind11/functional.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <utility>

#include "core/app/ApplicationController.hpp"
#include "core/renderer/Transition.hpp"
#include "core/types/Common.hpp"

namespace py = pybind11;

// Recursively convert a Python menu tree ({label, action?, children?} dicts)
// into C++ UiMenuItem; called on the Python thread (no GIL crossing).
static std::vector<UiMenuItem> parseMenuItems(const py::list &items) {
    std::vector<UiMenuItem> out;
    out.reserve(items.size());
    for (const py::handle &h : items) {
        py::dict d = py::cast<py::dict>(h);
        UiMenuItem item;
        item.label = py::cast<std::string>(d["label"]);
        if (d.contains("action")) {
            item.action = py::cast<std::string>(d["action"]);
        }
        if (d.contains("children")) {
            item.children = parseMenuItems(py::cast<py::list>(d["children"]));
        }
        out.push_back(std::move(item));
    }
    return out;
}

static std::vector<uint32_t> readSpirv(const py::bytes &blob) {
    const size_t size = py::len(blob);
    if (size < 20 || size % 4 != 0) {
        throw std::invalid_argument("invalid SPIR-V shader size");
    }
    std::vector<uint32_t> words(size / 4);
    std::memcpy(words.data(), PyBytes_AS_STRING(blob.ptr()), size);
    if (words.front() != 0x07230203) {
        throw std::invalid_argument("invalid SPIR-V byte order or magic");
    }
    return words;
}

static size_t textureSize(std::array<int, 2> size, int channels) {
    if (size[0] != 2048 || size[1] <= 0 || size[1] > 8192) {
        throw std::invalid_argument("invalid shader scene texture dimensions");
    }
    return static_cast<size_t>(size[0]) * size[1] * channels;
}

static ShaderScene
parseShaderScene(const py::bytes &vertex, const py::bytes &fragment,
                 const py::bytes &mask, std::array<int, 2> maskSize,
                 const py::bytes &records, std::array<int, 2> recordSize,
                 std::vector<float> materialInputs) {
    if (std::endian::native != std::endian::little) {
        throw std::invalid_argument(
            "shader scene resources require a little-endian host");
    }
    const size_t size = textureSize(recordSize, 16);
    if (py::len(mask) != textureSize(maskSize, 1) || py::len(records) != size) {
        throw std::invalid_argument("shader scene texture size mismatch");
    }
    if (!std::ranges::all_of(materialInputs,
                             [](float v) { return std::isfinite(v); })) {
        throw std::invalid_argument("material inputs must be finite");
    }
    std::vector<float> table(size / sizeof(float));
    std::memcpy(table.data(), PyBytes_AS_STRING(records.ptr()), size);
    auto integer = [](float value) {
        return value >= 1 && value <= 65536 && value == std::trunc(value);
    };
    // Large record offsets are exact texel addresses, but adding a tile
    // count in float32 can round the end of the directory down.
    const double directoryEnd =
        static_cast<double>(table[6]) + table[5] * std::ceil(table[4] / 64);
    if (table[0] != 1 ||
        !(0 <= table[1] && table[1] < table[2] && table[2] <= 10'000'000) ||
        !integer(table[3]) || !integer(table[4]) ||
        table[5] != std::ceil(table[3] / 64) ||
        !(table[6] >= 7 && table[6] == std::trunc(table[6]) &&
          directoryEnd <= table.size())) {
        throw std::invalid_argument("invalid continuous shader scene header");
    }
    materialInputs.resize((materialInputs.size() + 3) / 4 * 4);
    return {readSpirv(vertex),
            readSpirv(fragment),
            mask,
            maskSize,
            std::move(table),
            recordSize,
            std::move(materialInputs)};
}

PYBIND11_MODULE(asslayer, m) {
    m.doc() = "ASS and continuous shader subtitle overlay on wlr-layer-shell";

    py::class_<AppState>(m, "StateView")
        .def_readonly("paused", &AppState::paused)
        .def_readonly("hidden", &AppState::hidden)
        .def_readonly("locked", &AppState::locked)
        .def_readonly("start_time_ms", &AppState::startTimeMs)
        .def_readonly("drag_offset_x", &AppState::dragOffsetX)
        .def_readonly("drag_offset_y", &AppState::dragOffsetY)
        .def_readonly("target_fps", &AppState::targetFps);

    py::class_<ApplicationController>(m, "ApplicationController")
        .def(py::init<const std::string &>(), py::kw_only(),
             py::arg("namespace") = "asslayer")
        .def("start", &ApplicationController::start,
             py::call_guard<py::gil_scoped_release>())
        .def("stop", &ApplicationController::stop)
        .def("join", &ApplicationController::join,
             py::call_guard<py::gil_scoped_release>())
        .def("clear_input", &ApplicationController::clearInput)
        .def("set_ass_input", &ApplicationController::setAssInput,
             py::arg("content"))
        .def(
            "set_shader_input",
            [](ApplicationController &ctrl, const py::bytes &vertex,
               const py::bytes &fragment, const py::bytes &mask,
               std::array<int, 2> maskSize, const py::bytes &records,
               std::array<int, 2> recordSize, std::vector<float> materialInputs,
               std::optional<double> playbackTime) {
                ctrl.setShaderInput(
                    parseShaderScene(vertex, fragment, mask, maskSize, records,
                                     recordSize, std::move(materialInputs)),
                    playbackTime);
            },
            py::kw_only(), py::arg("vertex"), py::arg("fragment"),
            py::arg("mask"), py::arg("mask_size"), py::arg("records"),
            py::arg("record_size"),
            py::arg("material_inputs") = std::vector<float>{},
            py::arg("playback_time") = py::none())
        .def("set_hook_input", &ApplicationController::setHookInput,
             py::arg("content"), py::kw_only(),
             py::arg("playback_time") = py::none())
        .def("set_playback_time", &ApplicationController::setPlaybackTime,
             py::arg("seconds"))
        .def(
            "set_ui_menu",
            [](ApplicationController &ctrl, py::list items) {
                ctrl.setUiMenu(parseMenuItems(items));
            },
            py::arg("items"))
        .def("open_ui_menu", &ApplicationController::openUiMenu, py::arg("x"),
             py::arg("y"))
        .def("reset_drag", &ApplicationController::resetDrag)
        .def(
            "set_animation",
            [](ApplicationController &ctrl, const std::string &effect,
               int durationMs, int amplitude) {
                TransitionEffect parsed = TransitionEffect::Fade;
                if (!Transition::fromName(effect, parsed)) {
                    throw std::invalid_argument("unknown animation: " + effect);
                }
                ctrl.setTransition(parsed, durationMs, amplitude);
            },
            py::arg("effect"), py::arg("duration_ms") = 200,
            py::arg("amplitude") = 48)
        .def("set_status",
             [](ApplicationController &ctrl, py::kwargs kwargs) {
                 PendingUpdate update;
                 for (auto &[key, val] : kwargs) {
                     std::string k = py::cast<std::string>(key);
                     if (k == "paused") {
                         update.paused = py::cast<bool>(val);
                         update.mask |= PendingUpdate::PAUSED;
                     } else if (k == "hidden") {
                         update.hidden = py::cast<bool>(val);
                         update.mask |= PendingUpdate::HIDDEN;
                     } else if (k == "locked") {
                         update.locked = py::cast<bool>(val);
                         update.mask |= PendingUpdate::LOCKED;
                     } else if (k == "start_time_ms") {
                         update.startTimeMs = py::cast<int64_t>(val);
                         update.mask |= PendingUpdate::START_TIME;
                     } else if (k == "target_fps") {
                         update.targetFps = py::cast<int>(val);
                         update.mask |= PendingUpdate::TARGET_FPS;
                     } else {
                         throw std::invalid_argument("unknown status field: " +
                                                     k);
                     }
                 }
                 ctrl.setStatus(update);
             })
        .def_property_readonly(
            "state",
            [](ApplicationController &ctrl) -> const AppState & {
                return ctrl.state();
            },
            py::return_value_policy::reference_internal)
        .def("poll_key_events",
             [](ApplicationController &ctrl) {
                 std::vector<KeyEvent> events = ctrl.pollKeyEvents();
                 py::list out;
                 for (const auto &e : events) {
                     out.append(py::make_tuple(e.key, e.state, e.mods));
                 }
                 return out;
             })
        .def("poll_ui_events",
             [](ApplicationController &ctrl) { return ctrl.pollUiEvents(); });
}
