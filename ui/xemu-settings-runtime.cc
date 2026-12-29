/*
 * Opt-in developer settings capture.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "xemu-settings-runtime.h"
#include "xui/common.hh"
#include "xui/debug.hh"
#include "xui/monitor.hh"
#include "xui/viewport-manager.hh"
#include "xui/xemu-hud.h"

extern "C" {
#include "qapi/qapi-commands-machine.h"
#include "qom/object.h"
#include "xemu-input.h"
#include "xemu-net.h"
#include "xemu-widescreen.h"
}

#include <array>
#include <cstring>

using nlohmann::json;

namespace {

template <size_t N> bool copy_text(char (&dest)[N], const char *source)
{
    if (!source) {
        return false;
    }
    size_t size = strlen(source);
    memcpy(dest, source, std::min(size, N - 1));
    return size >= N;
}

struct DisplayMode {
    bool available;
    int width, height;
    float density, refresh_rate;
    int refresh_numerator, refresh_denominator;
    uint32_t format;
};

DisplayMode display_mode(const SDL_DisplayMode *mode)
{
    DisplayMode result;
    memset(&result, 0, sizeof(result));
    if (mode) {
        result.available = true;
        result.width = mode->w;
        result.height = mode->h;
        result.density = mode->pixel_density;
        result.refresh_rate = mode->refresh_rate;
        result.refresh_numerator = mode->refresh_rate_numerator;
        result.refresh_denominator = mode->refresh_rate_denominator;
        result.format = mode->format;
    }
    return result;
}

json mode_json(const DisplayMode &mode)
{
    if (!mode.available) {
        return nullptr;
    }
    return {
        { "width", mode.width },
        { "height", mode.height },
        { "pixel_density", mode.density },
        { "refresh_rate", mode.refresh_rate },
        { "refresh_numerator", mode.refresh_numerator },
        { "refresh_denominator", mode.refresh_denominator },
        { "pixel_format", mode.format },
    };
}

struct InputPort {
    bool bound;
    int type;
    SDL_JoystickID id;
    char name[256], guid[40], driver[64];
    int peripheral_types[2];
    bool peripheral_connected[2];
    char peripheral_paths[2][4096];
    bool text_truncated;
};

struct RuntimeState {
    bool renderer_available, apu_available;
    NV2ARuntimeSettings renderer;
    McpxApuRuntimeSettings apu;
    bool window_available, window_size_available, pixel_size_available;
    int window_width, window_height, pixel_width, pixel_height;
    uint64_t window_flags;
    int fullscreen_requested;
    bool swap_interval_available;
    int swap_interval;
    SDL_DisplayID display;
    DisplayMode mode, fullscreen_mode;
    int runstate;
    bool widescreen;
    float ui_scale, ui_pixel_density;
    bool apu_debug_open, video_debug_open, monitor_open;
    int input_test_mode;
    bool background_input;
    InputPort ports[4];
    unsigned int mapping_generation;
    bool network_enabled;
    int network_driver;
    int network_link_down;
    char network_info[256];
};

struct MappingCache {
    SDL_JoystickID id = 0;
    SDL_Gamepad *gamepad = nullptr;
    std::string mapping;
    bool available = false;
};

json machine_state()
{
    json result = json::object();
    MemoryInfo *memory = qmp_query_memory_size_summary(nullptr);
    result["memory_bytes"] = memory ? json(memory->base_memory) : json(nullptr);
    qapi_free_MemoryInfo(memory);
    Object *machine =
        object_resolve_path_component(object_get_root(), "machine");
    for (const char *key :
         { "avpack", "bootrom", "smc-version", "video-encoder" }) {
        char *value = machine && object_property_find(machine, key) ?
                          object_property_get_str(machine, key, nullptr) :
                          nullptr;
        result[key] = value ? json(value) : json(nullptr);
        g_free(value);
    }
    result["short-animation"] =
        machine && object_property_find(machine, "short-animation") ?
            json(
                object_property_get_bool(machine, "short-animation", nullptr)) :
            json(nullptr);
    result["capture_policy"] =
        "machine_properties_at_first_initialized_observation";
    return result;
}

json renderer_json(const RuntimeState &state)
{
    if (!state.renderer_available) {
        return nullptr;
    }
    const char *name = "unknown";
    switch (state.renderer.renderer) {
    case CONFIG_DISPLAY_RENDERER_NULL:
        name = "NULL";
        break;
    case CONFIG_DISPLAY_RENDERER_OPENGL:
        name = "OPENGL";
        break;
    case CONFIG_DISPLAY_RENDERER_VULKAN:
        name = "VULKAN";
        break;
    }
    return {
        { "backend", name },
        { "surface_scale", state.renderer.has_surface_scale ?
                               json(state.renderer.surface_scale) :
                               json(nullptr) },
        { "capture_policy", "latest_successful_nonblocking_sample" },
    };
}

json apu_json(const RuntimeState &state)
{
    if (!state.apu_available) {
        return nullptr;
    }
    const auto &apu = state.apu;
    json muted = json::array();
    for (int voice = 0; voice < 256; voice++) {
        if (apu.muted_voices[voice / 64] & (UINT64_C(1) << (voice % 64))) {
            muted.push_back(voice);
        }
    }
    return {
        { "monitor_point", apu.monitor },
        { "gp_realtime", apu.gp_realtime },
        { "ep_realtime", apu.ep_realtime },
        { "gp_engine", apu.gp_available ?
                           json(apu.gp_jit ? "jit" : "interpreter") :
                           json(nullptr) },
        { "ep_engine", apu.ep_available ?
                           json(apu.ep_jit ? "jit" : "interpreter") :
                           json(nullptr) },
        { "output_available", apu.output_available },
        { "voice_workers", apu.voice_workers },
        { "isolated_voice", apu.isolated_voice },
        { "muted_voices", muted },
        { "capture_policy", "latest_successful_nonblocking_sample" },
    };
}

} // namespace

const json &xemu_settings_log_runtime(bool initialized)
{
    static json unavailable = {
        { "initialized", false }, { "renderer", nullptr },
        { "audio", nullptr },     { "window", nullptr },
        { "input", nullptr },     { "machine", nullptr },
    };
    if (!initialized) {
        return unavailable;
    }

    static RuntimeState previous = {};
    static RuntimeState safely_observed = {};
    static bool have_previous;
    static json cached;
    static json machine = machine_state();
    static std::array<MappingCache, 4> mappings;
    static uint64_t last_sdl_probe;
    static unsigned int mapping_generation;
    RuntimeState current;
    memset(&current, 0, sizeof(current));

    NV2ARuntimeSettings renderer = {};
    if (nv2a_try_get_runtime_settings(&renderer)) {
        safely_observed.renderer = renderer;
        safely_observed.renderer_available = true;
    }
    McpxApuRuntimeSettings apu = {};
    if (mcpx_apu_try_get_runtime_settings(&apu)) {
        safely_observed.apu = apu;
        safely_observed.apu_available = true;
    }
    current.renderer_available = safely_observed.renderer_available;
    current.renderer = safely_observed.renderer;
    current.apu_available = safely_observed.apu_available;
    current.apu = safely_observed.apu;

    uint64_t now = SDL_GetTicks();
    bool probe_sdl = !have_previous || now - last_sdl_probe >= 1000;
    SDL_Window *window = xemu_get_window();
    current.window_available = window != nullptr;
    if (window) {
        current.window_size_available = SDL_GetWindowSize(
            window, &current.window_width, &current.window_height);
        current.pixel_size_available = SDL_GetWindowSizeInPixels(
            window, &current.pixel_width, &current.pixel_height);
        current.window_flags = SDL_GetWindowFlags(window);
        current.fullscreen_requested = xemu_is_fullscreen();
        current.swap_interval_available =
            SDL_GL_GetSwapInterval(&current.swap_interval);
        current.display = SDL_GetDisplayForWindow(window);
        current.fullscreen_mode =
            display_mode(SDL_GetWindowFullscreenMode(window));
        if (probe_sdl || current.display != previous.display ||
            current.window_flags != previous.window_flags) {
            safely_observed.mode =
                display_mode(SDL_GetCurrentDisplayMode(current.display));
        }
        current.mode = safely_observed.mode;
    }

    current.runstate = runstate_get();
    current.widescreen = xemu_get_widescreen();
    current.ui_scale = g_viewport_mgr.m_scale;
    current.ui_pixel_density = g_viewport_mgr.m_pixel_density;
    current.apu_debug_open = apu_window.m_is_open;
    current.video_debug_open = video_window.m_is_open;
    current.monitor_open = monitor_window.is_open;
    current.input_test_mode = xemu_input_get_test_mode();
    current.background_input =
        SDL_GetHintBoolean(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, false);
    for (int port = 0; port < 4; port++) {
        auto &input = current.ports[port];
        input.text_truncated |= copy_text(input.driver, bound_drivers[port]);
        ControllerState *controller = bound_controllers[port];
        auto &mapping = mappings[port];
        SDL_Gamepad *gamepad = controller ? controller->sdl_gamepad : nullptr;
        SDL_JoystickID id = controller ? controller->sdl_joystick_id : 0;
        if (probe_sdl || mapping.id != id || mapping.gamepad != gamepad) {
            char *value = gamepad ? SDL_GetGamepadMapping(gamepad) : nullptr;
            bool available = value != nullptr;
            if (mapping.id != id || mapping.gamepad != gamepad ||
                mapping.available != available ||
                mapping.mapping != (value ? value : "")) {
                mapping.id = id;
                mapping.gamepad = gamepad;
                mapping.available = available;
                mapping.mapping = value ? value : "";
                mapping_generation++;
            }
            SDL_free(value);
        }
        if (!controller) {
            continue;
        }
        input.bound = true;
        input.type = controller->type;
        input.id = controller->sdl_joystick_id;
        input.text_truncated |= copy_text(input.name, controller->name);
        SDL_GUIDToString(controller->sdl_joystick_guid, input.guid,
                         sizeof(input.guid));
        for (int slot = 0; slot < 2; slot++) {
            input.peripheral_types[slot] = controller->peripheral_types[slot];
            input.peripheral_connected[slot] =
                controller->peripherals[slot] != nullptr;
            if (controller->peripheral_types[slot] == PERIPHERAL_XMU &&
                controller->peripherals[slot]) {
                auto *xmu =
                    static_cast<XmuState *>(controller->peripherals[slot]);
                input.text_truncated |=
                    copy_text(input.peripheral_paths[slot], xmu->filename);
            }
        }
    }
    current.mapping_generation = mapping_generation;
    if (probe_sdl) {
        last_sdl_probe = now;
    }
    XemuNetRuntimeSettings network;
    xemu_net_get_runtime_settings(&network);
    current.network_enabled = network.enabled;
    current.network_driver = network.driver;
    current.network_link_down = network.link_down;
    copy_text(current.network_info, network.info);

    if (have_previous && !memcmp(&current, &previous, sizeof(current))) {
        return cached;
    }
    memcpy(&previous, &current, sizeof(previous));
    have_previous = true;

    json input = {
        { "test_mode", current.input_test_mode },
        { "background_events_hint", current.background_input },
        { "mapping_probe_interval_ms", 1000 },
        { "ports", json::array() },
    };
    for (int port = 0; port < 4; port++) {
        const auto &state = current.ports[port];
        json item = {
            { "port", port + 1 },
            { "bound", state.bound },
            { "driver", state.driver },
            { "device_type", state.bound ? json(state.type) : json(nullptr) },
            { "joystick_id", state.bound ? json(state.id) : json(nullptr) },
            { "name", state.bound ? json(state.name) : json(nullptr) },
            { "guid", state.bound ? json(state.guid) : json(nullptr) },
            { "sdl_mapping", mappings[port].available ?
                                 json(mappings[port].mapping) :
                                 json(nullptr) },
            { "text_truncated", state.text_truncated },
            { "peripherals", json::array() },
        };
        for (int slot = 0; slot < 2; slot++) {
            item["peripherals"].push_back({
                { "slot", slot + 1 },
                { "type", state.peripheral_types[slot] },
                { "connected", state.peripheral_connected[slot] },
                { "path", state.peripheral_paths[slot] },
            });
        }
        input["ports"].push_back(std::move(item));
    }
    json window_state = nullptr;
    if (window) {
        window_state = {
            { "logical_width", current.window_size_available ?
                                   json(current.window_width) :
                                   json(nullptr) },
            { "logical_height", current.window_size_available ?
                                    json(current.window_height) :
                                    json(nullptr) },
            { "pixel_width", current.pixel_size_available ?
                                 json(current.pixel_width) :
                                 json(nullptr) },
            { "pixel_height", current.pixel_size_available ?
                                  json(current.pixel_height) :
                                  json(nullptr) },
            { "fullscreen",
              bool(current.window_flags & SDL_WINDOW_FULLSCREEN) },
            { "fullscreen_requested", bool(current.fullscreen_requested) },
            { "flags", current.window_flags },
            { "swap_interval", current.swap_interval_available ?
                                   json(current.swap_interval) :
                                   json(nullptr) },
            { "display_id", current.display },
            { "display_mode", mode_json(current.mode) },
            { "fullscreen_mode", mode_json(current.fullscreen_mode) },
            { "display_mode_probe_interval_ms", 1000 },
            { "video_driver", SDL_GetCurrentVideoDriver() ?
                                  json(SDL_GetCurrentVideoDriver()) :
                                  json(nullptr) },
        };
    }
    cached = {
        { "initialized", true },
        { "renderer", renderer_json(current) },
        { "audio", apu_json(current) },
        { "window", std::move(window_state) },
        { "input", std::move(input) },
        { "machine", machine },
        { "runstate", RunState_str(static_cast<RunState>(current.runstate)) },
        { "guest_widescreen", current.widescreen },
        { "ui",
          {
              { "effective_scale", current.ui_scale },
              { "pixel_density", current.ui_pixel_density },
              { "apu_debug_open", current.apu_debug_open },
              { "video_debug_open", current.video_debug_open },
              { "monitor_open", current.monitor_open },
          } },
        { "network",
          {
              { "enabled", current.network_enabled },
              { "driver", current.network_enabled ?
                              json(current.network_driver) :
                              json(nullptr) },
              { "link_down", current.network_enabled ?
                                 json(current.network_link_down) :
                                 json(nullptr) },
              { "info", current.network_enabled ? json(current.network_info) :
                                                  json(nullptr) },
          } },
    };
    return cached;
}
