#pragma once

#include "runtime/FlightAxes.h"
#include "runtime/ShipBindings.h"

#include <array>
#include <optional>
#include <string>
#include <vector>

// Analog HOTAS control for Starfield's free camera (tfc) with dedicated axis bindings,
// an optional speed-limit lever axis, smoothed rates, and Euler+roll state integration.
// Pure math and configuration: no game or Windows dependency, so unit tests run directly.
namespace AbsoluteControl::Runtime
{
    struct FreeCameraAxisConfig
    {
        ConfiguredBinding binding;
        AxisShape shape{ false, 1.0F, 1.0F, 0.06F };
    };

    struct FreeCameraConfig
    {
        bool enabled{ true };
        ConfiguredBinding toggleButton;
        ConfiguredBinding lockRotationButton;
        ConfiguredBinding resetRollButton;
        std::string toggleKey{ "Ctrl+Alt+F" };
        float moveSpeed{ 100.0F }; // Percent of 3.0 m/s base speed (10 to 500).
        float turnSpeed{ 100.0F }; // Percent of 45 deg/s base rate (10 to 300).
        float smoothing{ 0.75F };  // Exponential smoothing factor, 0 to 0.95 (75% default).
        float curve{ 2.0F };       // Stick/axis expo exponent, 1.0 to 3.0 (200% default).
        bool rollEnabled{ true };

        // Optional analog speed limit axis (e.g. a throttle lever) that scales movement speed
        // between speedLimitMin% and 100% of moveSpeed.
        ConfiguredBinding speedLimitAxis;
        bool speedLimitInvert{ false };
        float speedLimitMin{ 5.0F }; // Percent floor at lever minimum (0 to 50).
        bool speedLimitAffectsTurn{ false };

        // Dedicated centered camera axes (unbound by default).
        FreeCameraAxisConfig forward;
        FreeCameraAxisConfig sideways;
        FreeCameraAxisConfig vertical;
        FreeCameraAxisConfig yaw;
        FreeCameraAxisConfig pitch;
        FreeCameraAxisConfig roll;
    };

    // Stored under [FreeCamera] and [FreeCameraForward/Sideways/Vertical/Yaw/Pitch/Roll] in AbsoluteControl.ini.
    [[nodiscard]] FreeCameraConfig LoadFreeCameraConfig(const IniValues& ini);
    [[nodiscard]] std::vector<SettingEntry> WriteFreeCameraConfig(const FreeCameraConfig& config);

    // Raw -1..1 readings from dedicated free-camera axis slots.
    struct FreeCameraInputs
    {
        std::optional<float> forward;
        std::optional<float> sideways;
        std::optional<float> vertical;
        std::optional<float> yaw;
        std::optional<float> pitch;
        std::optional<float> roll;
        std::optional<float> speedLimit;
    };

    // Smoothed camera velocities in camera/world frame.
    struct FreeCameraRates
    {
        float dolly{};    // m/s along camera forward (+Y)
        float truck{};    // m/s along camera right (+X)
        float crane{};    // m/s along world up (+Z)
        float yawDeg{};   // deg/s right (+ turns right around world -Z)
        float pitchDeg{}; // deg/s up (+ pitches up around camera +X)
        float rollDeg{};  // deg/s clockwise (+ tilts top right around camera +Y)
    };

    class FreeCameraMixer
    {
    public:
        FreeCameraRates Tick(const FreeCameraConfig& config, const FreeCameraInputs& inputs,
            float dtSeconds, bool active, bool lockRotation) noexcept;
        void Reset() noexcept;

    private:
        FreeCameraRates smoothed_{};
    };

    // Updates Starfield FreeWalk / FreeAdvanced Euler angles (pitchRad at +0x7C, yawRad at +0x80)
    // plus tracked rollRad (applied via GetRotation hook) and translates camera position.
    void IntegrateFreeWalkCamera(std::array<float, 3>& pos, float& pitchRad, float& yawRad, float& rollRad,
        const FreeCameraRates& rates, float dtSeconds) noexcept;

    // Post-multiplies a camera quaternion (w, x, y, z) by a clockwise local +Y roll.
    [[nodiscard]] std::array<float, 4> ComposeFreeCameraRoll(const std::array<float, 4>& nativeQuat,
        float rollRad) noexcept;

    // Applies one integration step to camera position (x, y, z) and rotation quaternion (w, x, y, z)
    // for FreeFly / FreeTethered states.
    void IntegrateFreeCamera(std::array<float, 3>& pos, std::array<float, 4>& quat,
        const FreeCameraRates& rates, float dtSeconds, bool clampPitchEuler) noexcept;
}
