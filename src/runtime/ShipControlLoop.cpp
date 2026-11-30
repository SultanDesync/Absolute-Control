#include "runtime/ShipControlLoop.h"

#include "EvidenceLog.h"
#include "ShipActionCatalog.h"
#include "runtime/AimRestriction.h"
#include "runtime/BackendRuntime.h"
#include "runtime/CameraLook.h"
#include "runtime/ControlMapReader.h"
#include "runtime/ControlSettings.h"
#include "runtime/CooperativeService.h"
#include "runtime/FlightAxes.h"
#include "runtime/FlightOutput.h"
#include "runtime/FlightTelemetry.h"
#include "runtime/FlightSignals.h"
#include "runtime/FreeCamera.h"
#include "runtime/FreeCameraAxes.h"
#include "runtime/LookAxes.h"
#include "runtime/ShipControlCore.h"
#include "runtime/ShipOutputs.h"
#include "runtime/WalkSpeedRuntime.h"

#include <ShlObj.h>

#include <array>
#include <map>
#include <cmath>
#include <charconv>
#include <algorithm>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>

namespace AbsoluteControl::Runtime
{
    namespace
    {
        namespace Log = AbsoluteControlPanelResearch::EvidenceLog;
        using AbsoluteControlPanelResearch::Runtime::CallbackGate;
        using AbsoluteControlPanelResearch::Runtime::CooperativeService;
        using AbsoluteControlPanelResearch::Runtime::InterruptibleWait;

        constexpr auto kTickInterval = std::chrono::milliseconds(8);

