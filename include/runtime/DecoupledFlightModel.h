#pragma once

#include "runtime/FlightAxes.h"
#include "runtime/ShipBindings.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Pure 6DoF Newtonian/Decoupled flight model ported from Sultan's NMS Fighter law,
// scaled to Starfield's 150 m/s cruise baseline with mod-owned overheat boost,
// yielding/latched parking brake, optional coupled assist, and HOSAS centered thrust.
// No Windows or Starfield headers, so unit tests run directly.
namespace AbsoluteControl::Runtime
{
    enum class DecoupledFlightMode : std::uint8_t
    {
        Off = 0,
        Decoupled = 1,     // 6DoF Newtonian translation + rate-stabilized rotation
        FullNewtonian = 2, // 6DoF Newtonian translation + torque-based free rotation
    };

    enum class DecoupledScope : std::uint8_t
    {
        Off = 0,
        PerShip = 1,        // Only ships explicitly toggled on in EnabledShips
        ArrowAndTagged = 2, // Avro Arrows (including Parasite Bay) + any ship in EnabledShips
        AllShips = 3,       // Every ship the player pilots
    };

    enum class DecoupledActivation : std::uint8_t
    {
        AutoEngage = 0,   // Engages automatically on qualifying ships (respecting bay mode for Arrows)
        ManualToggle = 1, // Starts Off on ship entry; pilot engages with Toggle button/key
    };

    enum class LongitudinalInputMode : std::uint8_t
    {
        CenteredDualStick = 0, // Centered stick = 0 acceleration, +/- = analog forward/retro thrust
        UnipolarThrottle = 1,  // Uses FlightAxes lever throttle (0..1) + reverse zone/axis
    };

    enum class ArrowLongitudinalMode : std::uint8_t
    {
        Inherit = 0,           // Uses the global 6DoF LongitudinalInput setting
        CenteredDualStick = 1, // Centered stick = 0 acceleration for Arrow only
        UnipolarThrottle = 2,  // Unipolar lever for Arrow only
    };

    enum class BrakeMode : std::uint8_t
    {
        HoldYielding = 0, // Held brake lets BrakeOverride share of thrust push through
        Latched = 1,      // Latched toggle brake ignores translation until released
    };

    struct Vec3
    {
        float x{};
        float y{};
        float z{};
    };

    struct DecoupledAxisConfig
    {
        ConfiguredBinding binding;
        AxisShape shape{ false, 1.0F, 1.0F, 0.05F };
    };

    // Fighter baseline profile (SULTAN_BASELINES[2], scaled for Starfield 150 / boost cap).
    struct DecoupledTuning
    {
        // Translation authority ratios (signed per body axis, tri-chording additive).
        float accelerationScale{ 1.0F }; // 0.25 .. 3.0
        float forwardRatio{ 1.00F };      // 0.25 .. 2.0
        float retroRatio{ 0.85F };        // 0.10 .. 1.5
        float lateralRatio{ 0.65F };      // 0.10 .. 1.5
        float upRatio{ 0.80F };           // 0.10 .. 1.5
        float downRatio{ 0.45F };         // 0.10 .. 1.5
        float rcsScale{ 1.0F };           // 0.25 .. 3.0 (scales retro/lateral/up/down for bay/user tuning)

        // Rotation character ("Point, Roll, Pull": fast roll & pitch, deliberate yaw, pure yaw).
        float pitchRateScale{ 1.15F };
        float yawRateScale{ 0.60F };
        float rollRateScale{ 1.50F };
        float turnRateScale{ 1.0F };      // 0.25 .. 2.5
        bool autoBankOnYaw{ false };

        // Speed envelope & energy model (slowly accelerates up to full boost cap without flight assist).
        float maxSpeed{ 0.0F };           // 0 = ship top boost cap (~600 m/s), >0 = m/s cap
        float accelFadeExponent{ 1.85F }; // 0 .. 5.0 (1 - (s/C)^k)
        float momentum{ 1.0F };           // 0 .. 1.0 (Fighter = 1.0 parity braking/turning)
        float brakeFloor{ 1.0F };         // 0 .. 1.0
        float overspeedBleedTime{ 2.0F }; // 0 .. 10.0 s
        float jerkLimit{ 120.0F };        // 0 .. 500 m/s^3 (0 = off)

        // Mod-owned boost (multiplies acceleration on all 6 axes and overheats; never raises cap).
        bool boostEnabled{ true };
        float boostMultiplier{ 2.2F };    // 1.0 .. 4.0
        float boostHeatTime{ 6.0F };      // 1.0 .. 15.0 s
        float boostCoolTime{ 7.0F };      // 1.0 .. 20.0 s
        float boostCoolDelay{ 0.5F };     // 0.0 .. 3.0 s
        float boostRelightLevel{ 0.30F }; // 0.0 .. 0.9
        float boostColdStrength{ 0.50F }; // 0.0 .. 1.0
        float boostHotZone{ 0.70F };      // 0.2 .. 0.95

