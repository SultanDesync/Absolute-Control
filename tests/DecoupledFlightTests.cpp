#include "runtime/DecoupledFlightModel.h"

#include <array>
#include <cmath>
#include <iostream>

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::cerr << __LINE__ << ": " << #__VA_ARGS__ << '\n'; return false; } } while (false)

namespace
{
    using namespace AbsoluteControl::Runtime;

    bool Near(float a, float b, float eps = 0.05F)
    {
        return std::abs(a - b) <= eps;
    }

    std::array<float, 16> IdentityMat()
    {
        return {
            1.0F, 0.0F, 0.0F, 0.0F,
            0.0F, 1.0F, 0.0F, 0.0F,
            0.0F, 0.0F, 1.0F, 0.0F,
            0.0F, 0.0F, 0.0F, 1.0F,
        };
    }

    std::array<float, 16> Yaw90Delta()
    {
        return {
            0.0F, 1.0F, 0.0F, 0.0F,
            -1.0F, 0.0F, 0.0F, 0.0F,
            0.0F, 0.0F, 1.0F, 0.0F,
            0.0F, 0.0F, 0.0F, 1.0F,
        };
    }

    DecoupledStepInput MakeBaseInput()
    {
        DecoupledStepInput in;
        in.rowA = { 1.0F, 0.0F, 0.0F };
        in.rowB = { 0.0F, 1.0F, 0.0F };
        in.rowC = { 0.0F, 0.0F, 1.0F };
        in.limits = { 40.0F, 60.0F, 40.0F };
        in.angularLimits = { 3.0F, 4.5F, 3.0F };
        in.forwardCap = 150.0F;
        in.boostSpeed = 600.0F;
        in.yawRateNow = 1.65F;
        return in;
    }

