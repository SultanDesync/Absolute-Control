#include "runtime/FreeCamera.h"

#include "EvidenceLog.h"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <optional>

namespace AbsoluteControl::Runtime::FreeCamera
{
    namespace
    {
        namespace Log = AbsoluteControlPanelResearch::EvidenceLog;
        using UpdateFn = void (*)(void*);
        using GetQuatFn = void (*)(void*, float*);
        using GetVec3Fn = void (*)(void*, float*);
        using SetQuatFn = void (*)(void*, const float*);
        using SetVec3Fn = void (*)(void*, const float*);

        // Starfield 1.16.244 FreeCamera state vtables and TESCameraState virtual slots.
        constexpr std::uintptr_t kPlayerCameraSingletonRva = 0x61DD460;
        constexpr std::size_t kUpdateSlot = 12;
        constexpr std::size_t kGetRotationSlot = 13;
        constexpr std::size_t kGetTranslationSlot = 14;
        constexpr std::size_t kSetRotationSlot = 15;
        constexpr std::size_t kSetTranslationSlot = 16;
        constexpr std::uintptr_t kFreeWalkPitchOffset = 0x7C;
        constexpr std::uintptr_t kFreeWalkYawOffset = 0x80;
        constexpr std::uintptr_t kFreeWalkGetRotationRva = 0xFA95D0;
        constexpr std::int64_t kFreshMilliseconds = 250;

        struct StateHookSpec
        {
            std::uintptr_t vtableRva;
            std::uintptr_t expectedUpdateRva;
            bool useFreeWalkEuler;
        };

        constexpr std::array<StateHookSpec, 4> kSpecs{ {
            { 0x4D05488, 0xFA88E0, true },  // FreeWalkCameraState (0x0D)
            { 0x4D05548, 0xFA4D90, true },  // FreeAdvancedCameraState (0x0E)
            { 0x4D05260, 0xFA6830, false }, // FreeFlyCameraState (0x0F)
            { 0x4D05310, 0xFA79C0, false }, // FreeTetheredCameraState (0x10)
        } };

        std::array<UpdateFn, 4> g_originals{};
        std::array<GetQuatFn, 2> g_origGetRotations{};
        std::atomic<bool> g_ready{};
        std::array<std::atomic<std::uint32_t>, 6> g_rates{};
        std::atomic<std::uint32_t> g_freeWalkRollRad{};
        std::atomic<std::int64_t> g_publishedAt{};
        std::atomic<std::int64_t> g_lastUpdateMs{};

        std::int64_t SteadyMilliseconds()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        }

#pragma warning(push)
#pragma warning(disable: 4733)
        template <class T> bool SafeRead(std::uintptr_t address, T& value) noexcept
        {
            if (!address) return false;
            __try {
                value = *reinterpret_cast<volatile T*>(address);
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        template <class T> bool SafeWrite(std::uintptr_t address, T value) noexcept
        {
            if (!address) return false;
            __try {
                *reinterpret_cast<volatile T*>(address) = value;
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool SafeCopy(void* destination, const void* source, std::size_t size) noexcept
        {
            if (!destination || !source || !size) return false;
            __try {
                std::memcpy(destination, source, size);
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }
#pragma warning(pop)

        bool SwapSlot(std::uintptr_t* slot, std::uintptr_t expected, std::uintptr_t detour)
        {
            std::uintptr_t current{};
            if (!SafeRead(reinterpret_cast<std::uintptr_t>(slot), current) || current != expected) return false;
            DWORD protection{};
            if (!::VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection)) return false;
            ::InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot), reinterpret_cast<void*>(detour));
            ::FlushInstructionCache(::GetCurrentProcess(), slot, sizeof(*slot));
            ::VirtualProtect(slot, sizeof(*slot), protection, &protection);
            return true;
        }

        bool IsCurrentCameraState(void* state) noexcept
        {
            if (!state) return false;
            const auto module = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));
            std::uintptr_t playerCamera{}, currentState{};
            return SafeRead(module + kPlayerCameraSingletonRva, playerCamera) && playerCamera &&
                SafeRead(playerCamera + 0x10, currentState) && currentState == reinterpret_cast<std::uintptr_t>(state);
        }

