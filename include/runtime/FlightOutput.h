#pragma once

#include "runtime/FlightAxes.h"

#include <cstdint>

// Writes flight axes into the game. The seams are AbsoluteHOTAS's, for Starfield 1.16.244:
// four gates on the block that stores roll, vertical strafe, yaw and pitch, direct writes
// of throttle, and hooks that hold back the game's own throttle stores so a lever position
// stays put. Everything is called from the control loop's thread.
namespace AbsoluteControl::Runtime::FlightOutput
{
    struct InstallResult
    {
        bool steeringGates{}; // False if the block wasn't found, as when another mod owns it.
        bool sharedGate{};    // Then roll and the strafes are set just after that mod's code.
        int storeHooks{};     // Game stores that can be held back.
        bool splitHook{};     // Roll and sideways strafe can be written separately.
    };

    // Patches the game's code once. Safe to call again: later calls return the first result.
    InstallResult Install();

    struct Target
    {
        std::uintptr_t manager{}; // PlayerControls::Manager.
        std::uintptr_t cluster{}; // The flight handler it points to.
    };

    struct DecoupledVisuals
    {
        float fwdThrottle{}; // -1..1 (reverse .. full forward, never >= 2 boost)
        float lateral{};     // -1..1 RCS lateral fire
        float vertical{};    // -1..1 RCS vertical fire
        float pitch{};       // -1..1 pitch rate command (for vJoy puck & RCS pitch thrusters)
        float roll{};        // -1..1 roll command
        float yaw{};         // -1..1 yaw command
        bool ownPitchYaw{};  // True when plug-in axes/stick drive pitch/yaw
        bool ownRoll{};      // True when plug-in axes/stick drive roll
        bool boostActive{};  // True when custom 6DoF overheat boost is actively firing
    };

    // One tick with flight output allowed. boostHeld is the booster key, from a button or
    // the lever's boost zone. mouseSteeringOwned leaves pitch and yaw to another mod.
    // targetHeld is a target lock or Targeting Mode: the aim point is left to the game's
    // auto-aim, and the stick keeps steering the ship directly in every reticle mode.
    void Apply(const FlightConfig& config, const FlightFrame& frame, const Target& target,
        bool boostHeld, bool mouseSteeringOwned, bool targetHeld, std::uint64_t nowNanoseconds);

    // Feeds 6DoF decoupled thrust/attitude visuals, engine sound, and the vJoy puck without
    // triggering Starfield's native boost fuel path.
    void ApplyDecoupledVisuals(const FlightConfig& config, const FlightFrame& frame,
        const DecoupledVisuals& visuals, const Target& target, bool mouseSteeringOwned,
        bool targetHeld, std::uint64_t nowNanoseconds);

    // Hands every lane back to the game. Nothing is zeroed: the game's next store wins.
    void Suspend();
}
