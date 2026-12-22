#include "runtime/DecoupledFlightModel.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <format>
#include <ranges>
#include <string_view>

namespace AbsoluteControl::Runtime
{
    namespace
    {
        constexpr float kDegreesToRadians = 0.01745329251994329577F;
        constexpr float kCenteredFallbackDeadzone = 0.05F;
        constexpr float kParityMaxX = 0.97F;
        constexpr float kParityMinSpeed = 1.0F;
        constexpr int kParitySteps = 512;
        constexpr float kGravity = 9.81F;
        constexpr float kGRecoveryDelay = 0.5F;
        constexpr float kGWakeStrain = 0.60F;

        float SmoothStep(float edge0, float edge1, float x) noexcept
        {
            const float denom = std::max(edge1 - edge0, 1e-6F);
            const float t = std::clamp((x - edge0) / denom, 0.0F, 1.0F);
            return t * t * (3.0F - 2.0F * t);
        }

        // Starfield 150-scaled Arrow baseline authority (m/s^2 and rad/s).
        // 60.0 * 0.85 = 51 m/s^2 base forward: 0 -> 150 m/s in ~3 s, tapering slowly up to top boost speed.
        constexpr float kArrowBaseForwardAuthority = 60.0F;
        constexpr Vec3 kArrowBaseAngAccel{ 4.5F, 6.5F, 4.5F };
        constexpr float kArrowBaseYawRate = 1.65F;
        constexpr float kArrowBaseMaxSpeed = 600.0F;

        struct AxisSectionSpec
        {
            std::string_view section;
            std::string_view id;
            DecoupledAxisConfig DecoupledFlightConfig::*member;
        };

        constexpr std::array<AxisSectionSpec, 12> kAxisSpecs{ {
            { "DecoupledForward", "DecoupledForward", &DecoupledFlightConfig::forward },
            { "DecoupledLateral", "DecoupledLateral", &DecoupledFlightConfig::lateral },
            { "DecoupledVertical", "DecoupledVertical", &DecoupledFlightConfig::vertical },
            { "DecoupledPitch", "DecoupledPitch", &DecoupledFlightConfig::pitch },
            { "DecoupledYaw", "DecoupledYaw", &DecoupledFlightConfig::yaw },
            { "DecoupledRoll", "DecoupledRoll", &DecoupledFlightConfig::roll },
            { "ArrowForward", "ArrowForward", &DecoupledFlightConfig::arrowForward },
            { "ArrowLateral", "ArrowLateral", &DecoupledFlightConfig::arrowLateral },
            { "ArrowVertical", "ArrowVertical", &DecoupledFlightConfig::arrowVertical },
            { "ArrowPitch", "ArrowPitch", &DecoupledFlightConfig::arrowPitch },
            { "ArrowYaw", "ArrowYaw", &DecoupledFlightConfig::arrowYaw },
            { "ArrowRoll", "ArrowRoll", &DecoupledFlightConfig::arrowRoll },
        } };

        std::string_view Trim(std::string_view text) noexcept
        {
            const auto first = text.find_first_not_of(" \t\r\n");
            if (first == std::string_view::npos) return {};
            return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
        }

        std::string Lower(std::string_view text)
        {
            std::string out(text);
            for (char& ch : out) {
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            }
            return out;
        }

        bool SameAscii(std::string_view a, std::string_view b) noexcept
        {
            return std::ranges::equal(Trim(a), Trim(b), [](char ca, char cb) {
                auto lo = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
                return lo(ca) == lo(cb);
            });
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

        std::string NormalizeShipKey(std::string_view key)
        {
            return Lower(Trim(key));
        }

        float Limit(float value, float target, float rate, float dt) noexcept
        {
            const float delta = target - value;
            const float step = std::min(rate, std::abs(delta)) * dt;
            return value + (delta > 0.0F ? step : (delta < 0.0F ? -step : 0.0F));
        }

        float Dot(const Vec3& a, const Vec3& b) noexcept
        {
            return a.x * b.x + a.y * b.y + a.z * b.z;
        }

        float Norm(const Vec3& v) noexcept
        {
            return std::sqrt(Dot(v, v));
        }

        Vec3 Combine(float x, const Vec3& a, float y, const Vec3& b, float z, const Vec3& c) noexcept
        {
            return {
                x * a.x + y * b.x + z * c.x,
                x * a.y + y * b.y + z * c.y,
                x * a.z + y * b.z + z * c.z,
            };
        }

        float ShapeVectorAxis(const std::optional<float>& raw, const DecoupledAxisConfig& axis, float curve) noexcept
        {
            if (!raw || !std::isfinite(*raw)) return 0.0F;
            return ShapeExpoAxis(ShapeAxis(*raw, axis.shape), curve);
        }

        struct TauCache
        {
            float exponent{ -1.0F };
            std::array<float, kParitySteps + 1> table{};
        };

        const std::array<float, kParitySteps + 1>& GetTauTable(float exponent) noexcept
        {
            thread_local TauCache cache;
            if (cache.exponent != exponent) {
                cache.exponent = exponent;
                const float step = kParityMaxX / static_cast<float>(kParitySteps);
                cache.table[0] = 0.0F;
                for (int i = 0; i < kParitySteps; ++i) {
                    const float u = (static_cast<float>(i) + 0.5F) * step;
                    const float denom = std::max(1e-6F, 1.0F - std::pow(u, exponent));
                    cache.table[static_cast<std::size_t>(i + 1)] = cache.table[static_cast<std::size_t>(i)] + step / denom;
                }
            }
            return cache.table;
        }

        struct BodyLimits
        {
            float negX{}, posX{};
            float negY{}, posY{};
            float negZ{}, posZ{};
        };

        BodyLimits ComputeAuthority(float baseForce, const DecoupledTuning& tuning, float boostMultiplier) noexcept
        {
            const float scale = std::max(baseForce, 0.0F) *
                std::clamp(tuning.accelerationScale, 0.25F, 3.0F) *
                std::max(boostMultiplier, 1.0F);
            const float rcs = std::clamp(tuning.rcsScale, 0.25F, 3.0F);
            const float lat = scale * std::clamp(tuning.lateralRatio, 0.10F, 1.50F) * rcs;
            return {
                lat, lat,
                scale * std::clamp(tuning.retroRatio, 0.10F, 1.50F) * rcs,
                scale * std::clamp(tuning.forwardRatio, 0.25F, 2.00F),
                scale * std::clamp(tuning.downRatio, 0.10F, 1.50F) * rcs,
                scale * std::clamp(tuning.upRatio, 0.10F, 1.50F) * rcs,
            };
        }

        void CoolBudget(BoostBudget& budget, const DecoupledTuning& tuning, float dt) noexcept
        {
            const float delay = std::clamp(tuning.boostCoolDelay, 0.0F, 3.0F);
            const float coolTime = std::max(tuning.boostCoolTime, 0.1F);
            const float before = std::max(0.0F, budget.idleTime - delay);
            budget.idleTime += dt;
            const float cooling = std::max(0.0F, budget.idleTime - delay) - before;
            budget.heat = std::max(0.0F, budget.heat - cooling / coolTime);
            if (budget.overheated && budget.heat <= std::clamp(tuning.boostRelightLevel, 0.0F, 0.95F)) {
                budget.overheated = false;
            }
        }
    }

    std::string_view DecoupledScopeName(DecoupledScope scope) noexcept
    {
        switch (scope) {
        case DecoupledScope::Off: return "Off";
        case DecoupledScope::PerShip: return "PerShip";
        case DecoupledScope::AllShips: return "AllShips";
        default: return "ArrowAndTagged";
        }
    }

    DecoupledScope ParseDecoupledScope(std::string_view text) noexcept
    {
        if (SameAscii(text, "Off")) return DecoupledScope::Off;
        if (SameAscii(text, "PerShip")) return DecoupledScope::PerShip;
        if (SameAscii(text, "AllShips")) return DecoupledScope::AllShips;
        return DecoupledScope::ArrowAndTagged;
    }

    std::string_view DecoupledActivationName(DecoupledActivation activation) noexcept
    {
        switch (activation) {
        case DecoupledActivation::ManualToggle: return "ManualToggle";
        default: return "AutoEngage";
        }
    }

    DecoupledActivation ParseDecoupledActivation(std::string_view text) noexcept
    {
        if (SameAscii(text, "ManualToggle") || SameAscii(text, "Manual")) {
            return DecoupledActivation::ManualToggle;
        }
        return DecoupledActivation::AutoEngage;
    }

    std::string_view DecoupledModeName(DecoupledFlightMode mode) noexcept
    {
        switch (mode) {
        case DecoupledFlightMode::Off: return "Off";
        case DecoupledFlightMode::FullNewtonian: return "FullNewtonian";
        default: return "Decoupled";
        }
    }

    DecoupledFlightMode ParseDecoupledMode(std::string_view text) noexcept
    {
        if (SameAscii(text, "Off") || SameAscii(text, "Stock")) return DecoupledFlightMode::Off;
        if (SameAscii(text, "FullNewtonian") || SameAscii(text, "Newtonian")) {
            return DecoupledFlightMode::FullNewtonian;
        }
        return DecoupledFlightMode::Decoupled;
    }

