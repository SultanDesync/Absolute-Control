#include "runtime/FreeCameraAxes.h"

#include <array>
#include <cmath>
#include <cstdlib>
#include <iostream>

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::cerr << __LINE__ << ": " << #__VA_ARGS__ << '\n'; return false; } } while (false)

namespace
{
    using namespace AbsoluteControl::Runtime;

    constexpr float kPi = 3.14159265358979323846F;
    constexpr float kTwoPi = 6.28318530717958647692F;
    constexpr float kRadPerDeg = 0.01745329251994329577F;

    bool Near(float value, float expected, float tolerance = 0.01F)
    {
        return std::abs(value - expected) <= tolerance;
    }

    std::array<float, 3> RotateVec(const std::array<float, 4>& q, const std::array<float, 3>& v)
    {
        const float tx = 2.0F * (q[2] * v[2] - q[3] * v[1]);
        const float ty = 2.0F * (q[3] * v[0] - q[1] * v[2]);
        const float tz = 2.0F * (q[1] * v[1] - q[2] * v[0]);
        return {
            v[0] + q[0] * tx + (q[2] * tz - q[3] * ty),
            v[1] + q[0] * ty + (q[3] * tx - q[1] * tz),
            v[2] + q[0] * tz + (q[1] * ty - q[2] * tx),
        };
    }

    std::array<float, 4> FreeWalkNativeQuat(float pitchRad, float yawRad)
    {
        // Matches Starfield FreeWalk::GetRotation M = Rx(-pitch) * Rz(-yaw)
        const float hy = -yawRad * 0.5F;
        const float hp = -pitchRad * 0.5F;
        const std::array<float, 4> qy{ std::cos(hy), 0.0F, 0.0F, std::sin(hy) };
        const std::array<float, 4> qp{ std::cos(hp), std::sin(hp), 0.0F, 0.0F };
        return {
            qy[0] * qp[0] - qy[1] * qp[1] - qy[2] * qp[2] - qy[3] * qp[3],
            qy[0] * qp[1] + qy[1] * qp[0] + qy[2] * qp[3] - qy[3] * qp[2],
            qy[0] * qp[2] - qy[1] * qp[3] + qy[2] * qp[0] + qy[3] * qp[1],
            qy[0] * qp[3] + qy[1] * qp[2] - qy[2] * qp[1] + qy[3] * qp[0],
        };
    }