        // Space / parking brake (T126) & optional coupled assist (T128).
        float brakeStrength{ 1.0F };      // 0.1 .. 1.0
        float brakeOverride{ 0.10F };     // 0.0 .. 0.5 (thrust pushing through held brake)
        float settleTime{ 0.40F };        // 0.1 .. 3.0 s
        float holdThreshold{ 0.25F };     // m/s
        float speedHoldGain{ 1.0F };      // coupled assist follower gain

        // Stick shaping & bespoke Arrow interceptor baseline.
        float stickCurve{ 1.35F };        // 1.0 .. 3.0 expo exponent
        bool useArrowBaseline{ false };

        // G-force simulation (blackout on +G, redout vignette on -G, optional input loss on blackout).
        bool gEffectsEnabled{ true };
        bool gBlackoutControls{ true };
        float gUnitScale{ 1.0F };         // 0.2 .. 5.0 (1.0 = Starfield m/s^2 -> G directly)
        float gToleranceUp{ 6.0F };       // 1.0 .. 40.0 g (+Gz canopy-up blackout tolerance)
        float gToleranceDown{ 3.0F };     // 1.0 .. 40.0 g (-Gz negative-G redout tolerance)
        float gToleranceLateral{ 5.0F };  // 1.0 .. 40.0 g
        float gToleranceForward{ 9.0F };  // 1.0 .. 60.0 g
        float gOnset{ 3.5F };             // 0.5 .. 20.0 s at 2x tolerance
        float gRecovery{ 4.0F };          // 0.5 .. 20.0 s after 0.5 s delay
    };

    struct DecoupledFlightConfig
    {
        bool enabled{ true };
        DecoupledScope scope{ DecoupledScope::ArrowAndTagged };
        DecoupledActivation activation{ DecoupledActivation::AutoEngage };
        DecoupledFlightMode defaultMode{ DecoupledFlightMode::Decoupled };
        LongitudinalInputMode inputMode{ LongitudinalInputMode::CenteredDualStick };
        BrakeMode brakeMode{ BrakeMode::HoldYielding };
        bool coupledAssist{ false };
        bool useBayTuning{ true };
        bool showHudMarker{ true };

        ConfiguredBinding toggleButton;
        ConfiguredBinding freeRotationButton;
        ConfiguredBinding brakeButton;
        ConfiguredBinding boostButton;
        ConfiguredBinding coupledToggleButton;
        std::string toggleKey{ "F7" };
        std::string freeRotationKey{ "F8" };
        std::string brakeKey{ "X" };
        std::string boostKey{};
        std::string coupledToggleKey{};

        // Optional dedicated HOSAS axes for 6DoF. When unbound, longitudinal falls back to
        // [Throttle], strafe to [StrafeSideways]/[StrafeVertical], and rotation to [Pitch]/[Yaw]/[Roll].
        DecoupledAxisConfig forward;
        DecoupledAxisConfig lateral;
        DecoupledAxisConfig vertical;
        DecoupledAxisConfig pitch;
        DecoupledAxisConfig yaw;
        DecoupledAxisConfig roll;

        // Optional Avro Arrow bespoke inputs (overrides matching Decoupled/native inputs when enabled).
        bool arrowBespokeInputs{ false };
        ArrowLongitudinalMode arrowInputMode{ ArrowLongitudinalMode::Inherit };
        ConfiguredBinding arrowBoostButton;
        ConfiguredBinding arrowBrakeButton;
        DecoupledAxisConfig arrowForward;
        DecoupledAxisConfig arrowLateral;
        DecoupledAxisConfig arrowVertical;
        DecoupledAxisConfig arrowPitch;
        DecoupledAxisConfig arrowYaw;
        DecoupledAxisConfig arrowRoll;

        DecoupledTuning tuning;
        std::vector<std::string> enabledShips;
    };