    std::string_view LongitudinalInputModeName(LongitudinalInputMode mode) noexcept
    {
        switch (mode) {
        case LongitudinalInputMode::UnipolarThrottle: return "UnipolarThrottle";
        default: return "CenteredDualStick";
        }
    }

    LongitudinalInputMode ParseLongitudinalInputMode(std::string_view text) noexcept
    {
        if (SameAscii(text, "UnipolarThrottle") || SameAscii(text, "Unipolar")) {
            return LongitudinalInputMode::UnipolarThrottle;
        }
        return LongitudinalInputMode::CenteredDualStick;
    }

    std::string_view ArrowLongitudinalModeName(ArrowLongitudinalMode mode) noexcept
    {
        switch (mode) {
        case ArrowLongitudinalMode::CenteredDualStick: return "CenteredDualStick";
        case ArrowLongitudinalMode::UnipolarThrottle: return "UnipolarThrottle";
        default: return "Inherit";
        }
    }

    ArrowLongitudinalMode ParseArrowLongitudinalMode(std::string_view text) noexcept
    {
        if (SameAscii(text, "CenteredDualStick") || SameAscii(text, "Centered")) {
            return ArrowLongitudinalMode::CenteredDualStick;
        }
        if (SameAscii(text, "UnipolarThrottle") || SameAscii(text, "Unipolar")) {
            return ArrowLongitudinalMode::UnipolarThrottle;
        }
        return ArrowLongitudinalMode::Inherit;
    }

    std::string_view BrakeModeName(BrakeMode mode) noexcept
    {
        switch (mode) {
        case BrakeMode::Latched: return "Latched";
        default: return "HoldYielding";
        }
    }

    BrakeMode ParseBrakeMode(std::string_view text) noexcept
    {
        if (SameAscii(text, "Latched") || SameAscii(text, "Toggle")) {
            return BrakeMode::Latched;
        }
        return BrakeMode::HoldYielding;
    }

    std::vector<std::string> ParseEnabledShips(std::string_view text)
    {
        std::vector<std::string> ships;
        while (!text.empty()) {
            const auto comma = text.find(',');
            const auto item = NormalizeShipKey(comma == std::string_view::npos ? text : text.substr(0, comma));
            text = comma == std::string_view::npos ? std::string_view{} : text.substr(comma + 1);
            if (!item.empty() && std::ranges::find(ships, item) == ships.end()) {
                ships.push_back(item);
            }
        }
        return ships;
    }

    std::string FormatEnabledShips(const std::vector<std::string>& ships)
    {
        std::string out;
        for (const auto& ship : ships) {
            const auto norm = NormalizeShipKey(ship);
            if (norm.empty()) continue;
            if (!out.empty()) out += ", ";
            out += norm;
        }
        return out;
    }

    bool HasEnabledShip(const DecoupledFlightConfig& config, std::string_view shipKey) noexcept
    {
        const auto norm = NormalizeShipKey(shipKey);
        if (norm.empty()) return false;
        return std::ranges::find(config.enabledShips, norm) != config.enabledShips.end();
    }

    bool ToggleEnabledShip(DecoupledFlightConfig& config, std::string_view shipKey)
    {
        const auto norm = NormalizeShipKey(shipKey);
        if (norm.empty()) return false;
        const auto it = std::ranges::find(config.enabledShips, norm);
        if (it != config.enabledShips.end()) {
            config.enabledShips.erase(it);
            return false;
        }
        config.enabledShips.push_back(norm);
        return true;
    }

    DecoupledFlightConfig LoadDecoupledFlightConfig(const IniValues& ini)
    {
        DecoupledFlightConfig cfg;
        cfg.enabled = Bool(ini, "DecoupledFlight", "Enabled", cfg.enabled);
        cfg.scope = ParseDecoupledScope(ini.Get("DecoupledFlight", "Scope").value_or("ArrowAndTagged"));
        cfg.activation = ParseDecoupledActivation(ini.Get("DecoupledFlight", "Activation").value_or("AutoEngage"));
        cfg.defaultMode = ParseDecoupledMode(ini.Get("DecoupledFlight", "DefaultMode").value_or("Decoupled"));
        if (cfg.defaultMode == DecoupledFlightMode::Off) cfg.defaultMode = DecoupledFlightMode::Decoupled;
        cfg.inputMode = ParseLongitudinalInputMode(ini.Get("DecoupledFlight", "LongitudinalInput").value_or("CenteredDualStick"));
        cfg.brakeMode = ParseBrakeMode(ini.Get("DecoupledFlight", "BrakeMode").value_or("HoldYielding"));
        cfg.coupledAssist = Bool(ini, "DecoupledFlight", "CoupledAssist", cfg.coupledAssist);
        cfg.useBayTuning = Bool(ini, "DecoupledFlight", "UseBayTuning", cfg.useBayTuning);
        cfg.showHudMarker = Bool(ini, "DecoupledFlight", "ShowHudMarker", cfg.showHudMarker);
        cfg.arrowBespokeInputs = Bool(ini, "DecoupledFlight", "ArrowBespokeInputs", cfg.arrowBespokeInputs);
        cfg.arrowInputMode = ParseArrowLongitudinalMode(ini.Get("DecoupledFlight", "ArrowLongitudinalInput").value_or("Inherit"));

        if (const auto token = ini.Get("DecoupledFlight", "ToggleButton")) {
            cfg.toggleButton = ParseShipBinding("DecoupledToggle", *token);
        }
        if (const auto token = ini.Get("DecoupledFlight", "FreeRotationButton")) {
            cfg.freeRotationButton = ParseShipBinding("DecoupledFreeRotation", *token);
        }
        if (const auto token = ini.Get("DecoupledFlight", "BrakeButton")) {
            cfg.brakeButton = ParseShipBinding("DecoupledBrake", *token);
        }
        if (const auto token = ini.Get("DecoupledFlight", "BoostButton")) {
            cfg.boostButton = ParseShipBinding("DecoupledBoost", *token);
        }
        if (const auto token = ini.Get("DecoupledFlight", "CoupledToggleButton")) {
            cfg.coupledToggleButton = ParseShipBinding("DecoupledCoupledToggle", *token);
        }
        if (const auto token = ini.Get("DecoupledFlight", "ArrowBoostButton")) {
            cfg.arrowBoostButton = ParseShipBinding("ArrowBoost", *token);
        }
        if (const auto token = ini.Get("DecoupledFlight", "ArrowBrakeButton")) {
            cfg.arrowBrakeButton = ParseShipBinding("ArrowBrake", *token);
        }
        if (const auto key = ini.Get("DecoupledFlight", "ToggleKey")) cfg.toggleKey = std::string(Trim(*key));
        if (const auto key = ini.Get("DecoupledFlight", "FreeRotationKey")) cfg.freeRotationKey = std::string(Trim(*key));
        if (const auto key = ini.Get("DecoupledFlight", "BrakeKey")) cfg.brakeKey = std::string(Trim(*key));
        if (const auto key = ini.Get("DecoupledFlight", "BoostKey")) cfg.boostKey = std::string(Trim(*key));
        if (const auto key = ini.Get("DecoupledFlight", "CoupledToggleKey")) cfg.coupledToggleKey = std::string(Trim(*key));

        auto& t = cfg.tuning;
        t.accelerationScale = std::clamp(Float(ini, "DecoupledFlight", "AccelerationScale", 100.0F) / 100.0F, 0.25F, 3.0F);
        t.forwardRatio = std::clamp(Float(ini, "DecoupledFlight", "ForwardRatio", 100.0F) / 100.0F, 0.25F, 2.0F);
        t.retroRatio = std::clamp(Float(ini, "DecoupledFlight", "RetroRatio", 85.0F) / 100.0F, 0.10F, 1.5F);
        t.lateralRatio = std::clamp(Float(ini, "DecoupledFlight", "LateralRatio", 65.0F) / 100.0F, 0.10F, 1.5F);
        t.upRatio = std::clamp(Float(ini, "DecoupledFlight", "UpRatio", 80.0F) / 100.0F, 0.10F, 1.5F);
        t.downRatio = std::clamp(Float(ini, "DecoupledFlight", "DownRatio", 45.0F) / 100.0F, 0.10F, 1.5F);
        t.rcsScale = std::clamp(Float(ini, "DecoupledFlight", "RcsScale", 100.0F) / 100.0F, 0.25F, 3.0F);

        t.pitchRateScale = std::clamp(Float(ini, "DecoupledFlight", "PitchRateScale", 115.0F) / 100.0F, 0.25F, 2.5F);
        t.yawRateScale = std::clamp(Float(ini, "DecoupledFlight", "YawRateScale", 60.0F) / 100.0F, 0.25F, 2.5F);
        t.rollRateScale = std::clamp(Float(ini, "DecoupledFlight", "RollRateScale", 150.0F) / 100.0F, 0.25F, 2.5F);
        t.turnRateScale = std::clamp(Float(ini, "DecoupledFlight", "TurnRate", 100.0F) / 100.0F, 0.25F, 2.5F);
        t.autoBankOnYaw = Bool(ini, "DecoupledFlight", "AutoBankOnYaw", t.autoBankOnYaw);

        t.maxSpeed = std::clamp(Float(ini, "DecoupledFlight", "MaxSpeed", 0.0F), 0.0F, 5000.0F);
        t.accelFadeExponent = std::clamp(Float(ini, "DecoupledFlight", "AccelFadeExponent", 185.0F) / 100.0F, 0.0F, 5.0F);
        t.momentum = std::clamp(Float(ini, "DecoupledFlight", "MomentumParity", 100.0F) / 100.0F, 0.0F, 1.0F);
        t.brakeFloor = std::clamp(Float(ini, "DecoupledFlight", "BrakeFloor", 100.0F) / 100.0F, 0.0F, 1.0F);
        t.overspeedBleedTime = std::clamp(Float(ini, "DecoupledFlight", "OverspeedBleedTenths", 20.0F) / 10.0F, 0.0F, 10.0F);
        t.jerkLimit = std::clamp(Float(ini, "DecoupledFlight", "JerkLimit", 120.0F), 0.0F, 500.0F);

        t.boostEnabled = Bool(ini, "DecoupledFlight", "BoostEnabled", t.boostEnabled);
        t.boostMultiplier = std::clamp(Float(ini, "DecoupledFlight", "BoostMultiplier", 220.0F) / 100.0F, 1.0F, 4.0F);
        t.boostHeatTime = std::clamp(Float(ini, "DecoupledFlight", "BoostHeatTenths", 60.0F) / 10.0F, 1.0F, 15.0F);
        t.boostCoolTime = std::clamp(Float(ini, "DecoupledFlight", "BoostCoolTenths", 70.0F) / 10.0F, 1.0F, 20.0F);
        t.boostCoolDelay = std::clamp(Float(ini, "DecoupledFlight", "BoostCoolDelayTenths", 5.0F) / 10.0F, 0.0F, 3.0F);
        t.boostRelightLevel = std::clamp(Float(ini, "DecoupledFlight", "BoostRelight", 30.0F) / 100.0F, 0.0F, 0.9F);
        t.boostColdStrength = std::clamp(Float(ini, "DecoupledFlight", "BoostColdStrength", 50.0F) / 100.0F, 0.0F, 1.0F);
        t.boostHotZone = std::clamp(Float(ini, "DecoupledFlight", "BoostHotZone", 70.0F) / 100.0F, 0.2F, 0.95F);

        t.brakeStrength = std::clamp(Float(ini, "DecoupledFlight", "BrakeStrength", 100.0F) / 100.0F, 0.1F, 1.0F);
        t.brakeOverride = std::clamp(Float(ini, "DecoupledFlight", "BrakeOverride", 10.0F) / 100.0F, 0.0F, 0.5F);
        t.settleTime = std::clamp(Float(ini, "DecoupledFlight", "BrakeSettleTenths", 4.0F) / 10.0F, 0.1F, 3.0F);
        t.stickCurve = std::clamp(Float(ini, "DecoupledFlight", "StickCurve", 135.0F) / 100.0F, 1.0F, 3.0F);

        t.gEffectsEnabled = Bool(ini, "DecoupledFlight", "GEffectsEnabled", t.gEffectsEnabled);
        t.gBlackoutControls = Bool(ini, "DecoupledFlight", "GBlackoutControls", t.gBlackoutControls);
        t.gUnitScale = std::clamp(Float(ini, "DecoupledFlight", "GUnitScale", 100.0F) / 100.0F, 0.2F, 5.0F);
        t.gToleranceUp = std::clamp(Float(ini, "DecoupledFlight", "GToleranceUp", 60.0F) / 10.0F, 1.0F, 40.0F);
        t.gToleranceDown = std::clamp(Float(ini, "DecoupledFlight", "GToleranceDown", 30.0F) / 10.0F, 1.0F, 40.0F);
        t.gToleranceLateral = std::clamp(Float(ini, "DecoupledFlight", "GToleranceLateral", 50.0F) / 10.0F, 1.0F, 40.0F);
        t.gToleranceForward = std::clamp(Float(ini, "DecoupledFlight", "GToleranceForward", 90.0F) / 10.0F, 1.0F, 60.0F);
        t.gOnset = std::clamp(Float(ini, "DecoupledFlight", "GOnsetTenths", 35.0F) / 10.0F, 0.5F, 20.0F);
        t.gRecovery = std::clamp(Float(ini, "DecoupledFlight", "GRecoveryTenths", 40.0F) / 10.0F, 0.5F, 20.0F);

        cfg.enabledShips = ParseEnabledShips(ini.Get("DecoupledFlight", "EnabledShips").value_or(""));

        for (const auto& spec : kAxisSpecs) {
            auto& axis = cfg.*(spec.member);
            if (const auto token = ini.Get(spec.section, "Axis")) {
                axis.binding = ParseAxisBinding(spec.id, *token);
            }
            axis.shape.invert = Bool(ini, spec.section, "Invert", false);
            axis.shape.deadzone = std::clamp(Float(ini, spec.section, "Deadzone", 5.0F) / 100.0F, 0.0F, 0.5F);
            axis.shape.saturation = std::clamp(Float(ini, spec.section, "FullOutputAt", 100.0F) / 100.0F, 0.05F, 1.0F);
            axis.shape.sensitivity = std::clamp(Float(ini, spec.section, "Sensitivity", 100.0F) / 100.0F, 0.1F, 2.0F);
        }
        return cfg;
    }

