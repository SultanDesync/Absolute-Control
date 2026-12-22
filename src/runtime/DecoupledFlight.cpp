#include "runtime/DecoupledFlight.h"

#include "EvidenceLog.h"
#include "ui/FlightMarkerMenu.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace AbsoluteControl::Runtime::DecoupledFlight
{
    namespace
    {
        namespace Log = AbsoluteControlPanelResearch::EvidenceLog;
        namespace Hud = AbsoluteControlPanelResearch::Ui::FlightMarkerMenu;

        constexpr std::uint64_t kStateUpdateId = 125837;
        constexpr std::uint64_t kIntegrateId = 125835;
        constexpr std::uint64_t kEulerId = 147128;
        constexpr std::uint64_t kGetShipStateId = 57413;
        constexpr std::uint64_t kCruiseId = 1141301;
        constexpr std::uint64_t kFarTravelAId = 828574;
        constexpr std::uint64_t kFarTravelBId = 828575;
        constexpr std::size_t kIntegrateCallOffset = 0x177;

        using IntegrateFn = void (*)(void*, float);
        using EulerToMatrixFn = void (*)(float*, float, float, float);

        IntegrateFn g_stockIntegrate{};
        EulerToMatrixFn g_euler{};
        const std::uint8_t* g_cruise{};
        const std::uint32_t* g_farTravelA{};
        const std::uint32_t* g_farTravelB{};

        std::atomic<bool> g_installTried{ false };
        std::atomic<bool> g_installed{ false };
        std::atomic<void*> g_playerState{ nullptr };
        std::atomic<std::uint64_t> g_lastPollNs{ 0 };
        std::atomic<bool> g_pollInFlight{ false };

        // Lock-free seqlock-guarded command frame read by physics worker pool.
        std::atomic<std::uint64_t> g_cmdSeq{ 0 };
        CommandFrame g_cmdData{};
        std::atomic<bool> g_allowed{ false };

        // Physics worker state (player ship updates never overlap across worker threads).
        void* g_lastStatePtr{ nullptr };
        DecoupledPhysicsState g_phys{};
        CommandFrame g_cachedCmd{};
        std::atomic<std::uint64_t> g_faults{ 0 };

        // Latest telemetry for menu / diagnostics.
        std::atomic<bool> g_telActive{ false };
        std::atomic<float> g_telSpeed{ 0.0F };
        std::atomic<float> g_telFwdSpeed{ 0.0F };
        std::atomic<float> g_telBoostHeat{ 0.0F };
        std::atomic<bool> g_telBoostOverheated{ false };
        std::atomic<float> g_telGTotal{ 0.0F };
        std::atomic<float> g_telGVertical{ 0.0F };
        std::atomic<float> g_telGLoad{ 0.0F };
        std::atomic<bool> g_telGBlackout{ false };

        std::atomic<float> g_vfxFwd{ 0.0F };
        std::atomic<float> g_vfxLat{ 0.0F };
        std::atomic<float> g_vfxVert{ 0.0F };
        std::atomic<bool> g_vfxBoost{ false };

        // Game-thread cached RCSF / Parasite forms.
        struct BayForms
        {
            bool lookedUp{ false };
            RE::BGSKeyword* parasiteFighterKw{};
            RE::TESForm* arrowShipBase{};
            RE::TESForm* niskaShipBase{};
            RE::TESGlobal* acLinkGlobal{};
            RE::TESGlobal* arrowModeGlobal{};
            RE::TESGlobal* arrowThrustGlobal{};
            RE::TESGlobal* arrowRcsGlobal{};
            RE::TESGlobal* arrowTurnGlobal{};
            RE::TESGlobal* arrowMomentumGlobal{};
            RE::TESGlobal* arrowMaxSpeedGlobal{};
            RE::ActorValueInfo* boostFuelAv{};
        };

        BayForms g_bayForms;
        std::mutex g_shipMutex;
        ShipContextSnapshot g_shipContext;
        std::uint32_t g_lastLoggedShipId{ 0 };

        Vec3 ReadVec3(const std::uint8_t* base, std::size_t offset) noexcept
        {
            Vec3 value;
            std::memcpy(&value, base + offset, sizeof(value));
            return value;
        }

        void WriteVec3(std::uint8_t* base, std::size_t offset, const Vec3& value) noexcept
        {
            const float vec[4]{ value.x, value.y, value.z, 0.0F };
            std::memcpy(base + offset, vec, sizeof(vec));
        }

        CommandFrame LoadCommandSnapshot() noexcept
        {
            for (int tries = 0; tries < 4; ++tries) {
                const auto s1 = g_cmdSeq.load(std::memory_order_acquire);
                if (s1 & 1ULL) continue;
                const CommandFrame copy = g_cmdData;
                const auto s2 = g_cmdSeq.load(std::memory_order_acquire);
                if (s1 == s2) {
                    g_cachedCmd = copy;
                    return copy;
                }
            }
            return g_cachedCmd;
        }

        template <class FormT>
        FormT* FindFormByEditorId(RE::FormType formType, std::string_view editorId)
        {
            if (auto* direct = RE::TESForm::LookupByEditorID<FormT>(RE::BSFixedString{ editorId })) {
                return direct;
            }
            auto* handler = RE::TESDataHandler::GetSingleton();
            if (!handler) return nullptr;
            auto& bucket = handler->formArrays[std::to_underlying(formType)];
            RE::BSAutoLock<RE::BSReadWriteLock, RE::BSAutoLockReadLockPolicy> lock{ bucket.lock };
            for (const auto& formPtr : bucket.formArray) {
                auto* form = formPtr.get();
                if (!form) continue;
                const char* id = form->GetFormEditorID();
                if (id && editorId == id) {
                    return form->As<FormT>();
                }
            }
            return nullptr;
        }

        void EnsureBayFormsLookedUp()
        {
            if (g_bayForms.lookedUp) return;
            g_bayForms.lookedUp = true;

            g_bayForms.parasiteFighterKw = FindFormByEditorId<RE::BGSKeyword>(RE::FormType::kKYWD, "RCSF_ParasiteFighterKW");
            g_bayForms.arrowShipBase = RE::TESForm::LookupByEditorID(RE::BSFixedString{ "RCSF_Arrow_Ship" });
            g_bayForms.niskaShipBase = RE::TESForm::LookupByEditorID(RE::BSFixedString{ "RCSF_Niska_Ship" });
            g_bayForms.acLinkGlobal = FindFormByEditorId<RE::TESGlobal>(RE::FormType::kGLOB, "RCSF_AbsoluteControlLink");
            g_bayForms.arrowModeGlobal = FindFormByEditorId<RE::TESGlobal>(RE::FormType::kGLOB, "RCSF_ArrowFlightMode");
            g_bayForms.arrowThrustGlobal = FindFormByEditorId<RE::TESGlobal>(RE::FormType::kGLOB, "RCSF_ArrowThrustPct");
            g_bayForms.arrowRcsGlobal = FindFormByEditorId<RE::TESGlobal>(RE::FormType::kGLOB, "RCSF_ArrowRcsPct");
            g_bayForms.arrowTurnGlobal = FindFormByEditorId<RE::TESGlobal>(RE::FormType::kGLOB, "RCSF_ArrowTurnPct");
            g_bayForms.arrowMomentumGlobal = FindFormByEditorId<RE::TESGlobal>(RE::FormType::kGLOB, "RCSF_ArrowMomentumPct");
            g_bayForms.arrowMaxSpeedGlobal = FindFormByEditorId<RE::TESGlobal>(RE::FormType::kGLOB, "RCSF_ArrowMaxSpeed");
            g_bayForms.boostFuelAv = FindFormByEditorId<RE::ActorValueInfo>(RE::FormType::kAVIF, "SpaceshipBoostFuel");

            Log::Event("decoupled_bay_link", std::format("kw={} arrow_base={} niska_base={} link={} mode={} thrust={} rcs={} turn={} mom={} cap={} boost_av={}",
                g_bayForms.parasiteFighterKw ? 1 : 0,
                g_bayForms.arrowShipBase ? 1 : 0,
                g_bayForms.niskaShipBase ? 1 : 0,
                g_bayForms.acLinkGlobal ? 1 : 0,
                g_bayForms.arrowModeGlobal ? 1 : 0,
                g_bayForms.arrowThrustGlobal ? 1 : 0,
                g_bayForms.arrowRcsGlobal ? 1 : 0,
                g_bayForms.arrowTurnGlobal ? 1 : 0,
                g_bayForms.arrowMomentumGlobal ? 1 : 0,
                g_bayForms.arrowMaxSpeedGlobal ? 1 : 0,
                g_bayForms.boostFuelAv ? 1 : 0));
        }

        bool IsArrowShip(RE::TESObjectREFR* ship)
        {
            if (!ship) return false;
            if (g_bayForms.parasiteFighterKw && ship->HasKeyword(g_bayForms.parasiteFighterKw)) {
                return true;
            }
            const auto base = ship->GetBaseObject();
            if (!base) return false;
            if ((g_bayForms.arrowShipBase && base.get() == g_bayForms.arrowShipBase) ||
                (g_bayForms.niskaShipBase && base.get() == g_bayForms.niskaShipBase)) {
                return true;
            }
            if (const char* edid = base->GetFormEditorID()) {
                const std::string_view sv{ edid };
                if (sv.starts_with("RCSF_Parasite_Arrow") || sv.starts_with("RCSF_ParasiteArrow") ||
                    sv.starts_with("RCSF_Arrow_Ship") || sv.starts_with("RCSF_RL602") ||
                    sv.starts_with("RCSF_Niska") || sv.starts_with("P602_RL602") ||
                    sv.starts_with("P606_Niska") || sv.starts_with("RL602TestShip") ||
                    sv.starts_with("NiskaTestShip") || sv.starts_with("ArrowTestShip")) {
                    return true;
                }
            }
            if (const char* name = ship->GetDisplayFullName()) {
                const std::string_view sv{ name };
                if (sv.find("Avro Arrow") != std::string_view::npos || sv == "Niska" ||
                    sv.find("606-Niska") != std::string_view::npos) {
                    return true;
                }
            }
            return false;
        }

        void NewtonIntegrate(void* a_state, float a_dt)
        {
            if (a_state != g_playerState.load(std::memory_order_acquire)) {
                g_stockIntegrate(a_state, a_dt);
                return;
            }

            if (a_state != g_lastStatePtr) {
                g_lastStatePtr = a_state;
                g_phys.Reset();
            }

            auto* state = static_cast<std::uint8_t*>(a_state);
            const auto targetVel = ReadVec3(state, 0x20);
            const auto targetAng = ReadVec3(state, 0x30);
            const auto limits = ReadVec3(state, 0x50);
            const auto angularLimits = ReadVec3(state, 0x70);
            const float forwardCap = *reinterpret_cast<const float*>(state + 0x80);
            const float backCap = *reinterpret_cast<const float*>(state + 0x84);
            const float boostSpeed = *reinterpret_cast<const float*>(state + 0x88);
            const float yawRateNow = *reinterpret_cast<const float*>(state + 0x8C);
            const bool nativeBoost = state[0x90] != 0;
            const bool drift = state[0x91] != 0;
            const bool powered = forwardCap > 0.0F || backCap > 0.0F;

            const CommandFrame cmd = LoadCommandSnapshot();
            // Cruise can start between the control loop's gate check and this physics step.
            if (!g_allowed.load(std::memory_order_acquire) || cmd.mode == DecoupledFlightMode::Off ||
                !(a_dt > 0.0F) || InCruiseOrFarTravel()) {
                g_phys.BreakContinuity();
                g_stockIntegrate(a_state, a_dt);
                return;
            }

            DecoupledStepInput stepIn;
            stepIn.mode = cmd.mode;
            stepIn.thrustInput = cmd.thrust;
            stepIn.rotationInput = cmd.rotation;
            stepIn.nativeTargetVel = targetVel;
            stepIn.nativeTargetAng = targetAng;
            stepIn.limits = limits;
            stepIn.angularLimits = angularLimits;
            stepIn.localVelocity = ReadVec3(state, 0xD0);
            stepIn.angularVelocity = ReadVec3(state, 0xE0);
            stepIn.angularShadow = ReadVec3(state, 0x100);
            stepIn.rowA = ReadVec3(state, 0xA0);
            stepIn.rowB = ReadVec3(state, 0xB0);
            stepIn.rowC = ReadVec3(state, 0xC0);
            stepIn.forwardCap = forwardCap;
            stepIn.backCap = backCap;
            stepIn.boostSpeed = boostSpeed;
            stepIn.yawRateNow = yawRateNow;
            stepIn.bankAmount = *reinterpret_cast<const float*>(state + 0x118);
            stepIn.bankNow = *reinterpret_cast<const float*>(state + 0x11C);
            stepIn.boostRequested = cmd.boostRequested;
            stepIn.nativeBoost = nativeBoost;
            stepIn.drift = drift;
            stepIn.parkingBrake = cmd.parkingBrake;
            stepIn.brakeYielding = cmd.brakeYielding;
            stepIn.coupledAssist = cmd.coupledAssist;
            stepIn.powered = powered;
            stepIn.suppressNativePitchYaw = cmd.suppressNativePitchYaw;
            stepIn.suppressNativeRoll = cmd.suppressNativeRoll;
            stepIn.suppressNativeStrafe = cmd.suppressNativeStrafe;

            // Compute exact game delta rotation matrix from this step's angular velocity via a
            // provisional probe step on a copy of phys, keeping StepDecoupledFlight pure C++ and
            // guaranteeing exact g_euler frame agreement.
            alignas(16) std::array<float, 16> delta{
                1.0F, 0.0F, 0.0F, 0.0F,
                0.0F, 1.0F, 0.0F, 0.0F,
                0.0F, 0.0F, 1.0F, 0.0F,
                0.0F, 0.0F, 0.0F, 1.0F,
            };
            {
                DecoupledPhysicsState probe = g_phys;
                const auto pre = StepDecoupledFlight(probe, stepIn, cmd.tuning, delta, a_dt);
                if (!pre.fault) {
                    g_euler(delta.data(), a_dt * pre.angularVelocity.z, a_dt * pre.angularVelocity.x, a_dt * pre.angularVelocity.y);
                }
            }

            const bool starting = !g_phys.continuing;
            const bool guarding = g_phys.resumeGuardSeconds > 0.0F;
            const auto out = StepDecoupledFlight(g_phys, stepIn, cmd.tuning, delta, a_dt);
            if (out.fault) {
                g_faults.fetch_add(1, std::memory_order_relaxed);
                g_allowed.store(false, std::memory_order_release);
                g_stockIntegrate(a_state, a_dt);
                return;
            }

            if (starting || (guarding && g_phys.resumeGuardSeconds == 0.0F)) {
                Log::Event("decoupled_limits", std::format(
                    "phase={} native_accel={:.2f} native_cap={:.2f} saved_accel={:.2f} saved_cap={:.2f} native_boost={} powered={}",
                    starting ? "start" : "settled", limits.y, boostSpeed, g_phys.forwardAuthority,
                    g_phys.boostCap, nativeBoost ? 1 : 0, powered ? 1 : 0));
            }

            WriteVec3(state, 0xD0, out.localVelocity);
            WriteVec3(state, 0xF0, out.localVelocity);
            WriteVec3(state, 0xE0, out.angularVelocity);
            WriteVec3(state, 0x100, out.angularShadow);
            WriteVec3(state, 0x40, out.worldVelocity);
            *reinterpret_cast<float*>(state + 0x11C) = out.bankOut;

            g_telActive.store(true, std::memory_order_relaxed);
            g_telSpeed.store(out.speed, std::memory_order_relaxed);
            g_telFwdSpeed.store(out.forwardSpeed, std::memory_order_relaxed);
            g_telBoostHeat.store(out.boostHeat, std::memory_order_relaxed);
            g_telBoostOverheated.store(out.boostOverheated, std::memory_order_relaxed);
            g_telGTotal.store(out.gEffects.gTotal, std::memory_order_relaxed);
            g_telGVertical.store(out.gEffects.gVertical, std::memory_order_relaxed);
            g_telGLoad.store(out.gEffects.load, std::memory_order_relaxed);
            g_telGBlackout.store(out.gEffects.blackout, std::memory_order_relaxed);
            g_vfxFwd.store(out.thrusterFire.y, std::memory_order_relaxed);
            g_vfxLat.store(out.thrusterFire.x, std::memory_order_relaxed);
            g_vfxVert.store(out.thrusterFire.z, std::memory_order_relaxed);
            g_vfxBoost.store(out.boostActive, std::memory_order_relaxed);

            const auto tvi = ProjectTviToScreen(out.localVelocity, static_cast<float>(Hud::ViewportAspect()));
            Hud::HudTelemetry hud{};
            hud.alpha = cmd.showHudMarker ? 1.0 : 0.0;
            hud.markerX = tvi.ndcX;
            hud.markerY = tvi.ndcY;
            hud.markerRetrograde = tvi.retrograde;
            hud.markerClamped = tvi.clamped;
            hud.speed = out.speed;
            hud.forwardSpeed = out.forwardSpeed;
            hud.flightMode = static_cast<int>(cmd.mode);
            hud.coupled = cmd.coupledAssist;
            hud.brakeState = cmd.parkingBrake ? (cmd.brakeYielding ? 1 : 2) : 0;
            hud.boostHeat = out.boostHeat;
            hud.boostHotZone = cmd.tuning.boostHotZone;
            hud.boostRelight = cmd.tuning.boostRelightLevel;
            hud.boostActive = out.boostActive;
            hud.boostOverheated = out.boostOverheated;
            hud.gTotal = out.gEffects.gTotal;
            hud.gVertical = out.gEffects.gVertical;
            hud.gLoad = out.gEffects.load;
            hud.gDotX = out.gEffects.gDotX;
            hud.gDotY = out.gEffects.gDotY;
            hud.gStrain = out.gEffects.strain;
            hud.gTunnel = out.gEffects.tunnel;
            hud.gFade = out.gEffects.fade;
            hud.gRed = out.gEffects.red;
            hud.gGreyout = out.gEffects.greyout;
            hud.gBlackout = out.gEffects.blackout;
            Hud::Publish(hud);
        }
    }

    bool Install() noexcept
    {
        if (g_installed.load(std::memory_order_acquire)) return true;
        if (g_installTried.exchange(true, std::memory_order_acq_rel)) return false;

        try {
            const auto site = REL::Relocation<std::uintptr_t>{ REL::ID(kStateUpdateId) }.address() + kIntegrateCallOffset;
            const auto expected = REL::Relocation<std::uintptr_t>{ REL::ID(kIntegrateId) }.address();
            const auto* bytes = reinterpret_cast<const std::uint8_t*>(site);
            std::int32_t relative{};
            std::memcpy(&relative, bytes + 1, sizeof(relative));
            const auto target = site + 5 + static_cast<std::intptr_t>(relative);
            if (bytes[0] != 0xE8 || target != expected) {
                Log::Event("decoupled_hook_refused", std::format("byte=0x{:02X} target=0x{:X} expected=0x{:X}",
                    bytes[0], target, expected));
                return false;
            }
            g_euler = reinterpret_cast<EulerToMatrixFn>(REL::Relocation<std::uintptr_t>{ REL::ID(kEulerId) }.address());
            g_cruise = reinterpret_cast<const std::uint8_t*>(REL::Relocation<std::uintptr_t>{ REL::ID(kCruiseId) }.address());
            g_farTravelA = reinterpret_cast<const std::uint32_t*>(REL::Relocation<std::uintptr_t>{ REL::ID(kFarTravelAId) }.address());
            g_farTravelB = reinterpret_cast<const std::uint32_t*>(REL::Relocation<std::uintptr_t>{ REL::ID(kFarTravelBId) }.address());
            g_stockIntegrate = reinterpret_cast<IntegrateFn>(expected);
            REL::GetTrampoline().write_call<5>(site, &NewtonIntegrate);
            g_installed.store(true, std::memory_order_release);
            Log::Event("decoupled_hook_installed", "ok=1");
            return true;
        } catch (...) {
            Log::Event("decoupled_hook_failed", "exception");
            return false;
        }
    }

    bool Installed() noexcept
    {
        return g_installed.load(std::memory_order_acquire);
    }

    bool InCruiseOrFarTravel() noexcept
    {
        if (!g_installed.load(std::memory_order_acquire)) return false;
        __try {
            if (g_cruise && *g_cruise != 0) return true;
            if (g_farTravelA && *g_farTravelA != 0) return true;
            if (g_farTravelB && *g_farTravelB != 0) return true;
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void TickShipPoll(std::uint64_t nowNs, bool linkActive) noexcept
    {
        constexpr std::uint64_t kPollPeriodNs = 100'000'000ULL;
        const auto last = g_lastPollNs.load(std::memory_order_relaxed);
        if (nowNs - last < kPollPeriodNs) return;
        if (g_pollInFlight.exchange(true, std::memory_order_acq_rel)) return;
        g_lastPollNs.store(nowNs, std::memory_order_relaxed);

        const auto* tasks = SFSE::GetTaskInterface();
        if (!tasks) {
            g_pollInFlight.store(false, std::memory_order_release);
            return;
        }
        tasks->AddTask([linkActive]() {
            try {
                EnsureBayFormsLookedUp();
                if (g_bayForms.acLinkGlobal) {
                    const float wantLink = (linkActive && g_installed.load(std::memory_order_acquire)) ? 1.0F : 0.0F;
                    if (std::abs(g_bayForms.acLinkGlobal->value - wantLink) > 0.1F) {
                        g_bayForms.acLinkGlobal->value = wantLink;
                    }
                }
                auto* player = RE::PlayerCharacter::GetSingleton();
                auto* ship = player ? player->GetSpaceship(true) : nullptr;
                void* statePtr = nullptr;
                ShipContextSnapshot snap;
                if (ship) {
                    static REL::Relocation<void* (*)(void*)> getShipState{ REL::ID(kGetShipStateId) };
                    statePtr = getShipState(ship);
                    snap.hasShip = true;
                    const auto formId = ship->GetFormID();
                    snap.shipKey = std::format("0x{:08x}", formId);
                    if (const char* name = ship->GetDisplayFullName(); name && name[0] != '\0') {
                        snap.shipName = name;
                    } else {
                        snap.shipName = snap.shipKey;
                    }
                    snap.isArrow = IsArrowShip(ship);
                    snap.grounded = ship->IsSpaceshipDocked() || ship->IsSpaceshipLanded();

                    if (g_bayForms.boostFuelAv && g_allowed.load(std::memory_order_acquire) && !snap.grounded) {
                        const float baseFuel = ship->GetBaseActorValue(*g_bayForms.boostFuelAv);
                        const float curFuel = ship->GetActorValue(*g_bayForms.boostFuelAv);
                        if (baseFuel > 0.0F && curFuel < baseFuel * 0.90F) {
                            ship->RestoreActorValue(*g_bayForms.boostFuelAv, baseFuel - curFuel);
                        }
                    }

                    if (formId != g_lastLoggedShipId) {
                        g_lastLoggedShipId = formId;
                        Log::Event("decoupled_ship_changed", std::format("ship={} name=\"{}\" arrow={} grounded={}",
                            snap.shipKey, snap.shipName, snap.isArrow ? 1 : 0, snap.grounded ? 1 : 0));
                    }
                }
                if (g_bayForms.arrowModeGlobal) {
                    snap.bayLinkPresent = true;
                    snap.bayMode = static_cast<int>(std::lround(g_bayForms.arrowModeGlobal->value));
                }
                if (g_bayForms.arrowThrustGlobal) snap.bayThrustPct = g_bayForms.arrowThrustGlobal->value;
                if (g_bayForms.arrowRcsGlobal) snap.bayRcsPct = g_bayForms.arrowRcsGlobal->value;
                if (g_bayForms.arrowTurnGlobal) snap.bayTurnPct = g_bayForms.arrowTurnGlobal->value;
                if (g_bayForms.arrowMomentumGlobal) snap.bayMomentumPct = g_bayForms.arrowMomentumGlobal->value;
                if (g_bayForms.arrowMaxSpeedGlobal) snap.bayMaxSpeed = g_bayForms.arrowMaxSpeedGlobal->value;

                g_playerState.store(statePtr, std::memory_order_release);
                {
                    const std::scoped_lock lock{ g_shipMutex };
                    g_shipContext = std::move(snap);
                }
            } catch (...) {
            }
            g_pollInFlight.store(false, std::memory_order_release);
        });
    }

    ShipContextSnapshot CurrentShipContext()
    {
        const std::scoped_lock lock{ g_shipMutex };
        return g_shipContext;
    }

    void SyncBayFlightMode(DecoupledFlightMode mode) noexcept
    {
        const auto* tasks = SFSE::GetTaskInterface();
        if (!tasks) return;
        const float value = static_cast<float>(static_cast<int>(mode));
        tasks->AddTask([value]() {
            EnsureBayFormsLookedUp();
            if (g_bayForms.arrowModeGlobal) {
                g_bayForms.arrowModeGlobal->value = value;
            }
        });
    }

    void PublishFrame(const CommandFrame& frame) noexcept
    {
        const auto seq = g_cmdSeq.load(std::memory_order_relaxed);
        g_cmdSeq.store(seq + 1, std::memory_order_release);
        g_cmdData = frame;
        g_cmdSeq.store(seq + 2, std::memory_order_release);
        g_allowed.store(frame.mode != DecoupledFlightMode::Off, std::memory_order_release);
    }

    void Suspend() noexcept
    {
        if (!g_allowed.exchange(false, std::memory_order_acq_rel) && !g_telActive.load(std::memory_order_relaxed)) {
            return;
        }
        g_telActive.store(false, std::memory_order_relaxed);
        g_vfxFwd.store(0.0F, std::memory_order_relaxed);
        g_vfxLat.store(0.0F, std::memory_order_relaxed);
        g_vfxVert.store(0.0F, std::memory_order_relaxed);
        g_vfxBoost.store(false, std::memory_order_relaxed);
        Hud::Clear();
    }

    TelemetrySnapshot CurrentTelemetry() noexcept
    {
        TelemetrySnapshot snap;
        snap.active = g_telActive.load(std::memory_order_relaxed);
        snap.speed = g_telSpeed.load(std::memory_order_relaxed);
        snap.forwardSpeed = g_telFwdSpeed.load(std::memory_order_relaxed);
        snap.boostHeat = g_telBoostHeat.load(std::memory_order_relaxed);
        snap.boostOverheated = g_telBoostOverheated.load(std::memory_order_relaxed);
        snap.gTotal = g_telGTotal.load(std::memory_order_relaxed);
        snap.gVertical = g_telGVertical.load(std::memory_order_relaxed);
        snap.gLoad = g_telGLoad.load(std::memory_order_relaxed);
        snap.gBlackout = g_telGBlackout.load(std::memory_order_relaxed);
        return snap;
    }

    ThrusterVisuals CurrentThrusterVisuals() noexcept
    {
        ThrusterVisuals vfx;
        vfx.fwdThrottle = g_vfxFwd.load(std::memory_order_relaxed);
        vfx.lateral = g_vfxLat.load(std::memory_order_relaxed);
        vfx.vertical = g_vfxVert.load(std::memory_order_relaxed);
        vfx.boostActive = g_vfxBoost.load(std::memory_order_relaxed);
        return vfx;
    }
}
