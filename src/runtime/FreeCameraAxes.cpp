#include "runtime/FreeCameraAxes.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <format>
#include <string_view>

namespace AbsoluteControl::Runtime
{
    namespace
    {
        constexpr float kBaseMoveSpeedMetresPerSecond = 3.0F;
        constexpr float kBaseTurnSpeedDegreesPerSecond = 45.0F;
        constexpr float kRadiansPerDegree = 0.01745329251994329577F;
        constexpr float kPi = 3.14159265358979323846F;
        constexpr float kTwoPi = 6.28318530717958647692F;
        constexpr float kMaxPitchRad = 85.0F * kRadiansPerDegree;
        constexpr float kDefaultAxisDeadzone = 0.06F;

        struct AxisSectionSpec
        {
            std::string_view section;
            std::string_view id;
            FreeCameraAxisConfig FreeCameraConfig::*member;
        };

        constexpr std::array<AxisSectionSpec, 6> kAxisSpecs{ {
            { "FreeCameraForward", "FreeCameraForward", &FreeCameraConfig::forward },
            { "FreeCameraSideways", "FreeCameraSideways", &FreeCameraConfig::sideways },
            { "FreeCameraVertical", "FreeCameraVertical", &FreeCameraConfig::vertical },
            { "FreeCameraYaw", "FreeCameraYaw", &FreeCameraConfig::yaw },
            { "FreeCameraPitch", "FreeCameraPitch", &FreeCameraConfig::pitch },
            { "FreeCameraRoll", "FreeCameraRoll", &FreeCameraConfig::roll },
        } };

        std::string Lower(std::string_view text)
        {
            std::string result(text);
            for (char& value : result) {
                if (value >= 'A' && value <= 'Z') value = static_cast<char>(value - 'A' + 'a');
            }
            return result;
        }

        std::string_view Trim(std::string_view text) noexcept
        {
            const auto first = text.find_first_not_of(" \t\r");
            if (first == std::string_view::npos) return {};
            return text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
        }

        bool Bool(const IniValues& ini, std::string_view section, std::string_view key, bool fallback)
        {
            const auto text = ini.Get(section, key);
            if (!text) return fallback;
            const auto value = Lower(Trim(*text));
            if (value == "true" || value == "1" || value == "yes" || value == "on") return true;
            if (value == "false" || value == "0" || value == "no" || value == "off") return false;
            return fallback;
        }