    bool ConfigRoundTrip()
    {
        IniValues empty;
        const auto defaults = LoadFreeCameraConfig(empty);
        CHECK(defaults.enabled);
        CHECK(defaults.toggleKey == "Ctrl+Alt+F");
        CHECK(Near(defaults.moveSpeed, 100.0F));
        CHECK(Near(defaults.turnSpeed, 100.0F));
        CHECK(Near(defaults.smoothing, 0.75F));
        CHECK(Near(defaults.curve, 2.0F));
        CHECK(defaults.rollEnabled);
        CHECK(!defaults.speedLimitInvert);
        CHECK(Near(defaults.speedLimitMin, 5.0F));
        CHECK(!defaults.speedLimitAffectsTurn);
        CHECK(defaults.forward.binding.status == BindingStatus::Unbound);
        CHECK(Near(defaults.forward.shape.deadzone, 0.06F));
        CHECK(Near(defaults.forward.shape.sensitivity, 1.0F));

        auto edited = defaults;
        edited.enabled = false;
        edited.toggleButton = ParseShipBinding("FreeCamToggle", "T.16000M@6");
        edited.lockRotationButton = ParseShipBinding("FreeCamLock", "T.16000M@7");
        edited.resetRollButton = ParseShipBinding("FreeCamResetRoll", "T.16000M@8");
        edited.moveSpeed = 250.0F;
        edited.turnSpeed = 150.0F;
        edited.smoothing = 0.85F;
        edited.curve = 2.5F;
        edited.rollEnabled = false;
        edited.speedLimitAxis = ParseAxisBinding("FreeCameraSpeedLimit", "S-TECS@0x32");
        edited.speedLimitInvert = true;
        edited.speedLimitMin = 15.0F;
        edited.speedLimitAffectsTurn = true;
        edited.forward.binding = ParseAxisBinding("FreeCameraForward", "VKB@0x31");
        edited.forward.shape.invert = true;
        edited.forward.shape.deadzone = 0.12F;
        edited.forward.shape.sensitivity = 1.5F;
        edited.sideways.binding = ParseAxisBinding("FreeCameraSideways", "VKB@0x30");
        edited.vertical.binding = ParseAxisBinding("FreeCameraVertical", "VKB@0x32");
        edited.yaw.binding = ParseAxisBinding("FreeCameraYaw", "Stick@0x30");
        edited.pitch.binding = ParseAxisBinding("FreeCameraPitch", "Stick@0x31");
        edited.pitch.shape.invert = true;
        edited.roll.binding = ParseAxisBinding("FreeCameraRoll", "Rudder@0x30");

        IniValues ini;
        for (const auto& entry : WriteFreeCameraConfig(edited)) {
            ini.Set(entry.section, entry.key, entry.value);
        }
        const auto loaded = LoadFreeCameraConfig(ini);
        CHECK(!loaded.enabled);
        CHECK(loaded.toggleButton.channel == "button/5");
        CHECK(loaded.lockRotationButton.channel == "button/6");
        CHECK(loaded.resetRollButton.channel == "button/7");
        CHECK(Near(loaded.moveSpeed, 250.0F));
        CHECK(Near(loaded.turnSpeed, 150.0F));
        CHECK(Near(loaded.smoothing, 0.85F));
        CHECK(Near(loaded.curve, 2.5F));
        CHECK(!loaded.rollEnabled);
        CHECK(loaded.speedLimitAxis.status == BindingStatus::Bound);
        CHECK(loaded.speedLimitInvert);
        CHECK(Near(loaded.speedLimitMin, 15.0F));
        CHECK(loaded.speedLimitAffectsTurn);
        CHECK(loaded.forward.binding.status == BindingStatus::Bound);
        CHECK(loaded.forward.shape.invert);
        CHECK(Near(loaded.forward.shape.deadzone, 0.12F));
        CHECK(Near(loaded.forward.shape.sensitivity, 1.5F));
        CHECK(loaded.sideways.binding.status == BindingStatus::Bound);
        CHECK(loaded.vertical.binding.status == BindingStatus::Bound);
        CHECK(loaded.yaw.binding.status == BindingStatus::Bound);
        CHECK(loaded.pitch.binding.status == BindingStatus::Bound);
        CHECK(loaded.pitch.shape.invert);
        CHECK(loaded.roll.binding.status == BindingStatus::Bound);
        return true;
    }