    std::vector<SettingEntry> WriteDecoupledFlightConfig(const DecoupledFlightConfig& config)
    {
        const auto& t = config.tuning;
        std::vector<SettingEntry> entries{
            { "DecoupledFlight", "Enabled", Text(config.enabled) },
            { "DecoupledFlight", "Scope", std::string(DecoupledScopeName(config.scope)) },
            { "DecoupledFlight", "Activation", std::string(DecoupledActivationName(config.activation)) },
            { "DecoupledFlight", "DefaultMode", std::string(DecoupledModeName(config.defaultMode)) },
            { "DecoupledFlight", "LongitudinalInput", std::string(LongitudinalInputModeName(config.inputMode)) },
            { "DecoupledFlight", "BrakeMode", std::string(BrakeModeName(config.brakeMode)) },
            { "DecoupledFlight", "CoupledAssist", Text(config.coupledAssist) },
            { "DecoupledFlight", "UseBayTuning", Text(config.useBayTuning) },
            { "DecoupledFlight", "ShowHudMarker", Text(config.showHudMarker) },
            { "DecoupledFlight", "ArrowBespokeInputs", Text(config.arrowBespokeInputs) },
            { "DecoupledFlight", "ArrowLongitudinalInput", std::string(ArrowLongitudinalModeName(config.arrowInputMode)) },
            { "DecoupledFlight", "ToggleButton", Token(config.toggleButton) },
            { "DecoupledFlight", "FreeRotationButton", Token(config.freeRotationButton) },
            { "DecoupledFlight", "BrakeButton", Token(config.brakeButton) },
            { "DecoupledFlight", "BoostButton", Token(config.boostButton) },
            { "DecoupledFlight", "CoupledToggleButton", Token(config.coupledToggleButton) },
            { "DecoupledFlight", "ArrowBoostButton", Token(config.arrowBoostButton) },
            { "DecoupledFlight", "ArrowBrakeButton", Token(config.arrowBrakeButton) },
            { "DecoupledFlight", "ToggleKey", config.toggleKey },
            { "DecoupledFlight", "FreeRotationKey", config.freeRotationKey },
            { "DecoupledFlight", "BrakeKey", config.brakeKey },
            { "DecoupledFlight", "BoostKey", config.boostKey },
            { "DecoupledFlight", "CoupledToggleKey", config.coupledToggleKey },
            { "DecoupledFlight", "AccelerationScale", Text(t.accelerationScale * 100.0) },
            { "DecoupledFlight", "ForwardRatio", Text(t.forwardRatio * 100.0) },
            { "DecoupledFlight", "RetroRatio", Text(t.retroRatio * 100.0) },
            { "DecoupledFlight", "LateralRatio", Text(t.lateralRatio * 100.0) },
            { "DecoupledFlight", "UpRatio", Text(t.upRatio * 100.0) },
            { "DecoupledFlight", "DownRatio", Text(t.downRatio * 100.0) },
            { "DecoupledFlight", "RcsScale", Text(t.rcsScale * 100.0) },
            { "DecoupledFlight", "PitchRateScale", Text(t.pitchRateScale * 100.0) },
            { "DecoupledFlight", "YawRateScale", Text(t.yawRateScale * 100.0) },
            { "DecoupledFlight", "RollRateScale", Text(t.rollRateScale * 100.0) },
            { "DecoupledFlight", "TurnRate", Text(t.turnRateScale * 100.0) },
            { "DecoupledFlight", "AutoBankOnYaw", Text(t.autoBankOnYaw) },
            { "DecoupledFlight", "MaxSpeed", Text(t.maxSpeed) },
            { "DecoupledFlight", "AccelFadeExponent", Text(t.accelFadeExponent * 100.0) },
            { "DecoupledFlight", "MomentumParity", Text(t.momentum * 100.0) },
            { "DecoupledFlight", "BrakeFloor", Text(t.brakeFloor * 100.0) },
            { "DecoupledFlight", "OverspeedBleedTenths", Text(t.overspeedBleedTime * 10.0) },
            { "DecoupledFlight", "JerkLimit", Text(t.jerkLimit) },
            { "DecoupledFlight", "BoostEnabled", Text(t.boostEnabled) },
            { "DecoupledFlight", "BoostMultiplier", Text(t.boostMultiplier * 100.0) },
            { "DecoupledFlight", "BoostHeatTenths", Text(t.boostHeatTime * 10.0) },
            { "DecoupledFlight", "BoostCoolTenths", Text(t.boostCoolTime * 10.0) },
            { "DecoupledFlight", "BoostCoolDelayTenths", Text(t.boostCoolDelay * 10.0) },
            { "DecoupledFlight", "BoostRelight", Text(t.boostRelightLevel * 100.0) },
            { "DecoupledFlight", "BoostColdStrength", Text(t.boostColdStrength * 100.0) },
            { "DecoupledFlight", "BoostHotZone", Text(t.boostHotZone * 100.0) },
            { "DecoupledFlight", "BrakeStrength", Text(t.brakeStrength * 100.0) },
            { "DecoupledFlight", "BrakeOverride", Text(t.brakeOverride * 100.0) },
            { "DecoupledFlight", "BrakeSettleTenths", Text(t.settleTime * 10.0) },
            { "DecoupledFlight", "StickCurve", Text(t.stickCurve * 100.0) },
            { "DecoupledFlight", "GEffectsEnabled", Text(t.gEffectsEnabled) },
            { "DecoupledFlight", "GBlackoutControls", Text(t.gBlackoutControls) },
            { "DecoupledFlight", "GUnitScale", Text(t.gUnitScale * 100.0) },
            { "DecoupledFlight", "GToleranceUp", Text(t.gToleranceUp * 10.0) },
            { "DecoupledFlight", "GToleranceDown", Text(t.gToleranceDown * 10.0) },
            { "DecoupledFlight", "GToleranceLateral", Text(t.gToleranceLateral * 10.0) },
            { "DecoupledFlight", "GToleranceForward", Text(t.gToleranceForward * 10.0) },
            { "DecoupledFlight", "GOnsetTenths", Text(t.gOnset * 10.0) },
            { "DecoupledFlight", "GRecoveryTenths", Text(t.gRecovery * 10.0) },
            { "DecoupledFlight", "EnabledShips", FormatEnabledShips(config.enabledShips) },
        };
        for (const auto& spec : kAxisSpecs) {
            const auto& axis = config.*(spec.member);
            const std::string section{ spec.section };
            entries.push_back({ section, "Axis", Token(axis.binding) });
            entries.push_back({ section, "Invert", Text(axis.shape.invert) });
            entries.push_back({ section, "Deadzone", Text(axis.shape.deadzone * 100.0) });
            entries.push_back({ section, "FullOutputAt", Text(axis.shape.saturation * 100.0) });
            entries.push_back({ section, "Sensitivity", Text(axis.shape.sensitivity * 100.0) });
        }
        return entries;
    }