    bool ConfigRoundTrip()
    {
        IniValues empty;
        const auto defaults = LoadDecoupledFlightConfig(empty);
        CHECK(defaults.enabled);
        CHECK(defaults.scope == DecoupledScope::ArrowAndTagged);
        CHECK(defaults.activation == DecoupledActivation::AutoEngage);
        CHECK(defaults.defaultMode == DecoupledFlightMode::Decoupled);
        CHECK(defaults.inputMode == LongitudinalInputMode::CenteredDualStick);
        CHECK(defaults.brakeMode == BrakeMode::HoldYielding);
        CHECK(!defaults.coupledAssist);
        CHECK(defaults.useBayTuning);
        CHECK(defaults.showHudMarker);
        CHECK(Near(defaults.tuning.forwardRatio, 1.00F, 0.001F));
        CHECK(Near(defaults.tuning.retroRatio, 0.85F, 0.001F));
        CHECK(Near(defaults.tuning.lateralRatio, 0.65F, 0.001F));
        CHECK(Near(defaults.tuning.upRatio, 0.80F, 0.001F));
        CHECK(Near(defaults.tuning.downRatio, 0.45F, 0.001F));
        CHECK(Near(defaults.tuning.settleTime, 0.40F, 0.001F));
        CHECK(Near(defaults.tuning.stickCurve, 1.35F, 0.001F));
        CHECK(defaults.brakeKey == "X");
        CHECK(Near(defaults.tuning.accelFadeExponent, 1.85F, 0.001F));
        CHECK(Near(defaults.tuning.momentum, 1.0F, 0.001F));
        CHECK(defaults.tuning.boostEnabled);
        CHECK(defaults.tuning.gEffectsEnabled);
        CHECK(defaults.tuning.gBlackoutControls);
        CHECK(Near(defaults.tuning.gToleranceUp, 6.0F, 0.01F));
        CHECK(Near(defaults.tuning.gToleranceDown, 3.0F, 0.01F));

        auto edited = defaults;
        edited.scope = DecoupledScope::AllShips;
        edited.activation = DecoupledActivation::ManualToggle;
        edited.defaultMode = DecoupledFlightMode::FullNewtonian;
        edited.inputMode = LongitudinalInputMode::UnipolarThrottle;
        edited.brakeMode = BrakeMode::Latched;
        edited.coupledAssist = true;
        edited.useBayTuning = false;
        edited.showHudMarker = false;
        edited.toggleButton = ParseShipBinding("DecoupledToggle", "VKB@5");
        edited.boostButton = ParseShipBinding("DecoupledBoost", "VKB@9");
        edited.coupledToggleButton = ParseShipBinding("DecoupledCoupledToggle", "VKB@10");
        edited.toggleKey = "Ctrl+F7";
        edited.boostKey = "B";
        edited.tuning.accelerationScale = 1.4F;
        edited.tuning.rcsScale = 1.5F;
        edited.tuning.accelFadeExponent = 2.5F;
        edited.tuning.momentum = 0.65F;
        edited.tuning.boostMultiplier = 2.8F;
        edited.tuning.boostHeatTime = 4.5F;
        edited.tuning.boostCoolTime = 8.0F;
        edited.tuning.brakeOverride = 0.25F;
        edited.tuning.gEffectsEnabled = false;
        edited.tuning.gBlackoutControls = false;
        edited.tuning.gToleranceUp = 8.5F;
        edited.tuning.gToleranceDown = 4.2F;
        edited.forward.binding = ParseAxisBinding("DecoupledForward", "Left@0x31");
        edited.forward.shape.invert = true;
        edited.pitch.binding = ParseAxisBinding("DecoupledPitch", "Right@0x31");
        edited.yaw.binding = ParseAxisBinding("DecoupledYaw", "Right@0x30");
        edited.roll.binding = ParseAxisBinding("DecoupledRoll", "Right@0x35");
        edited.arrowBespokeInputs = true;
        edited.arrowInputMode = ArrowLongitudinalMode::CenteredDualStick;
        edited.arrowBoostButton = ParseShipBinding("ArrowBoost", "Right@3");
        edited.arrowBrakeButton = ParseShipBinding("ArrowBrake", "Left@4");
        edited.arrowForward.binding = ParseAxisBinding("ArrowForward", "Left@0x33");
        edited.arrowLateral.binding = ParseAxisBinding("ArrowLateral", "Left@0x30");
        edited.arrowVertical.binding = ParseAxisBinding("ArrowVertical", "Left@0x32");
        edited.arrowPitch.binding = ParseAxisBinding("ArrowPitch", "Right@0x32");
        edited.arrowYaw.binding = ParseAxisBinding("ArrowYaw", "Right@0x33");
        edited.arrowRoll.binding = ParseAxisBinding("ArrowRoll", "Right@0x34");
        ToggleEnabledShip(edited, "0x0012ABCD");

        IniValues ini;
        for (const auto& entry : WriteDecoupledFlightConfig(edited)) {
            ini.Set(entry.section, entry.key, entry.value);
        }
        const auto loaded = LoadDecoupledFlightConfig(ini);
        CHECK(loaded.scope == DecoupledScope::AllShips);
        CHECK(loaded.activation == DecoupledActivation::ManualToggle);
        CHECK(loaded.defaultMode == DecoupledFlightMode::FullNewtonian);
        CHECK(loaded.inputMode == LongitudinalInputMode::UnipolarThrottle);
        CHECK(loaded.brakeMode == BrakeMode::Latched);
        CHECK(loaded.coupledAssist);
        CHECK(!loaded.useBayTuning);
        CHECK(!loaded.showHudMarker);
        CHECK(loaded.toggleButton.channel == "button/4");
        CHECK(loaded.boostButton.channel == "button/8");
        CHECK(loaded.coupledToggleButton.channel == "button/9");
        CHECK(loaded.toggleKey == "Ctrl+F7");
        CHECK(loaded.boostKey == "B");
        CHECK(Near(loaded.tuning.accelerationScale, 1.4F, 0.01F));
        CHECK(Near(loaded.tuning.rcsScale, 1.5F, 0.01F));
        CHECK(Near(loaded.tuning.accelFadeExponent, 2.5F, 0.01F));
        CHECK(Near(loaded.tuning.momentum, 0.65F, 0.01F));
        CHECK(Near(loaded.tuning.boostMultiplier, 2.8F, 0.01F));
        CHECK(Near(loaded.tuning.boostHeatTime, 4.5F, 0.01F));
        CHECK(Near(loaded.tuning.boostCoolTime, 8.0F, 0.01F));
        CHECK(Near(loaded.tuning.brakeOverride, 0.25F, 0.01F));
        CHECK(!loaded.tuning.gEffectsEnabled);
        CHECK(!loaded.tuning.gBlackoutControls);
        CHECK(Near(loaded.tuning.gToleranceUp, 8.5F, 0.05F));
        CHECK(Near(loaded.tuning.gToleranceDown, 4.2F, 0.05F));
        CHECK(loaded.forward.binding.status == BindingStatus::Bound);
        CHECK(loaded.forward.shape.invert);
        CHECK(loaded.pitch.binding.status == BindingStatus::Bound);
        CHECK(loaded.yaw.binding.status == BindingStatus::Bound);
        CHECK(loaded.roll.binding.status == BindingStatus::Bound);
        CHECK(loaded.arrowBespokeInputs);
        CHECK(loaded.arrowInputMode == ArrowLongitudinalMode::CenteredDualStick);
        CHECK(loaded.arrowBoostButton.channel == "button/2");
        CHECK(loaded.arrowBrakeButton.channel == "button/3");
        CHECK(loaded.arrowForward.binding.status == BindingStatus::Bound);
        CHECK(loaded.arrowLateral.binding.status == BindingStatus::Bound);
        CHECK(loaded.arrowVertical.binding.status == BindingStatus::Bound);
        CHECK(loaded.arrowPitch.binding.status == BindingStatus::Bound);
        CHECK(loaded.arrowYaw.binding.status == BindingStatus::Bound);
        CHECK(loaded.arrowRoll.binding.status == BindingStatus::Bound);
        CHECK(HasEnabledShip(loaded, "0X0012abcd"));
        return true;
    }