    bool DedicatedAxesAndSpeedLimit()
    {
        auto config = LoadFreeCameraConfig({});
        config.smoothing = 0.0F;
        config.curve = 1.0F;
        config.forward.shape.deadzone = 0.10F;
        config.pitch.shape.invert = true;
        config.pitch.shape.deadzone = 0.0F;
        config.yaw.shape.deadzone = 0.0F;
        config.roll.shape.deadzone = 0.0F;
        config.sideways.shape.deadzone = 0.0F;
        config.vertical.shape.deadzone = 0.0F;
        config.speedLimitMin = 10.0F;

        FreeCameraMixer mixer;

        // Unbound axes stay 0 (no drift from ship throttle/flight axes).
        const auto unbound = mixer.Tick(config, {}, 0.016F, true, false);
        CHECK(Near(unbound.dolly, 0.0F));
        CHECK(Near(unbound.truck, 0.0F));
        CHECK(Near(unbound.crane, 0.0F));
        CHECK(Near(unbound.yawDeg, 0.0F));
        CHECK(Near(unbound.pitchDeg, 0.0F));
        CHECK(Near(unbound.rollDeg, 0.0F));

        // Deadzone respected on forward axis; full deflection moves at 3.0 m/s; invert flips pitch.
        FreeCameraInputs inputs;
        inputs.forward = 0.05F;
        inputs.sideways = -0.5F;
        inputs.vertical = 1.0F;
        inputs.yaw = 0.5F;
        inputs.pitch = 1.0F;
        inputs.roll = -1.0F;
        const auto full = mixer.Tick(config, inputs, 0.016F, true, false);
        CHECK(Near(full.dolly, 0.0F));
        CHECK(Near(full.truck, -1.5F));
        CHECK(Near(full.crane, 3.0F));
        CHECK(Near(full.yawDeg, 22.5F));
        CHECK(Near(full.pitchDeg, -45.0F));
        CHECK(Near(full.rollDeg, -45.0F));

        // Curve 200% squares shaped inputs; speedLimit lever at minimum (-1.0) scales move to 10%,
        // while turn rate stays full when speedLimitAffectsTurn is false.
        config.curve = 2.0F;
        config.forward.shape.deadzone = 0.0F;
        config.forward.shape.sensitivity = 1.0F;
        inputs.forward = 1.0F;
        inputs.speedLimit = -1.0F;
        const auto minSpeed = mixer.Tick(config, inputs, 0.016F, true, false);
        CHECK(Near(minSpeed.dolly, 0.30F));   // 10% of 3.0 m/s
        CHECK(Near(minSpeed.crane, 0.30F));   // 10% of 3.0 m/s
        CHECK(Near(minSpeed.yawDeg, 11.25F)); // 0.5^2 * 45 = 11.25 deg/s (unscaled)

        // Mid-travel speedLimit (0.0) -> halfway between 10% and 100% = 55%.
        inputs.speedLimit = 0.0F;
        const auto midSpeed = mixer.Tick(config, inputs, 0.016F, true, false);
        CHECK(Near(midSpeed.dolly, 3.0F * 0.55F));

        // Invert flips speedLimit: -1.0 becomes 100%, +1.0 becomes 10%.
        config.speedLimitInvert = true;
        config.speedLimitAffectsTurn = true;
        inputs.speedLimit = 1.0F;
        const auto invertedMin = mixer.Tick(config, inputs, 0.016F, true, false);
        CHECK(Near(invertedMin.dolly, 0.30F));
        CHECK(Near(invertedMin.yawDeg, 1.125F));

        // LockRotation zeroes yaw/pitch/roll while keeping translation active.
        const auto locked = mixer.Tick(config, inputs, 0.016F, true, true);
        CHECK(Near(locked.dolly, 0.30F));
        CHECK(Near(locked.yawDeg, 0.0F));
        CHECK(Near(locked.pitchDeg, 0.0F));
        CHECK(Near(locked.rollDeg, 0.0F));
        return true;
    }

    bool SmoothingAndReset()
    {
        auto config = LoadFreeCameraConfig({});
        config.smoothing = 0.80F;
        config.curve = 1.0F;
        config.forward.shape.deadzone = 0.0F;

        FreeCameraInputs inputs;
        inputs.forward = -1.0F;

        FreeCameraMixer mixer;
        const auto step1 = mixer.Tick(config, inputs, 0.05F, true, false);
        CHECK(step1.dolly < 0.0F && step1.dolly > -3.0F);

        FreeCameraRates settled = step1;
        for (int i = 0; i < 60; ++i) {
            settled = mixer.Tick(config, inputs, 0.05F, true, false);
        }
        CHECK(Near(settled.dolly, -3.0F, 0.05F));

        // Deactivating resets smoothing immediately.
        const auto off = mixer.Tick(config, inputs, 0.05F, false, false);
        CHECK(Near(off.dolly, 0.0F));
        return true;
    }