    bool ShipQualifiesForDecoupled(const DecoupledFlightConfig& config, bool isArrow, std::string_view shipKey) noexcept
    {
        if (!config.enabled) return false;
        switch (config.scope) {
        case DecoupledScope::Off: return false;
        case DecoupledScope::PerShip: return HasEnabledShip(config, shipKey);
        case DecoupledScope::ArrowAndTagged: return isArrow || HasEnabledShip(config, shipKey);
        case DecoupledScope::AllShips: return true;
        }
        return false;
    }

    DecoupledFlightMode DetermineInitialShipMode(const DecoupledFlightConfig& config, bool isArrow,
        std::string_view shipKey, bool bayPresent, int bayMode) noexcept
    {
        if (!ShipQualifiesForDecoupled(config, isArrow, shipKey)) {
            return DecoupledFlightMode::Off;
        }
        if (config.activation == DecoupledActivation::ManualToggle) {
            return DecoupledFlightMode::Off;
        }
        if (isArrow && config.useBayTuning && bayPresent) {
            if (bayMode <= 0) return DecoupledFlightMode::Off;
            if (bayMode >= 2) return DecoupledFlightMode::FullNewtonian;
            return DecoupledFlightMode::Decoupled;
        }
        return config.defaultMode == DecoupledFlightMode::Off ?
            DecoupledFlightMode::Decoupled : config.defaultMode;
    }

    float ShapeExpoAxis(float value, float curve) noexcept
    {
        if (!std::isfinite(value)) return 0.0F;
        const float clamped = std::clamp(value, -1.0F, 1.0F);
        const float mag = std::abs(clamped);
        if (mag <= 0.0F) return 0.0F;
        return std::copysign(std::pow(mag, std::clamp(curve, 1.0F, 3.0F)), clamped);
    }

    DecoupledCommandInputs EvaluateDecoupledInputs(const DecoupledFlightConfig& config,
        bool isArrow, const DecoupledAxisSamples& decoupledAxes, const DecoupledAxisSamples& arrowAxes,
        std::optional<float> mainThrottleRaw, const FlightConfig& flightConfig, const FlightFrame& flightFrame,
        bool mouseSteeringOwned) noexcept
    {
        DecoupledCommandInputs out{};
        const float curve = config.tuning.stickCurve;
        const bool useArrow = isArrow && config.arrowBespokeInputs;

        const auto resolveLinear = [&](const std::optional<float>& arrowRaw, const DecoupledAxisConfig& arrowAxis,
            const std::optional<float>& decRaw, const DecoupledAxisConfig& decAxis) -> std::optional<float> {
            if (useArrow && arrowRaw && arrowAxis.binding.status == BindingStatus::Bound) {
                return ShapeVectorAxis(arrowRaw, arrowAxis, curve);
            }
            if (decRaw && decAxis.binding.status == BindingStatus::Bound) {
                return ShapeVectorAxis(decRaw, decAxis, curve);
            }
            return std::nullopt;
        };

        const auto resolveRotation = [&](const std::optional<float>& arrowRaw, const DecoupledAxisConfig& arrowAxis,
            const std::optional<float>& decRaw, const DecoupledAxisConfig& decAxis, float nativeFallback) -> float {
            if (useArrow && arrowRaw && arrowAxis.binding.status == BindingStatus::Bound) {
                return std::clamp(ShapeExpoAxis(ShapeAxis(*arrowRaw, arrowAxis.shape), 1.0F), -1.0F, 1.0F);
            }
            if (decRaw && decAxis.binding.status == BindingStatus::Bound) {
                return std::clamp(ShapeExpoAxis(ShapeAxis(*decRaw, decAxis.shape), 1.0F), -1.0F, 1.0F);
            }
            return std::clamp(nativeFallback, -1.0F, 1.0F);
        };

        float forward = 0.0F;
        if (const auto resolved = resolveLinear(arrowAxes.forward, config.arrowForward, decoupledAxes.forward, config.forward)) {
            forward = *resolved;
        } else {
            LongitudinalInputMode effMode = config.inputMode;
            if (useArrow && config.arrowInputMode != ArrowLongitudinalMode::Inherit) {
                effMode = config.arrowInputMode == ArrowLongitudinalMode::UnipolarThrottle ?
                    LongitudinalInputMode::UnipolarThrottle : LongitudinalInputMode::CenteredDualStick;
            }
            if (effMode == LongitudinalInputMode::CenteredDualStick) {
                if (mainThrottleRaw && std::isfinite(*mainThrottleRaw)) {
                    const AxisShape centeredShape{
                        flightConfig.throttleConfig.invert,
                        std::clamp(flightConfig.throttleConfig.sensitivity, 0.1F, 2.0F),
                        std::clamp(flightConfig.throttleConfig.saturation, 0.05F, 1.0F),
                        kCenteredFallbackDeadzone
                    };
                    forward = ShapeExpoAxis(ShapeAxis(*mainThrottleRaw, centeredShape), curve);
                }
            } else {
                out.allowThrottleBoostZone = true;
                if (flightFrame.reverse) {
                    forward = -1.0F;
                } else if (flightFrame.throttleBound) {
                    forward = std::clamp(flightFrame.throttle, 0.0F, 1.0F);
                }
            }
        }

        float lateral = 0.0F;
        if (const auto resolved = resolveLinear(arrowAxes.lateral, config.arrowLateral, decoupledAxes.lateral, config.lateral)) {
            lateral = *resolved;
        } else if (flightFrame.splitActive || flightFrame.lateralActive) {
            lateral = ShapeExpoAxis(flightFrame.splitStrafe, curve);
        }

        float vertical = 0.0F;
        if (const auto resolved = resolveLinear(arrowAxes.vertical, config.arrowVertical, decoupledAxes.vertical, config.vertical)) {
            vertical = *resolved;
        } else if (flightFrame.verticalActive) {
            vertical = ShapeExpoAxis(flightFrame.vertical, curve);
        }

        out.thrust = {
            std::clamp(lateral, -1.0F, 1.0F),
            std::clamp(forward, -1.0F, 1.0F),
            std::clamp(vertical, -1.0F, 1.0F),
        };

        const float pitchFallback = (flightFrame.pitchYawBound && !mouseSteeringOwned) ? flightFrame.pitch : 0.0F;
        const float yawFallback = (flightFrame.pitchYawBound && !mouseSteeringOwned) ? flightFrame.yaw : 0.0F;
        const float rollFallback = flightFrame.splitRoll;
        out.hasStickPitchYaw = (useArrow && (config.arrowPitch.binding.status == BindingStatus::Bound ||
            config.arrowYaw.binding.status == BindingStatus::Bound)) ||
            (config.pitch.binding.status == BindingStatus::Bound ||
                config.yaw.binding.status == BindingStatus::Bound) ||
            (flightFrame.pitchYawBound && !mouseSteeringOwned);
        out.hasStickRoll = (useArrow && config.arrowRoll.binding.status == BindingStatus::Bound) ||
            config.roll.binding.status == BindingStatus::Bound ||
            (flightConfig.rollEnabled && flightConfig.roll.status == BindingStatus::Bound);
        out.hasStickStrafe = (useArrow && (config.arrowLateral.binding.status == BindingStatus::Bound ||
            config.arrowVertical.binding.status == BindingStatus::Bound)) ||
            (config.lateral.binding.status == BindingStatus::Bound ||
                config.vertical.binding.status == BindingStatus::Bound) ||
            (flightConfig.strafeLateral.status == BindingStatus::Bound ||
                flightConfig.strafeVertical.status == BindingStatus::Bound);
        out.rotation = {
            resolveRotation(arrowAxes.pitch, config.arrowPitch, decoupledAxes.pitch, config.pitch, pitchFallback),
            resolveRotation(arrowAxes.roll, config.arrowRoll, decoupledAxes.roll, config.roll, rollFallback),
            resolveRotation(arrowAxes.yaw, config.arrowYaw, decoupledAxes.yaw, config.yaw, yawFallback),
        };
        return out;
    }