        void ApplyStateDelta(void* state, bool useFreeWalkEuler)
        {
            const auto publishedAt = g_publishedAt.load(std::memory_order_acquire);
            const auto now = SteadyMilliseconds();
            if (!state || !publishedAt || now < publishedAt || now - publishedAt > kFreshMilliseconds) {
                g_lastUpdateMs.store(0, std::memory_order_relaxed);
                return;
            }

            if (!IsCurrentCameraState(state)) return;

            const FreeCameraRates rates{
                std::bit_cast<float>(g_rates[0].load(std::memory_order_relaxed)),
                std::bit_cast<float>(g_rates[1].load(std::memory_order_relaxed)),
                std::bit_cast<float>(g_rates[2].load(std::memory_order_relaxed)),
                std::bit_cast<float>(g_rates[3].load(std::memory_order_relaxed)),
                std::bit_cast<float>(g_rates[4].load(std::memory_order_relaxed)),
                std::bit_cast<float>(g_rates[5].load(std::memory_order_relaxed)),
            };

            const auto prevMs = g_lastUpdateMs.exchange(now, std::memory_order_relaxed);
            float dt = (prevMs > 0 && now >= prevMs && now - prevMs < kFreshMilliseconds)
                ? static_cast<float>(now - prevMs) / 1000.0F
                : 0.008F;
            dt = std::clamp(dt, 0.001F, 0.05F);

            const bool anyMove = std::abs(rates.dolly) > 1e-5F || std::abs(rates.truck) > 1e-5F ||
                std::abs(rates.crane) > 1e-5F || std::abs(rates.yawDeg) > 1e-5F ||
                std::abs(rates.pitchDeg) > 1e-5F || std::abs(rates.rollDeg) > 1e-5F;
            if (!anyMove) return;

            std::uintptr_t vtable{};
            if (!SafeRead(reinterpret_cast<std::uintptr_t>(state), vtable) || !vtable) return;
            std::uintptr_t getTransAddr{}, setTransAddr{};
            if (!SafeRead(vtable + kGetTranslationSlot * sizeof(std::uintptr_t), getTransAddr) || !getTransAddr ||
                !SafeRead(vtable + kSetTranslationSlot * sizeof(std::uintptr_t), setTransAddr) || !setTransAddr) {
                return;
            }

            std::array<float, 3> pos{};
            reinterpret_cast<GetVec3Fn>(getTransAddr)(state, pos.data());

            if (useFreeWalkEuler) {
                // FreeWalk::SetRotation (0xFA9800) decomposes to XYZ Euler and discards outY (corrupting
                // pitch whenever yaw != 0 and dropping roll). Update pitch (+0x7C) & yaw (+0x80) directly.
                float pitchRad{}, yawRad{};
                const auto stateAddr = reinterpret_cast<std::uintptr_t>(state);
                if (!SafeRead(stateAddr + kFreeWalkPitchOffset, pitchRad) ||
                    !SafeRead(stateAddr + kFreeWalkYawOffset, yawRad)) {
                    return;
                }
                float rollRad = std::bit_cast<float>(g_freeWalkRollRad.load(std::memory_order_relaxed));
                if (!std::isfinite(rollRad)) rollRad = 0.0F;

                IntegrateFreeWalkCamera(pos, pitchRad, yawRad, rollRad, rates, dt);

                SafeWrite(stateAddr + kFreeWalkPitchOffset, pitchRad);
                SafeWrite(stateAddr + kFreeWalkYawOffset, yawRad);
                g_freeWalkRollRad.store(std::bit_cast<std::uint32_t>(rollRad), std::memory_order_relaxed);
                reinterpret_cast<SetVec3Fn>(setTransAddr)(state, pos.data());
                return;
            }

            std::uintptr_t getRotAddr{}, setRotAddr{};
            if (!SafeRead(vtable + kGetRotationSlot * sizeof(std::uintptr_t), getRotAddr) || !getRotAddr ||
                !SafeRead(vtable + kSetRotationSlot * sizeof(std::uintptr_t), setRotAddr) || !setRotAddr) {
                return;
            }

            std::array<float, 4> quat{ 1.0F, 0.0F, 0.0F, 0.0F };
            reinterpret_cast<GetQuatFn>(getRotAddr)(state, quat.data());
            IntegrateFreeCamera(pos, quat, rates, dt, false);
            reinterpret_cast<SetQuatFn>(setRotAddr)(state, quat.data());
            reinterpret_cast<SetVec3Fn>(setTransAddr)(state, pos.data());
        }

        template <std::size_t Index>
        void HookedUpdate(void* state)
        {
            ApplyStateDelta(state, kSpecs[Index].useFreeWalkEuler);
            const auto original = g_originals[Index];
            if (original) original(state);
        }