        float Float(const IniValues& ini, std::string_view section, std::string_view key, float fallback)
        {
            const auto text = ini.Get(section, key);
            if (!text) return fallback;
            const auto trimmed = Trim(*text);
            float value{};
            const auto [end, error] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), value);
            return error == std::errc{} && end == trimmed.data() + trimmed.size() && std::isfinite(value) ? value : fallback;
        }

        std::string Text(double value)
        {
            auto text = std::format("{:.3f}", value);
            text.erase(text.find_last_not_of('0') + 1);
            if (text.ends_with('.')) text.pop_back();
            return text;
        }

        std::string Text(bool value) { return value ? "true" : "false"; }

        std::string Token(const ConfiguredBinding& binding)
        {
            if (binding.status != BindingStatus::Bound) return {};
            return std::string(Trim(binding.token));
        }

        float ApplyCurve(float value, float exponent) noexcept
        {
            if (!std::isfinite(value)) return 0.0F;
            const float clamped = std::clamp(value, -1.0F, 1.0F);
            const float mag = std::abs(clamped);
            if (mag <= 0.0F) return 0.0F;
            return std::copysign(std::pow(mag, std::clamp(exponent, 1.0F, 3.0F)), clamped);
        }

        float ShapeFreeCamAxis(const std::optional<float>& raw, const FreeCameraAxisConfig& axis, float curve) noexcept
        {
            if (!raw || !std::isfinite(*raw)) return 0.0F;
            return ApplyCurve(ShapeAxis(*raw, axis.shape), curve);
        }

        float SmoothStep(float current, float target, float smoothing, float dt) noexcept
        {
            const float s = std::clamp(smoothing, 0.0F, 0.95F);
            if (s <= 0.0F || dt <= 0.0F) return target;
            const float tau = (s / (1.0F - s)) * 0.12F;
            const float alpha = 1.0F - std::exp(-dt / std::max(tau, 1e-4F));
            return current + (target - current) * alpha;
        }

        float Wrap2Pi(float radians) noexcept
        {
            if (!std::isfinite(radians)) return 0.0F;
            float wrapped = std::fmod(radians, kTwoPi);
            if (wrapped < 0.0F) wrapped += kTwoPi;
            return wrapped;
        }

        float WrapPi(float radians) noexcept
        {
            if (!std::isfinite(radians)) return 0.0F;
            float wrapped = std::remainder(radians, kTwoPi);
            if (wrapped <= -kPi) wrapped += kTwoPi;
            return wrapped;
        }

        std::array<float, 4> AxisAngle(float x, float y, float z, float radians) noexcept
        {
            const float half = radians * 0.5F;
            const float s = std::sin(half);
            return { std::cos(half), x * s, y * s, z * s };
        }

        std::array<float, 4> MultiplyQuat(const std::array<float, 4>& a, const std::array<float, 4>& b) noexcept
        {
            return {
                a[0] * b[0] - a[1] * b[1] - a[2] * b[2] - a[3] * b[3],
                a[0] * b[1] + a[1] * b[0] + a[2] * b[3] - a[3] * b[2],
                a[0] * b[2] - a[1] * b[3] + a[2] * b[0] + a[3] * b[1],
                a[0] * b[3] + a[1] * b[2] - a[2] * b[1] + a[3] * b[0],
            };
        }

        std::array<float, 4> NormalizeQuat(const std::array<float, 4>& q) noexcept
        {
            const float norm = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
            if (!std::isfinite(norm) || norm < 1e-6F) return { 1.0F, 0.0F, 0.0F, 0.0F };
            return { q[0] / norm, q[1] / norm, q[2] / norm, q[3] / norm };
        }

        std::array<float, 3> RotateVec(const std::array<float, 4>& q, const std::array<float, 3>& v) noexcept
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
    }

    FreeCameraConfig LoadFreeCameraConfig(const IniValues& ini)
    {
        FreeCameraConfig config;
        config.enabled = Bool(ini, "FreeCamera", "Enabled", true);
        config.toggleButton = ParseShipBinding("FreeCamToggle", ini.Get("FreeCamera", "ToggleButton").value_or(""));
        config.lockRotationButton = ParseShipBinding("FreeCamLock", ini.Get("FreeCamera", "LockRotationButton").value_or(""));
        config.resetRollButton = ParseShipBinding("FreeCamResetRoll", ini.Get("FreeCamera", "ResetRollButton").value_or(""));
        config.toggleKey = ini.Get("FreeCamera", "ToggleKey").value_or(config.toggleKey);
        config.moveSpeed = std::clamp(Float(ini, "FreeCamera", "MoveSpeed", 100.0F), 10.0F, 500.0F);
        config.turnSpeed = std::clamp(Float(ini, "FreeCamera", "TurnSpeed", 100.0F), 10.0F, 300.0F);
        config.smoothing = std::clamp(Float(ini, "FreeCamera", "Smoothing", 75.0F) / 100.0F, 0.0F, 0.95F);
        config.curve = std::clamp(Float(ini, "FreeCamera", "Curve", 200.0F) / 100.0F, 1.0F, 3.0F);
        config.rollEnabled = Bool(ini, "FreeCamera", "RollEnabled", true);

        config.speedLimitAxis = ParseAxisBinding("FreeCameraSpeedLimit", ini.Get("FreeCamera", "SpeedLimitAxis").value_or(""));
        config.speedLimitInvert = Bool(ini, "FreeCamera", "SpeedLimitInvert", false);
        config.speedLimitMin = std::clamp(Float(ini, "FreeCamera", "SpeedLimitMin", 5.0F), 0.0F, 50.0F);
        config.speedLimitAffectsTurn = Bool(ini, "FreeCamera", "SpeedLimitAffectsTurn", false);

        for (const auto& spec : kAxisSpecs) {
            auto& axis = config.*(spec.member);
            axis.binding = ParseAxisBinding(spec.id, ini.Get(spec.section, "Axis").value_or(""));
            axis.shape.invert = Bool(ini, spec.section, "Invert", false);
            axis.shape.deadzone = std::clamp(
                Float(ini, spec.section, "Deadzone", kDefaultAxisDeadzone * 100.0F) / 100.0F, 0.0F, 0.95F);
            axis.shape.sensitivity = std::clamp(Float(ini, spec.section, "Sensitivity", 100.0F) / 100.0F, 0.1F, 2.0F);
            axis.shape.saturation = 1.0F;
        }
        return config;
    }

    std::vector<SettingEntry> WriteFreeCameraConfig(const FreeCameraConfig& config)
    {
        std::vector<SettingEntry> entries;
        const auto add = [&](std::string_view section, std::string_view key, std::string value) {
            entries.push_back({ std::string(section), std::string(key), std::move(value) });
        };
        add("FreeCamera", "Enabled", Text(config.enabled));
        add("FreeCamera", "ToggleButton", Token(config.toggleButton));
        add("FreeCamera", "LockRotationButton", Token(config.lockRotationButton));
        add("FreeCamera", "ResetRollButton", Token(config.resetRollButton));
        add("FreeCamera", "ToggleKey", config.toggleKey);
        add("FreeCamera", "MoveSpeed", Text(static_cast<double>(config.moveSpeed)));
        add("FreeCamera", "TurnSpeed", Text(static_cast<double>(config.turnSpeed)));
        add("FreeCamera", "Smoothing", Text(static_cast<double>(config.smoothing) * 100.0));
        add("FreeCamera", "Curve", Text(static_cast<double>(config.curve) * 100.0));
        add("FreeCamera", "RollEnabled", Text(config.rollEnabled));
        add("FreeCamera", "SpeedLimitAxis", Token(config.speedLimitAxis));
        add("FreeCamera", "SpeedLimitInvert", Text(config.speedLimitInvert));
        add("FreeCamera", "SpeedLimitMin", Text(static_cast<double>(config.speedLimitMin)));
        add("FreeCamera", "SpeedLimitAffectsTurn", Text(config.speedLimitAffectsTurn));

        for (const auto& spec : kAxisSpecs) {
            const auto& axis = config.*(spec.member);
            add(spec.section, "Axis", Token(axis.binding));
            add(spec.section, "Invert", Text(axis.shape.invert));
            add(spec.section, "Deadzone", Text(static_cast<double>(axis.shape.deadzone) * 100.0));
            add(spec.section, "Sensitivity", Text(static_cast<double>(axis.shape.sensitivity) * 100.0));
        }
        return entries;
    }

    void FreeCameraMixer::Reset() noexcept
    {
        smoothed_ = {};
    }

    FreeCameraRates FreeCameraMixer::Tick(const FreeCameraConfig& config, const FreeCameraInputs& inputs,
        float dtSeconds, bool active, bool lockRotation) noexcept
    {
        if (!config.enabled || !active) {
            smoothed_ = {};
            return {};
        }

        const float dt = std::clamp(dtSeconds, 0.0F, 0.1F);
        float speedScale = 1.0F;
        if (inputs.speedLimit && std::isfinite(*inputs.speedLimit)) {
            float travel = std::clamp((*inputs.speedLimit + 1.0F) * 0.5F, 0.0F, 1.0F);
            if (config.speedLimitInvert) travel = 1.0F - travel;
            const float minFloor = std::clamp(config.speedLimitMin, 0.0F, 50.0F) / 100.0F;
            speedScale = minFloor + (1.0F - minFloor) * travel;
        }

        const float moveMax = kBaseMoveSpeedMetresPerSecond *
            (std::clamp(config.moveSpeed, 10.0F, 500.0F) / 100.0F) * speedScale;
        const float turnMax = kBaseTurnSpeedDegreesPerSecond *
            (std::clamp(config.turnSpeed, 10.0F, 300.0F) / 100.0F) *
            (config.speedLimitAffectsTurn ? speedScale : 1.0F);
        const float curve = std::clamp(config.curve, 1.0F, 3.0F);

        FreeCameraRates target;
        target.dolly = ShapeFreeCamAxis(inputs.forward, config.forward, curve) * moveMax;
        target.truck = ShapeFreeCamAxis(inputs.sideways, config.sideways, curve) * moveMax;
        target.crane = ShapeFreeCamAxis(inputs.vertical, config.vertical, curve) * moveMax;
        if (!lockRotation) {
            target.yawDeg = ShapeFreeCamAxis(inputs.yaw, config.yaw, curve) * turnMax;
            target.pitchDeg = ShapeFreeCamAxis(inputs.pitch, config.pitch, curve) * turnMax;
            target.rollDeg = config.rollEnabled ? ShapeFreeCamAxis(inputs.roll, config.roll, curve) * turnMax : 0.0F;
        }

        smoothed_.dolly = SmoothStep(smoothed_.dolly, target.dolly, config.smoothing, dt);
        smoothed_.truck = SmoothStep(smoothed_.truck, target.truck, config.smoothing, dt);
        smoothed_.crane = SmoothStep(smoothed_.crane, target.crane, config.smoothing, dt);
        smoothed_.yawDeg = SmoothStep(smoothed_.yawDeg, target.yawDeg, config.smoothing, dt);
        smoothed_.pitchDeg = SmoothStep(smoothed_.pitchDeg, target.pitchDeg, config.smoothing, dt);
        smoothed_.rollDeg = SmoothStep(smoothed_.rollDeg, target.rollDeg, config.smoothing, dt);
        return smoothed_;
    }

    std::array<float, 4> ComposeFreeCameraRoll(const std::array<float, 4>& nativeQuat, float rollRad) noexcept
    {
        const auto clean = NormalizeQuat(nativeQuat);
        if (!std::isfinite(rollRad) || std::abs(rollRad) <= 1e-6F) return clean;
        return NormalizeQuat(MultiplyQuat(clean, AxisAngle(0.0F, 1.0F, 0.0F, rollRad)));
    }

    void IntegrateFreeWalkCamera(std::array<float, 3>& pos, float& pitchRad, float& yawRad, float& rollRad,
        const FreeCameraRates& rates, float dtSeconds) noexcept
    {
        if (dtSeconds <= 0.0F || !std::isfinite(dtSeconds)) return;

        // FreeWalk::Update wraps Euler fields [0x7C] & [0x80] into [0, 2*pi).
        // +pitchDeg pitches up (decreasing [0x7C]); +yawDeg turns right (increasing [0x80]).
        const float unwrappedPitch = WrapPi(pitchRad);
        const float clampedPitch = std::clamp(
            unwrappedPitch - rates.pitchDeg * kRadiansPerDegree * dtSeconds, -kMaxPitchRad, kMaxPitchRad);
        pitchRad = Wrap2Pi(clampedPitch);
        yawRad = Wrap2Pi(yawRad + rates.yawDeg * kRadiansPerDegree * dtSeconds);
        rollRad = WrapPi(rollRad + rates.rollDeg * kRadiansPerDegree * dtSeconds);

        const auto qYaw = AxisAngle(0.0F, 0.0F, 1.0F, -yawRad);
        const auto qPitch = AxisAngle(1.0F, 0.0F, 0.0F, -clampedPitch);
        const auto qRoll = AxisAngle(0.0F, 1.0F, 0.0F, rollRad);
        const auto quat = NormalizeQuat(MultiplyQuat(MultiplyQuat(qYaw, qPitch), qRoll));

        const auto forward = RotateVec(quat, { 0.0F, 1.0F, 0.0F });
        const auto right = RotateVec(quat, { 1.0F, 0.0F, 0.0F });
        const float dollyStep = rates.dolly * dtSeconds;
        const float truckStep = rates.truck * dtSeconds;
        const float craneStep = rates.crane * dtSeconds;

        pos[0] += forward[0] * dollyStep + right[0] * truckStep;
        pos[1] += forward[1] * dollyStep + right[1] * truckStep;
        pos[2] += forward[2] * dollyStep + right[2] * truckStep + craneStep;
    }

    void IntegrateFreeCamera(std::array<float, 3>& pos, std::array<float, 4>& quat,
        const FreeCameraRates& rates, float dtSeconds, bool clampPitchEuler) noexcept
    {
        if (dtSeconds <= 0.0F || !std::isfinite(dtSeconds)) return;
        const std::array<float, 4> baseQuat = NormalizeQuat(quat);

        const auto qYaw = AxisAngle(0.0F, 0.0F, 1.0F, -rates.yawDeg * kRadiansPerDegree * dtSeconds);
        float pitchRad = rates.pitchDeg * kRadiansPerDegree * dtSeconds;
        if (clampPitchEuler) {
            const auto baseFwd = RotateVec(baseQuat, { 0.0F, 1.0F, 0.0F });
            const float horiz = std::hypot(baseFwd[0], baseFwd[1]);
            const float currentPitch = std::atan2(baseFwd[2], horiz);
            const float targetPitch = std::clamp(currentPitch + pitchRad, -kMaxPitchRad, kMaxPitchRad);
            pitchRad = targetPitch - currentPitch;
        }
        const auto qPitch = AxisAngle(1.0F, 0.0F, 0.0F, pitchRad);
        const auto qRoll = clampPitchEuler
            ? std::array<float, 4>{ 1.0F, 0.0F, 0.0F, 0.0F }
            : AxisAngle(0.0F, 1.0F, 0.0F, rates.rollDeg * kRadiansPerDegree * dtSeconds);

        quat = NormalizeQuat(MultiplyQuat(MultiplyQuat(qYaw, baseQuat), MultiplyQuat(qPitch, qRoll)));

        const auto forward = RotateVec(quat, { 0.0F, 1.0F, 0.0F });
        const auto right = RotateVec(quat, { 1.0F, 0.0F, 0.0F });
        const float dollyStep = rates.dolly * dtSeconds;
        const float truckStep = rates.truck * dtSeconds;
        const float craneStep = rates.crane * dtSeconds;

        pos[0] += forward[0] * dollyStep + right[0] * truckStep;
        pos[1] += forward[1] * dollyStep + right[1] * truckStep;
        pos[2] += forward[2] * dollyStep + right[2] * truckStep + craneStep;
    }
}