    Vec3 EvaluateDualStickThrust(const DecoupledFlightConfig& config,
        std::optional<float> dedicatedForward, std::optional<float> mainThrottleRaw,
        const FlightConfig& flightConfig, const FlightFrame& flightFrame,
        std::optional<float> dedicatedLateral, std::optional<float> dedicatedVertical) noexcept
    {
        const DecoupledAxisSamples decSamples{
            dedicatedForward, dedicatedLateral, dedicatedVertical, std::nullopt, std::nullopt, std::nullopt
        };
        return EvaluateDecoupledInputs(config, false, decSamples, {}, mainThrottleRaw,
            flightConfig, flightFrame, false).thrust;
    }

    void BoostBudget::Reset() noexcept
    {
        heat = 0.0F;
        overheated = false;
        idleTime = 0.0F;
    }

    float EvaluateBoostStrength(float heat, const DecoupledTuning& tuning) noexcept
    {
        const float hotZone = std::clamp(tuning.boostHotZone, 0.05F, 0.99F);
        const float cold = std::clamp(tuning.boostColdStrength, 0.0F, 1.0F);
        const float x = std::clamp(heat / hotZone, 0.0F, 1.0F);
        const float smooth = x * x * (3.0F - 2.0F * x);
        return cold + (1.0F - cold) * smooth;
    }

    BoostStepResult StepBoostBudget(BoostBudget& budget, const DecoupledTuning& tuning,
        bool requested, float dt) noexcept
    {
        if (!(dt > 0.0F) || !std::isfinite(dt)) return {};
        const float targetMul = (tuning.boostEnabled && requested) ?
            std::clamp(tuning.boostMultiplier, 1.0F, 4.0F) : 1.0F;
        if (targetMul <= 1.0F || budget.overheated) {
            CoolBudget(budget, tuning, dt);
            return { 1.0F, false };
        }
        const float heatTime = std::max(tuning.boostHeatTime, 0.1F);
        const float burn = std::min(dt, std::max(0.0F, (1.0F - budget.heat) * heatTime));
        const float strength = EvaluateBoostStrength(budget.heat, tuning);
        budget.heat = std::min(1.0F, budget.heat + burn / heatTime);
        budget.idleTime = 0.0F;
        if (budget.heat >= 1.0F - 1e-6F) {
            budget.heat = 1.0F;
            budget.overheated = true;
            const float remainder = std::max(0.0F, dt - burn);
            if (remainder > 0.0F) {
                CoolBudget(budget, tuning, remainder);
            }
        }
        return { 1.0F + (targetMul - 1.0F) * strength * (burn / dt), burn > 0.0F };
    }

    float MirroredBraking(float speed, float cap, float forwardAuthority, float exponent) noexcept
    {
        if (forwardAuthority <= 0.0F || cap <= 0.0F) return 0.0F;
        if (exponent <= 0.0F) return forwardAuthority;
        const float x = std::clamp(speed / cap, 0.0F, kParityMaxX);
        return forwardAuthority * (1.0F - std::pow(x, exponent));
    }

    float ParityAcceleration(float speed, float cap, float forwardAuthority, float exponent) noexcept
    {
        if (forwardAuthority <= 0.0F || cap <= 0.0F) return 0.0F;
        if (exponent <= 0.0F) return forwardAuthority;
        const float x = std::clamp(speed / cap, 0.0F, kParityMaxX);
        if (x <= 0.0F) return forwardAuthority;
        const auto& table = GetTauTable(exponent);
        const float pos = (x / kParityMaxX) * static_cast<float>(kParitySteps);
        const int idx = std::min(static_cast<int>(pos), kParitySteps - 1);
        const float tau = table[static_cast<std::size_t>(idx)] +
            (table[static_cast<std::size_t>(idx + 1)] - table[static_cast<std::size_t>(idx)]) * (pos - static_cast<float>(idx));
        return tau > 0.0F ? (forwardAuthority * x / tau) : forwardAuthority;
    }

    void GStrainState::Reset() noexcept
    {
        strain = 0.0F;
        blackout = false;
        underTime = 0.0F;
        load = 0.0F;
        redout = 0.0F;
        gAxis = {};
    }

    GEffectsOutput StepGStrain(GStrainState& state, const Vec3& bodyAccel,
        const DecoupledTuning& tuning, float dt) noexcept
    {
        GEffectsOutput out;
        const float scale = std::clamp(tuning.gUnitScale, 0.2F, 5.0F) / kGravity;
        const float gLat = std::isfinite(bodyAccel.x) ? bodyAccel.x * scale : 0.0F;
        const float gFwd = std::isfinite(bodyAccel.y) ? bodyAccel.y * scale : 0.0F;
        const float gUp = std::isfinite(bodyAccel.z) ? bodyAccel.z * scale : 0.0F;
        state.gAxis = { gLat, gFwd, gUp };

        const float tolUp = std::max(tuning.gToleranceUp, 0.5F);
        const float tolDown = std::max(tuning.gToleranceDown, 0.5F);
        const float tolLat = std::max(tuning.gToleranceLateral, 0.5F);
        const float tolFwd = std::max(tuning.gToleranceForward, 0.5F);

        const float upRatio = std::max(gUp, 0.0F) / tolUp;
        const float downRatio = std::min(gUp, 0.0F) / tolDown; // <= 0
        const float latRatio = gLat / tolLat;
        const float fwdRatio = gFwd / tolFwd;
        state.load = std::sqrt(upRatio * upRatio + downRatio * downRatio + latRatio * latRatio + fwdRatio * fwdRatio);

        out.gTotal = std::sqrt(gLat * gLat + gFwd * gFwd + gUp * gUp);
        out.gVertical = gUp;
        out.load = state.load;
        // Dot shows where G pushes the pilot (opposite acceleration): +G up presses down (+y on HUD).
        float dotX = -latRatio;
        float dotY = gUp >= 0.0F ? upRatio : (gUp / tolDown);
        const float dotMag = std::sqrt(dotX * dotX + dotY * dotY);
        if (dotMag > 1.4F) {
            dotX *= 1.4F / dotMag;
            dotY *= 1.4F / dotMag;
        }
        out.gDotX = dotX;
        out.gDotY = dotY;

        if (!tuning.gEffectsEnabled) {
            state.strain = 0.0F;
            state.blackout = false;
            state.underTime = 0.0F;
            state.redout = 0.0F;
            return out;
        }

        const float clampedDt = (dt > 0.0F && std::isfinite(dt)) ? std::min(dt, 0.25F) : 0.0F;
        if (clampedDt > 0.0F) {
            const float onset = std::max(tuning.gOnset, 0.1F);
            const float recovery = std::max(tuning.gRecovery, 0.1F);
            if (state.load > 1.0F) {
                state.underTime = 0.0F;
                const float oldStrain = state.strain;
                const float newStrain = std::min(1.0F, oldStrain + (state.load - 1.0F) * clampedDt / onset);
                state.strain = newStrain;
                const float delta = newStrain - oldStrain;
                const float negShare = std::clamp((downRatio * downRatio) / std::max(state.load * state.load, 1e-9F), 0.0F, 1.0F);
                if (delta > 0.0F) {
                    if (oldStrain <= 0.0F) {
                        state.redout = negShare;
                    } else {
                        state.redout = std::clamp((oldStrain * state.redout + delta * negShare) / std::max(newStrain, 1e-9F), 0.0F, 1.0F);
                    }
                } else if (oldStrain >= 1.0F) {
                    state.redout = std::clamp(state.redout + (negShare - state.redout) * std::min(1.0F, clampedDt / onset), 0.0F, 1.0F);
                }
            } else {
                state.underTime += clampedDt;
                if (state.underTime > kGRecoveryDelay) {
                    state.strain = std::max(0.0F, state.strain - clampedDt / recovery);
                }
            }
            if (state.strain >= 1.0F) {
                state.blackout = true;
            } else if (state.blackout && state.strain <= kGWakeStrain) {
                state.blackout = false;
            }
            if (state.strain <= 0.0F) {
                state.redout = 0.0F;
            }
        }

        out.strain = state.strain;
        out.blackout = state.blackout;
        if (state.blackout) {
            out.greyout = 1.0F - state.redout;
            out.tunnel = 1.0F;
            out.fade = SmoothStep(kGWakeStrain, kGWakeStrain + 0.15F, state.strain);
            out.red = state.redout;
            out.controlScale = tuning.gBlackoutControls ? 0.0F : 1.0F;
        } else {
            out.red = state.redout * SmoothStep(0.15F, 0.85F, state.strain);
            out.greyout = SmoothStep(0.20F, 0.70F, state.strain) * (1.0F - state.redout);
            out.tunnel = SmoothStep(0.35F, 0.90F, state.strain);
            out.fade = SmoothStep(0.80F, 1.00F, state.strain);
            out.controlScale = 1.0F;
        }
        return out;
    }