    [[nodiscard]] std::string_view DecoupledScopeName(DecoupledScope scope) noexcept;
    [[nodiscard]] DecoupledScope ParseDecoupledScope(std::string_view text) noexcept;
    [[nodiscard]] std::string_view DecoupledActivationName(DecoupledActivation activation) noexcept;
    [[nodiscard]] DecoupledActivation ParseDecoupledActivation(std::string_view text) noexcept;
    [[nodiscard]] std::string_view DecoupledModeName(DecoupledFlightMode mode) noexcept;
    [[nodiscard]] DecoupledFlightMode ParseDecoupledMode(std::string_view text) noexcept;
    [[nodiscard]] std::string_view LongitudinalInputModeName(LongitudinalInputMode mode) noexcept;
    [[nodiscard]] LongitudinalInputMode ParseLongitudinalInputMode(std::string_view text) noexcept;
    [[nodiscard]] std::string_view ArrowLongitudinalModeName(ArrowLongitudinalMode mode) noexcept;
    [[nodiscard]] ArrowLongitudinalMode ParseArrowLongitudinalMode(std::string_view text) noexcept;
    [[nodiscard]] std::string_view BrakeModeName(BrakeMode mode) noexcept;
    [[nodiscard]] BrakeMode ParseBrakeMode(std::string_view text) noexcept;

    [[nodiscard]] std::vector<std::string> ParseEnabledShips(std::string_view text);
    [[nodiscard]] std::string FormatEnabledShips(const std::vector<std::string>& ships);
    [[nodiscard]] bool HasEnabledShip(const DecoupledFlightConfig& config, std::string_view shipKey) noexcept;
    bool ToggleEnabledShip(DecoupledFlightConfig& config, std::string_view shipKey);

    [[nodiscard]] DecoupledFlightConfig LoadDecoupledFlightConfig(const IniValues& ini);
    [[nodiscard]] std::vector<SettingEntry> WriteDecoupledFlightConfig(const DecoupledFlightConfig& config);

    [[nodiscard]] bool ShipQualifiesForDecoupled(const DecoupledFlightConfig& config, bool isArrow,
        std::string_view shipKey) noexcept;
    [[nodiscard]] DecoupledFlightMode DetermineInitialShipMode(const DecoupledFlightConfig& config, bool isArrow,
        std::string_view shipKey, bool bayPresent, int bayMode) noexcept;

    [[nodiscard]] float ShapeExpoAxis(float value, float curve) noexcept;

    struct DecoupledAxisSamples
    {
        std::optional<float> forward;
        std::optional<float> lateral;
        std::optional<float> vertical;
        std::optional<float> pitch;
        std::optional<float> yaw;
        std::optional<float> roll;
    };

    struct DecoupledCommandInputs
    {
        Vec3 thrust{};
        Vec3 rotation{};
        bool allowThrottleBoostZone{ false };
        bool hasStickPitchYaw{ false };
        bool hasStickRoll{ false };
        bool hasStickStrafe{ false };
    };

    // Evaluates 6DoF translation + rotation using 3-tier per-axis priority:
    // 1. Bound Arrow* axis (when isArrow && config.arrowBespokeInputs)
    // 2. Bound Decoupled* axis
    // 3. Fallback to native [Throttle] / [FlightAxes]
    [[nodiscard]] DecoupledCommandInputs EvaluateDecoupledInputs(const DecoupledFlightConfig& config,
        bool isArrow, const DecoupledAxisSamples& decoupledAxes, const DecoupledAxisSamples& arrowAxes,
        std::optional<float> mainThrottleRaw, const FlightConfig& flightConfig, const FlightFrame& flightFrame,
        bool mouseSteeringOwned) noexcept;

    // Produces normalized (-1..1) local thrust command (x = lateral, y = forward/retro, z = vertical)
    // assuming dual-stick centered zero-acceleration by default.
    [[nodiscard]] Vec3 EvaluateDualStickThrust(const DecoupledFlightConfig& config,
        std::optional<float> dedicatedForward, std::optional<float> mainThrottleRaw,
        const FlightConfig& flightConfig, const FlightFrame& flightFrame,
        std::optional<float> dedicatedLateral, std::optional<float> dedicatedVertical) noexcept;

    // Mod-owned boost heat state machine (hot-zone smoothstep + overheat lockout/relight).
    struct BoostBudget
    {
        float heat{ 0.0F };
        bool overheated{ false };
        float idleTime{ 0.0F };

        void Reset() noexcept;
    };

    struct BoostStepResult
    {
        float multiplier{ 1.0F };
        bool active{ false };
    };

    [[nodiscard]] float EvaluateBoostStrength(float heat, const DecoupledTuning& tuning) noexcept;
    [[nodiscard]] BoostStepResult StepBoostBudget(BoostBudget& budget, const DecoupledTuning& tuning,
        bool requested, float dt) noexcept;

    // Momentum parity math (from newtonian_flight.py).
    [[nodiscard]] float MirroredBraking(float speed, float cap, float forwardAuthority, float exponent) noexcept;
    [[nodiscard]] float ParityAcceleration(float speed, float cap, float forwardAuthority, float exponent) noexcept;