        template <std::size_t Index>
        void HookedGetRotation(void* state, float* quaternion)
        {
            const auto original = g_origGetRotations[Index];
            if (!original) return;
            original(state, quaternion);

            const auto publishedAt = g_publishedAt.load(std::memory_order_acquire);
            const auto now = SteadyMilliseconds();
            if (!state || !quaternion || !publishedAt || now < publishedAt || now - publishedAt > kFreshMilliseconds) {
                return;
            }
            if (!IsCurrentCameraState(state)) return;

            const float rollRad = std::bit_cast<float>(g_freeWalkRollRad.load(std::memory_order_relaxed));
            if (!std::isfinite(rollRad) || std::abs(rollRad) <= 1e-6F) return;

            std::array<float, 4> native{};
            if (!SafeCopy(native.data(), quaternion, sizeof(native))) return;
            const auto rolled = ComposeFreeCameraRoll(native, rollRad);
            SafeCopy(quaternion, rolled.data(), sizeof(rolled));
        }
    }

    InstallResult Install()
    {
        static std::mutex mutex;
        static std::optional<InstallResult> done;
        std::lock_guard lock(mutex);
        if (done) return *done;

        InstallResult result;
        const auto module = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));
        constexpr std::array<UpdateFn, 4> kDetours{
            &HookedUpdate<0>, &HookedUpdate<1>, &HookedUpdate<2>, &HookedUpdate<3>
        };
        std::array<bool, 4> hooked{};
        for (std::size_t i = 0; i < kSpecs.size(); ++i) {
            auto* slot = reinterpret_cast<std::uintptr_t*>(module + kSpecs[i].vtableRva +
                kUpdateSlot * sizeof(std::uintptr_t));
            g_originals[i] = reinterpret_cast<UpdateFn>(module + kSpecs[i].expectedUpdateRva);
            hooked[i] = SwapSlot(slot, module + kSpecs[i].expectedUpdateRva,
                reinterpret_cast<std::uintptr_t>(kDetours[i]));
            if (!hooked[i]) g_originals[i] = nullptr;
        }
        result.freeWalk = hooked[0];
        result.freeAdvanced = hooked[1];
        result.freeFly = hooked[2];
        result.freeTethered = hooked[3];

        constexpr std::array<GetQuatFn, 2> kRotDetours{
            &HookedGetRotation<0>, &HookedGetRotation<1>
        };
        std::array<bool, 2> rotHooked{};
        for (std::size_t i = 0; i < rotHooked.size(); ++i) {
            auto* slot = reinterpret_cast<std::uintptr_t*>(module + kSpecs[i].vtableRva +
                kGetRotationSlot * sizeof(std::uintptr_t));
            g_origGetRotations[i] = reinterpret_cast<GetQuatFn>(module + kFreeWalkGetRotationRva);
            rotHooked[i] = SwapSlot(slot, module + kFreeWalkGetRotationRva,
                reinterpret_cast<std::uintptr_t>(kRotDetours[i]));
            if (!rotHooked[i]) g_origGetRotations[i] = nullptr;
        }
        result.freeWalkRotation = rotHooked[0];
        result.freeAdvancedRotation = rotHooked[1];

        g_ready.store(result.freeWalk || result.freeFly, std::memory_order_release);
        Log::Event("freecam_install", std::format("walk={} adv={} fly={} tethered={} walk_rot={} adv_rot={}",
            result.freeWalk ? 1 : 0, result.freeAdvanced ? 1 : 0,
            result.freeFly ? 1 : 0, result.freeTethered ? 1 : 0,
            result.freeWalkRotation ? 1 : 0, result.freeAdvancedRotation ? 1 : 0));
        done = result;
        return result;
    }

    bool Ready() noexcept
    {
        return g_ready.load(std::memory_order_acquire);
    }

    void Publish(const FreeCameraRates& rates)
    {
        const std::array<float, 6> values{
            rates.dolly, rates.truck, rates.crane, rates.yawDeg, rates.pitchDeg, rates.rollDeg
        };
        for (std::size_t i = 0; i < values.size(); ++i) {
            const float clean = std::isfinite(values[i]) ? values[i] : 0.0F;
            g_rates[i].store(std::bit_cast<std::uint32_t>(clean), std::memory_order_relaxed);
        }
        g_publishedAt.store(SteadyMilliseconds(), std::memory_order_release);
    }

    void ResetRoll()
    {
        g_freeWalkRollRad.store(std::bit_cast<std::uint32_t>(0.0F), std::memory_order_relaxed);
    }

    void Clear()
    {
        g_publishedAt.store(0, std::memory_order_release);
        g_lastUpdateMs.store(0, std::memory_order_relaxed);
        ResetRoll();
    }
}