    void DecoupledPhysicsState::Reset() noexcept
    {
        anchorWorld[0] = 0.0;
        anchorWorld[1] = 0.0;
        anchorWorld[2] = 0.0;
        prevPilotAccelWorld = {};
        continuing = false;
        boost.Reset();
        gStrain.Reset();
        forwardAuthority = 0.0F;
        boostCap = 0.0F;
        resumeGuardSeconds = 0.0F;
        maxAngularLimit = {};
        maxYawRate = 0.0F;
        maxStrafeTarget[0] = 1.0F;
        maxStrafeTarget[1] = 1.0F;
    }

    DecoupledStepOutput StepDecoupledFlight(DecoupledPhysicsState& phys,
        const DecoupledStepInput& in, const DecoupledTuning& tuning,
        const std::array<float, 16>& deltaMat, float dt) noexcept
    {
        DecoupledStepOutput out;
        if (!(dt > 0.0F) || !std::isfinite(dt)) {
            out.fault = true;
            return out;
        }

        const bool continuing = phys.continuing;
        phys.continuing = false;

        // While G-LOC / blackout has control, pilot inputs drop out and the ship coasts Newtonially.
        const bool pilotOut = phys.gStrain.blackout && tuning.gEffectsEnabled && tuning.gBlackoutControls;
        const Vec3 thrustCmd = pilotOut ? Vec3{} : in.thrustInput;
        const Vec3 rotCmd = pilotOut ? Vec3{} : in.rotationInput;
        const bool boostCmd = pilotOut ? false : in.boostRequested;

        if (in.powered && !in.nativeBoost) {
            // Cruise can leave inflated values on the same ship after control returns.
            // Ignore increases during handoff. Use the latest valid unboosted sample
            // thereafter so even a late Cruise sample cannot become a permanent peak.
            const auto observe = [&](float& saved, float sample) {
                if (sample > 0.0F && std::isfinite(sample) &&
                    (saved == 0.0F || sample <= saved || phys.resumeGuardSeconds <= 0.0F)) {
                    saved = sample;
                }
            };
            observe(phys.forwardAuthority, in.limits.y);
            observe(phys.boostCap, in.boostSpeed);
            phys.resumeGuardSeconds = std::max(0.0F, phys.resumeGuardSeconds - dt);
        }
        phys.maxStrafeTarget[0] = std::max(phys.maxStrafeTarget[0], std::abs(in.nativeTargetVel.x));
        phys.maxStrafeTarget[1] = std::max(phys.maxStrafeTarget[1], std::abs(in.nativeTargetVel.z));
        if (in.powered) {
            phys.maxAngularLimit.x = std::max(phys.maxAngularLimit.x, in.angularLimits.x);
            phys.maxAngularLimit.y = std::max(phys.maxAngularLimit.y, in.angularLimits.y);
            phys.maxAngularLimit.z = std::max(phys.maxAngularLimit.z, in.angularLimits.z);
            phys.maxYawRate = std::max(phys.maxYawRate, in.yawRateNow);
        }

        // Rotation: Fighter character scales (pitch 1.15, yaw 0.60, roll 1.50) * turnRateScale.
        const Vec3 angularLimitBase = tuning.useArrowBaseline ? kArrowBaseAngAccel :
            Vec3{ std::max(phys.maxAngularLimit.x, in.angularLimits.x), std::max(phys.maxAngularLimit.y, in.angularLimits.y), std::max(phys.maxAngularLimit.z, in.angularLimits.z) };
        const float maxYawBase = tuning.useArrowBaseline ? kArrowBaseYawRate : std::max(phys.maxYawRate, in.yawRateNow);
        const float rateScale = std::clamp(tuning.turnRateScale, 0.25F, 2.5F);
        const float pitchScale = rateScale * std::clamp(tuning.pitchRateScale, 0.25F, 2.5F);
        const float yawScale = rateScale * std::clamp(tuning.yawRateScale, 0.25F, 2.5F);
        const float rollScale = rateScale * std::clamp(tuning.rollRateScale, 0.25F, 2.5F);
        const float nativeScale = (!tuning.useArrowBaseline && in.yawRateNow > 0.0F) ? (maxYawBase / in.yawRateNow) : 1.0F;
        const float rollRatio = angularLimitBase.x > 0.0F ? angularLimitBase.y / angularLimitBase.x : 1.0F;
        const float maxPitch = maxYawBase * pitchScale;
        const float maxYaw = maxYawBase * yawScale;
        const float maxRoll = maxYawBase * rollRatio * rollScale;

        const float nativeAngPitch = in.suppressNativePitchYaw ? 0.0F : in.nativeTargetAng.x;
        const float nativeAngRoll = in.suppressNativeRoll ? 0.0F : in.nativeTargetAng.y;
        const float nativeAngYaw = in.suppressNativePitchYaw ? 0.0F : in.nativeTargetAng.z;
        const Vec3 angularTarget{
            std::clamp(nativeAngPitch * nativeScale * pitchScale + rotCmd.x * maxPitch, -maxPitch, maxPitch),
            std::clamp(nativeAngRoll * nativeScale * rollScale + rotCmd.y * maxRoll, -maxRoll, maxRoll),
            std::clamp(nativeAngYaw * nativeScale * yawScale + rotCmd.z * maxYaw, -maxYaw, maxYaw),
        };
        const Vec3 effectiveAngLimit{
            angularLimitBase.x * pitchScale,
            angularLimitBase.y * rollScale,
            angularLimitBase.z * yawScale,
        };
        if (in.mode == DecoupledFlightMode::FullNewtonian) {
            out.angularVelocity.x = std::clamp(in.angularVelocity.x + std::clamp(angularTarget.x, -effectiveAngLimit.x, effectiveAngLimit.x) * dt, -maxPitch * 3.0F, maxPitch * 3.0F);
            out.angularVelocity.y = std::clamp(in.angularVelocity.y + std::clamp(angularTarget.y, -effectiveAngLimit.y, effectiveAngLimit.y) * dt, -maxRoll * 3.0F, maxRoll * 3.0F);
            out.angularVelocity.z = std::clamp(in.angularVelocity.z + std::clamp(angularTarget.z, -effectiveAngLimit.z, effectiveAngLimit.z) * dt, -maxYaw * 3.0F, maxYaw * 3.0F);
            out.angularShadow = out.angularVelocity;
        } else {
            const float k = 1.0F - std::exp(dt * -3.3333333F);
            const auto stepAng = [&](float oldVal, float shadowOld, float target, float limit, float& outShadow) {
                outShadow = Limit(shadowOld, target, limit, dt);
                return Limit(oldVal, target, limit, dt) - k * (oldVal - outShadow);
            };
            out.angularVelocity.x = stepAng(in.angularVelocity.x, in.angularShadow.x, angularTarget.x, effectiveAngLimit.x, out.angularShadow.x);
            out.angularVelocity.y = stepAng(in.angularVelocity.y, in.angularShadow.y, angularTarget.y, effectiveAngLimit.y, out.angularShadow.y);
            out.angularVelocity.z = stepAng(in.angularVelocity.z, in.angularShadow.z, angularTarget.z, effectiveAngLimit.z, out.angularShadow.z);
        }

        // Advance rotation basis using game's delta matrix.
        const Vec3 newA = Combine(deltaMat[0], in.rowA, deltaMat[1], in.rowB, deltaMat[2], in.rowC);
        const Vec3 newB = Combine(deltaMat[4], in.rowA, deltaMat[5], in.rowB, deltaMat[6], in.rowC);
        const Vec3 newC = Combine(deltaMat[8], in.rowA, deltaMat[9], in.rowB, deltaMat[10], in.rowC);

        // Anchor world velocity in double precision so turning adds zero drift.
        const Vec3 measured = Combine(in.localVelocity.x, in.rowA, in.localVelocity.y, in.rowB, in.localVelocity.z, in.rowC);
        double anchor[3]{ phys.anchorWorld[0], phys.anchorWorld[1], phys.anchorWorld[2] };
        bool resync = !continuing;
        if (continuing) {
            const double dx = measured.x - anchor[0];
            const double dy = measured.y - anchor[1];
            const double dz = measured.z - anchor[2];
            const double diff = std::sqrt(dx * dx + dy * dy + dz * dz);
            const double mag = std::sqrt(anchor[0] * anchor[0] + anchor[1] * anchor[1] + anchor[2] * anchor[2]);
            if (diff > std::max(0.05, mag * 1e-4)) {
                resync = true;
                out.resynced = true;
            }
        }
        if (resync) {
            anchor[0] = measured.x;
            anchor[1] = measured.y;
            anchor[2] = measured.z;
            phys.prevPilotAccelWorld = {};
        }

        const Vec3 worldVel{ static_cast<float>(anchor[0]), static_cast<float>(anchor[1]), static_cast<float>(anchor[2]) };
        const float speed = Norm(worldVel);
        const float cap = tuning.maxSpeed > 0.0F ? tuning.maxSpeed :
            (phys.boostCap > 0.0F ? phys.boostCap :
                (in.boostSpeed > 0.0F ? in.boostSpeed :
                    (in.forwardCap > 0.0F ? in.forwardCap * 4.0F : kArrowBaseMaxSpeed)));

        // Mod-owned boost heat budget (never raises speed cap; assists space braking while moving).
        const bool boostAllowed = in.powered && boostCmd &&
            (!in.parkingBrake || speed > std::max(tuning.holdThreshold, 0.0F));
        const auto boostStep = StepBoostBudget(phys.boost, tuning, boostAllowed, dt);
        out.boostHeat = phys.boost.heat;
        out.boostMultiplier = boostStep.multiplier;
        out.boostActive = boostStep.active;
        out.boostOverheated = phys.boost.overheated;

        const float baseForwardForce = tuning.useArrowBaseline ?
            std::max(phys.forwardAuthority, kArrowBaseForwardAuthority) :
            (phys.forwardAuthority > 0.0F ? phys.forwardAuthority : in.limits.y);
        const BodyLimits limits = ComputeAuthority(baseForwardForce, tuning, boostStep.multiplier);

        Vec3 accelWorld{};
        Vec3 requestedBody{};
        if (in.powered) {
            const Vec3 bodyVel{ Dot(newA, worldVel), Dot(newB, worldVel), Dot(newC, worldVel) };
            const float nativeX = (in.drift && !in.suppressNativeStrafe) ? (in.nativeTargetVel.x / phys.maxStrafeTarget[0]) : 0.0F;
            const float nativeZ = (in.drift && !in.suppressNativeStrafe) ? (in.nativeTargetVel.z / phys.maxStrafeTarget[1]) : 0.0F;
            const float cmdX = std::clamp((pilotOut ? 0.0F : nativeX) + thrustCmd.x, -1.0F, 1.0F);
            const float cmdY = std::clamp(thrustCmd.y, -1.0F, 1.0F);
            const float cmdZ = std::clamp((pilotOut ? 0.0F : nativeZ) + thrustCmd.z, -1.0F, 1.0F);

            Vec3 pushBody{};
            if (in.parkingBrake) {
                const float settle = std::clamp(tuning.settleTime, 0.1F, 3.0F);
                const float holdThresh = std::max(tuning.holdThreshold, 0.0F);
                const float gain = speed <= holdThresh ? (1.0F / dt) : (-std::expm1(-dt / settle) / dt);
                const float strength = std::clamp(tuning.brakeStrength, 0.1F, 1.0F);
                requestedBody.x = std::clamp(-bodyVel.x * gain, -limits.negX * strength, limits.posX * strength);
                requestedBody.y = std::clamp(-bodyVel.y * gain, -limits.negY * strength, limits.posY * strength);
                requestedBody.z = std::clamp(-bodyVel.z * gain, -limits.negZ * strength, limits.posZ * strength);

                if (in.brakeYielding && tuning.brakeOverride > 0.0F) {
                    const float ov = std::clamp(tuning.brakeOverride, 0.0F, 0.5F);
                    pushBody.x = ov * cmdX * (cmdX >= 0.0F ? limits.posX : limits.negX);
                    pushBody.y = ov * cmdY * (cmdY >= 0.0F ? limits.posY : limits.negY);
                    pushBody.z = ov * cmdZ * (cmdZ >= 0.0F ? limits.posZ : limits.negZ);
                    requestedBody.x += pushBody.x;
                    requestedBody.y += pushBody.y;
                    requestedBody.z += pushBody.z;
                }
            } else {
                // Tri-chording additive per axis (never normalized).
                requestedBody.x = cmdX * (cmdX >= 0.0F ? limits.posX : limits.negX);
                requestedBody.y = cmdY * (cmdY >= 0.0F ? limits.posY : limits.negY);
                requestedBody.z = cmdZ * (cmdZ >= 0.0F ? limits.posZ : limits.negZ);

                if (in.coupledAssist) {
                    const float holdGain = std::clamp(tuning.speedHoldGain, 0.1F, 5.0F);
                    const float gain = -std::expm1(-holdGain * dt) / dt;
                    const float targetSpeed = cmdY * cap;
                    requestedBody.y = std::clamp((targetSpeed - bodyVel.y) * gain, -limits.negY, limits.posY);
                    if (std::abs(cmdX) < 1e-4F) {
                        requestedBody.x = std::clamp(-bodyVel.x * gain, -limits.negX, limits.posX);
                    }
                    if (std::abs(cmdZ) < 1e-4F) {
                        requestedBody.z = std::clamp(-bodyVel.z * gain, -limits.negZ, limits.posZ);
                    }
                }
            }

            accelWorld = Combine(requestedBody.x, newA, requestedBody.y, newB, requestedBody.z, newC);

            if (tuning.jerkLimit > 0.0F) {
                const Vec3 delta{
                    accelWorld.x - phys.prevPilotAccelWorld.x,
                    accelWorld.y - phys.prevPilotAccelWorld.y,
                    accelWorld.z - phys.prevPilotAccelWorld.z,
                };
                const float change = Norm(delta);
                const float step = tuning.jerkLimit * dt;
                if (change > step && change > 0.0F) {
                    const float s = step / change;
                    accelWorld = {
                        phys.prevPilotAccelWorld.x + delta.x * s,
                        phys.prevPilotAccelWorld.y + delta.y * s,
                        phys.prevPilotAccelWorld.z + delta.z * s,
                    };
                }
            }

            // Authority clamp after jerk smoothing.
            Vec3 clampedBody{
                std::clamp(Dot(newA, accelWorld), -limits.negX, limits.posX),
                std::clamp(Dot(newB, accelWorld), -limits.negY, limits.posY),
                std::clamp(Dot(newC, accelWorld), -limits.negZ, limits.posZ),
            };

            if (in.parkingBrake) {
                const float strength = std::clamp(tuning.brakeStrength, 0.1F, 1.0F);
                const auto safeBrake = [&](float a, float v, float p, float neg, float pos) {
                    const float bound = std::min(std::abs(v) / dt, (v > 0.0F ? neg : pos) * strength);
                    const float low = v > 0.0F ? -bound : 0.0F;
                    const float high = v < 0.0F ? bound : 0.0F;
                    return std::clamp(std::clamp(a, low + std::min(p, 0.0F), high + std::max(p, 0.0F)), -neg, pos);
                };
                clampedBody.x = safeBrake(clampedBody.x, bodyVel.x, pushBody.x, limits.negX, limits.posX);
                clampedBody.y = safeBrake(clampedBody.y, bodyVel.y, pushBody.y, limits.negY, limits.posY);
                clampedBody.z = safeBrake(clampedBody.z, bodyVel.z, pushBody.z, limits.negZ, limits.posZ);
            }
            accelWorld = Combine(clampedBody.x, newA, clampedBody.y, newB, clampedBody.z, newC);

            // Energy model: acceleration fade + brake floor + Fighter momentum parity.
            if (!in.parkingBrake && cap > 0.0F && speed > 0.0F && speed < cap) {
                const Vec3 unit{ worldVel.x / speed, worldVel.y / speed, worldVel.z / speed };
                const float parallel = Dot(accelWorld, unit);
                float factor = 1.0F;
                if (parallel > 0.0F && tuning.accelFadeExponent > 0.0F) {
                    factor = std::clamp(1.0F - std::pow(speed / cap, tuning.accelFadeExponent), 0.0F, 1.0F);
                } else if (parallel < 0.0F) {
                    factor = std::max(tuning.brakeFloor, std::min(1.0F, 0.25F * cap / speed));
                }
                if (factor != 1.0F) {
                    const float adj = parallel * (factor - 1.0F);
                    accelWorld.x += adj * unit.x;
                    accelWorld.y += adj * unit.y;
                    accelWorld.z += adj * unit.z;
                }
            }

            if (!in.parkingBrake && tuning.momentum > 0.0F && cap > 0.0F && speed > kParityMinSpeed) {
                const Vec3 unit{ worldVel.x / speed, worldVel.y / speed, worldVel.z / speed };
                float parallel = Dot(accelWorld, unit);
                Vec3 side{
                    accelWorld.x - parallel * unit.x,
                    accelWorld.y - parallel * unit.y,
                    accelWorld.z - parallel * unit.z,
                };
                const auto blend = [&](float mag, float limit) {
                    return mag <= limit ? mag : mag * (1.0F - tuning.momentum * (1.0F - limit / mag));
                };
                if (parallel < 0.0F) {
                    parallel = -blend(-parallel, MirroredBraking(speed, cap, limits.posY, tuning.accelFadeExponent));
                }
                const float sideMag = Norm(side);
                if (sideMag > 0.0F) {
                    const float keep = blend(sideMag, ParityAcceleration(speed, cap, limits.posY, tuning.accelFadeExponent)) / sideMag;
                    side = { side.x * keep, side.y * keep, side.z * keep };
                }
                accelWorld = {
                    parallel * unit.x + side.x,
                    parallel * unit.y + side.y,
                    parallel * unit.z + side.z,
                };
            }

            // Cap envelope: strip outward radial thrust at/above cap while preserving steering & braking.
            if (cap > 0.0F && speed >= cap && speed > 0.0F) {
                out.capActive = true;
                const Vec3 unit{ worldVel.x / speed, worldVel.y / speed, worldVel.z / speed };
                const float outward = Dot(accelWorld, unit);
                if (outward > 0.0F) {
                    accelWorld.x -= outward * unit.x;
                    accelWorld.y -= outward * unit.y;
                    accelWorld.z -= outward * unit.z;
                }
            }

            phys.prevPilotAccelWorld = accelWorld;

            // Overspeed bleed (outside pilot jerk history).
            if (!in.parkingBrake && cap > 0.0F && speed > cap && tuning.overspeedBleedTime > 0.0F) {
                out.bleedingOverspeed = true;
                const float decel = (speed - cap) * (-std::expm1(-dt / tuning.overspeedBleedTime) / dt);
                const Vec3 unit{ worldVel.x / speed, worldVel.y / speed, worldVel.z / speed };
                accelWorld.x -= decel * unit.x;
                accelWorld.y -= decel * unit.y;
                accelWorld.z -= decel * unit.z;
            }
        } else {
            phys.prevPilotAccelWorld = {};
        }

        anchor[0] += static_cast<double>(accelWorld.x) * dt;
        anchor[1] += static_cast<double>(accelWorld.y) * dt;
        anchor[2] += static_cast<double>(accelWorld.z) * dt;

        double newSpeed = std::sqrt(anchor[0] * anchor[0] + anchor[1] * anchor[1] + anchor[2] * anchor[2]);
        if (in.parkingBrake && !in.brakeYielding && newSpeed <= tuning.holdThreshold && in.powered) {
            anchor[0] = 0.0;
            anchor[1] = 0.0;
            anchor[2] = 0.0;
            newSpeed = 0.0;
        }

        out.worldVelocity = { static_cast<float>(anchor[0]), static_cast<float>(anchor[1]), static_cast<float>(anchor[2]) };
        out.localVelocity = { Dot(newA, out.worldVelocity), Dot(newB, out.worldVelocity), Dot(newC, out.worldVelocity) };
        out.localAccel = { Dot(newA, accelWorld), Dot(newB, accelWorld), Dot(newC, accelWorld) };
        if (in.powered && !out.bleedingOverspeed) {
            const BodyLimits unboosted = ComputeAuthority(baseForwardForce, tuning, 1.0F);
            out.thrusterFire.x = std::abs(out.localAccel.x) >= 0.5F ?
                std::clamp(out.localAccel.x / std::max(unboosted.posX, 1.0F), -1.0F, 1.0F) : 0.0F;
            if (out.localAccel.y >= 0.5F) {
                out.thrusterFire.y = std::clamp(out.localAccel.y / std::max(unboosted.posY, 1.0F), 0.0F, 1.0F);
            } else if (out.localAccel.y <= -0.5F) {
                out.thrusterFire.y = -std::clamp(-out.localAccel.y / std::max(unboosted.negY, 1.0F), 0.0F, 1.0F);
            }
            if (out.localAccel.z >= 0.5F) {
                out.thrusterFire.z = std::clamp(out.localAccel.z / std::max(unboosted.posZ, 1.0F), 0.0F, 1.0F);
            } else if (out.localAccel.z <= -0.5F) {
                out.thrusterFire.z = -std::clamp(-out.localAccel.z / std::max(unboosted.negZ, 1.0F), 0.0F, 1.0F);
            }
        }
        out.speed = static_cast<float>(newSpeed);
        out.forwardSpeed = out.localVelocity.y;
        out.gEffects = StepGStrain(phys.gStrain, out.localAccel, tuning, dt);

        const float check = out.localVelocity.x + out.localVelocity.y + out.localVelocity.z +
            out.angularVelocity.x + out.angularVelocity.y + out.angularVelocity.z;
        if (!std::isfinite(check)) {
            out.fault = true;
            return out;
        }

        const float sideways = std::sqrt(out.localVelocity.x * out.localVelocity.x + out.localVelocity.z * out.localVelocity.z);
        const float localSpeed = std::sqrt(sideways * sideways + out.localVelocity.y * out.localVelocity.y);
        if (localSpeed > 1.0F && sideways > 0.0F) {
            constexpr float kPi = 3.14159265358979323846F;
            const float off = std::atan2(sideways, out.localVelocity.y) / kPi;
            out.noseRelativeFlow = { off * out.localVelocity.x / sideways, 0.0F, off * out.localVelocity.z / sideways };
        } else if (localSpeed > 1.0F && out.localVelocity.y < 0.0F) {
            out.noseRelativeFlow = { 0.0F, 0.0F, -1.0F };
        }

        // Pure yaw by default (autoBankOnYaw == false decays cosmetic bank to 0).
        float targetBank = 0.0F;
        if (tuning.autoBankOnYaw && !in.drift && in.yawRateNow > 0.0F) {
            const float ratio = std::clamp(std::abs(out.angularVelocity.z) / in.yawRateNow, 0.0F, 1.0F);
            const float sign = out.angularVelocity.z > 0.0F ? 1.0F : (out.angularVelocity.z < 0.0F ? -1.0F : 0.0F);
            targetBank = sign * in.bankAmount * -kDegreesToRadians * ratio;
        }
        out.bankOut = in.bankNow + (targetBank - in.bankNow) * std::min(dt, 1.0F);

        phys.anchorWorld[0] = anchor[0];
        phys.anchorWorld[1] = anchor[1];
        phys.anchorWorld[2] = anchor[2];
        phys.continuing = true;
        return out;
    }