    bool DualStickCoastingAndFighterRatios()
    {
        DecoupledFlightConfig cfg;
        cfg.tuning.stickCurve = 1.0F;
        FlightConfig fc;
        FlightFrame ff{};
        ff.splitActive = true;
        ff.splitStrafe = 0.5F;
        ff.verticalActive = true;
        ff.vertical = -0.5F;

        const auto centered = EvaluateDualStickThrust(cfg, std::nullopt, 0.0F, fc, ff, std::nullopt, std::nullopt);
        CHECK(Near(centered.y, 0.0F, 0.001F));
        CHECK(Near(centered.x, 0.5F, 0.001F));
        CHECK(Near(centered.z, -0.5F, 0.001F));

        DecoupledPhysicsState phys;
        DecoupledTuning tuning;
        tuning.useArrowBaseline = true;
        tuning.jerkLimit = 0.0F;
        tuning.gEffectsEnabled = false;
        tuning.accelFadeExponent = 0.0F;
        tuning.momentum = 0.0F;

        auto in = MakeBaseInput();
        // Tri-chording: full forward + lateral + up must add independently (not normalize).
        in.thrustInput = { 1.0F, 1.0F, 1.0F };
        auto out = StepDecoupledFlight(phys, in, tuning, IdentityMat(), 0.5F);
        CHECK(!out.fault);
        // Base 60.0 * (lateral 0.65, forward 1.00, up 0.80) = (39.0, 60.0, 48.0) m/s^2.
        CHECK(Near(out.localAccel.x, 39.0F, 0.1F));
        CHECK(Near(out.localAccel.y, 60.0F, 0.1F));
        CHECK(Near(out.localAccel.z, 48.0F, 0.1F));
        CHECK(out.forwardSpeed > 25.0F);

        // Release thrust and turn 90 deg yaw: world velocity preserved.
        const float wx = out.worldVelocity.x;
        const float wy = out.worldVelocity.y;
        const float wz = out.worldVelocity.z;
        in.thrustInput = {};
        in.localVelocity = out.localVelocity;
        out = StepDecoupledFlight(phys, in, tuning, Yaw90Delta(), 0.5F);
        CHECK(!out.resynced);
        CHECK(Near(out.worldVelocity.x, wx, 0.05F));
        CHECK(Near(out.worldVelocity.y, wy, 0.05F));
        CHECK(Near(out.worldVelocity.z, wz, 0.05F));
        return true;
    }

    bool AccelerationFadeMomentumParityAndBleed()
    {
        DecoupledPhysicsState phys;
        DecoupledTuning tuning;
        tuning.useArrowBaseline = true;
        tuning.jerkLimit = 0.0F;
        tuning.gEffectsEnabled = false;
        tuning.maxSpeed = 600.0F;
        tuning.accelFadeExponent = 2.0F;
        tuning.momentum = 1.0F;
        tuning.overspeedBleedTime = 2.0F;

        auto in = MakeBaseInput();
        in.thrustInput = { 0.0F, 1.0F, 0.0F };
        float lowSpeedAccel = 0.0F;
        float highSpeedAccel = 0.0F;
        for (int step = 0; step < 300; ++step) {
            in.localVelocity = step == 0 ? Vec3{} : in.localVelocity;
            auto out = StepDecoupledFlight(phys, in, tuning, IdentityMat(), 0.05F);
            in.localVelocity = out.localVelocity;
            if (step == 0) lowSpeedAccel = out.localAccel.y;
            if (out.speed >= 450.0F && highSpeedAccel == 0.0F) highSpeedAccel = out.localAccel.y;
        }
        // Fade slows acceleration as speed climbs toward 600 m/s top cap, without overshooting cap.
        CHECK(lowSpeedAccel > 45.0F);
        CHECK(highSpeedAccel > 0.0F && highSpeedAccel < lowSpeedAccel * 0.55F);
        CHECK(in.localVelocity.y <= 600.1F);

        // Parity helpers behave monotonically.
        const float brakeLow = MirroredBraking(100.0F, 600.0F, 51.0F, 2.0F);
        const float brakeHigh = MirroredBraking(500.0F, 600.0F, 51.0F, 2.0F);
        CHECK(brakeLow > brakeHigh);
        const float sideLow = ParityAcceleration(100.0F, 600.0F, 51.0F, 2.0F);
        const float sideHigh = ParityAcceleration(500.0F, 600.0F, 51.0F, 2.0F);
        CHECK(sideLow > 48.0F && sideHigh > 20.0F);

        // Overspeed bleed decays speed smoothly back toward cap without going under.
        phys.Reset();
        in.thrustInput = {};
        in.localVelocity = { 0.0F, 800.0F, 0.0F };
        for (int step = 0; step < 120; ++step) {
            auto out = StepDecoupledFlight(phys, in, tuning, IdentityMat(), 0.05F);
            in.localVelocity = out.localVelocity;
            CHECK(out.speed >= 599.9F);
        }
        CHECK(in.localVelocity.y < 615.0F);
        return true;
    }

