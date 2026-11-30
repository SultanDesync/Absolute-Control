#pragma once

#include "runtime/DecoupledFlightModel.h"

#include <cstdint>
#include <string>

namespace AbsoluteControl::Runtime::DecoupledFlight
{
    struct ShipContextSnapshot
    {
        bool hasShip{};
        std::string shipKey;
        std::string shipName;
        bool isArrow{};
        bool grounded{};
        bool bayLinkPresent{};
        int bayMode{ 1 };
        float bayThrustPct{ 100.0F };
        float bayRcsPct{ 100.0F };
        float bayTurnPct{ 100.0F };
        float bayMomentumPct{ 100.0F };
        float bayMaxSpeed{ 0.0F };
    };

    struct CommandFrame
    {
        DecoupledFlightMode mode{ DecoupledFlightMode::Off };
        Vec3 thrust{};
        Vec3 rotation{};
        bool boostRequested{};
        bool parkingBrake{};
        bool brakeYielding{ true };
        bool coupledAssist{};
        bool showHudMarker{ true };
        bool suppressNativePitchYaw{ false };
        bool suppressNativeRoll{ false };
        bool suppressNativeStrafe{ false };
        DecoupledTuning tuning{};
    };

    struct ThrusterVisuals
    {
        float fwdThrottle{};
        float lateral{};
        float vertical{};
        bool boostActive{};
    };

    struct TelemetrySnapshot
    {
        bool active{};
        float speed{};
        float forwardSpeed{};
        float boostHeat{};
        bool boostOverheated{};
        float gTotal{};
        float gVertical{};
        float gLoad{};
        bool gBlackout{};
    };

    // Installs the bhkCharacterStateSpaceship integrator detour once per process after verifying
    // Starfield 1.16.244 call-site bytes. Safe to call repeatedly.
    bool Install() noexcept;
    [[nodiscard]] bool Installed() noexcept;
    [[nodiscard]] bool InCruiseOrFarTravel() noexcept;

    // Queues a lightweight game-thread poll (~100 ms cadence) to refresh the player's current
    // spaceship pointer, Arrow tags, grounded state, and Parasite Bay console globals.
    void TickShipPoll(std::uint64_t nowNs, bool linkActive = true) noexcept;
    [[nodiscard]] ShipContextSnapshot CurrentShipContext();

    // Writes RCSF_ArrowFlightMode back on the game thread when toggled in-flight on an Arrow.
    void SyncBayFlightMode(DecoupledFlightMode mode) noexcept;

    // Publishes the latest dual-stick command frame for the physics worker thread and HUD.
    void PublishFrame(const CommandFrame& frame) noexcept;
    void Suspend() noexcept;

    [[nodiscard]] TelemetrySnapshot CurrentTelemetry() noexcept;
    [[nodiscard]] ThrusterVisuals CurrentThrusterVisuals() noexcept;
}