        std::filesystem::path RebindPath()
        {
            PWSTR documents{};
            std::filesystem::path path;
            if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &documents)) && documents) {
                path = std::filesystem::path(documents) / L"My Games" / L"Starfield" / L"ControlMap_Custom.txt";
            }
            if (documents) ::CoTaskMemFree(documents);
            return path;
        }

        ControlMap::File LoadRebinds()
        {
            const auto path = RebindPath();
            return path.empty() ? ControlMap::File{} : ControlMap::ReadFile(path);
        }

        // Changes when the game saves a rebind, so a key changed mid-session is picked up.
        std::filesystem::file_time_type RebindStamp(const std::filesystem::path& path)
        {
            std::error_code error;
            const auto stamp = std::filesystem::last_write_time(path, error);
            return error ? std::filesystem::file_time_type{} : stamp;
        }

        std::vector<ResolvedShipOutput> LoadOutputs(const IniValues& ini)
        {
            const auto rebinds = LoadRebinds();
            auto outputs = ResolveShipOutputs(ini, rebinds.records);
            std::size_t rebound{}, overridden{}, none{};
            for (const auto& entry : outputs) {
                if (entry.source == KeyboardResolutionSource::ControlMapCustom) ++rebound;
                if (entry.source == KeyboardResolutionSource::LegacyManualOverride) ++overridden;
                if (entry.output.kind == ShipActionOutputKind::None) ++none;
            }
            Log::Event("ship_outputs_resolved", std::format("actions={} control_map={} rebound={} overridden={} none={}",
                outputs.size(), rebinds.valid ? 1 : 0, rebound, overridden, none));
            return outputs;
        }

        // How a target's system is picked in Targeting Mode. The game uses its own pair of
        // keys for it there (A and D unless rebound), which are flight keys everywhere else,
        // so none of these press anything outside Targeting Mode.
        enum class TargetCycle
        {
            PowerButtons, // Previous and Next System press both their own key and the target's.
            Roll,         // A push of the axis is one step.
            Yaw,
            StrafeSideways,
            OwnButtons    // Previous and Next Target System.
        };

        TargetCycle LoadTargetCycle(const IniValues& ini)
        {
            std::string text = ini.Get("ShipButtons", "CycleTargetSystemWith").value_or("");
            std::erase_if(text, [](char c) { return c == ' ' || c == '\t' || c == '\r'; });
            for (char& c : text) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
            if (text == "roll") return TargetCycle::Roll;
            if (text == "yaw") return TargetCycle::Yaw;
            if (text == "strafesideways") return TargetCycle::StrafeSideways;
            if (text == "ownbuttons") return TargetCycle::OwnButtons;
            return TargetCycle::PowerButtons;
        }

        std::size_t ActionIndex(std::string_view actionId)
        {
            for (std::size_t index = 0; index < kShipActionCatalog.size(); ++index) {
                if (kShipActionCatalog[index].actionId == actionId) return index;
            }
            return kShipActionCatalog.size();
        }

        // Keys go to whichever window has focus, so nothing is pressed unless it's the game's.
        bool GameHasFocus()
        {
            DWORD process{};
            ::GetWindowThreadProcessId(::GetForegroundWindow(), &process);
            return process == ::GetCurrentProcessId();
        }

        // A keyboard shortcut, held exactly: Ctrl+Alt+C isn't also Ctrl+Alt+Shift+C.
        bool ChordDown(const std::optional<KeyChord>& chord)
        {
            if (!chord) return false;
            const auto down = [](int key) { return (::GetAsyncKeyState(key) & 0x8000) != 0; };
            return down(chord->key) && down(VK_CONTROL) == chord->control && down(VK_MENU) == chord->alt &&
                down(VK_SHIFT) == chord->shift;
        }

        // Look axes take slots 10 to 15 (two per axis); Free Camera axes take slots 16 to 22.
        // Buttons 0..1 are Look, 2..4 are Free Camera.
        constexpr std::size_t kLookSlot = 10;
        constexpr std::size_t kFreeCamAxisSlot = 16;
        constexpr std::size_t kRecentreButton = 0;
        constexpr std::size_t kToggleButton = 1;
        constexpr std::size_t kFreeCamToggleButton = 2;
        constexpr std::size_t kFreeCamLockButton = 3;
        constexpr std::size_t kFreeCamResetRollButton = 4;

        void SendOutput(const ShipActionOutputSpec& output, bool down)
        {
            INPUT input{};
            if (output.kind == ShipActionOutputKind::Keyboard) {
                input.type = INPUT_KEYBOARD;
                input.ki.wScan = output.code;
                input.ki.dwFlags = KEYEVENTF_SCANCODE | (output.extended ? KEYEVENTF_EXTENDEDKEY : 0) |
                    (down ? 0 : KEYEVENTF_KEYUP);
            } else if (output.kind == ShipActionOutputKind::Mouse) {
                input.type = INPUT_MOUSE;
                switch (output.code) {
                case 1: input.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP; break;
                case 2: input.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP; break;
                case 3: input.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP; break;
                case 4:
                    input.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
                    input.mi.mouseData = XBUTTON1;
                    break;
                default: return;
                }
            } else {
                return;
            }
            const auto sent = ::SendInput(1, &input, sizeof(INPUT));
            Log::Event("ship_output", std::format("kind={} code=0x{:02X} down={} sent={}",
                output.kind == ShipActionOutputKind::Keyboard ? "key" : "mouse", output.code, down ? 1 : 0, sent));
        }
    }
    namespace
    {
        // Names whichever axis or button was last moved, in the form a binding is written
        // in, so a control can be bound by hand without knowing its number.
        class InputIdentifier
        {
        public:
            void Tick(const DeviceStore& devices, std::uint64_t now)
            {
                namespace D = DeviceDraft;
                if (now < next_) return;
                next_ = now + 100'000'000;
                const auto snapshot = devices.Snapshot();
                for (const auto& description : snapshot.devices) {
                    D::Frame frame;
                    std::uint32_t required{};
                    if (devices.CopyLatest(description.device, frame, buffer_.data(), static_cast<std::uint32_t>(buffer_.size()),
                        &required, now, ShipControlCore::kMaximumFrameAgeNanoseconds) != D::Result::Ok ||
                        frame.validity != D::Validity::Valid) continue;
                    auto& states = states_[description.device.physical];
                    states.resize(description.channels.size());
                    std::string_view name{ description.device.displayName };
                    while (!name.empty() && name.front() == ' ') name.remove_prefix(1);
                    while (!name.empty() && name.back() == ' ') name.remove_suffix(1);
                    const auto count = std::min<std::size_t>(required, description.channels.size());
                    for (std::size_t index = 0; index < count; ++index) {
                        const auto& sample = buffer_[index];
                        if (sample.validity != D::Validity::Valid) continue;
                        const std::string_view id{ description.channels[index].identity.channel };
                        auto& state = states[index];
                        const auto control = AxisTokenControl(id);
                        if (sample.shape == D::Shape::Scalar && control) {
                            const double value = sample.value[0];
                            // Half a stick's travel, or a head turned about 36 degrees.
                            const double deliberate = control->starts_with("0x") ? 0.5 : 0.2;
                            if (!state.seen) {
                                state.seen = true;
                                state.value = value;
                            } else if (std::abs(value - state.value) >= deliberate) {
                                state.value = value;
                                Log::Event("input_moved", std::format("token={}@{} value={:.2f}", name, *control, value));
                            }
                        } else if (id.starts_with("button/")) {
                            const bool down = sample.value[0] != 0;
                            if (down && !state.down && state.seen) {
                                Log::Event("input_pressed", std::format("token={}@{}", name, Number(id.substr(7)) + 1));
                            }
                            state.seen = true;
                            state.down = down;
                        }
                    }
                }
            }

        private:
            struct State
            {
                bool seen{};
                bool down{};
                double value{};
            };

            static unsigned Number(std::string_view text)
            {
                unsigned value{};
                std::from_chars(text.data(), text.data() + text.size(), value);
                return value;
            }

            std::map<std::string, std::vector<State>> states_;
            std::vector<DeviceDraft::Sample> buffer_ = std::vector<DeviceDraft::Sample>(DeviceStore::kChannelLimit);
            std::uint64_t next_{};
        };
    }
    void StartShipControlLoop() noexcept
    {
        try {
            // Process lifetime, like NativeBackend: never join a worker under the loader lock.
            static auto* service = new CooperativeService;
            auto& settings = ControlSettings::Instance();
            {
                const auto report = settings.Report();
                Log::Event("settings_loaded", std::format("origin={} imported_from={} not_carried={}",
                    settings.Origin(), report.from, report.dropped.size()));
                if (settings.Origin() == "imported") {
                    for (const auto& line : report.dropped) Log::Event("settings_not_carried", line);
                }
            }

            // Only the loop's thread touches these once it is running.
            auto held = std::make_shared<HeldOutputs>(&SendOutput);
            auto outputs = std::make_shared<std::vector<ResolvedShipOutput>>();
            auto boostButton = std::make_shared<bool>(false);
            auto targeting = std::make_shared<bool>(false);
            auto targetCycle = std::make_shared<TargetCycle>(TargetCycle::PowerButtons);
            // AbsoluteZero steers pitch and yaw through the same aim point.
            const bool mouseSteeringOwned = ::GetModuleHandleW(L"AbsoluteZero.dll") != nullptr;
            // The old Head Tracking plugin turns the same camera; with it loaded, it keeps doing so.
            const bool headTrackingPlugin = ::GetModuleHandleW(L"AbsoluteHeadTracking.dll") != nullptr;

            struct Loaded
            {
                std::shared_ptr<ShipControlCore> core;
                std::shared_ptr<const FlightConfig> flight;
                bool flightOutput{};
                std::shared_ptr<const LookConfig> look;
                bool lookOutput{};
                std::optional<KeyChord> recentreKey, toggleKey;
                std::shared_ptr<const FreeCameraConfig> freeCam;
                std::optional<KeyChord> freeCamToggleKey;
            };
            // Everything that comes from the settings and the game's key bindings. Run again
            // whenever either changes, so the menu and the game's own rebind screen both take
            // effect without a restart.
            const auto load = [held, outputs, boostButton, targeting, targetCycle, mouseSteeringOwned, headTrackingPlugin]() {
                const auto ini = ControlSettings::Instance().Merged();
                *outputs = LoadOutputs(ini);
                *targetCycle = LoadTargetCycle(ini);
                Log::Event("target_cycle", std::format("mode={}", static_cast<int>(*targetCycle)));
                Loaded loaded;
                loaded.core = std::make_shared<ShipControlCore>(LoadShipBindings(ini),
                    [held, outputs, boostButton, targeting, targetCycle](std::string_view actionId, bool down) {
                        Log::Event("ship_action_intent", std::format("action={} held={}", actionId, down ? 1 : 0));
                        const bool previousTarget = actionId == "PreviousTargetSystem";
                        // The target's own buttons: only when chosen, and only in Targeting Mode.
                        // A release always goes through.
                        if (down && (previousTarget || actionId == "NextTargetSystem") &&
                            (!*targeting || *targetCycle != TargetCycle::OwnButtons)) return;
                        // The power buttons also step the target's system in Targeting Mode.
                        if (*targetCycle == TargetCycle::PowerButtons && (actionId == "PreviousSystem" || actionId == "NextSystem")) {
                            const auto target = ActionIndex(actionId == "PreviousSystem" ? "PreviousTargetSystem" : "NextTargetSystem");
                            if (target < outputs->size() && (!down || *targeting)) {
                                held->Set((*outputs)[target].output, static_cast<std::uint32_t>(2000 + target), down);
                            }
                        }
                        if (actionId == "FireBoosters") *boostButton = down;
                        // Bindings, outputs and the catalog share one order.
                        for (std::size_t index = 0; index < outputs->size(); ++index) {
                            if (kShipActionCatalog[index].actionId != actionId) continue;
                            held->Set((*outputs)[index].output, static_cast<std::uint32_t>(index), down);
                            return;
                        }
                    },
                    [](std::string_view event, std::string_view detail) { Log::Event(event, detail); });

                // Flight axes take slots 1 to 9; slot 0 stays the walk speed axis.
                const auto flight = std::make_shared<const FlightConfig>(LoadFlightConfig(ini));
                const std::array<const ConfiguredBinding*, 9> axes{ &flight->throttle, &flight->pitch, &flight->yaw,
                    &flight->roll, &flight->strafeLateral, &flight->strafeVertical, &flight->reverse, &flight->aimYaw, &flight->aimPitch };
                bool anyAxis{};
                for (std::size_t index = 0; index < axes.size(); ++index) {
                    loaded.core->SetAxisBinding(index + 1, *axes[index]);
                    anyAxis = anyAxis || axes[index]->status != BindingStatus::Unbound;
                }
                for (const auto& name : flight->ignored) Log::Event("flight_setting_ignored", std::format("setting={}", name));
                // The game's code is only patched for someone who has a flight axis bound.
                loaded.flightOutput = flight->enabled && anyAxis;
                const auto installed = loaded.flightOutput ? FlightOutput::Install() : FlightOutput::InstallResult{};
                Log::Event("flight_config", std::format("enabled={} axes={} output={} gates={} shared={} store_hooks={} split={} aim={} zero={} ignored={}",
                    flight->enabled ? 1 : 0, anyAxis ? 1 : 0, loaded.flightOutput ? 1 : 0, installed.steeringGates ? 1 : 0,
                    installed.sharedGate ? 1 : 0, installed.storeHooks, installed.splitHook ? 1 : 0,
                    ReticleModeName(flight->reticle), mouseSteeringOwned ? 1 : 0, flight->ignored.size()));
                loaded.flight = flight;

                // Looking around: each axis has two inputs, added together.
                const auto look = std::make_shared<const LookConfig>(LoadLookConfig(ini));
                bool anyLook{};
                for (std::size_t axis = 0; axis < kLookAxes; ++axis) {
                    const auto& config = look->axes[axis];
                    loaded.core->SetAxisBinding(kLookSlot + axis * 2, config.input.binding);
                    loaded.core->SetAxisBinding(kLookSlot + axis * 2 + 1, config.second.binding);
                    anyLook = anyLook || (config.enabled && (config.input.binding.status == BindingStatus::Bound ||
                        config.second.binding.status == BindingStatus::Bound));
                }
                loaded.core->SetButtonBinding(kRecentreButton, look->recentreButton);
                loaded.core->SetButtonBinding(kToggleButton, look->toggleButton);
                loaded.recentreKey = ParseKeyChord(look->recentreKey);
                loaded.toggleKey = ParseKeyChord(look->toggleKey);
                AimRestriction::SetFiringCone(look->firingCone);
                // Never under the old Head Tracking plugin, which patches the same camera. The
                // game's code is patched later, the first time a look input reports: the tracker
                // is bound by default, and someone without one shouldn't get the hooks.
                loaded.lookOutput = look->enabled && anyLook && !headTrackingPlugin;
                Log::Event("look_config", std::format("enabled={} axes={} output={} cone={:.0f} head_tracking_plugin={}",
                    look->enabled ? 1 : 0, anyLook ? 1 : 0, loaded.lookOutput ? 1 : 0, look->firingCone, headTrackingPlugin ? 1 : 0));
                loaded.look = look;

                const auto freeCam = std::make_shared<const FreeCameraConfig>(LoadFreeCameraConfig(ini));
                const std::array<const ConfiguredBinding*, 7> freeCamAxes{
                    &freeCam->forward.binding, &freeCam->sideways.binding, &freeCam->vertical.binding,
                    &freeCam->yaw.binding, &freeCam->pitch.binding, &freeCam->roll.binding,
                    &freeCam->speedLimitAxis
                };
                std::size_t freeCamBoundCount{};
                for (std::size_t index = 0; index < freeCamAxes.size(); ++index) {
                    loaded.core->SetAxisBinding(kFreeCamAxisSlot + index, *freeCamAxes[index]);
                    if (index < 6 && freeCamAxes[index]->status == BindingStatus::Bound) ++freeCamBoundCount;
                }
                loaded.core->SetButtonBinding(kFreeCamToggleButton, freeCam->toggleButton);
                loaded.core->SetButtonBinding(kFreeCamLockButton, freeCam->lockRotationButton);
                loaded.core->SetButtonBinding(kFreeCamResetRollButton, freeCam->resetRollButton);
                loaded.freeCamToggleKey = ParseKeyChord(freeCam->toggleKey);
                Log::Event("freecam_config", std::format("enabled={} axes={} speed_axis={} move={:.0f} turn={:.0f} smooth={:.0f} curve={:.0f} roll={}",
                    freeCam->enabled ? 1 : 0, freeCamBoundCount,
                    freeCam->speedLimitAxis.status == BindingStatus::Bound ? 1 : 0,
                    freeCam->moveSpeed, freeCam->turnSpeed, freeCam->smoothing * 100.0F,
                    freeCam->curve * 100.0F, freeCam->rollEnabled ? 1 : 0));
                loaded.freeCam = freeCam;
                return loaded;
            };

            const auto rebindPath = RebindPath();
            const auto first = std::make_shared<const Loaded>(load());
            const auto firstStamp = RebindStamp(rebindPath);
            const auto firstGeneration = settings.Generation();

            const bool started = service->Start(
                [load, first, firstStamp, firstGeneration, rebindPath, held, outputs, boostButton, targeting, targetCycle, mouseSteeringOwned](
                    std::stop_token stop, const std::shared_ptr<CallbackGate>&) {
                    constexpr std::uint32_t kStrafeOwner = 1000;
                    constexpr std::uint32_t kBoostZoneOwner = 1001;
                    constexpr std::uint32_t kTargetAxisOwner = 1002;
                    // An axis used to step the target's system: one short key press per push.
                    bool targetAxisArmed = true;
                    std::optional<ShipActionOutputSpec> targetPulse;
                    std::uint64_t targetPulseEnd{};
                    std::uint64_t nextThrottleLog{};
                    const auto outputFor = [&](std::string_view actionId) {
                        for (std::size_t index = 0; index < outputs->size(); ++index) {
                            if (kShipActionCatalog[index].actionId == actionId) return (*outputs)[index].output;
                        }
                        return ShipActionOutputSpec{};
                    };
                    auto current = *first;
                    auto strafeKey = outputFor("SwitchFlightModes");
                    auto boostKey = outputFor("FireBoosters");
                    auto stamp = firstStamp;
                    auto generation = firstGeneration;
                    std::uint64_t nextRebindCheck{};

                    const auto& devices = NativeBackend().Devices();
                    auto& telemetry = FlightTelemetry::Shared();
                    std::optional<std::string> axisToken;
                    bool flightLive{};
                    bool targetLocked{};
                    InputIdentifier identifier;
                    LookMixer look;
                    auto& lookTelemetry = FlightTelemetry::Look();
                    bool lookOn = true;
                    bool lookTurning{};
                    bool lookInstallTried{};
                    bool recentreWasDown{}, toggleWasDown{};
                    std::uint64_t lastLookTick{};
                    bool freeCamOn = false;
                    bool freeCamToggleWasDown = false;
                    bool freeCamResetRollWasDown = false;
                    bool freeCamInstallTried = false;
                    bool freeCamDriving = false;
                    FreeCameraMixer freeCamMixer;
                    std::uint64_t lastFreeCamTick{};
                    while (!stop.stop_requested()) {
                        const auto now = BackendRuntime::Now();
                        // The game saves a rebind to its file; the menu bumps the generation.
                        bool changed = ControlSettings::Instance().Generation() != generation;
                        const char* reason = "settings_applied";
                        if (!changed && now >= nextRebindCheck) {
                            nextRebindCheck = now + 1'000'000'000;
                            changed = RebindStamp(rebindPath) != stamp;
                            reason = "control_map_changed";
                        }
                        if (changed) {
                            generation = ControlSettings::Instance().Generation();
                            stamp = RebindStamp(rebindPath);
                            // Let go of everything first: a held key or a bound axis may be about to change.
                            held->ReleaseAll();
                            targetPulse.reset();
                            FlightOutput::Suspend();
                            CameraLook::Clear();
                            FreeCamera::Clear();
                            freeCamMixer.Reset();
                            freeCamDriving = false;
                            lookTurning = false;
                            *boostButton = false;
                            flightLive = false;
                            current = load();
                            strafeKey = outputFor("SwitchFlightModes");
                            boostKey = outputFor("FireBoosters");
                            axisToken.reset();
                            Log::Event("ship_outputs_reloaded", std::format("reason={}", reason));
                        }
                        const auto& core = current.core;
                        const auto& flight = current.flight;

                        if (auto token = WalkSpeedRuntime::AxisToken(); !axisToken || token != *axisToken) {
                            axisToken = std::move(token);
                            core->SetAxisBinding(ParseAxisBinding("WalkSpeed", *axisToken));
                        }
                        const auto signals = ReadFlightSignals();
                        PilotObservation observation;
                        if (signals) {
                            observation.seated = signals->flag != 0;
                            observation.targeting = signals->tm != 0;
                            observation.inputActive = signals->active != 0 && GameHasFocus();
                        }
                        *targeting = observation.targeting;
                        // A target lock, read from the HUD's selected target. Logged on change so a
                        // flight shows it agrees with what the player saw.
                        if (const bool locked = signals && signals->target != 0; locked != targetLocked) {
                            targetLocked = locked;
                            Log::Event("target_lock", std::format("locked={}", locked ? 1 : 0));
                        }
                        core->Tick(devices, observation, now);
                        identifier.Tick(devices, now);
                        WalkSpeedRuntime::Tick(signals, core->AxisValue(), now);

                        // Looking around. Worked out every tick so the menu can show it; the
                        // camera only turns while piloting from the cockpit.
                        {
                            const bool focus = GameHasFocus();
                            const bool recentreDown = core->ButtonDown(kRecentreButton) || (focus && ChordDown(current.recentreKey));
                            const bool toggleDown = core->ButtonDown(kToggleButton) || (focus && ChordDown(current.toggleKey));
                            if (recentreDown && !recentreWasDown) {
                                look.Recentre();
                                AimRestriction::ResetSpatialState();
                                Log::Event("look_recentre", "");
                            }
                            if (toggleDown && !toggleWasDown) {
                                lookOn = !lookOn;
                                if (lookOn) {
                                    look.Recentre();
                                    AimRestriction::ResetSpatialState();
                                }
                                Log::Event("look_toggle", std::format("on={}", lookOn ? 1 : 0));
                            }
                            recentreWasDown = recentreDown;
                            toggleWasDown = toggleDown;

                            std::array<std::array<LookReading, 2>, kLookAxes> readings{};
                            for (std::size_t axis = 0; axis < kLookAxes; ++axis) {
                                for (std::size_t input = 0; input < 2; ++input) {
                                    const auto slot = kLookSlot + axis * 2 + input;
                                    if (const auto value = core->AxisValue(slot)) {
                                        const bool angle = core->AxisIsAngle(slot);
                                        readings[axis][input] = { angle ? *value * 180.0 : *value, angle };
                                    }
                                }
                            }
                            const float seconds = lastLookTick ? static_cast<float>(now - lastLookTick) / 1e9F : 0.0F;
                            lastLookTick = now;
                            const auto lookFrame = look.Tick(*current.look, readings, seconds, lookOn);
                            if (current.lookOutput && lookFrame.active && !lookInstallTried) {
                                // Once per process; a failed check leaves the camera the game's own.
                                lookInstallTried = true;
                                CameraLook::Install();
                                lookTelemetry.ready.store(CameraLook::Ready(), std::memory_order_relaxed);
                            }
                            const bool turning = current.lookOutput && lookFrame.active && CameraLook::Ready() &&
                                core->GateOpen() && signals && signals->cam != 0xA;
                            if (turning) CameraLook::Publish(LookRotation(lookFrame.degrees));
                            else if (lookTurning) CameraLook::Clear();
                            if (turning != lookTurning) {
                                lookTurning = turning;
                                Log::Event("look_camera", std::format("turning={}", turning ? 1 : 0));
                            }
                            for (std::size_t axis = 0; axis < kLookAxes; ++axis) {
                                lookTelemetry.tracker[axis].store(lookFrame.tracker[axis], std::memory_order_relaxed);
                                lookTelemetry.output[axis].store(lookFrame.degrees[axis], std::memory_order_relaxed);
                            }
                            lookTelemetry.reporting.store(lookFrame.active, std::memory_order_relaxed);
                            lookTelemetry.on.store(lookOn, std::memory_order_relaxed);
                            lookTelemetry.turning.store(turning, std::memory_order_relaxed);
                        }

                        // Worked out every tick, piloting or not, so the menu can show an axis
                        // responding while it is being set up.
                        const auto axis = [&](std::size_t slot) -> std::optional<float> {
                            const auto value = core->AxisValue(slot);
                            return value ? std::optional<float>(static_cast<float>(*value)) : std::nullopt;
                        };
                        const FlightInputs inputs{ axis(1), axis(2), axis(3), axis(4), axis(5), axis(6), axis(7), axis(8), axis(9) };
                        const auto frame = ComputeFlightFrame(*flight, inputs);
                        const std::array<std::optional<float>, 9> positions{ inputs.throttle, inputs.pitch, inputs.yaw,
                            inputs.roll, inputs.strafeLateral, inputs.strafeVertical, inputs.reverse, inputs.aimYaw, inputs.aimPitch };
                        const std::array<float, 9> shaped{ frame.throttle, frame.pitch, frame.yaw, frame.splitRoll,
                            frame.splitStrafe, frame.vertical, frame.reverse ? 1.0F : 0.0F, frame.aimYaw, frame.aimPitch };
                        for (std::size_t index = 0; index < positions.size(); ++index) {
                            FlightTelemetry::SetPosition(index, positions[index]);
                            telemetry.output[index].store(shaped[index], std::memory_order_relaxed);
                        }
                        telemetry.reverse.store(frame.reverse, std::memory_order_relaxed);
                        telemetry.boost.store(frame.boost, std::memory_order_relaxed);

                        {
                            float push{};
                            switch (*targetCycle) {
                            case TargetCycle::Roll: push = frame.splitRoll; break;
                            case TargetCycle::Yaw: push = frame.yaw; break;
                            case TargetCycle::StrafeSideways: push = frame.splitStrafe; break;
                            default: break;
                            }
                            if (targetPulse && now >= targetPulseEnd) {
                                held->Set(*targetPulse, kTargetAxisOwner, false);
                                targetPulse.reset();
                            }
                            // It has to come back towards the centre before it can step again.
                            if (std::abs(push) < 0.25F) {
                                targetAxisArmed = true;
                            } else if (targetAxisArmed && !targetPulse && std::abs(push) >= 0.5F &&
                                observation.targeting && core->GateOpen()) {
                                targetAxisArmed = false;
                                targetPulse = outputFor(push < 0 ? "PreviousTargetSystem" : "NextTargetSystem");
                                targetPulseEnd = now + 80'000'000;
                                held->Set(*targetPulse, kTargetAxisOwner, true);
                                Log::Event("target_axis_step", std::format("push={:.2f}", push));
                            }
                        }

                        bool freeCamActive = false;
                        {
                            const bool focus = GameHasFocus();
                            const bool fcToggleDown = core->ButtonDown(kFreeCamToggleButton) ||
                                (focus && ChordDown(current.freeCamToggleKey));
                            if (fcToggleDown && !freeCamToggleWasDown) {
                                freeCamOn = !freeCamOn;
                                freeCamMixer.Reset();
                                if (!freeCamOn) FreeCamera::Clear();
                                Log::Event("freecam_toggle", std::format("on={}", freeCamOn ? 1 : 0));
                            }
                            freeCamToggleWasDown = fcToggleDown;

                            if (current.freeCam->enabled && freeCamOn && !freeCamInstallTried) {
                                freeCamInstallTried = true;
                                FreeCamera::Install();
                            }

                            const bool inFreeCamState = signals && signals->cam >= 0x0D && signals->cam <= 0x10;
                            freeCamActive = current.freeCam->enabled && freeCamOn &&
                                FreeCamera::Ready() && focus && inFreeCamState;

                            const bool fcResetRollDown = core->ButtonDown(kFreeCamResetRollButton);
                            if (fcResetRollDown && !freeCamResetRollWasDown && freeCamActive) {
                                FreeCamera::ResetRoll();
                                Log::Event("freecam_reset_roll", "");
                            }
                            freeCamResetRollWasDown = fcResetRollDown;

                            const float fcDt = lastFreeCamTick ? static_cast<float>(now - lastFreeCamTick) / 1e9F : 0.008F;
                            lastFreeCamTick = now;
                            const FreeCameraInputs fcInputs{
                                axis(kFreeCamAxisSlot + 0),
                                axis(kFreeCamAxisSlot + 1),
                                axis(kFreeCamAxisSlot + 2),
                                axis(kFreeCamAxisSlot + 3),
                                axis(kFreeCamAxisSlot + 4),
                                axis(kFreeCamAxisSlot + 5),
                                axis(kFreeCamAxisSlot + 6),
                            };
                            const auto fcRates = freeCamMixer.Tick(*current.freeCam, fcInputs,
                                fcDt, freeCamActive, core->ButtonDown(kFreeCamLockButton));
                            if (freeCamActive) {
                                FreeCamera::Publish(fcRates);
                            } else if (freeCamDriving) {
                                FreeCamera::Clear();
                            }
                            if (freeCamActive != freeCamDriving) {
                                freeCamDriving = freeCamActive;
                                Log::Event("freecam_drive", std::format("active={} cam=0x{:X}",
                                    freeCamActive ? 1 : 0, signals ? signals->cam : 0xFFU));
                            }
                        }

                        // Camera state 0xA is the take-off, docking and undocking cutscene.
                        // Suppress ship flight outputs while HOTAS Free Camera is driving tfc.
                        const bool allowed = current.flightOutput && core->GateOpen() && signals &&
                            signals->clusterAddress && signals->cam != 0xA && !freeCamActive;
                        telemetry.piloting.store(allowed, std::memory_order_relaxed);
                        if (current.flightOutput && allowed != flightLive) {
                            flightLive = allowed;
                            Log::Event("flight_gate", std::format("open={}", allowed ? 1 : 0));
                        }
                        // Once a second while piloting with a lever bound: where the lever is,
                        // what was asked for, and what the game holds, read before this tick's
                        // write. It answers throttle questions from the log instead of from feel.
                        if (allowed && frame.throttleBound && now >= nextThrottleLog) {
                            nextThrottleLog = now + 1'000'000'000;
                            Log::Event("flight_throttle", std::format("lever={:.2f} asked={:.2f} game_target={:.2f} game_effective={:.2f} speed={:.1f} reverse={} boost={}",
                                inputs.throttle.value_or(0.0F), frame.throttle, signals->manual, signals->effective, signals->speed,
                                frame.reverse ? 1 : 0, frame.boost ? 1 : 0));
                        }
                        if (allowed) {
                            FlightOutput::Apply(*flight, frame, { signals->managerAddress, signals->clusterAddress },
                                frame.boost || *boostButton, mouseSteeringOwned, targetLocked || observation.targeting, now);
                            // Strafing needs the game's flight mode key held, and the lever's boost
                            // zone presses the booster key.
                            held->Set(strafeKey, kStrafeOwner, frame.strafeModifier);
                            held->Set(boostKey, kBoostZoneOwner, frame.boost);
                        } else if (current.flightOutput) {
                            FlightOutput::Suspend();
                            held->Set(strafeKey, kStrafeOwner, false);
                            held->Set(boostKey, kBoostZoneOwner, false);
                        }
                        if (!InterruptibleWait(stop, kTickInterval)) break;
                    }
                    FlightOutput::Suspend();
                    CameraLook::Clear();
                    FreeCamera::Clear();
                    held->ReleaseAll();
                });
            Log::Event(started ? "control_loop_started" : "control_loop_failed", "output=sendinput");
        } catch (...) {
            Log::Event("control_loop_failed", "exception during start");
        }
    }
}