    bool CruiseDoesNotRaiseShipLimits()
    {
        DecoupledPhysicsState phys;
        DecoupledTuning tuning;
        tuning.jerkLimit = 0.0F; // Expose the actual thrust limit on the first frame.
        tuning.gEffectsEnabled = false;
        auto in = MakeBaseInput();
        in.thrustInput.y = 1.0F;
        const auto before = StepDecoupledFlight(phys, in, tuning, IdentityMat(), 0.05F);
        CHECK(Near(before.localAccel.y, 60.0F));

        // Same ship, stock integrator during Cruise, then several stale frames on return.
        phys.BreakContinuity();
        auto stale = in;
        stale.limits.y = 6000.0F;
        stale.boostSpeed = 9000.0F;
        for (int i = 0; i < 5; ++i) {
            const auto resumed = StepDecoupledFlight(phys, stale, tuning, IdentityMat(), 0.05F);
            CHECK(!resumed.fault && Near(resumed.localAccel.y, before.localAccel.y));
        }
        in.localVelocity.y = in.boostSpeed;
        const auto capped = StepDecoupledFlight(phys, in, tuning, IdentityMat(), 0.05F);
        CHECK(capped.capActive && Near(capped.localAccel.y, 0.0F));
        in.localVelocity = {};
        const auto after = StepDecoupledFlight(phys, in, tuning, IdentityMat(), 0.05F);
        CHECK(Near(after.localAccel.y, before.localAccel.y));

        // A delayed spike outside the handoff window must also clear on the next good sample.
        for (int i = 0; i < 12; ++i) {
            CHECK(!StepDecoupledFlight(phys, in, tuning, IdentityMat(), 0.05F).fault);
        }
        stale.thrustInput = {};
        CHECK(!StepDecoupledFlight(phys, stale, tuning, IdentityMat(), 0.05F).fault);
        const auto recovered = StepDecoupledFlight(phys, in, tuning, IdentityMat(), 0.05F);
        CHECK(Near(recovered.localAccel.y, before.localAccel.y));
        CHECK(Near(phys.boostCap, in.boostSpeed));

        // A real ship change must still pick up the new ship's performance immediately.
        phys.Reset();
        in.limits.y = 95.0F;
        in.boostSpeed = 800.0F;
        const auto other = StepDecoupledFlight(phys, in, tuning, IdentityMat(), 0.05F);
        CHECK(Near(other.localAccel.y, 95.0F));
        return true;
    }

    bool BoostHeatOverheatAndRelight()
    {
        BoostBudget budget;
        DecoupledTuning tuning;
        tuning.boostEnabled = true;
        tuning.boostMultiplier = 2.2F;
        tuning.boostHeatTime = 4.0F;
        tuning.boostCoolTime = 4.0F;
        tuning.boostCoolDelay = 0.5F;
        tuning.boostRelightLevel = 0.30F;
        tuning.boostColdStrength = 0.50F;
        tuning.boostHotZone = 0.70F;

        const auto cold = StepBoostBudget(budget, tuning, true, 0.1F);
        CHECK(cold.active);
        // Cold strength ~0.5 => mul ~1.6.
        CHECK(cold.multiplier > 1.55F && cold.multiplier < 1.70F);

        // Burn into hot zone (0.70+) where multiplier reaches full 2.2x.
        BoostStepResult hot{};
        for (int i = 0; i < 30; ++i) {
            hot = StepBoostBudget(budget, tuning, true, 0.1F);
        }
        CHECK(budget.heat >= 0.70F && !budget.overheated);
        CHECK(Near(hot.multiplier, 2.2F, 0.02F));

        // Burn to overheat lockout.
        for (int i = 0; i < 15; ++i) {
            static_cast<void>(StepBoostBudget(budget, tuning, true, 0.1F));
        }
        CHECK(budget.overheated);
        const auto locked = StepBoostBudget(budget, tuning, true, 0.1F);
        CHECK(!locked.active && Near(locked.multiplier, 1.0F, 0.001F));

        // Hold cooling: stays locked out during 0.5s delay and above 0.30 relight, then relights on release/cooling.
        for (int i = 0; i < 40; ++i) {
            static_cast<void>(StepBoostBudget(budget, tuning, false, 0.1F));
        }
        CHECK(!budget.overheated && budget.heat <= 0.30F);
        const auto relit = StepBoostBudget(budget, tuning, true, 0.1F);
        CHECK(relit.active && relit.multiplier > 1.0F);
        return true;
    }