    // G-load strain state & visual/control output (from g_strain.py & flight_hud.py).
    struct GStrainState
    {
        float strain{ 0.0F };
        bool blackout{ false };
        float underTime{ 0.0F };
        float load{ 0.0F };
        float redout{ 0.0F }; // 0..1 negative-G share of accumulated strain
        Vec3 gAxis{};         // (lateral, forward, vertical up+) in g

        void Reset() noexcept;
    };

    struct GEffectsOutput
    {
        float greyout{ 0.0F };
        float tunnel{ 0.0F };
        float fade{ 0.0F };
        float red{ 0.0F };
        float controlScale{ 1.0F };
        bool blackout{ false };
        float strain{ 0.0F };
        float load{ 0.0F };
        float gTotal{ 0.0F };
        float gVertical{ 0.0F };
        float gDotX{ 0.0F };
        float gDotY{ 0.0F };
    };

    [[nodiscard]] GEffectsOutput StepGStrain(GStrainState& state, const Vec3& bodyAccel,
        const DecoupledTuning& tuning, float dt) noexcept;

    struct DecoupledPhysicsState
    {
        double anchorWorld[3]{};
        Vec3 prevPilotAccelWorld{};
        bool continuing{ false };
        BoostBudget boost{};
        GStrainState gStrain{};
        float forwardAuthority{};
        float boostCap{};
        float resumeGuardSeconds{};
        Vec3 maxAngularLimit{};
        float maxYawRate{};
        float maxStrafeTarget[2]{ 1.0F, 1.0F };

        void Reset() noexcept;
        void BreakContinuity() noexcept
        {
            continuing = false;
            prevPilotAccelWorld = {};
            // Keep flying on the known ship limits while stock flight hands control back.
            resumeGuardSeconds = 0.5F;
        }
    };

    struct DecoupledStepInput
    {
        DecoupledFlightMode mode{ DecoupledFlightMode::Decoupled };
        Vec3 thrustInput{};      // Normalized -1..1 (x lateral, y forward/retro, z vertical)
        Vec3 rotationInput{};    // Normalized -1..1 (x pitch, y roll, z yaw)
        Vec3 nativeTargetVel{};  // state+0x20
        Vec3 nativeTargetAng{};  // state+0x30
        Vec3 limits{};           // state+0x50
        Vec3 angularLimits{};    // state+0x70
        Vec3 localVelocity{};    // state+0xD0 (from Havok proxy)
        Vec3 angularVelocity{};  // state+0xE0
        Vec3 angularShadow{};    // state+0x100
        Vec3 rowA{};             // state+0xA0
        Vec3 rowB{};             // state+0xB0
        Vec3 rowC{};             // state+0xC0
        float forwardCap{};      // state+0x80
        float backCap{};         // state+0x84
        float boostSpeed{};      // state+0x88
        float yawRateNow{};      // state+0x8C
        float bankAmount{};      // state+0x118
        float bankNow{};         // state+0x11C
        bool boostRequested{};
        bool nativeBoost{};
        bool drift{};
        bool parkingBrake{};
        bool brakeYielding{ true };
        bool coupledAssist{};
        bool powered{ true };
        bool suppressNativePitchYaw{ false };
        bool suppressNativeRoll{ false };
        bool suppressNativeStrafe{ false };
    };

    struct DecoupledStepOutput
    {
        Vec3 localVelocity{};
        Vec3 worldVelocity{};
        Vec3 angularVelocity{};
        Vec3 angularShadow{};
        Vec3 localAccel{};
        Vec3 thrusterFire{};     // Normalized -1..1 per axis for engine audio & VFX (x lat, y fwd/retro, z vert)
        float bankOut{};
        float speed{};
        float forwardSpeed{};    // Signed velocity along ship nose (+Y) for TVI color/sign
        float boostHeat{};
        float boostMultiplier{ 1.0F };
        bool boostActive{ false };
        bool boostOverheated{ false };
        bool capActive{ false };
        bool bleedingOverspeed{ false };
        GEffectsOutput gEffects{};
        Vec3 noseRelativeFlow{}; // Normalized flow vector in ship frame (for HUD marker)
        bool fault{ false };
        bool resynced{ false };
    };

    struct TviProjection
    {
        float ndcX{};
        float ndcY{};
        bool retrograde{};
        bool clamped{};
    };

    [[nodiscard]] TviProjection ProjectTviToScreen(const Vec3& localVelocity, float aspectRatio,
        float tanHalfVerticalFov = 0.55F) noexcept;

    [[nodiscard]] DecoupledStepOutput StepDecoupledFlight(DecoupledPhysicsState& phys,
        const DecoupledStepInput& in, const DecoupledTuning& tuning,
        const std::array<float, 16>& deltaMat, float dt) noexcept;
}