    bool FreeWalkEulerPitchYawRoll()
    {
        // Verify pitch works cleanly at EVERY yaw heading (0, 90, 180, 270 deg),
        // including the yaw = 90 deg case that Starfield's FreeWalk::SetRotation broke!
        for (float yawDeg : { 0.0F, 90.0F, 180.0F, 270.0F }) {
            std::array<float, 3> pos{ 0.0F, 0.0F, 0.0F };
            float pitchRad = 0.0F;
            float yawRad = yawDeg * kRadPerDeg;
            float rollRad = 0.0F;

            FreeCameraRates rates;
            rates.pitchDeg = 30.0F; // Pitch UP +30 deg over 1s
            IntegrateFreeWalkCamera(pos, pitchRad, yawRad, rollRad, rates, 1.0F);

            // Upward pitch decreases stored FreeWalk pitch [0x7C], wrapped into [0, 2*pi).
            CHECK(Near(yawRad, yawDeg * kRadPerDeg, 0.005F));
            const float expectedWrappedPitch = kTwoPi - 30.0F * kRadPerDeg;
            CHECK(Near(pitchRad, expectedWrappedPitch, 0.005F));

            // Forward vector tilted upward (+Z = sin(30 deg) = 0.5) at every yaw!
            const auto nativeQ = FreeWalkNativeQuat(pitchRad, yawRad);
            const auto fwd = RotateVec(nativeQ, { 0.0F, 1.0F, 0.0F });
            CHECK(Near(fwd[2], 0.5F, 0.01F));

            // Pitch clamp stops at +/-85 deg and never enters [pi/2, 3*pi/2].
            rates.pitchDeg = 80.0F;
            IntegrateFreeWalkCamera(pos, pitchRad, yawRad, rollRad, rates, 1.0F);
            CHECK(pitchRad > 1.5F * kPi && pitchRad < kTwoPi);
            CHECK(Near(pitchRad, kTwoPi - 85.0F * kRadPerDeg, 0.005F));

            // Pitch down past zero into positive [0x7C], clamped at +85 deg.
            rates.pitchDeg = -200.0F;
            IntegrateFreeWalkCamera(pos, pitchRad, yawRad, rollRad, rates, 1.0F);
            CHECK(pitchRad > 0.0F && pitchRad < 0.5F * kPi);
            CHECK(Near(pitchRad, 85.0F * kRadPerDeg, 0.005F));
        }

        // Roll accumulation & ComposeFreeCameraRoll preserves forward while rolling right/up clockwise.
        std::array<float, 3> pos{ 0.0F, 0.0F, 0.0F };
        float pitchRad = 0.0F;
        float yawRad = 90.0F * kRadPerDeg; // Facing East (+X)
        float rollRad = 0.0F;
        FreeCameraRates rollAndMove;
        rollAndMove.rollDeg = 30.0F;
        rollAndMove.dolly = 2.0F;
        IntegrateFreeWalkCamera(pos, pitchRad, yawRad, rollRad, rollAndMove, 1.0F);
        CHECK(Near(rollRad, 30.0F * kRadPerDeg, 0.005F));
        CHECK(Near(pos[0], 2.0F, 0.02F));
        CHECK(Near(pos[1], 0.0F, 0.02F));

        const auto nativeEast = FreeWalkNativeQuat(pitchRad, yawRad);
        const auto rolledEast = ComposeFreeCameraRoll(nativeEast, rollRad);
        const auto fwd = RotateVec(rolledEast, { 0.0F, 1.0F, 0.0F });
        const auto right = RotateVec(rolledEast, { 1.0F, 0.0F, 0.0F });
        CHECK(Near(fwd[0], 1.0F, 0.01F));
        CHECK(Near(right[2], -0.5F, 0.01F)); // Clockwise roll tilts camera right downward (-Z)
        return true;
    }

    bool FreeFlyIntegration()
    {
        // Starting facing +Y (identity quat), turning right 90 deg at 90 deg/s for 1s,
        // then dollying forward 2 m/s for 1s moves along +X.
        std::array<float, 3> pos{ 0.0F, 0.0F, 0.0F };
        std::array<float, 4> quat{ 1.0F, 0.0F, 0.0F, 0.0F };
        FreeCameraRates turnRight;
        turnRight.yawDeg = 90.0F;
        IntegrateFreeCamera(pos, quat, turnRight, 1.0F, false);

        FreeCameraRates dolly;
        dolly.dolly = 2.0F;
        IntegrateFreeCamera(pos, quat, dolly, 1.0F, false);
        CHECK(Near(pos[0], 2.0F, 0.02F));
        CHECK(Near(pos[1], 0.0F, 0.02F));
        CHECK(Near(pos[2], 0.0F, 0.02F));
        return true;
    }
}

int main()
{
    const bool ok = ConfigRoundTrip() && DedicatedAxesAndSpeedLimit() &&
        SmoothingAndReset() && FreeWalkEulerPitchYawRoll() && FreeFlyIntegration();
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
