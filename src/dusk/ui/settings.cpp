#include "settings.hpp"

#include "bool_button.hpp"
#include "controller_config.hpp"
#include "graphics_tuner.hpp"
#include "menu_bar.hpp"
#include "modal.hpp"
#include "number_button.hpp"
#include "pane.hpp"
#include "prelaunch.hpp"
#include "saves_window.hpp"
#include "touch_controls_editor.hpp"
#include "ui.hpp"

#include "dusk/app_info.hpp"
#include "dusk/audio/DuskAudioSystem.h"
#include "dusk/audio/DuskDsp.hpp"
#include "dusk/config.hpp"
#include "dusk/data.hpp"
#include "dusk/discord_presence.hpp"
#include "dusk/hotkeys.h"
#include "dusk/imgui/ImGuiEngine.hpp"
#include "dusk/language.hpp"
#include "dusk/livesplit.h"
#include "dusk/presentation.hpp"
#include "dusk/speedrun.h"

#include <aurora/gfx.h>
#include <aurora/lib/window.hpp>
#include <borealis/file_select.hpp>
#include <borealis/io.hpp>
#if BOREALIS_HAS_SENTRY
#include <borealis/sentry.hpp>
#endif
#include <fmt/format.h>
#include <SDL3/SDL_filesystem.h>

#include <algorithm>
#include <filesystem>

// Set while an OpenXR session is running (vr_main.cpp). Always true on the
// Quest; on PC only when playing in a headset.
extern "C" bool g_duskVRSessionActive;

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(TARGET_ANDROID) || defined(__ANDROID__) ||                                             \
    (defined(__APPLE__) && TARGET_OS_IOS && !TARGET_OS_MACCATALYST)
#define TOUCH_CONTROLS_AVAILABLE true
#else
#define TOUCH_CONTROLS_AVAILABLE false
#endif

// Standalone VR (Quest) has no desktop window and no PC VR runtime, so the VR tab hides the
// desktop-mirror toggle and the runtime-specific brightness sliders there. Keyed on
// TARGET_ANDROID rather than TARGET_PC, since TARGET_PC is defined on every non-console build.
#if defined(TARGET_ANDROID) || defined(__ANDROID__)
#define VR_SETTINGS_STANDALONE true
#else
#define VR_SETTINGS_STANDALONE false
#endif

namespace dusk::ui {
namespace {

constexpr std::array kCardFileTypes = {
    "Card Image",
    "GCI Folder",
};

constexpr std::array kFpsOverlayCornerNames = {
    "Top Left",
    "Top Right",
    "Bottom Left",
    "Bottom Right",
};

constexpr std::array kInterpolationModes = {
    "Off",
    "Capped",
    "Unlimited",
};

constexpr std::array kAudioOutputModeNames = {
    "Stereo (Speakers)",
    "Stereo (Headphones)",
    "5.1 Surround",
    "7.1 Surround",
};

constexpr std::array kLetterboxModes = {
    "Off",
    "On",
    "Only During Gameplay",
    "Only During Cutscenes",
};

constexpr std::array kVrLightingModeLabels = {
    "Original",
    "Sun/Moon",
    "Follow Look",
};

constexpr std::array kTouchTargetingLabels = {
    "Hybrid",
    "Hold",
    "Switch",
};

constexpr std::array kTouchTargetingDescriptions = {
    "Tap once to lock on when a target is found. Double-tap when none is found to hold L.",
    "L stays held only while your finger is on the button.",
    "Tap L to keep it held. Tap again to release it.",
};

constexpr std::array kGyroInputModeLabels = {
    "Sensor",
    "Mouse",
};

constexpr std::array kMenuScalingModeLabels = {
    "GameCube",
    "Wii",
    "Dusklight",
};

constexpr std::array kAlwaysGreatspinModes = {
    "Off",
    "After Learning Skill",
    "Always",
};

constexpr std::array kMagicArmorModes = {
    "Normal",
    "On Damage",
    "Double Defense",
    "Invincible",
    "Cosmetic",
};

bool try_parse_backend(std::string_view backend, AuroraBackend& outBackend) {
    if (backend == "auto") {
        outBackend = BACKEND_AUTO;
        return true;
    }
    if (backend == "d3d11") {
        outBackend = BACKEND_D3D11;
        return true;
    }
    if (backend == "d3d12") {
        outBackend = BACKEND_D3D12;
        return true;
    }
    if (backend == "metal") {
        outBackend = BACKEND_METAL;
        return true;
    }
    if (backend == "vulkan") {
        outBackend = BACKEND_VULKAN;
        return true;
    }
    if (backend == "opengl") {
        outBackend = BACKEND_OPENGL;
        return true;
    }
    if (backend == "opengles") {
        outBackend = BACKEND_OPENGLES;
        return true;
    }
    if (backend == "webgpu") {
        outBackend = BACKEND_WEBGPU;
        return true;
    }
    if (backend == "null") {
        outBackend = BACKEND_NULL;
        return true;
    }

    return false;
}

std::string_view backend_name(AuroraBackend backend) {
    switch (backend) {
    default:
        return "Auto";
    case BACKEND_D3D12:
        return "D3D12";
    case BACKEND_D3D11:
        return "D3D11";
    case BACKEND_METAL:
        return "Metal";
    case BACKEND_VULKAN:
        return "Vulkan";
    case BACKEND_OPENGL:
        return "OpenGL";
    case BACKEND_OPENGLES:
        return "OpenGL ES";
    case BACKEND_WEBGPU:
        return "WebGPU";
    case BACKEND_NULL:
        return "Null";
    }
}

std::string_view backend_id(AuroraBackend backend) {
    switch (backend) {
    default:
        return "auto";
    case BACKEND_D3D12:
        return "d3d12";
    case BACKEND_D3D11:
        return "d3d11";
    case BACKEND_METAL:
        return "metal";
    case BACKEND_VULKAN:
        return "vulkan";
    case BACKEND_OPENGL:
        return "opengl";
    case BACKEND_OPENGLES:
        return "opengles";
    case BACKEND_WEBGPU:
        return "webgpu";
    case BACKEND_NULL:
        return "null";
    }
}

std::vector<AuroraBackend> available_backends() {
    std::vector<AuroraBackend> backends;
    backends.emplace_back(BACKEND_AUTO);
    size_t backendCount = 0;
    const AuroraBackend* raw = aurora_get_available_backends(&backendCount);
    for (size_t i = 0; i < backendCount; ++i) {
        // Do not expose NULL
        if (raw[i] != BACKEND_NULL) {
            backends.emplace_back(raw[i]);
        }
    }
    return backends;
}

AuroraBackend configured_backend() {
    AuroraBackend configuredBackend = BACKEND_AUTO;
    const auto configuredId = getSettings().backend.graphicsBackend.getValue();
    if (!try_parse_backend(configuredId, configuredBackend)) {
        configuredBackend = BACKEND_AUTO;
    }
    return configuredBackend;
}

bool is_graphics_backend_restart_pending() {
    return getSettings().backend.graphicsBackend.getValue() !=
           prelaunch_state().initialGraphicsBackend;
}

Rml::String graphics_backend_display_name() {
    if (is_graphics_backend_restart_pending()) {
        return Rml::String{backend_name(configured_backend())};
    }
    return Rml::String{backend_name(aurora_get_backend())};
}

Rml::String configured_data_path_display_name() {
    const auto path = data::abbreviated_path_string(data::configured_data_path());
    if (path.empty()) {
        return "(none)";
    }

    auto display = borealis::io::display_name(path);
    if (display.empty()) {
        return path;
    }
    return display;
}

class DataFolderPathText : public Component {
public:
    explicit DataFolderPathText(Rml::Element* parent)
        : Component(append(parent, "data-folder-path")) {
        append_text_element(mRoot, "small", "Current data folder:");
        mPath = append(mRoot, "file-path");
    }

