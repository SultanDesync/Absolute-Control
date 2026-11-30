#pragma once

#include "runtime/ButtonRouter.h"
#include "runtime/DeviceStore.h"
#include "runtime/PilotSignal.h"
#include "runtime/ShipBindings.h"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <vector>

namespace AbsoluteControl::Runtime
{
    // The one interface ship actions leave through: this action is now held or released.
    using ActionSink = std::function<void(std::string_view actionId, bool held)>;
    using ControlLog = std::function<void(std::string_view event, std::string_view detail)>;

    // One control-loop step: read bound buttons off the bus, gate them on the pilot signal,
    // and report intents. It has no game or hardware dependency, so tests can drive it.
    class ShipControlCore
    {
    public:
        static constexpr std::uint64_t kMaximumFrameAgeNanoseconds = 250'000'000;

        ShipControlCore(ShipBindingConfig config, ActionSink sink, ControlLog log);

        void Tick(const DeviceStore& devices, const PilotObservation& observation, std::uint64_t now);
        [[nodiscard]] bool GateOpen() const noexcept { return gateOpen_; }

        // Axes read off the bus each tick. Slot 0 is the walk speed axis, 1 to 9 the flight
        // axes, 10 to 15 the look axes, 16 to 22 the free camera axes, 23 to 28 the
        // dedicated 6DoF axes (fwd, lat, vert, pitch, yaw, roll), and 29 to 34 the bespoke
        // Arrow axes (fwd, lat, vert, pitch, yaw, roll). Nothing is read for a slot that's unbound.
        static constexpr std::size_t kAxisSlots = 35;
        void SetAxisBinding(ConfiguredBinding binding) { SetAxisBinding(0, std::move(binding)); }
        void SetAxisBinding(std::size_t slot, ConfiguredBinding binding);
        // -1 to 1, or nothing if the axis is unbound, missing, stale or has no known range.
        [[nodiscard]] std::optional<double> AxisValue(std::size_t slot = 0) const noexcept
        {
            return slot < axes_.size() ? axes_[slot].value : std::nullopt;
        }
        // The axis reports an angle, such as a head tracker's: -1 to 1 is then -180 to 180 degrees.
        [[nodiscard]] bool AxisIsAngle(std::size_t slot) const noexcept
        {
            return slot < axes_.size() && axes_[slot].resolved.angle;
        }

        // Buttons that aren't ship actions, read off the bus each tick whether piloting or not.
        // Slots 0..1 are Look, 2..4 are Free Camera, 5..9 are Decoupled 6DoF (toggle, free rot,
        // parking brake, custom boost, coupled assist toggle), and 10..11 are bespoke Arrow
        // boost and brake buttons.
        static constexpr std::size_t kButtonSlots = 12;
        void SetButtonBinding(std::size_t slot, ConfiguredBinding binding);
        [[nodiscard]] bool ButtonDown(std::size_t slot) const noexcept
        {
            return slot < buttons_.size() && buttons_[slot].down;
        }

    private:
        struct Resolved
        {
            BindingStatus status{ BindingStatus::Unbound };
            std::size_t deviceSlot{};
            std::size_t channelIndex{};
            bool angle{};
        };
        [[nodiscard]] Resolved Resolve(const ConfiguredBinding& binding, const DeviceSnapshot& snapshot);
        void Reconcile(const DeviceStore& devices);
        void SampleButtons(const DeviceStore& devices, std::uint64_t now);

        struct AxisSlot
        {
            ConfiguredBinding binding;
            Resolved resolved;
            std::optional<double> value;
        };
        std::array<AxisSlot, kAxisSlots> axes_;
        struct ButtonSlot
        {
            ConfiguredBinding binding;
            Resolved resolved;
            bool down{};
        };
        std::array<ButtonSlot, kButtonSlots> buttons_;
        ShipBindingConfig config_;
        ActionSink sink_;
        ControlLog log_;
        ButtonRouter router_;
        ButtonRouter secondaryRouter_;
        PilotSignal pilot_;
        std::vector<Resolved> resolved_;
        std::vector<Resolved> secondaryResolved_;
        std::vector<DeviceDraft::Device> slots_;
        std::vector<ButtonSample> samples_;
        std::vector<ButtonSample> secondarySamples_;
        std::vector<bool> heldPrimary_;
        std::vector<bool> heldSecondary_;
        std::vector<DeviceDraft::Sample> buffer_;
        std::uint64_t cursor_{};
        bool reconciled_{};
        bool gateOpen_{};
        bool gateLogged_{};
    };
}