    bool ParkingBrakeLatchedVsHeldYielding()
    {
        DecoupledPhysicsState phys;
        DecoupledTuning tuning;
        tuning.useArrowBaseline = true;
        tuning.gEffectsEnabled = false;
        tuning.jerkLimit = 0.0F;
        tuning.accelFadeExponent = 0.0F;
        tuning.momentum = 0.0F;
        tuning.brakeOverride = 0.10F;

        auto in = MakeBaseInput();
        in.localVelocity = { 20.0F, 40.0F, 0.0F };
        in.parkingBrake = true;
        in.brakeYielding = false;
        in.thrustInput = { 1.0F, 1.0F, 0.0F }; // Latched brake ignores pilot translation.

        DecoupledStepOutput out{};
        for (int i = 0; i < 160; ++i) {
            out = StepDecoupledFlight(phys, in, tuning, IdentityMat(), 0.05F);
            in.localVelocity = out.localVelocity;
        }
        CHECK(Near(out.speed, 0.0F, 0.05F));

        // Held yielding brake from rest lets pilot creep forward with 10% override.
        in.brakeYielding = true;
        out = StepDecoupledFlight(phys, in, tuning, IdentityMat(), 0.25F);
        CHECK(out.forwardSpeed > 0.5F && out.forwardSpeed < 5.0F);

        // Boost-assisted space braking decelerates faster while moving, and stops heating at zero speed.
        DecoupledPhysicsState physNoBoost;
        DecoupledPhysicsState physBoost;
        auto unboostedIn = MakeBaseInput();
        unboostedIn.localVelocity = { 0.0F, 300.0F, 0.0F };
        unboostedIn.parkingBrake = true;
        unboostedIn.brakeYielding = true;
        unboostedIn.boostRequested = false;

        auto boostedIn = unboostedIn;
        boostedIn.boostRequested = true;
        const auto noBoostOut = StepDecoupledFlight(physNoBoost, unboostedIn, tuning, IdentityMat(), 0.5F);
        const auto boostOut = StepDecoupledFlight(physBoost, boostedIn, tuning, IdentityMat(), 0.5F);
        CHECK(boostOut.boostActive);
        CHECK(boostOut.forwardSpeed < noBoostOut.forwardSpeed - 10.0F);

        DecoupledPhysicsState physStopped;
        auto stoppedIn = MakeBaseInput();
        stoppedIn.localVelocity = {};
        stoppedIn.parkingBrake = true;
        stoppedIn.boostRequested = true;
        const auto stoppedOut = StepDecoupledFlight(physStopped, stoppedIn, tuning, IdentityMat(), 0.5F);
        CHECK(!stoppedOut.boostActive && Near(stoppedOut.boostHeat, 0.0F, 0.001F));
        return true;
    }

    bool GSimulationBlackoutAndNegativeGRedout()
    {
        DecoupledPhysicsState phys;
        DecoupledTuning tuning;
        tuning.useArrowBaseline = true;
        tuning.accelerationScale = 2.5F;
        tuning.upRatio = 1.0F;
        tuning.downRatio = 1.0F;
        tuning.rcsScale = 1.0F;
        tuning.jerkLimit = 0.0F;
        tuning.accelFadeExponent = 0.0F;
        tuning.momentum = 0.0F;
        tuning.gEffectsEnabled = true;
        tuning.gBlackoutControls = true;
        tuning.gToleranceUp = 6.0F;
        tuning.gToleranceDown = 3.0F;
        tuning.gOnset = 2.0F;
        tuning.gRecovery = 2.0F;

        auto in = MakeBaseInput();
        in.thrustInput = { 0.0F, 0.0F, 1.0F }; // +Gz upward acceleration (~15 g > 6 g tol)
        DecoupledStepOutput out{};
        for (int i = 0; i < 40; ++i) {
            out = StepDecoupledFlight(phys, in, tuning, IdentityMat(), 0.1F);
            in.localVelocity = out.localVelocity;
        }
        CHECK(out.gEffects.blackout);
        CHECK(Near(out.gEffects.controlScale, 0.0F, 0.001F));
        CHECK(out.gEffects.red < 0.05F);
        CHECK(out.gEffects.fade > 0.5F);

        // Next step while blacked out: pilot thrust is suppressed to zero even while stick is held.
        out = StepDecoupledFlight(phys, in, tuning, IdentityMat(), 0.1F);
        CHECK(Near(out.localAccel.z, 0.0F, 0.01F));
        // Release stick and recover below wake threshold.
        in.thrustInput = {};
        for (int i = 0; i < 20; ++i) {
            out = StepDecoupledFlight(phys, in, tuning, IdentityMat(), 0.1F);
        }
        CHECK(!out.gEffects.blackout);

        // Negative-G (-Gz) builds redout vignette polarity.
        phys.Reset();
        in.localVelocity = {};
        in.thrustInput = { 0.0F, 0.0F, -1.0F };
        for (int i = 0; i < 3; ++i) {
            out = StepDecoupledFlight(phys, in, tuning, IdentityMat(), 0.1F);
            in.localVelocity = out.localVelocity;
        }
        CHECK(out.gEffects.gVertical < -5.0F);
        CHECK(out.gEffects.red > 0.5F);
        return true;
    }