    void update() override {
        const Rml::String path = data::abbreviated_path_string(data::configured_data_path());
        if (path != mCurrentPath) {
            set_text_content(mPath, path);
            mCurrentPath = path;
        }
        Component::update();
    }

private:
    Rml::Element* mPath = nullptr;
    Rml::String mCurrentPath;
};

void show_data_folder_error_modal(std::string_view message) {
    auto dismiss = [](Modal& modal) {
        mDoAud_seStartMenu(kSoundWindowClose);
        modal.pop();
    };
    push_document(std::make_unique<Modal>(Modal::Props{
        .title = "Data Folder Not Changed",
        .bodyText = Rml::String{message},
        .actions =
            {
                ModalAction{
                    .label = "OK",
                    .onPressed = dismiss,
                },
            },
        .onDismiss = dismiss,
        .icon = "warning",
    }));
    if (auto* doc = top_document()) {
        doc->focus();
    }
}

void data_folder_dialog_callback(borealis::file_select::Result result) {
    if (result.status == borealis::file_select::Status::Canceled) {
        return;
    }
    if (result.status != borealis::file_select::Status::Selected || result.locations.empty()) {
        show_data_folder_error_modal("Dusklight could not open the folder picker.");
        return;
    }

    std::string dataPathError;
    if (data::set_custom_data_path(result.locations.front(), &dataPathError)) {
        mDoAud_seStartMenu(kSoundItemChange);
        return;
    }

    if (dataPathError.empty()) {
        dataPathError =
            fmt::format("{} could not use the selected folder as its data folder.", AppName);
    }
    show_data_folder_error_modal(dataPathError);
}

const Rml::String kInternalResolutionHelpText =
    "Configure the resolution used for rendering the game. Higher values are more demanding on "
    "your graphics hardware.";
const Rml::String kShadowResolutionHelpText =
    "Configure the shadow-map resolution. Higher values improve shadow quality but increase GPU "
    "and memory usage.";
const Rml::String kResamplerHelpText =
    "Configure the sampling method used when scaling the internal resolution for final presentation.";
const Rml::String kBloomHelpText =
    "Configure the post-processing bloom effect. Classic uses the original bloom pass; Dusklight uses "
    "a higher-quality bloom pass.";
const Rml::String kBloomBrightnessHelpText =
    "Configure bloom intensity. Higher values make bright areas glow more strongly.";
const Rml::String kDepthOfFieldHelpText =
    "Configure the post-processing depth-of-field effect. Classic uses the original depth-of-field pass;"
    " Dusklight uses a higher-quality depth-of-field pass.";
const Rml::String kUnlockFramerateHelpText =
    "<br/>Uses inter-frame interpolation to enable higher frame rates.<br/><br/>May introduce minor "
    "visual artifacts or animation glitches.";
const Rml::String kTextureReplacementHelpText =
    "Enable installed texture replacements.";

int float_setting_percent(ConfigVar<float>& var) {
    return static_cast<int>(var.getValue() * 100.0f + 0.5f);
}

bool gyro_enabled() {
    return getSettings().game.enableGyroAim || getSettings().game.enableGyroRollgoal;
}

Rml::String touch_targeting_label(TouchTargeting targeting) {
    const auto index = static_cast<size_t>(targeting);
    if (index >= kTouchTargetingLabels.size()) {
        return "Unknown";
    }
    return kTouchTargetingLabels[index];
}

struct ConfigBoolProps {
    Rml::String key;
    Rml::String icon;
    Rml::String helpText;
    std::function<void(bool)> onChange;
    std::function<bool()> isDisabled;
};

SelectButton& config_bool_select(
    Pane& leftPane, Pane& rightPane, ConfigVar<bool>& var, ConfigBoolProps props) {
    auto& button = leftPane.add_child<BoolButton>(BoolButton::Props{
        .key = std::move(props.key),
        .icon = std::move(props.icon),
        .getValue = [&var] { return var.getValue(); },
        .setValue =
            [&var, callback = std::move(props.onChange)](bool value) {
                if (value == var.getValue()) {
                    return;
                }
                var.setValue(value);
                config::save();
                if (callback) {
                    callback(value);
                }
            },
        .isDisabled = std::move(props.isDisabled),
        .isModified = [&var] { return var.getValue() != var.getDefaultValue(); },
    });
    leftPane.register_control(
        button, rightPane, [helpText = std::move(props.helpText)](Pane& pane) {
            pane.clear();
            pane.add_rml(helpText);
        });
    return button;
}

void add_speedrun_disabled_option(Pane& leftPane, Pane& rightPane, ConfigVar<bool>& var,
    const Rml::String& key, const Rml::String& helpText) {
    config_bool_select(leftPane, rightPane, var, {
        .key = key,
        .helpText = helpText,
        .isDisabled = [] { return speedrun::isActive(); },
    });
}

SelectButton& config_percent_select(Pane& leftPane, Pane& rightPane, ConfigVar<float>& var,
    Rml::String key, Rml::String helpText, int min, int max, int step = 5,
    std::function<bool()> isDisabled = {}) {
    auto& button = leftPane.add_child<NumberButton>(NumberButton::Props{
        .key = std::move(key),
        .getValue = [&var] { return float_setting_percent(var); },
        .setValue =
            [&var, min, max](int value) {
                var.setValue(std::clamp(value, min, max) / 100.0f);
                config::save();
            },
        .isDisabled = std::move(isDisabled),
        .isModified = [&var] { return var.getValue() != var.getDefaultValue(); },
        .min = min,
        .max = max,
        .step = step,
        .suffix = "%",
    });
    leftPane.register_control(button, rightPane, [helpText = std::move(helpText)](Pane& pane) {
        pane.clear();
        pane.add_rml(helpText);
    });
    return button;
}

SelectButton& config_int_select(Pane& leftPane, Pane& rightPane, ConfigVar<int>& var,
    Rml::String key, Rml::String helpText, int min, int max, int step = 5,
    std::function<bool()> isDisabled = {}, std::function<void(int)> onChange = {},
    std::string suffix = "") {
    auto& button = leftPane.add_child<NumberButton>(NumberButton::Props{
        .key = std::move(key),
        .getValue = [&var] { return var.getValue(); },
        .setValue =
            [&var, min, max, callback = std::move(onChange)](int value) {
                const int clampedValue = std::clamp(value, min, max);
                var.setValue(clampedValue);
                config::save();
                if (callback) {
                    callback(clampedValue);
                }
            },
        .isDisabled = std::move(isDisabled),
        .isModified = [&var] { return var.getValue() != var.getDefaultValue(); },
        .min = min,
        .max = max,
        .step = step,
        .suffix = suffix,
    });
    leftPane.register_control(button, rightPane, [helpText = std::move(helpText)](Pane& pane) {
        pane.clear();
        pane.add_text(helpText);
    });
    return button;
}

void graphics_tuner_control(Window& window, Pane& leftPane, Pane& rightPane,
    const GraphicsTunerProps& props) {
    const auto setting = GraphicsSetting::of(props.option);
    leftPane.register_control(
        leftPane
            .add_select_button({
                .key = props.title,
                .getValue = [setting] { return setting.text(); },
                .isModified = [setting] { return setting.isModified(); },
                .submit = false,
            })
            .on_nav_command([&window, props](Rml::Event&, NavCommand cmd) {
                if (cmd == NavCommand::Confirm || cmd == NavCommand::Left ||
                    cmd == NavCommand::Right) {
                    window.push(std::make_unique<GraphicsTuner>(props));
                    return true;
                }
                return false;
            }),
        rightPane, [helpText = props.helpText](Pane& pane) {
            pane.clear();
            pane.add_text(helpText);
        });
}

}  // namespace

SettingsWindow::SettingsWindow(bool prelaunch) : mPrelaunch(prelaunch) {
    if (prelaunch) {
        add_tab("Prelaunch", [this](Rml::Element* content) {
            auto& leftPane = add_child<Pane>(content, Pane::Type::Controlled);
            auto& rightPane = add_child<Pane>(content, Pane::Type::Uncontrolled);

            leftPane.register_control(
                leftPane
                    .add_select_button({
                        .key = "Disc Image",
                        .getValue =
                            [] {
                                const auto& path = prelaunch_state().configuredDiscPath;
                                std::string display;
                                if (path.empty()) {
                                    display = "(none)";
                                } else {
                                    display = borealis::io::display_name(path);
                                    if (display.empty()) {
                                        display = path;
                                    }
                                }
                                return display;
                            },
                        .isModified =
                            [] {
                                const auto& state = prelaunch_state();
                                const auto& active = state.activeDiscPath;
                                return !active.empty() && state.configuredDiscPath != active;
                            },
                    })
                    .on_pressed([] { open_iso_picker(); }),
                rightPane, [](Pane& pane) {
                    pane.add_rml("Set the disc image that Dusklight uses to launch the game.<br/><br/>"
                                 "Changes require a restart.");
                });
            if (data::manager().capabilities().canChangeLocation &&
                borealis::file_select::capabilities().canOpenFolder)
            {
                leftPane.register_control(
                    leftPane.add_select_button({
                        .key = "Data Folder",
                        .getValue = [] { return configured_data_path_display_name(); },
                        .isModified = [] { return data::is_data_path_restart_pending(); },
                    }),
                    rightPane, [](Pane& pane) {
                        pane.add_text("The data folder is where Dusklight stores settings, saves, "
                                      "logs, texture replacements, and other app data.");
                        pane.add_child<DataFolderPathText>();
#if DUSK_CAN_OPEN_DATA_FOLDER
                        pane.add_button("Open Data Folder").on_pressed([] {
                            if (data::open_data_path()) {
                                mDoAud_seStartMenu(kSoundClick);
                            }
                        });
#endif
                        pane.add_button("Change Data Folder").on_pressed([] {
                            const auto defaultLocation =
                                borealis::io::fs_path_to_string(data::configured_data_path());
                            borealis::file_select::open_folder(
                                {
                                    .parentWindow = aurora::window::get_sdl_window(),
                                    .defaultLocation = defaultLocation,
                                    .requireRealPath = true,
                                },
                                &data_folder_dialog_callback);
                        });
#if defined(_WIN32)
                        pane.add_button("Portable Mode").on_pressed([] {
                            if (data::set_portable_data_path()) {
                                mDoAud_seStartMenu(kSoundItemChange);
                            }
                        });
#endif
                        pane.add_button(
                                {
                                    .text = "Reset to Default",
                                    .isDisabled = [] { return data::is_default_data_path(); },
                                })
                            .on_pressed([] {
                                if (data::reset_data_path()) {
                                    mDoAud_seStartMenu(kSoundItemChange);
                                }
                            });
                        pane.add_rml("Data will be migrated automatically on restart.");
                    });
            }
            leftPane.register_control(
                leftPane.add_select_button({
                    .key = "Language",
                    .getValue =
                        [] {
                            return language::language_name(getSettings().game.language.getValue());
                        },
                    .isDisabled =
                        [] {
                            const auto& state = prelaunch_state();
                            if (!state.configuredDiscCanLaunch) {
                                return true;
                            }
                            return language::available_languages(state.configuredDiscInfo).size() <= 1;
                        },
                    .isModified =
                        [] {
                            return getSettings().game.language.getValue() !=
                                   prelaunch_state().initialLanguage;
                        },
                }),
                rightPane, [](Pane& pane) {
                    const auto& state = prelaunch_state();
                    const auto languages = state.configuredDiscCanLaunch
                                               ? language::available_languages(state.configuredDiscInfo)
                                               : language::available_languages({});
                    for (const GameLanguage language : languages) {
                        pane.add_button({
                                            .text = language::language_name(language),
                                            .isSelected =
                                                [language] {
                                                    return getSettings().game.language.getValue() ==
                                                           language;
                                                },
                                        })
                            .on_pressed([language] {
                                mDoAud_seStartMenu(kSoundItemChange);
                                getSettings().game.language.setValue(language);
                                config::save();
                            });
                    }
                    pane.add_rml("<br/>Changes require a restart.");
                });
            leftPane.register_control(
                leftPane.add_select_button({
                    .key = "Graphics Backend",
                    .getValue = [] { return graphics_backend_display_name(); },
                    .isModified = [] { return is_graphics_backend_restart_pending(); },
                }),
                rightPane, [](Pane& pane) {
                    const auto availableBackends = available_backends();
                    for (const auto backend : availableBackends) {
                        pane
                            .add_button({
                                .text = Rml::String{backend_name(backend)},
                                .isSelected = [backend] { return configured_backend() == backend; },
                            })
                            .on_pressed([backend] {
                                mDoAud_seStartMenu(kSoundItemChange);
                                getSettings().backend.graphicsBackend.setValue(
                                    std::string{backend_id(backend)});
                                config::save();
                            });
                    }
                    pane.add_rml("<br/>Changes require a restart.");
                });
            leftPane.register_control(
                leftPane.add_select_button({
                    .key = "Save File Type",
                    .getValue =
                        [] {
                            return kCardFileTypes[getSettings().backend.cardFileType.getValue()];
                        },
                    .isModified =
                        [] {
                            return getSettings().backend.cardFileType.getValue() !=
                                   prelaunch_state().initialCardFileType;
                        },
                }),
                rightPane, [](Pane& pane) {
                    for (int i = 0; i < kCardFileTypes.size(); i++) {
                        pane
                            .add_button({
                                .text = kCardFileTypes[i],
                                .isSelected =
                                    [i] {
                                        return getSettings().backend.cardFileType.getValue() == i;
                                    },
                            })
                            .on_pressed([i] {
                                mDoAud_seStartMenu(kSoundItemChange);
                                getSettings().backend.cardFileType.setValue(i);
                                config::save();
                            });
                    }
                });
            add_save_files_control(leftPane, rightPane);
        });
    }

    add_tab("Video", [this](Rml::Element* content) {
        auto& leftPane = add_child<Pane>(content, Pane::Type::Controlled);
        auto& rightPane = add_child<Pane>(content, Pane::Type::Uncontrolled);

        leftPane.add_section("Display");

        leftPane.register_control(leftPane.add_button("Toggle Fullscreen").on_pressed([] {
            mDoAud_seStartMenu(kSoundItemChange);
            getSettings().video.enableFullscreen.setValue(!getSettings().video.enableFullscreen);
            VISetWindowFullscreen(getSettings().video.enableFullscreen);
            config::save();
        }),
            rightPane, [](Pane& pane) { pane.clear(); });
        leftPane.register_control(leftPane.add_button("Restore Default Window Size").on_pressed([] {
            mDoAud_seStartMenu(kSoundItemChange);
            getSettings().video.enableFullscreen.setValue(false);
            VISetWindowFullscreen(false);
            VISetWindowSize(FB_WIDTH * 2, FB_HEIGHT * 2);
            VICenterWindow();
        }),
            rightPane, [](Pane& pane) { pane.clear(); });
        config_bool_select(leftPane, rightPane, getSettings().video.enableVsync,
            {
                .key = "Enable VSync",
                .helpText = "Synchronizes the frame rate to your monitor's refresh rate.",
                .onChange = [](bool value) { aurora_enable_vsync(value); },
            });
        config_bool_select(leftPane, rightPane, getSettings().video.lockAspectRatio,
            {
                .key = "Lock 4:3 Aspect Ratio",
                .helpText = "Lock the game's aspect ratio to the original.",
                .onChange =
                    [](bool value) {
                        AuroraSetViewportPolicy(
                            value ? AURORA_VIEWPORT_FIT : AURORA_VIEWPORT_STRETCH);
                    },
            });
        config_bool_select(leftPane, rightPane, getSettings().game.pauseOnFocusLost,
            {
                .key = "Pause on Focus Lost",
                .helpText = "Pause the game when window focus is lost.",
                .isDisabled = [] { return IsMobile || speedrun::isActive(); },
            });
        leftPane.register_control(
            leftPane.add_select_button({
                .key = "Show FPS Counter",
                .getValue =
                    [] {
                        if (!getSettings().video.enableFpsOverlay.getValue()) {
                            return Rml::String{"Off"};
                        }
                        const int idx = getSettings().video.fpsOverlayCorner.getValue();
                        return Rml::String{kFpsOverlayCornerNames[idx]};
                    },
                .isModified =
                    [] {
                        const auto& enable = getSettings().video.enableFpsOverlay;
                        const auto& corner = getSettings().video.fpsOverlayCorner;
                        return enable.getValue() != enable.getDefaultValue() ||
                               (enable.getValue() && corner.getValue() != corner.getDefaultValue());
                    },
            }),
            rightPane, [](Pane& pane) {
                pane.add_button(
                        {
                            .text = "Off",
                            .isSelected =
                                [] { return !getSettings().video.enableFpsOverlay.getValue(); },
                        })
                    .on_pressed([] {
                        mDoAud_seStartMenu(kSoundItemChange);
                        getSettings().video.enableFpsOverlay.setValue(false);
                        config::save();
                    });
                for (int i = 0; i < static_cast<int>(kFpsOverlayCornerNames.size()); ++i) {
                    pane.add_button(
                            {
                                .text = kFpsOverlayCornerNames[i],
                                .isSelected =
                                    [i] {
                                        return getSettings().video.enableFpsOverlay.getValue() &&
                                               getSettings().video.fpsOverlayCorner.getValue() == i;
                                    },
                            })
                        .on_pressed([i] {
                            mDoAud_seStartMenu(kSoundItemChange);
                            getSettings().video.enableFpsOverlay.setValue(true);
                            getSettings().video.fpsOverlayCorner.setValue(i);
                            config::save();
                        });
                }
                pane.add_rml(
                    "<br/>Display the current framerate in a corner of the screen while playing.");
            });
        config_bool_select(leftPane, rightPane, getSettings().video.rememberWindowSize,
            {
                .key = "Remember Window Size",
                .helpText = "Save and restore the previous session's window size when opening Dusklight.",
                .onChange =
                    [](bool value) {
                        if (value && !getSettings().video.enableFullscreen) {
                            const auto windowSize = aurora::window::get_window_size();
                            getSettings().video.lastWindowWidth.setValue(windowSize.width);
                            getSettings().video.lastWindowHeight.setValue(windowSize.height);
                            config::save();
                        }
                    },
                .isDisabled = [] { return IsMobile; },
            });

        config_int_select(leftPane, rightPane, getSettings().video.uiScale,
            "UI Scale", 
            "Scales the Dusklight interface relative to the display's DPI scale. Has no effect on the game's UI and HUD.",
            50, 200, 25, {}, {}, "%");

        leftPane.add_section("Resolution");
        graphics_tuner_control(*this, leftPane, rightPane,
            GraphicsTunerProps{
                .option = GraphicsOption::InternalResolution,
                .title = "Internal Resolution",
                .helpText = kInternalResolutionHelpText,
            });
        graphics_tuner_control(*this, leftPane, rightPane,
            GraphicsTunerProps{
                .option = GraphicsOption::ShadowResolution,
                .title = "Shadow Resolution",
                .helpText = kShadowResolutionHelpText,
            });
        graphics_tuner_control(*this, leftPane, rightPane,
            GraphicsTunerProps{
                .option = GraphicsOption::Resampler,
                .title = "Output Resampling",
                .helpText = kResamplerHelpText,
            });

        leftPane.add_section("Post-Processing");
        graphics_tuner_control(*this, leftPane, rightPane,
            GraphicsTunerProps{
                .option = GraphicsOption::BloomMode,
                .title = "Bloom",
                .helpText = kBloomHelpText,
            });
        graphics_tuner_control(*this, leftPane, rightPane,
            GraphicsTunerProps{
                .option = GraphicsOption::BloomMultiplier,
                .title = "Bloom Brightness",
                .helpText = kBloomBrightnessHelpText,
            });
        graphics_tuner_control(*this, leftPane, rightPane,
            GraphicsTunerProps{
                .option = GraphicsOption::DepthOfFieldMode,
                .title = "Depth of Field",
                .helpText = kDepthOfFieldHelpText,
            });

        leftPane.add_section("Rendering");
        graphics_tuner_control(*this, leftPane, rightPane,
            GraphicsTunerProps{
                .option = GraphicsOption::TextureReplacements,
                .title = "Enable Texture Replacements",
                .helpText = kTextureReplacementHelpText,
            });
        leftPane.register_control(
            leftPane.add_select_button({
                .key = "Unlock Framerate",
                .getValue =
                    [] {
                        return kInterpolationModes[static_cast<u8>(
                            getSettings().game.enableFrameInterpolation.getValue())];
                    },
                .isModified =
                    [] {
                        return getSettings().game.enableFrameInterpolation.getValue() !=
                               getSettings().game.enableFrameInterpolation.getDefaultValue();
                    },
            }),
            rightPane, [](Pane& pane) {
                for (int i = 0; i < kInterpolationModes.size(); i++) {
                    pane.add_button({
                            .text = kInterpolationModes[i],
                            .isSelected =
                                [i] {
                                    return getSettings().game.enableFrameInterpolation.getValue() == static_cast<FrameInterpMode>(i);
                                },
                        })
                        .on_pressed([i] {
                            mDoAud_seStartMenu(kSoundItemChange);
                            getSettings().game.enableFrameInterpolation.setValue(static_cast<FrameInterpMode>(i));
                            presentation::update_frame_rate_preference();
                            config::save();
                        });
                }
                pane.add_rml(kUnlockFramerateHelpText);
            });
        config_int_select(leftPane, rightPane, getSettings().video.maxFrameRate,
            "Framerate Cap", "Limit the framerate to the specified value.", 30, 540, 1,
            [] { return getSettings().game.enableFrameInterpolation.getValue() != FrameInterpMode::Capped; },
            [](int) { presentation::update_frame_rate_preference(); });
        config_bool_select(leftPane, rightPane, getSettings().game.enableMapBackground,
            {
                .key = "Enable Mini-Map Shadows",
                .helpText = "Render a thick shadow around the mini-map. May impact performance."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.disableCutscenePillarboxing,
            {
                .key = "Disable Cutscene Pillarboxing",
                .helpText = "Disable black bars on the left and right sides of the screen "
                            "during some cutscenes, particularly on ultra-wide displays. "
                            "Visuals beyond the original intended framing may appear buggy.",
            });
        leftPane.register_control(
            leftPane.add_select_button({
                .key = "Disable Letterboxing",
                .getValue =
                    [] {
                        return kLetterboxModes[static_cast<u8>(getSettings().game.disableLetterboxing.getValue())];
                    },
                .isModified =
                    [] {
                        return getSettings().game.disableLetterboxing.getValue() !=
                               getSettings().game.disableLetterboxing.getDefaultValue();
                    },
            }),
            rightPane, [](Pane& pane) {
                for (int i = 0; i < static_cast<int>(kLetterboxModes.size()); i++) {
                    pane.add_button({
                            .text = kLetterboxModes[i],
                            .isSelected =
                                [i] {
                                    return getSettings().game.disableLetterboxing.getValue() == static_cast<LetterboxMode>(i);
                                },
                        })
                        .on_pressed([i] {
                            mDoAud_seStartMenu(kSoundItemChange);
                            getSettings().game.disableLetterboxing.setValue(static_cast<LetterboxMode>(i));
                            config::save();
                        });
                }
                pane.add_rml(
                    "<br/>Disable the top and bottom black bars during L-targeting, aiming, "
                    "cutscenes, dialogue, etc.");
            });
    });

    add_tab("VR", [this](Rml::Element* content) {
        auto& leftPane = add_child<Pane>(content, Pane::Type::Controlled);
        auto& rightPane = add_child<Pane>(content, Pane::Type::Uncontrolled);

        leftPane.add_section("Display");
        config_bool_select(leftPane, rightPane, getSettings().game.vrScreenMode,
            {
                .key = "Giant Screen Mode",
                .helpText = "Shows flat-camera gameplay on a large 16:9 screen about 5.3 m wide and 4.5 m away. "
                            "The screen follows your head; the room stays black. Switches live."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrScreenModeStereo,
            {
                .key = "Stereoscopic 3D Screen",
                .helpText = "When Giant Screen Mode is active, renders stereoscopic 3D onto the virtual display "
                            "with depth converging on Link (like GalaxyQuest / 3D cinema). Turn off for 2D flat display.",
                .isDisabled = [] { return !dusk::getSettings().game.vrScreenMode.getValue(); }
            });
        config_percent_select(leftPane, rightPane, getSettings().game.vrScreenModeDepth,
            "3D Screen Depth",
            "Amount of 3D depth on the virtual screen (50% .. 200%). Higher values make background scenery "
            "recede farther into the screen and Link pop out toward you.",
            20, 200, 10,
            [] { return !dusk::getSettings().game.vrScreenMode.getValue() || !dusk::getSettings().game.vrScreenModeStereo.getValue(); });
#if !VR_SETTINGS_STANDALONE
        // Standalone (Quest) has no desktop window to mirror to. The setting itself stays
        // registered and defaults ON there -- the mirror path also drives the Dusklight overlay's
        // scaling -- it's just not user-facing.
        config_bool_select(leftPane, rightPane, getSettings().game.vrDesktopMirror,
            {
                .key = "VR Desktop Mirror",
                .helpText = "While playing in VR, show one eye's view in the game window "
                            "instead of leaving it blank. Reuses the game's existing present "
                            "pass, so this has no meaningful performance cost."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrMirrorSingleEye,
            {
                .key = "Mirror One Eye",
                .helpText = "Shows only your left eye in the game window, scaled and cropped to "
                            "fill it, instead of both eyes side by side. On by default.",
                .isDisabled = [] { return !dusk::getSettings().game.vrDesktopMirror.getValue(); }
            });
#endif

        leftPane.add_section("Comfort");
        config_bool_select(leftPane, rightPane, getSettings().game.vrPositionalTracking,
            {
                .key = "Positional Tracking",
                .helpText = "Lets leaning, ducking, or side-stepping with your real head "
                            "move the VR camera to match, on top of the normal head-turning "
                            "tracking. Only offsets the camera view -- Link's actual position "
                            "and collision stay where the game puts him, so leaning far enough "
                            "can let you see through thin geometry. The maximum lean distance "
                            "is tunable in Debug > Graphics Settings. On by default."
            });

        config_bool_select(leftPane, rightPane, getSettings().game.vrSmoothStartStop,
            {
                .key = "Smooth Start/Stop",
                .helpText = "Speeds Link up and slows him down at an even rate. The original "
                            "game syncs his speed to his footsteps when starting and stopping, "
                            "which in first person feels like a stutter. Off restores the "
                            "original footstep-synced movement. On by default."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrInstantStartFacing,
            {
                .key = "Instant Start Facing",
                .helpText = "When you start moving from a standstill, Link immediately faces "
                            "the direction you push, instead of turning on the spot or curving "
                            "round from wherever he was last facing. Off restores the original "
                            "turn. On by default."
            });

        leftPane.add_section("Lighting");
        leftPane.register_control(
            leftPane.add_select_button({
                .key = "Lighting",
                .getValue =
                    [] {
                        return kVrLightingModeLabels[static_cast<u8>(
                            getSettings().game.vrLightingMode.getValue())];
                    },
                .isModified =
                    [] {
                        return getSettings().game.vrLightingMode.getValue() !=
                               getSettings().game.vrLightingMode.getDefaultValue();
                    },
            }),
            rightPane, [](Pane& pane) {
                for (int i = 0; i < static_cast<int>(kVrLightingModeLabels.size()); i++) {
                    pane.add_button({
                            .text = kVrLightingModeLabels[i],
                            .isSelected =
                                [i] {
                                    return getSettings().game.vrLightingMode.getValue() ==
                                           static_cast<VrLightingMode>(i);
                                },
                        })
                        .on_pressed([i] {
                            mDoAud_seStartMenu(kSoundItemChange);
                            getSettings().game.vrLightingMode.setValue(static_cast<VrLightingMode>(i));
                            config::save();
                        });
                }
                pane.add_rml(
                    "<br/>Where the main light on characters and objects comes from outdoors. "
                    "The original game attaches it to the camera, which in VR is an invisible "
                    "camera swinging around behind Link, so the scene relights as you move."
                    "<br/><br/><b>Original:</b> the game's camera-attached light."
                    "<br/><b>Sun/Moon:</b> from the sun by day and the moon by night. Fixed in "
                    "the world; only changes with time of day. (Default)"
                    "<br/><b>Follow Look:</b> from above and behind where you're looking, "
                    "following your head with about a one-second delay.");
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrAccurateObjectLighting,
            {
                .key = "Accurate Object Lighting",
                .helpText = "Lights signs, fences, crates and other still objects from your "
                            "own view. Off, they keep lighting meant for the flatscreen camera, "
                            "which shifts as you move around them, but it saves some processor "
                            "time in busy areas. On by default."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrSunGlareDimming,
            {
                .key = "Sun Glare Dimming",
                .helpText = "The original game darkens the whole scene when the sun is near "
                            "the middle of the view and not blocked, imitating your eyes "
                            "adjusting to glare. In VR it's based on an invisible camera rather "
                            "than where you're looking, so walking under a tree or roof makes "
                            "everything brighten and dim. The lens flare is unaffected. Off by "
                            "default."
            });

        leftPane.add_section("Turning");
        config_bool_select(leftPane, rightPane, getSettings().game.vrCutsceneFaceCamera,
            {
                .key = "Face Cutscene Camera",
                .helpText = "At the start of a cutscene and every time it cuts to a new shot, "
                            "turns your view to face the way the cutscene camera points, no "
                            "matter how you'd turned in-game. When the cutscene ends, turns "
                            "you to face the way Link faces. Smooth camera pans inside a shot "
                            "are never followed, so the view never slides on its own. On by "
                            "default."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrSnapTurn,
            {
                .key = "Snap Turn",
                .helpText = "Off: pushing the right stick (or a gamepad's C-stick) left/right "
                            "turns your view smoothly at the Smooth Turn Speed below. On: each "
                            "flick of the stick instantly rotates the view by the Snap Turn "
                            "Angle instead -- easier on the stomach for many people, since the "
                            "view never slides. Return the stick to center between snaps. Off "
                            "by default."
            });
        config_int_select(leftPane, rightPane, getSettings().game.vrSmoothTurnSpeed,
            "Smooth Turn Speed",
            "How fast the view rotates, in degrees per second, with the right stick pushed "
            "all the way over. Only used while Snap Turn is off.",
            30, 360, 15,
            [] { return getSettings().game.vrSnapTurn.getValue(); }, {}, " deg/s");
        config_int_select(leftPane, rightPane, getSettings().game.vrSnapTurnAngle,
            "Snap Turn Angle",
            "How many degrees each snap rotates the view. Only used while Snap Turn is on.",
            15, 90, 15,
            [] { return !getSettings().game.vrSnapTurn.getValue(); }, {}, " deg");
        config_bool_select(leftPane, rightPane, getSettings().game.vrTurnWithEpona,
            {
                .key = "Turn With Epona",
                .helpText = "While riding Epona, your view turns left and right with her as "
                            "she turns. You can still look anywhere with the headset. On by "
                            "default.",
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrSpinAttackCameraSpin,
            {
                .key = "Spin With Spin Attack",
                .helpText = "In first person, your view spins a full 360 degrees with Link "
                            "when he does a spin attack, ending where it started. Off keeps "
                            "the view still. On by default.",
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrIronBootsCameraFlip,
            {
                .key = "Flip With Iron Boots",
                .helpText = "While Iron Boots hold you to a magnetic wall or ceiling, your "
                            "view tilts with Link so the surface under his feet is your floor. "
                            "Off keeps the view upright. On by default.",
            });

        leftPane.add_section("Appearance");
        config_bool_select(leftPane, rightPane, getSettings().game.vrHudOnLeftArm,
            {
                .key = "HUD on Left Arm",
                .helpText = "Shows the HUD (hearts, rupees, minimap and buttons) on the back "
                            "of your left hand, like a watch, instead of in front of your "
                            "face. It only appears while you turn the back of your hand "
                            "toward your eyes and look at it. Off by default."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrFullBody,
            {
                .key = "Full Body",
                .helpText = "Shows Link's whole body in first person (everything except his "
                            "head), with his arms following your hands. On by default."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrFullBodyShowRolls,
            {
                .key = "Show Roll Animations",
                .helpText = "With Full Body on, rolls, backflips and side rolls play Link's normal "
                            "animation: his body, hands and anything he holds let go of the headset "
                            "and controllers until the move ends. Off by default (his body holds "
                            "still and stays with you instead)."
            });
        config_percent_select(leftPane, rightPane, getSettings().game.vrArmStretchMax,
            "Arm Stretch Limit",
            "With Full Body on, lets Link's arms lengthen up to this much of their normal "
            "length when you reach further than he can, so his hands stay attached. "
            "100% turns stretching off.",
            100, 150, 5);
        config_bool_select(leftPane, rightPane, getSettings().game.vrShadows,
            {
                .key = "Shadows",
                .helpText = "Draws the shadows under Link, characters and objects. "
                            "Needs Single-Pass Stereo."
            });        config_bool_select(leftPane, rightPane, getSettings().game.vrThirdPerson,
            {
                .key = "Third Person",
                .helpText = "Plays the entire game in third person while in VR, the same "
                            "camera Wolf Link and cutscenes already use -- your headset "
                            "still looks around freely, just from behind Link instead of "
                            "through his eyes. Also shows his body. Off by default."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrThirdPersonOnEpona,
            {
                .key = "Third Person On Epona",
                .helpText = "Switches to the third-person camera only while riding Epona, "
                            "and stays first person everywhere else. Off by default.",
                .isDisabled = [] { return getSettings().game.vrThirdPerson.getValue(); },
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrThirdPersonFollowCameraYaw,
            {
                .key = "Turn With Game Camera",
                .helpText = "Third Person only. When the game's own camera swings left or "
                            "right (for example following Link as he runs), your view turns "
                            "with it. You can still look anywhere with the headset. On by "
                            "default.",
                .isDisabled = [] {
                    return !getSettings().game.vrThirdPerson.getValue() &&
                           !getSettings().game.vrThirdPersonOnEpona.getValue();
                },
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrZTargetCameraFocus,
            {
                .key = "Z-Target Camera Focus",
                .helpText = "Z-targeting turns your view to face the target, like the "
                            "normal game camera does, and keeps turning with it as the "
                            "target or Link moves. You can still look around freely with "
                            "the headset. On by default.",
            });
        // "Attach Body Rotation to Headset" (game.vrAttachBodyRotationToHead) is
        // intentionally not exposed here -- still a real ConfigVar, editable
        // directly in the config file, but now DEFAULTS TO FALSE (disabled).
        // The underlying feature has a long history of movement-lockup bugs
        // (rounds 1-10 in vr-mod-notes, "body ends up in front of me on
        // rotation" -- never fully root-caused) culminating in a real "stuck,
        // can't move" report even after the UI toggle to turn it off was
        // removed from this screen; the code path itself was still forcing
        // shape_angle.y to the headset's yaw regardless. Disabled at the
        // ConfigVar default 2026-09-19 rather than left silently on. Do not
        // re-enable without new evidence the underlying bug is actually fixed.
        config_bool_select(leftPane, rightPane, getSettings().game.vrExperimentalCutsceneFirstPerson,
            {
                .key = "EXPERIMENTAL: Cutscenes First-Person",
                .helpText = "By default, scripted cutscenes play in third person while "
                            "you're otherwise in first-person VR (dialogue and door/"
                            "loading transitions are unaffected and always stay first "
                            "person). Turn this on to force first person during cutscenes "
                            "too, whenever Link's own body is actually the thing drawn in "
                            "the shot. EXPERIMENTAL: many cutscene cameras were never "
                            "authored to be viewed this way and can put your view somewhere "
                            "the shot wasn't designed for. Off by default."
            });

        leftPane.add_section("Combat");
        config_bool_select(leftPane, rightPane, getSettings().game.vrSwapSwordShieldHands,
            {
                .key = "Swap Sword/Shield Hands",
                .helpText = "Draws the sword in your right hand and the shield in your left "
                            "(the base game always has Link hold the sword in his left hand). "
                            "Also swaps which hand's swing/thrust gesture triggers a sword "
                            "attack vs. a shield bash, so the hand actually holding each item "
                            "is the one that uses it. Off by default."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrPhysicalSword,
            {
                .key = "Physical Sword",
                .helpText = "Swinging your sword hand no longer presses the attack button. "
                            "Instead the sword itself deals damage: while you swing it fast, "
                            "its blade is a live hitbox that hurts whatever it touches, until "
                            "the swing slows down. Link doesn't play an attack animation. "
                            "The real attack button still works normally. Off by default."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrPhysicalSheath,
            {
                .key = "Physical Sheathing",
                .helpText = "Reach over the shoulder on your sword hand's side and squeeze grip "
                            "to draw the sword. To put it away, bring the sword back over that "
                            "shoulder and let go of grip. Grip doesn't raise the shield while "
                            "your hand is there. The attack and Put Away buttons still work."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrPhysicalGrab,
            {
                .key = "Physical Grabbing",
                .helpText = "Touch something you can lift (pots, rocks, boxes, cats...) and "
                            "squeeze that hand's grip to pick it up; it snaps to your hand. Grab "
                            "it with your other hand too to hold it between both. Let go to "
                            "throw it, or to drop it if your hand is still. Grip doesn't press "
                            "its usual button while touching or holding. The A button still "
                            "lifts and throws as normal."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrPhysicalBow,
            {
                .key = "Physical Bow",
                .helpText = "Hold the bow button, bring your other hand to the bow to nock "
                            "the arrow, pull it back, then release the button to fire. "
                            "Releasing without pulling back puts the arrow away."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrLeftHandedBow,
            {
                .key = "Left-Handed Bow",
                .helpText = "Holds the bow in your left hand and the arrow in your right, and "
                            "aims with the left controller. Off puts them the way the game "
                            "does: bow in the right hand, arrow in the left."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrPhysicalSlingshot,
            {
                .key = "Physical Slingshot",
                .helpText = "Holds the slingshot in your left hand. Hold the slingshot button "
                            "and bring your right hand to the slingshot to load a seed, pull it "
                            "back, then release the button to shoot. Both hands aim it. "
                            "Releasing without pulling back puts the seed away."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrPhysicalBoomerang,
            {
                .key = "Physical Boomerang",
                .helpText = "Holds the boomerang in your right hand. Hold the boomerang button, "
                            "point your left controller to aim, then make a throwing motion "
                            "with your right hand. Releasing the button without throwing "
                            "cancels."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrPhysicalDominionRod,
            {
                .key = "Physical Dominion Rod",
                .helpText = "Holds the Dominion Rod in your sword hand and aims it with your "
                            "other hand. With the rod out, point your other controller and swing "
                            "the rod to send out the orb. Hold the rod's button first to see the "
                            "aim. While you control a statue, swing the rod to make it act."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrPhysicalBottle,
            {
                .key = "Physical Bottle",
                .helpText = "Bottles sit in your left hand and tilt with it. After pressing the "
                            "bottle button, bring it to your mouth and tip it to drink, or tip "
                            "it upside down to pour it out. B puts it away unused. Swing the "
                            "empty bottle to catch things (the button still works too)."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrPhysicalClimbing,
            {
                .key = "Physical Climbing",
                .helpText = "On ladders and climbable walls, squeeze a grip to grab and pull "
                            "your hand down to climb up (push it up to climb down, or pull "
                            "sideways on walls). The stick still works too."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrPhysicalSwimming,
            {
                .key = "Physical Swimming",
                .helpText = "Swim with your arms: quick strokes with your palms push you the "
                            "opposite way, so a one-armed stroke turns you. Moving your hand "
                            "edge-first or back-first doesn't push, so turn your hands to bring "
                            "them back. With the Zora Armor this also works underwater, steering "
                            "up and down. The stick and buttons still work too."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrMoveWhileAiming,
            {
                .key = "Move While Aiming",
                .helpText = "Lets you walk while aiming the bow, slingshot, boomerang, "
                            "clawshot or Dominion Rod, strafing like when Z-targeting. "
                            "Off keeps you standing still while you aim, like the game does."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrManualReel,
            {
                .key = "Manual Reeling",
                .helpText = "While fishing, wind your free hand (the one not holding the rod) in "
                            "circles like turning a reel's handle to reel the line in. Faster "
                            "circles reel faster. "
                            "Holding B still reels too."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrHideAimCrosshair,
            {
                .key = "Hide Aim Crosshair",
                .helpText = "Hides the aim dot shown while aiming the bow, slingshot, "
                            "hookshot or boomerang. Off by default."
            });

        leftPane.add_section("Performance");
        config_bool_select(leftPane, rightPane, getSettings().game.vrSinglePassStereo,
            {
                .key = "Single-Pass Stereo",
                .helpText = "Draws both eyes in one rendering pass instead of two. Roughly halves "
                            "the CPU work per frame, which is what the standalone headset needs to "
                            "hold a steady framerate. On by default; turn off if you see anything wrong in one eye."
            });
        config_percent_select(leftPane, rightPane, getSettings().game.vrRenderScale,
            "VR Render Resolution",
            "Renders each eye at this fraction of the headset's recommended resolution; "
            "the headset scales it back up. Lowering it is the most direct way to get "
            "more GPU headroom on the standalone headset -- 90% cuts the pixel count "
            "by a fifth. Takes effect the next time the game starts.",
            50, 100, 5);
#if VR_SETTINGS_STANDALONE
        config_bool_select(leftPane, rightPane, getSettings().game.vrHighClocks,
            {
                .key = "High Clocks",
                .helpText = "Asks the headset to run its CPU and GPU at a higher sustained speed, "
                            "at the cost of more heat and battery. Off lets the headset choose. "
                            "Takes effect the next time the game starts. On by default."
            });
        config_bool_select(leftPane, rightPane, getSettings().game.vrSuperResolution,
            {
                .key = "Super Resolution (Sharpening)",
                .helpText = "Asks the headset to apply its own edge-aware sharpening to the picture, "
                            "making distant scenery and textures look crisper. Applies immediately. "
                            "On by default."
            });
#endif

#if !VR_SETTINGS_STANDALONE
        // Standalone renders through the native Quest runtime -- no SteamVR / Virtual Desktop /
        // Meta Link compositor in the loop, and its gamma is already correct, so neither
        // compensation slider applies there.
        leftPane.add_section("Brightness");
        config_percent_select(leftPane, rightPane, getSettings().game.vrGammaCompensation,
            "VR Brightness Compensation",
            "Corrects how bright the game looks inside the headset on most VR runtimes "
            "(Virtual Desktop, Meta Link, etc.) compared to the desktop window. Lower "
            "values brighten the image, higher values darken it. Raise this if VR looks "
            "washed out; lower it if VR looks too dark. Has no effect on the desktop "
            "window or on SteamVR.",
            30, 300, 5);
        config_percent_select(leftPane, rightPane, getSettings().game.vrGammaCompensationSteamVr,
            "VR Brightness Compensation (SteamVR)",
            "The same correction as above, but tuned separately for SteamVR -- its "
            "compositor handles color differently than other VR runtimes. Only applies "
            "while running through SteamVR.",
            30, 220, 5);
#endif
    });

    add_tab("Input", [this](Rml::Element* content) {
        auto& leftPane = add_child<Pane>(content, Pane::Type::Controlled);
        auto& rightPane = add_child<Pane>(content, Pane::Type::Uncontrolled);

        auto addOption = [&](const Rml::String& key, ConfigVar<bool>& value,
                             const Rml::String& helpText, std::function<bool()> isDisabled = {}) {
            config_bool_select(leftPane, rightPane, value,
                {
                    .key = key,
                    .helpText = helpText,
                    .isDisabled = std::move(isDisabled),
                });
        };

        // VR controller diagram (res/vr-controls.png, a 1600px copy of
        // "Graphic design/TPVR controls.png"). First item, so it's what the
        // right pane shows when this tab opens.
        leftPane.add_section("VR Controls");
        leftPane.register_control(
            leftPane.add_group_button({.text = "VR Controller Layout"}),
            rightPane, [](Pane& pane) {
                pane.clear();
                pane.add_rml("<img src=\"res/vr-controls.png\" "
                             "style=\"display: block; width: 100%; height: auto;\" />");
                pane.add_text("Open the Dusklight menu: hold the right trigger and the left Menu "
                              "button (or click the right stick) together for 1 second.");
                pane.add_text("Steam Frame uses a standard gamepad layout instead: A/B/X/Y and the "
                              "D-pad as labelled, LT = L (target), RT = R (shield), RB = Z (Midna), "
                              "LB = previous menu tab, Menu = Start, View = Dusklight menu. "
                              "Hold left stick click and RT for 1 second to toggle third person. "
                              "Grips are for gestures only. "
                              "Every button can be rebound in SteamVR.");
            });
        // Gesture how-to. Longer than the pane, so in VR the right stick
        // scrolls it (dusk::ui::scroll_reading_pane(), fed from vr_main.cpp).
        leftPane.register_control(
            leftPane.add_group_button({.text = "VR GESTURE INSTRUCTIONS"}),
            rightPane, [](Pane& pane) {
                pane.clear();
                static const char* const kGestures[][2] = {
                    {"Sword draw",
                     "Reach up to your shoulder with your sword hand until you feel a rumble, then "
                     "press grip to draw the sword, press it again to sheathe it"},
                    {"Grab object (rocks, pumpkins, cats, etc.)",
                     "Reach down and touch the object, then squeeze the corresponding grip button "
                     "to grab it. Throw it by swinging the controller and releasing grip"},
                    {"Swimming", "Physically push yourself away from the water using any swimming method"},
                    {"Climbing",
                     "Walk onto a ladder or climbable surface, then press grip to grab onto it and "
                     "pull yourself up, down, left or right"},
                    {"Bow",
                     "Equip the Bow and hold the same button to pull out an arrow, then nock it, "
                     "pull back, aim, and release to fire"},
                    {"Slingshot",
                     "Equip the Slingshot and grab the string, then pull back, aim, and release to fire"},
                    {"Gale Boomerang and Dominion Rod",
                     "Aim with the opposite hand and swing the hand holding the item to throw/fire"},
                    {"Bottles",
                     "Equip the bottle, pull the cork out, and either physically drink the contents, "
                     "pour them out, or scoop something with an empty bottle"},
                };
                pane.add_text("Use the right stick to scroll.");
                for (const auto& gesture : kGestures) {
                    pane.add_rml(Rml::String("<b>") + gesture[0] + ":</b><br/>" + gesture[1]);
                }
            });

        leftPane.add_section("Inputs");
        // Remapping only applies to real gamepads and the keyboard; VR motion
        // controllers bypass it (vr_main.cpp feeds a fixed layout straight to the
        // virtual pad), and its "Custom Action Bindings" replace default controls
        // with buttons a VR controller can't press (the Call Midna bug). So it's
        // offered when not in VR, or in VR only once a regular controller is
        // connected. Re-checked every time this tab opens.
        if (!g_duskVRSessionActive || PADCount() > 0) {
            leftPane.register_control(
                leftPane.add_group_button({.text = "Configure Inputs"}).on_pressed([this] {
                    push(std::make_unique<ControllerConfigWindow>());
                }),
                rightPane, [](Pane& pane) {
                    pane.clear();
                    pane.add_text(g_duskVRSessionActive ?
                                      "Remap buttons on a connected controller. VR motion "
                                      "controllers use a fixed layout and aren't affected." :
                                      "Open input binding configuration.");
                });
        }
        config_bool_select(leftPane, rightPane, getSettings().game.allowBackgroundInput,
            {
                .key = "Allow Background Inputs",
                .helpText = "Allow inputs even when the game window is not focused.",
                .onChange = [](bool value) { aurora_set_background_input(value); },
            });

#if TOUCH_CONTROLS_AVAILABLE
        leftPane.add_section("Touch");
        addOption("Touch Controls", getSettings().game.enableTouchControls,
            "Enables controls overlay for touch screens.<br/><br/>Press and drag on the left side "
            "of the screen to move, and on the right side of the screen to control the camera.");
        auto& customizeTouchLayout = leftPane.add_group_button(GroupButton::Props{
            .text = "Customize Layout",
            .isDisabled = [] { return !getSettings().game.enableTouchControls; },
        });
        leftPane.register_control(customizeTouchLayout.on_pressed(
                                      [this] { push(std::make_unique<TouchControlsEditor>()); }),
            rightPane, [](Pane& pane) {
                pane.clear();
                pane.add_text("Open the touch controls layout editor.");
            });
        leftPane.register_control(
            leftPane.add_select_button({
                .key = "Touch Targeting",
                .getValue =
                    [] {
                        return touch_targeting_label(getSettings().game.touchTargeting.getValue());
                    },
                .isDisabled = [] { return !getSettings().game.enableTouchControls; },
                .isModified =
                    [] {
                        const auto& targeting = getSettings().game.touchTargeting;
                        return targeting.getValue() != targeting.getDefaultValue();
                    },
            }),
            rightPane, [](Pane& pane) {
                pane.clear();
                for (int i = 0; i < static_cast<int>(kTouchTargetingLabels.size()); ++i) {
                    pane.add_button({
                            .text = kTouchTargetingLabels[i],
                            .isSelected =
                                [i] {
                                    return getSettings().game.touchTargeting.getValue() ==
                                           static_cast<TouchTargeting>(i);
                                },
                        })
                        .on_pressed([i] {
                            mDoAud_seStartMenu(kSoundItemChange);
                            getSettings().game.touchTargeting.setValue(
                                static_cast<TouchTargeting>(i));
                            config::save();
                        });
                }
                pane.add_rml(fmt::format("<br/>Hybrid: {}<br/>Hold: {}<br/>Switch: {}",
                    kTouchTargetingDescriptions[0], kTouchTargetingDescriptions[1],
                    kTouchTargetingDescriptions[2]));
            });
        config_percent_select(leftPane, rightPane, getSettings().game.touchCameraXSensitivity,
            "Touch Camera X Sensitivity",
            "Adjusts touch camera horizontal sensitivity.<br/><br/>Applies to touch input only.",
            25, 400, 5, [] { return !getSettings().game.enableTouchControls; });
        config_percent_select(leftPane, rightPane, getSettings().game.touchCameraYSensitivity,
            "Touch Camera Y Sensitivity",
            "Adjusts touch camera vertical sensitivity.<br/><br/>Applies to touch input only.", 25,
            400, 5, [] { return !getSettings().game.enableTouchControls; });
#endif

        leftPane.add_section("Camera");
        addOption("Free Camera", getSettings().game.freeCamera,
            "Enables free camera control, letting you control the camera fully with the C-Stick.");
        config_percent_select(leftPane, rightPane, getSettings().game.freeCameraXSensitivity,
            "Free Camera X Sensitivity",
            "Adjusts horizontal free camera sensitivity.<br/><br/>Applies to the control stick only.",
            50, 200, 5, [] { return !getSettings().game.freeCamera; });
        config_percent_select(leftPane, rightPane, getSettings().game.freeCameraYSensitivity,
            "Free Camera Y Sensitivity",
            "Adjusts vertical free camera sensitivity.<br/><br/>Applies to the control stick only.",
            50, 200, 5, [] { return !getSettings().game.freeCamera; });
        addOption("Invert Camera X Axis", getSettings().game.invertCameraXAxis,
            "Invert horizontal camera movement.<br/><br/>Applies to the control stick only.");
        addOption("Invert Camera Y Axis", getSettings().game.invertCameraYAxis,
            "Invert vertical camera movement.<br/><br/>Applies to the control stick only.",
            [] { return !getSettings().game.freeCamera; });
        addOption("Invert First Person X Axis", getSettings().game.invertFirstPersonXAxis,
            "Invert horizontal movement while aiming with items or first person camera.<br/><br/>Applies to the control stick only.");
        addOption("Invert First Person Y Axis", getSettings().game.invertFirstPersonYAxis,
            "Invert vertical movement while aiming with items or first person camera.<br/><br/>Applies to the control stick only.");

        leftPane.add_section("Gyro");
        addOption("Gyro Aim", getSettings().game.enableGyroAim,
            "Enables gyro controls while in look mode, aiming a hawk, and aiming "
            "supported items.<br/><br/>Supported items include the Slingshot, Gale Boomerang, "
            "Hero's Bow, Clawshot(s), Ball and Chain, and Dominion Rod.");
        addOption("Gyro Rollgoal", getSettings().game.enableGyroRollgoal,
            "Enables gyro controls for Rollgoal in Hena's Cabin.");
        config_percent_select(leftPane, rightPane, getSettings().game.gyroSensitivityY,
            "Gyro Pitch Sensitivity", "Controls vertical gyro aiming sensitivity.", 25, 400, 5,
            [] { return !gyro_enabled(); });
        config_percent_select(leftPane, rightPane, getSettings().game.gyroSensitivityX,
            "Gyro Yaw Sensitivity", "Controls horizontal gyro aiming sensitivity.", 25, 400, 5,
            [] { return !gyro_enabled(); });
        config_percent_select(leftPane, rightPane, getSettings().game.gyroSensitivityRollgoal,
            "Rollgoal Sensitivity", "Controls how strongly gyro input tilts the Rollgoal table.",
            25, 400, 5,
            [] { return !getSettings().game.enableGyroRollgoal; });
        config_percent_select(leftPane, rightPane, getSettings().game.gyroDeadband, "Gyro Deadband",
            "Ignores small gyro movement to reduce drift and jitter.", 0, 50, 1,
            [] { return !gyro_enabled(); });
        config_percent_select(leftPane, rightPane, getSettings().game.gyroSmoothing,
            "Gyro Smoothing", "Higher values smooth gyro input over time.", 0, 100, 1,
            [] { return !gyro_enabled(); });
        addOption("Invert Gyro Pitch", getSettings().game.gyroInvertPitch,
            "Invert vertical gyro aiming.", [] { return !gyro_enabled(); });
        addOption("Invert Gyro Yaw", getSettings().game.gyroInvertYaw,
            "Invert horizontal gyro aiming.", [] { return !gyro_enabled(); });

        leftPane.add_section("Mouse");
        addOption("Mouse Aim", getSettings().game.enableMouseAim,
            "Enables mouse input while in look mode, aiming a hawk, and aiming "
            "supported items.<br/><br/>Supported items include the Slingshot, Gale Boomerang, "
            "Hero's Bow, Clawshot(s), Ball and Chain, and Dominion Rod.");
        addOption("Mouse Camera", getSettings().game.enableMouseCamera,
            "Enables mouse input for controlling the third-person camera.");
        config_percent_select(leftPane, rightPane, getSettings().game.mouseAimSensitivity,
            "Mouse Aim Sensitivity", "Controls mouse aim sensitivity.", 25, 400, 5,
            [] { return !getSettings().game.enableMouseAim; });
        config_percent_select(leftPane, rightPane, getSettings().game.mouseCameraSensitivity,
            "Mouse Camera Sensitivity", "Controls mouse camera sensitivity.", 25, 400, 5,
            [] { return !getSettings().game.enableMouseCamera; });
        addOption("Invert Mouse Y", getSettings().game.invertMouseY,
            "Invert vertical mouse control for both aiming and camera.",
            [] { return !getSettings().game.enableMouseAim || !getSettings().game.enableMouseCamera; });

        leftPane.add_section("Gameplay");
        addOption("Mouse/Touch in Menus", getSettings().game.enableMenuPointer,
            "Enables mouse and touch input for supported in-game menus.");
        addOption("Invert Air/Swim X Axis", getSettings().game.invertAirSwimX,
            "Invert horizontal movement while flying or swimming.");
        addOption("Invert Air/Swim Y Axis", getSettings().game.invertAirSwimY,
            "Invert vertical movement while flying or swimming.");
        addOption("Swap Direct Select Input", getSettings().game.swapDirectSelect,
            "Swap the controls for using Direct Select on the item wheel, making Direct Select the default and holding L to scroll the wheel.");

        leftPane.add_section("Tools");
        addOption("Turbo Key", getSettings().game.enableTurboKeybind,
            "Hold Tab to increase game speed by up to 4x.",
            [] { return speedrun::isActive(); });
        addOption("Reset Key (" + Rml::String{hotkeys::DO_RESET} + ")",
            getSettings().game.enableResetKeybind,
            "Press " + Rml::String{hotkeys::DO_RESET} + " to reset the game.");
    });

    add_tab("Audio", [this](Rml::Element* content) {
        auto& leftPane = add_child<Pane>(content, Pane::Type::Controlled);
        auto& rightPane = add_child<Pane>(content, Pane::Type::Uncontrolled);

        leftPane.add_section("Output");
        leftPane.register_control(
            leftPane.add_select_button({
                .key = "Output Mode",
                .getValue = [] {
                    const auto idx = static_cast<int>(getSettings().audio.outputMode.getValue());
                    return Rml::String{kAudioOutputModeNames[idx]};
                },
                .isModified = [] {
                    const auto& setting = getSettings().audio.outputMode;
                    return setting.getValue() != setting.getDefaultValue();
                },
            }), rightPane, [](Pane& pane) {
                for (int i = 0; i < static_cast<int>(kAudioOutputModeNames.size()); ++i) {
                    pane.add_button({
                        .text = kAudioOutputModeNames[i],
                        .isSelected = [i] {
                            const auto& setting = getSettings().audio.outputMode;
                            return setting.getValue() == static_cast<AudioOutputMode>(i);
                        },
                    }).on_pressed([i] {
                        mDoAud_seStartMenu(kSoundItemChange);
                        getSettings().audio.outputMode.setValue(static_cast<AudioOutputMode>(i));
                        config::save();
                        audio::Reinitialize();
                    });
                }
            });

        // TODO: Individual sliders for Sub Music, Sound Effects, and Fanfare.
        leftPane.add_section("Volume");
        leftPane.register_control(
            leftPane.add_child<NumberButton>(NumberButton::Props{
                .key = "Master Volume",
                .getValue = [] { return getSettings().audio.masterVolume.getValue(); },
                .setValue =
                    [](int value) {
                        getSettings().audio.masterVolume.setValue(value);
                        config::save();
                        audio::SetMasterVolume(audio::MasterVolumeToLinear(value / 100.0f));
                    },
                .isModified =
                    [] {
                        return getSettings().audio.masterVolume.getValue() !=
                               getSettings().audio.masterVolume.getDefaultValue();
                    },
                .max = 100,
                .suffix = "%",
            }),
            rightPane, [](Pane& pane) {
                pane.clear();
                pane.add_text("Adjusts the volume of all sounds in the game.");
            });
        leftPane.register_control(
            leftPane.add_child<NumberButton>(NumberButton::Props{
                .key = "Main Music Volume",
                .getValue = [] { return getSettings().audio.mainMusicVolume.getValue(); },
                .setValue =
                    [](int value) {
                        getSettings().audio.mainMusicVolume.setValue(value);
                        config::save();
                    },
                .isModified =
                    [] {
                        return getSettings().audio.mainMusicVolume.getValue() !=
                               getSettings().audio.mainMusicVolume.getDefaultValue();
                    },
                .max = 100,
                .suffix = "%",
            }),
            rightPane, [](Pane& pane) {
                pane.clear();
                pane.add_text("Adjusts the volume of all music in the game.");
            });

        leftPane.add_section("Effects");
        config_bool_select(leftPane, rightPane, getSettings().audio.enableReverb,
            {
                .key = "Enable Reverb",
                .helpText = "Enables the reverb effect in game audio.",
                .onChange = [](bool value) { audio::SetEnableReverb(value); },
            });
        config_bool_select(leftPane, rightPane, getSettings().audio.menuSounds,
            {
                .key = "Dusklight Menu Sounds",
                .helpText = "Play sound effects when navigating the Dusklight menu.",
            });

        leftPane.add_section("Tweaks");
        config_bool_select(leftPane, rightPane, getSettings().game.noLowHpSound,
            {
                .key = "No Low HP Sound",
                .helpText = "Disable the beeping sound when having low health.",
            });
        config_bool_select(leftPane, rightPane, getSettings().game.midnasLamentNonStop,
            {
                .key = "Non-Stop Midna's Lament",
                .helpText = "Prevents enemy music while Midna's Lament is playing.",
            });
    });

    add_tab("Gameplay", [this](Rml::Element* content) {
        auto& leftPane = add_child<Pane>(content, Pane::Type::Controlled);
        auto& rightPane = add_child<Pane>(content, Pane::Type::Uncontrolled);

        auto addOption = [&](const Rml::String& key, ConfigVar<bool>& value,
                             const Rml::String& helpText) {
            config_bool_select(leftPane, rightPane, value,
                {
                    .key = key,
                    .helpText = helpText,
                });
        };
        auto addSpeedrunDisabledOption = [&](const Rml::String& key, ConfigVar<bool>& value,
                                             const Rml::String& helpText) {
            add_speedrun_disabled_option(leftPane, rightPane, value, key, helpText);
        };

        leftPane.add_section("General");
        addOption("Mirror Mode", getSettings().game.enableMirrorMode,
            "Mirrors the world horizontally, matching the Wii version of the game.");
        addOption("Minimal HUD", getSettings().game.minimalHUD,
            "Disables the elements of the main HUD of the game.<br/>Useful for a more immersive "
            "experience.");
        config_percent_select(leftPane, rightPane, getSettings().game.hudScale,
            "HUD Scale",
            "Scales the size of the gameplay HUD (hearts, buttons, mini-map, etc.). Does not affect dialog boxes or menus.",
            50, 200, 5,
            [] { return getSettings().game.minimalHUD.getValue(); });
        addOption("Restore Wii 1.0 Glitches", getSettings().game.restoreWiiGlitches,
            "Restores patched glitches from Wii USA 1.0, the first released version.");
        addOption("Enable Rotating Link Doll", getSettings().game.enableLinkDollRotation,
            "Enables rotating Link in the collection menu with the C-Stick.");
        addOption("Hide Owl Statue Markers", getSettings().game.removeQuestMapMarkers,
            "Removes completed Owl Statue markers from the map and Minimap.");

        leftPane.add_section("Difficulty");
        leftPane.register_control(
            leftPane.add_child<NumberButton>(NumberButton::Props{
                .key = "Damage Multiplier",
                .getValue = [] { return getSettings().game.damageMultiplier.getValue(); },
                .setValue =
                    [](int value) {
                        getSettings().game.damageMultiplier.setValue(value);
                        config::save();
                    },
                .isDisabled = [] { return speedrun::isActive(); },
                .isModified =
                    [] {
                        return getSettings().game.damageMultiplier.getValue() !=
                               getSettings().game.damageMultiplier.getDefaultValue();
                    },
                .min = 1,
                .max = 8,
                .suffix = "×",
            }),
            rightPane, [](Pane& pane) {
                pane.clear();
                pane.add_text("Multiplies incoming damage.");
            });
        addSpeedrunDisabledOption(
            "Instant Death", getSettings().game.instantDeath, "Any hit will instantly kill you.");
        addSpeedrunDisabledOption("No Heart Drops", getSettings().game.noHeartDrops,
            "Hearts will never drop from enemies, pots, and various other places.");

        leftPane.add_section("Quality of Life");
        addOption("Bigger Wallets", getSettings().game.biggerWallets,
            "Wallet sizes are like in the HD version. (500, 1000, 2000)");
        addOption("Disable Rupee Cutscenes", getSettings().game.disableRupeeCutscenes,
            "Rupees will not play cutscenes after you have collected them the first time.");
        addSpeedrunDisabledOption("Faster Scene Transitions", getSettings().game.fastTransitions,
            "Reduces how long the transitions take when changing maps.");
        addOption("Faster Climbing", getSettings().game.fastClimbing,
            "Quicker climbing on ladders and vines like the HD version.");
        addOption("Faster Tears of Light", getSettings().game.fastTears,
            "Tears of Light dropped by Shadow Insects pop out faster like the HD version.");
        addSpeedrunDisabledOption("Autosave", getSettings().game.autoSave,
            "Autosaves the game when going to a new area or opening a dungeon door.");
        addOption("Instant Saves", getSettings().game.instantSaves,
            "Skips the delay when writing to the Memory Card.");
        addOption("Hold B for Instant Text", getSettings().game.instantText,
            "Makes text scroll immediately by holding B.");
        addSpeedrunDisabledOption("Hold Button to Mash", getSettings().game.holdToMash,
            "Hold the indicated button to mash automatically.");
        addOption("No Climbing Miss Animation", getSettings().game.noMissClimbing,
            "Prevents Link from playing a struggle animation when grabbing ledges or "
            "climbing on vines.");
        addOption("No Rupee Returns", getSettings().game.noReturnRupees,
            "Always collect Rupees even if your Wallet is too full.");
        addOption("No Sword Recoil", getSettings().game.noSwordRecoil,
            "Link will not recoil when his sword hits walls.");
        addOption("No 2nd Fish for Cat", getSettings().game.no2ndFishForCat,
            "Skip needing to catch a second fish for Sera's cat.");
        addOption("Button Fishing", getSettings().game.buttonFishing,
            "Allow fishing with the Fishing Rod using the button the item is assigned to.");
        addOption("Show Poe Count on Map", getSettings().game.enhancedMapMenus,
            "Displays collected/total number of Poe Souls for a region on the map.");
        addSpeedrunDisabledOption("Sun's Song (R+X)", getSettings().game.sunsSong,
            "Allows Wolf Link to howl and change the time of day.");
        addOption("Quick Transform (R+Y)", getSettings().game.enableQuickTransform,
            "Transform instantly by pressing R and Y simultaneously.");
        addOption("Aiming Reticle", getSettings().game.aimingReticle,
            "Shows the aiming reticle for bow and slingshot.");

        leftPane.add_section("Speedrunning");
        config_bool_select(leftPane, rightPane, getSettings().game.speedrunMode,
            {
                .key = "Speedrun Mode",
                .helpText =
                    "Enables Speedrun game mode option in the Dusklight launch menu.",
                .onChange =
                    [this](bool enabled) {
                        if (enabled) {
                            speedrun::registerSpeedrunGameMode();
                        } else {
                            if (speedrun::isActive()) {
                                pop();
                            }
                            speedrun::unregisterSpeedrunGameMode();
                        }
                        MenuBar::refresh_tabs();
                    },
            });
        config_bool_select(leftPane, rightPane, getSettings().game.liveSplitEnabled,
            {
                .key = "LiveSplit Connection",
                .helpText = "Connect to LiveSplit server on localhost:16834. For this to work you must right click LiveSplit, and turn on Control -> Start TCP Server."
                " To see IGT in LiveSplit you must change your comparison to Game Time.",
                .onChange =
                    [](bool enabled) {
                        if (enabled) {
                            speedrun::connectLiveSplit();
                        } else {
                            speedrun::disconnectLiveSplit();
                        }
                    },
                .isDisabled = [] { return IsMobile || !speedrun::isActive(); },
            });
        config_bool_select(leftPane, rightPane, getSettings().game.showSpeedrunRTATimer,
            {
                .key = "Show RTA",
                .helpText = "Display the RTA timer. IGT is always visible.",
                .isDisabled = [] { return !speedrun::isActive(); },
            });
    });

    add_tab("Cheats", [this](Rml::Element* content) {
        auto& leftPane = add_child<Pane>(content, Pane::Type::Controlled);
        auto& rightPane = add_child<Pane>(content, Pane::Type::Uncontrolled);

        auto addCheat = [&](const Rml::String& key, ConfigVar<bool>& value,
                            const Rml::String& helpText) {
            add_speedrun_disabled_option(leftPane, rightPane, value, key, helpText);
        };

        leftPane.add_section("Resources");
        addCheat("Infinite Hearts", getSettings().game.infiniteHearts, "Keeps your health full.");
        addCheat(
            "Infinite Arrows", getSettings().game.infiniteArrows, "Keeps your arrow count full.");
        addCheat("Infinite Seeds", getSettings().game.infiniteSeeds, "Keeps your slingshot pellets (seeds) full.");
        addCheat("Infinite Bombs", getSettings().game.infiniteBombs, "Keeps all bomb bags full.");
        addCheat("Infinite Oil", getSettings().game.infiniteOil, "Keeps your lantern oil full.");
        addCheat("Infinite Oxygen", getSettings().game.infiniteOxygen,
            "Keeps your underwater oxygen meter full.");
        addCheat(
            "Infinite Rupees", getSettings().game.infiniteRupees, "Keeps your rupee count full.");
        addCheat("No Item Timer", getSettings().game.enableIndefiniteItemDrops,
            "Item drops such as rupees and hearts will never disappear after they drop.");

        leftPane.add_section("Abilities");

        addCheat(
            "Moon Jump (R+A)", getSettings().game.moonJump, "Hold R and A to rise into the air.");
        addCheat(
            "Easy Quick Spin (R+B)", getSettings().game.easyQuickSpin, "Hold R to always do a Quick Spin when attacking with B.");

        addCheat("Super Clawshot", getSettings().game.superClawshot,
            "Extends Clawshot behavior beyond the normal game rules.");
        leftPane.register_control(
            leftPane.add_select_button({
                .key = "Always Greatspin",
                .getValue =
                    [] {
                        return kAlwaysGreatspinModes[static_cast<u8>(
                            getSettings().game.alwaysGreatspin.getValue())];
                    },
                .isDisabled = [] { return dusk::speedrun::isActive(); },
                .isModified =
                    [] {
                        return getSettings().game.alwaysGreatspin.getValue() !=
                               getSettings().game.alwaysGreatspin.getDefaultValue();
                    },
            }),
            rightPane, [](Pane& pane) {
                for (int i = 0; i < static_cast<int>(kAlwaysGreatspinModes.size()); i++) {
                    pane.add_button({
                            .text = kAlwaysGreatspinModes[i],
                            .isSelected =
                                [i] {
                                    return getSettings().game.alwaysGreatspin.getValue() ==
                                           static_cast<AlwaysGreatspinMode>(i);
                                },
                        })
                        .on_pressed([i] {
                            mDoAud_seStartMenu(kSoundItemChange);
                            getSettings().game.alwaysGreatspin.setValue(
                                static_cast<AlwaysGreatspinMode>(i));
                            config::save();
                        });
                }
                pane.add_rml("<br/>Allows the Great Spin attack without requiring full health.");
            });
        addCheat("Fast Iron Boots", getSettings().game.enableFastIronBoots,
            "Speeds up movement while heavy, including wearing the Iron Boots, holding the Ball and Chain, wearing Magic Armor without rupees, etc.");
        addCheat("Can Transform Anywhere", getSettings().game.canTransformAnywhere,
            "Allows transforming even if NPCs are looking.");
        addCheat("Fast Roll", getSettings().game.fastRoll,
            "Makes Link's roll animation and movement twice as fast.");
        addCheat("Fast Spinner", getSettings().game.fastSpinner,
            "Speeds up Spinner movement while holding R.");
        leftPane.register_control(
            leftPane.add_select_button({
                .key = "Magic Armor Behavior",
                .getValue =
                    [] {
                        return kMagicArmorModes[static_cast<u8>(
                            getSettings().game.armorRupeeDrain.getValue())];
                    },
                .isDisabled = [] { return speedrun::isActive(); },
                .isModified =
                    [] {
                        return getSettings().game.armorRupeeDrain.getValue() !=
                               getSettings().game.armorRupeeDrain.getDefaultValue();
                    },
            }),
            rightPane, [](Pane& pane) {
                for (int i = 0; i < kMagicArmorModes.size(); i++) {
                    pane.add_button({
                            .text = kMagicArmorModes[i],
                            .isSelected =
                                [i] {
                                    return getSettings().game.armorRupeeDrain.getValue() == static_cast<MagicArmorMode>(i);
                                },
                        })
                        .on_pressed([i] {
                            mDoAud_seStartMenu(kSoundItemChange);
                            getSettings().game.armorRupeeDrain.setValue(static_cast<MagicArmorMode>(i));
                            config::save();
                        });
                }
                pane.add_rml(
                    "<br/>Control the behavior of the Magic Armor.");
            });
        addCheat("Invincible Enemies", getSettings().game.invincibleEnemies,
            "Prevents enemies from taking damage.");
    });

    add_tab("Interface", [this](Rml::Element* content) {
        auto& leftPane = add_child<Pane>(content, Pane::Type::Controlled);
        auto& rightPane = add_child<Pane>(content, Pane::Type::Uncontrolled);

        leftPane.add_section("Dusklight");
#if DUSK_CAN_OPEN_DATA_FOLDER
        leftPane.register_control(
            leftPane.add_button("Open Data Folder").on_pressed([] {
                mDoAud_seStartMenu(kSoundClick);
                data::open_data_path();
            }),
            rightPane, [](Pane& pane) {
                pane.add_text(
                    "Open the folder where Dusklight stores settings, saves, logs, texture "
                    "replacements, and other app data.");
            });
#endif
        leftPane.register_control(leftPane.add_button("Restart to Main Menu").on_pressed([this] {
            mDoAud_seStartMenu(kSoundClick);
            pop();
            prelaunch_state().returnToPrelaunchOnReset = true;
            JUTGamePad::C3ButtonReset::sResetSwitchPushing = true;
        }),
            rightPane, [](Pane& pane) {
                pane.add_text("Restart Dusklight to the pre-launch menu to change settings, game "
                              "modes, or mods.");
            });
        leftPane.register_control(
            leftPane.add_select_button({
                .key = "Notifications",
                .getValue = [] {
                    const bool ach = getSettings().game.enableAchievementToasts.getValue();
                    const bool ctl = getSettings().game.enableControllerToasts.getValue();
                    if (!ach && !ctl) {
                        return Rml::String{"Off"};
                    }
                    if (ach && ctl) {
                        return Rml::String{"All"};
                    }
                    return Rml::String{"Some"};
                },
                .isModified = [] {
                    const auto& ach = getSettings().game.enableAchievementToasts;
                    const auto& ctl = getSettings().game.enableControllerToasts;
                    return ach.getValue() != ach.getDefaultValue() || ctl.getValue() != ctl.getDefaultValue();
                },
            }),
            rightPane, [](Pane& pane) {
                pane.clear();
                pane.add_button("Select All").on_pressed([] {
                    mDoAud_seStartMenu(kSoundItemChange);
                    getSettings().game.enableAchievementToasts.setValue(true);
                    getSettings().game.enableControllerToasts.setValue(true);
                    config::save();
                });
                pane.add_button("Select None").on_pressed([] {
                    mDoAud_seStartMenu(kSoundItemChange);
                    getSettings().game.enableAchievementToasts.setValue(false);
                    getSettings().game.enableControllerToasts.setValue(false);
                    config::save();
                });

                pane.add_section("Types");
                pane.add_button(
                    {
                        .text = "Achievements",
                        .isSelected =
                        [] {
                            return getSettings().game.enableAchievementToasts.getValue();
                        },
                    })
                    .on_pressed([] {
                        mDoAud_seStartMenu(kSoundItemChange);
                        auto& v = getSettings().game.enableAchievementToasts;
                        v.setValue(!v.getValue());
                        config::save();
                    });
                pane.add_button(
                    {
                        .text = "Missing Device",
                        .isSelected =
                            [] { return getSettings().game.enableControllerToasts.getValue(); },
                    })
                    .on_pressed([] {
                        mDoAud_seStartMenu(kSoundItemChange);
                        auto& v = getSettings().game.enableControllerToasts;
                        v.setValue(!v.getValue());
                        config::save();
                    });
                pane.add_rml("<br/>Choose which notifications can be displayed.");
            });
#if BOREALIS_HAS_SENTRY
        auto& crashReporting = leftPane.add_child<BoolButton>(BoolButton::Props{
            .key = "Crash Reporting",
            .getValue =
                [] { return borealis::sentry::get_consent() == borealis::sentry::Consent::Given; },
            .setValue = [](bool enabled) { borealis::sentry::set_consent(enabled); },
            .isDisabled =
                [] {
                    return borealis::sentry::get_consent() ==
                           borealis::sentry::Consent::Unavailable;
                },
            .isModified = [] { return false; },
        });
        leftPane.register_control(crashReporting, rightPane, [](Pane& pane) {
            pane.clear();
            pane.add_rml("Dusklight can automatically send crash reports to the developers. Crash "
                         "reports contain the following:<br/>• Operating system version<br/>• CPU "
                         "architecture<br/>• GPU model & driver version<br/>• File paths (may "
                         "include account username)<br/>• Stack trace");
        });
#endif
        config_bool_select(leftPane, rightPane, getSettings().backend.skipPreLaunchUI,
            {
                .key = "Skip Dusklight Main Menu",
                .helpText =
                    "When starting Dusklight, skip the main menu and boot straight into the "
                    "game if a disc image is available.<br/><br/>Note: If any mods register game "
                    "modes, this option will be ignored.",
            });
        // VR fork: the startup update check is disabled (see begin_update_check()
        // in prelaunch.cpp), so the "Check for Dusklight Updates" toggle is hidden.
#if BOREALIS_HAS_DISCORD
        config_bool_select(leftPane, rightPane, getSettings().game.enableDiscordPresence,
            {
                .key = "Enable Discord Rich Presence",
                .helpText = "Enable Dusklight to integrate with Discord Rich Presence. This allows Discord to show your status in-game.",
                .onChange = [](bool enabled) {
                    if (enabled) {
                        discord::initialize();
                    } else {
                        discord::shutdown();
                    }
                },
            });
#endif
        config_bool_select(leftPane, rightPane, getSettings().backend.enableAdvancedSettings,
            {
                .key = "Enable Advanced Settings",
                .icon = "warning",
                .helpText = "Show advanced settings and debugging tools with "
                            "Shift+F1.<br/><br/><icon class=\"warning\"/> WARNING: Debugging tools "
                            "can easily break your game. Do not use on a regular save!",
                .onChange = [](bool) { MenuBar::refresh_tabs(); },
                .isDisabled = [] { return speedrun::isActive(); },
            });
        config_bool_select(leftPane, rightPane, getSettings().game.showInputViewer,
            {
                .key = "Show Input Viewer",
                .helpText = "Display a controller input overlay while playing.",
            });
        config_bool_select(leftPane, rightPane, getSettings().game.showInputViewerGyro,
            {
                .key = "Show Gyro Input Viewer",
                .helpText = "Show gyro sensor values in the input viewer.",
                .isDisabled = [] { return !getSettings().game.showInputViewer; },
            });
        leftPane.add_section("Game");
        leftPane.register_control(
            leftPane.add_select_button({
                .key = "Menu Scaling Mode",
                .getValue =
                    [] {
                        return kMenuScalingModeLabels[static_cast<u8>(
                            getSettings().game.menuScalingMode.getValue())];
                    },
                .isModified =
                    [] {
                        const auto& mode = getSettings().game.menuScalingMode;
                        return mode.getValue() != mode.getDefaultValue();
                    },
            }),
            rightPane, [](Pane& pane) {
                for (int i = 0; i < static_cast<int>(kMenuScalingModeLabels.size()); ++i) {
                    pane
                        .add_button({
                            .text = kMenuScalingModeLabels[i],
                            .isSelected =
                                [i] {
                                    return getSettings().game.menuScalingMode.getValue() ==
                                           static_cast<MenuScaling>(i);
                                },
                        })
                        .on_pressed([i] {
                            mDoAud_seStartMenu(kSoundItemChange);
                            getSettings().game.menuScalingMode.setValue(
                                static_cast<MenuScaling>(i));
                            config::save();
                        });
                }
                pane.add_rml("<br/>Changes how the Collection and File Select menus scale to your "
                             "aspect ratio.");
            });
        config_bool_select(leftPane, rightPane, getSettings().game.hideTvSettingsScreen,
            {
                .key = "Skip TV Settings Screen",
                .helpText = "Skips the TV calibration screen shown when loading a save.",
            });
        add_speedrun_disabled_option(leftPane, rightPane, getSettings().game.recordingMode,
            "Recording Mode",
            "Disables the game HUD and all background music.<br/><br/>Useful for recording footage.");
    });

    add_tab("Tools", [this](Rml::Element* content) {
        auto& leftPane = add_child<Pane>(content, Pane::Type::Controlled);
        auto& rightPane = add_child<Pane>(content, Pane::Type::Uncontrolled);

        leftPane.add_section("Link");
        add_speedrun_disabled_option(leftPane, rightPane, getSettings().game.enableMoveLinkCombo,
            "Move Link (L+R+Y)",
            "Enables the L+R+Y button combo to toggle freely repositioning Link.");
        add_speedrun_disabled_option(leftPane, rightPane, getSettings().game.enableTeleportCombo,
            "Teleport (R+D-pad Up/Down)",
            "R+D-pad Up stores Link's current position.<br/>"
            "R+D-pad Down teleports Link back to it.");
    });
}

void SettingsWindow::update() {
    if (mPrelaunch && top_document() == this) {
        try_push_verification_modal(*this);
        try_push_language_unavailable_modal(*this);
    }

    Window::update();
}

void SettingsWindow::hide(bool close) {
    config::save();
    Window::hide(close);
}

}  // namespace dusk::ui