    TviProjection ProjectTviToScreen(const Vec3& localVelocity, float aspectRatio, float tanHalfVerticalFov) noexcept
    {
        TviProjection proj{};
        const float speed = Norm(localVelocity);
        if (!std::isfinite(speed) || speed < 1.0F) return proj;

        const float tanHalfV = std::clamp(tanHalfVerticalFov, 0.1F, 2.0F);
        const float tanHalfH = tanHalfV * std::clamp(aspectRatio, 1.0F, 4.5F);
        float sx{};
        float sy{};
        if (localVelocity.y < -0.5F) {
            proj.retrograde = true;
            const float inv = 1.0F / (-localVelocity.y);
            sx = (-localVelocity.x * inv) / tanHalfH;
            sy = (-localVelocity.z * inv) / tanHalfV;
        } else if (localVelocity.y >= 0.05F * speed) {
            proj.retrograde = false;
            const float inv = 1.0F / localVelocity.y;
            sx = (localVelocity.x * inv) / tanHalfH;
            sy = (localVelocity.z * inv) / tanHalfV;
        } else {
            proj.retrograde = false;
            sx = localVelocity.x / tanHalfH;
            sy = localVelocity.z / tanHalfV;
            const float maxAbs = std::max(std::abs(sx), std::abs(sy));
            if (maxAbs > 1e-5F) {
                sx /= maxAbs;
                sy /= maxAbs;
                proj.clamped = true;
            }
        }

        const float maxAbs = std::max(std::abs(sx), std::abs(sy));
        if (maxAbs > 1.0F) {
            sx /= maxAbs;
            sy /= maxAbs;
            proj.clamped = true;
        }
        proj.ndcX = std::clamp(sx, -1.0F, 1.0F);
        proj.ndcY = std::clamp(sy, -1.0F, 1.0F);
        return proj;
    }
}