    bool ShipPolicyAndBayModes()
    {
        DecoupledFlightConfig cfg;
        cfg.scope = DecoupledScope::ArrowAndTagged;
        cfg.activation = DecoupledActivation::AutoEngage;
        cfg.useBayTuning = true;
        ToggleEnabledShip(cfg, "0x00001000");

        CHECK(DetermineInitialShipMode(cfg, true, "0x02003000", true, 0) == DecoupledFlightMode::Off);
        CHECK(DetermineInitialShipMode(cfg, true, "0x02003000", true, 1) == DecoupledFlightMode::Decoupled);
        CHECK(DetermineInitialShipMode(cfg, true, "0x02003000", true, 2) == DecoupledFlightMode::FullNewtonian);
        CHECK(DetermineInitialShipMode(cfg, false, "0x00009999", true, 1) == DecoupledFlightMode::Off);
        CHECK(DetermineInitialShipMode(cfg, false, "0x00001000", true, 1) == DecoupledFlightMode::Decoupled);

        cfg.scope = DecoupledScope::AllShips;
        CHECK(DetermineInitialShipMode(cfg, false, "0x00009999", false, 0) == DecoupledFlightMode::Decoupled);

        cfg.activation = DecoupledActivation::ManualToggle;
        CHECK(DetermineInitialShipMode(cfg, true, "0x02003000", true, 2) == DecoupledFlightMode::Off);
        return true;
    }

    bool BespokeArrowAnd6DofInputRouting()
    {
        DecoupledFlightConfig cfg;
        cfg.tuning.stickCurve = 1.0F;
        cfg.inputMode = LongitudinalInputMode::UnipolarThrottle;
        cfg.forward.binding = ParseAxisBinding("DecoupledForward", "Left@0x31");
        cfg.forward.shape.deadzone = 0.0F;
        cfg.pitch.binding = ParseAxisBinding("DecoupledPitch", "Right@0x31");
        cfg.pitch.shape.deadzone = 0.0F;

        FlightConfig fc;
        FlightFrame ff{};
        ff.throttleBound = true;
        ff.throttle = 0.7F;
        ff.boost = true; // Native throttle parked in boost zone must NOT trigger boost when dedicated 6DoF fwd is bound.
        ff.pitchYawBound = true;
        ff.pitch = 0.25F;
        ff.yaw = -0.35F;
        ff.splitRoll = 0.15F;

        DecoupledAxisSamples decSamples{ -0.4F, std::nullopt, std::nullopt, 0.6F, std::nullopt, std::nullopt };
        DecoupledAxisSamples arrowSamples{ 0.9F, 0.5F, -0.3F, -0.8F, 0.2F, 0.7F };

        // 1. Dedicated DecoupledForward + DecoupledPitch take priority over native throttle/flight axes, and disable boost zone.
        const auto decOnly = EvaluateDecoupledInputs(cfg, false, decSamples, arrowSamples, 0.9F, fc, ff, false);
        CHECK(Near(decOnly.thrust.y, -0.4F, 0.001F));
        CHECK(!decOnly.allowThrottleBoostZone);
        CHECK(Near(decOnly.rotation.x, 0.6F, 0.001F));
        CHECK(Near(decOnly.rotation.z, -0.35F, 0.001F)); // Unbound DecoupledYaw falls back to native yaw.
        CHECK(Near(decOnly.rotation.y, 0.15F, 0.001F));  // Unbound DecoupledRoll falls back to native roll.

        // 2. Unipolar fallback when DecoupledForward is unbound enables allowThrottleBoostZone.
        DecoupledFlightConfig unipolarCfg = cfg;
        unipolarCfg.forward.binding = {};
        const auto unipolar = EvaluateDecoupledInputs(unipolarCfg, false, {}, {}, 0.7F, fc, ff, false);
        CHECK(Near(unipolar.thrust.y, 0.7F, 0.001F));
        CHECK(unipolar.allowThrottleBoostZone);

        // 3. Arrow bespoke disabled on Arrow still ignores Arrow* axes.
        cfg.arrowBespokeInputs = false;
        cfg.arrowForward.binding = ParseAxisBinding("ArrowForward", "Left@0x33");
        cfg.arrowForward.shape.deadzone = 0.0F;
        const auto arrowDisabled = EvaluateDecoupledInputs(cfg, true, decSamples, arrowSamples, 0.9F, fc, ff, false);
        CHECK(Near(arrowDisabled.thrust.y, -0.4F, 0.001F));

        // 4. Arrow bespoke enabled on Arrow overrides per-axis for bound Arrow* axes, falling back to Decoupled* then native.
        cfg.arrowBespokeInputs = true;
        cfg.arrowLateral.binding = ParseAxisBinding("ArrowLateral", "Left@0x30");
        cfg.arrowLateral.shape.deadzone = 0.0F;
        cfg.arrowPitch.binding = ParseAxisBinding("ArrowPitch", "Right@0x32");
        cfg.arrowPitch.shape.deadzone = 0.0F;
        const auto arrowOnArrow = EvaluateDecoupledInputs(cfg, true, decSamples, arrowSamples, 0.9F, fc, ff, false);
        CHECK(Near(arrowOnArrow.thrust.y, 0.9F, 0.001F));
        CHECK(Near(arrowOnArrow.thrust.x, 0.5F, 0.001F));
        CHECK(Near(arrowOnArrow.thrust.z, 0.0F, 0.001F));   // ArrowVertical/DecoupledVertical/native all unbound -> 0.
        CHECK(Near(arrowOnArrow.rotation.x, -0.8F, 0.001F)); // Bound ArrowPitch overrides DecoupledPitch.
        CHECK(Near(arrowOnArrow.rotation.z, -0.35F, 0.001F)); // Unbound ArrowYaw/DecoupledYaw -> native yaw.
        CHECK(!arrowOnArrow.allowThrottleBoostZone);

        // 5. Same config on a non-Arrow ship ignores Arrow* axes.
        const auto arrowOnOther = EvaluateDecoupledInputs(cfg, false, decSamples, arrowSamples, 0.9F, fc, ff, false);
        CHECK(Near(arrowOnOther.thrust.y, -0.4F, 0.001F));
        CHECK(Near(arrowOnOther.thrust.x, 0.0F, 0.001F));
        CHECK(Near(arrowOnOther.rotation.x, 0.6F, 0.001F));

        // 6. hasStickStrafe tracks whether native, 6DoF, or Arrow strafe axes are bound (for KBM Space+W/S fallback).
        DecoupledFlightConfig noStrafeCfg;
        FlightConfig noStrafeFc;
        CHECK(!EvaluateDecoupledInputs(noStrafeCfg, false, {}, {}, std::nullopt, noStrafeFc, {}, true).hasStickStrafe);
        FlightConfig nativeStrafeFc;
        nativeStrafeFc.strafeLateral = ParseAxisBinding("StrafeSideways", "Left@0x30");
        CHECK(EvaluateDecoupledInputs(noStrafeCfg, false, {}, {}, std::nullopt, nativeStrafeFc, {}, true).hasStickStrafe);
        DecoupledFlightConfig decStrafeCfg;
        decStrafeCfg.vertical.binding = ParseAxisBinding("DecoupledVertical", "Left@0x31");
        CHECK(EvaluateDecoupledInputs(decStrafeCfg, false, {}, {}, std::nullopt, noStrafeFc, {}, true).hasStickStrafe);
        DecoupledFlightConfig arrowStrafeCfg;
        arrowStrafeCfg.arrowBespokeInputs = true;
        arrowStrafeCfg.arrowLateral.binding = ParseAxisBinding("ArrowLateral", "Left@0x30");
        CHECK(!EvaluateDecoupledInputs(arrowStrafeCfg, false, {}, {}, std::nullopt, noStrafeFc, {}, true).hasStickStrafe);
        CHECK(EvaluateDecoupledInputs(arrowStrafeCfg, true, {}, {}, std::nullopt, noStrafeFc, {}, true).hasStickStrafe);
        return true;
    }

    bool TviProjectionThrusterVfxAndAntiDoubleSteer()
    {
        // 1. ProjectTviToScreen: forward velocity stays inside screen and scales by ultrawide aspect.
        const auto fwdWide = ProjectTviToScreen({ 40.0F, 100.0F, 20.0F }, 21.0F / 9.0F, 0.55F);
        const auto fwd16x9 = ProjectTviToScreen({ 40.0F, 100.0F, 20.0F }, 16.0F / 9.0F, 0.55F);
        CHECK(!fwdWide.retrograde && !fwdWide.clamped);
        CHECK(fwdWide.ndcX > 0.0F && fwdWide.ndcY > 0.0F);
        CHECK(fwdWide.ndcX < fwd16x9.ndcX); // Wider horizontal FOV -> smaller NDC X for same slip angle.
        CHECK(Near(fwdWide.ndcY, fwd16x9.ndcY, 0.001F));

        // Large sideways drift clamps cleanly onto the FOV border [-1, 1].
        const auto offScreen = ProjectTviToScreen({ 200.0F, 20.0F, 0.0F }, 21.0F / 9.0F, 0.55F);
        CHECK(!offScreen.retrograde && offScreen.clamped);
        CHECK(Near(offScreen.ndcX, 1.0F, 0.001F));

        // Retrograde velocity sets retrograde=true and projects anti-velocity direction.
        const auto retro = ProjectTviToScreen({ 0.0F, -100.0F, 0.0F }, 21.0F / 9.0F, 0.55F);
        CHECK(retro.retrograde && !retro.clamped);
        CHECK(Near(retro.ndcX, 0.0F, 0.001F) && Near(retro.ndcY, 0.0F, 0.001F));
        const auto retroOff = ProjectTviToScreen({ 30.0F, -100.0F, 0.0F }, 16.0F / 9.0F, 0.55F);
        CHECK(retroOff.retrograde && retroOff.ndcX < 0.0F);

        // 2. thrusterFire reflects coasting (0), active thrust (+), and space braking (-).
        DecoupledPhysicsState phys;
        DecoupledTuning tuning;
        tuning.useArrowBaseline = true;
        tuning.jerkLimit = 0.0F;
        tuning.gEffectsEnabled = false;
        tuning.accelFadeExponent = 0.0F;
        tuning.momentum = 0.0F;

        auto in = MakeBaseInput();
        in.thrustInput = { 0.0F, 0.0F, 0.0F };
        auto coast = StepDecoupledFlight(phys, in, tuning, IdentityMat(), 0.05F);
        CHECK(Near(coast.thrusterFire.x, 0.0F, 0.001F));
        CHECK(Near(coast.thrusterFire.y, 0.0F, 0.001F));
        CHECK(Near(coast.thrusterFire.z, 0.0F, 0.001F));

        in.thrustInput = { 1.0F, 1.0F, 1.0F };
        auto burn = StepDecoupledFlight(phys, in, tuning, IdentityMat(), 0.05F);
        CHECK(burn.thrusterFire.x > 0.9F && burn.thrusterFire.y > 0.9F && burn.thrusterFire.z > 0.9F);

        // Space brake while moving forward fires retro (-) thruster VFX.
        in.thrustInput = {};
        in.localVelocity = { 0.0F, 100.0F, 0.0F };
        in.parkingBrake = true;
        in.brakeYielding = true;
        auto brakeOut = StepDecoupledFlight(phys, in, tuning, IdentityMat(), 0.05F);
        CHECK(brakeOut.thrusterFire.y < -0.9F);

        // 3. Anti-double-steer suppresses nativeTargetAng when suppressNativePitchYaw / suppressNativeRoll are true.
        phys.Reset();
        auto steerIn = MakeBaseInput();
        steerIn.nativeTargetAng = { 0.5F, 0.5F, 0.5F };
        steerIn.rotationInput = { 0.2F, 0.0F, 0.2F };
        steerIn.suppressNativePitchYaw = true;
        steerIn.suppressNativeRoll = true;
        const auto steerOutA = StepDecoupledFlight(phys, steerIn, tuning, IdentityMat(), 0.5F);
        phys.Reset();
        steerIn.nativeTargetAng = {};
        const auto steerOutB = StepDecoupledFlight(phys, steerIn, tuning, IdentityMat(), 0.5F);
        CHECK(Near(steerOutA.angularVelocity.x, steerOutB.angularVelocity.x, 0.001F));
        CHECK(Near(steerOutA.angularVelocity.y, 0.0F, 0.001F));
        CHECK(Near(steerOutA.angularVelocity.z, steerOutB.angularVelocity.z, 0.001F));

        // 4. Non-Arrow ships ignore nativeBoost's doubled in.limits.y once base limit is captured.
        DecoupledPhysicsState shipPhys;
        DecoupledTuning shipTuning = tuning;
        shipTuning.useArrowBaseline = false;
        shipTuning.boostMultiplier = 2.0F;
        shipTuning.boostColdStrength = 1.0F;
        auto shipIn = MakeBaseInput();
        shipIn.limits = { 30.0F, 50.0F, 30.0F };
        shipIn.thrustInput = { 0.0F, 1.0F, 0.0F };
        shipIn.nativeBoost = false;
        const auto baseStep = StepDecoupledFlight(shipPhys, shipIn, shipTuning, IdentityMat(), 0.05F);
        CHECK(Near(baseStep.localAccel.y, 50.0F, 0.5F));

        shipIn.localVelocity = baseStep.localVelocity;
        shipIn.nativeBoost = true;
        shipIn.limits = { 60.0F, 100.0F, 60.0F }; // Game doubles limits when SetBoostActive(true) is running.
        shipIn.boostRequested = true;
        const auto boostedStep = StepDecoupledFlight(shipPhys, shipIn, shipTuning, IdentityMat(), 0.05F);
        // Should be 2x captured base (100 m/s^2), NOT 2x doubled limit (200 m/s^2).
        CHECK(Near(boostedStep.localAccel.y, 100.0F, 1.0F));
        return true;
    }
}

int main()
{
    if (!ConfigRoundTrip()) return 1;
    if (!DualStickCoastingAndFighterRatios()) return 1;
    if (!AccelerationFadeMomentumParityAndBleed()) return 1;
    if (!CruiseDoesNotRaiseShipLimits()) return 1;
    if (!BoostHeatOverheatAndRelight()) return 1;
    if (!ParkingBrakeLatchedVsHeldYielding()) return 1;
    if (!GSimulationBlackoutAndNegativeGRedout()) return 1;
    if (!ShipPolicyAndBayModes()) return 1;
    if (!BespokeArrowAnd6DofInputRouting()) return 1;
    if (!TviProjectionThrusterVfxAndAntiDoubleSteer()) return 1;
    return 0;
}
