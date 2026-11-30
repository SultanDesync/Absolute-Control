#include "ui/FlightMarkerMenu.h"

#include "EvidenceLog.h"
#include "ui/MenuMessaging.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <new>

namespace AbsoluteControlPanelResearch::Ui::FlightMarkerMenu
{
    namespace
    {
        constexpr auto kMenuName = "AbsoluteFlightMarker";
        constexpr auto kRootPath = "_root";
        constexpr std::uint32_t kMenuFlags = 0x14080C00;
        constexpr std::uint8_t kMenuPriority = 12;

        enum class NativeFunction : std::uint64_t
        {
            Alpha,
            AspectRatio,
            MarkerX,
            MarkerY,
            MarkerRetrograde,
            MarkerClamped,
            Speed,
            ForwardSpeed,
            FlightMode,
            Coupled,
            BrakeState,
            BoostHeat,
            BoostHotZone,
            BoostRelight,
            BoostActive,
            BoostOverheated,
            GTotal,
            GVertical,
            GLoad,
            GDotX,
            GDotY,
            GStrain,
            GTunnel,
            GFade,
            GRed,
            GGreyout,
            GBlackout,
        };

        struct AtomicHud
        {
            std::atomic<double> alpha{};
            std::atomic<double> markerX{};
            std::atomic<double> markerY{};
            std::atomic<double> markerRetrograde{};
            std::atomic<double> markerClamped{};
            std::atomic<double> speed{};
            std::atomic<double> forwardSpeed{};
            std::atomic<double> flightMode{ 1.0 };
            std::atomic<double> coupled{};
            std::atomic<double> brakeState{};
            std::atomic<double> boostHeat{};
            std::atomic<double> boostHotZone{ 0.70 };
            std::atomic<double> boostRelight{ 0.30 };
            std::atomic<double> boostActive{};
            std::atomic<double> boostOverheated{};
            std::atomic<double> gTotal{};
            std::atomic<double> gVertical{};
            std::atomic<double> gLoad{};
            std::atomic<double> gDotX{};
            std::atomic<double> gDotY{};
            std::atomic<double> gStrain{};
            std::atomic<double> gTunnel{};
            std::atomic<double> gFade{};
            std::atomic<double> gRed{};
            std::atomic<double> gGreyout{};
            std::atomic<double> gBlackout{};
        };

        AtomicHud g_hud;
        std::atomic<double> g_cachedAspect{ 16.0 / 9.0 };

        double QueryViewportAspect() noexcept
        {
            const HWND fg = ::GetForegroundWindow();
            DWORD pid{};
            if (fg) ::GetWindowThreadProcessId(fg, &pid);
            if (fg && pid == ::GetCurrentProcessId()) {
                RECT rc{};
                if (::GetClientRect(fg, &rc)) {
                    const double w = static_cast<double>(rc.right - rc.left);
                    const double h = static_cast<double>(rc.bottom - rc.top);
                    if (w > 0.0 && h > 0.0) {
                        const double aspect = std::clamp(w / h, 1.0, 4.5);
                        if (std::isfinite(aspect)) {
                            g_cachedAspect.store(aspect, std::memory_order_relaxed);
                            return aspect;
                        }
                    }
                }
            }
            const double cached = g_cachedAspect.load(std::memory_order_relaxed);
            if (cached >= 1.0 && cached <= 4.5) return cached;
            const int sw = ::GetSystemMetrics(SM_CXSCREEN);
            const int sh = ::GetSystemMetrics(SM_CYSCREEN);
            if (sw > 0 && sh > 0) {
                return std::clamp(static_cast<double>(sw) / static_cast<double>(sh), 1.0, 4.5);
            }
            return 16.0 / 9.0;
        }

        class NativeCallHandler final : public RE::Scaleform::GFx::FunctionHandler
        {
        public:
            static void* operator new(std::size_t size) { return ::operator new(size); }
            static void operator delete(void* memory) noexcept { ::operator delete(memory); }
            static void operator delete(void* memory, std::size_t) noexcept { ::operator delete(memory); }

            void Call(const Params& a_params) override
            {
                if (!a_params.ret) return;
                const auto read = [](const std::atomic<double>& slot) {
                    return slot.load(std::memory_order_relaxed);
                };
                switch (static_cast<NativeFunction>(reinterpret_cast<std::uintptr_t>(a_params.userData))) {
                case NativeFunction::Alpha: *a_params.ret = read(g_hud.alpha); break;
                case NativeFunction::AspectRatio: *a_params.ret = QueryViewportAspect(); break;
                case NativeFunction::MarkerX: *a_params.ret = read(g_hud.markerX); break;
                case NativeFunction::MarkerY: *a_params.ret = read(g_hud.markerY); break;
                case NativeFunction::MarkerRetrograde: *a_params.ret = read(g_hud.markerRetrograde); break;
                case NativeFunction::MarkerClamped: *a_params.ret = read(g_hud.markerClamped); break;
                case NativeFunction::Speed: *a_params.ret = read(g_hud.speed); break;
                case NativeFunction::ForwardSpeed: *a_params.ret = read(g_hud.forwardSpeed); break;
                case NativeFunction::FlightMode: *a_params.ret = read(g_hud.flightMode); break;
                case NativeFunction::Coupled: *a_params.ret = read(g_hud.coupled); break;
                case NativeFunction::BrakeState: *a_params.ret = read(g_hud.brakeState); break;
                case NativeFunction::BoostHeat: *a_params.ret = read(g_hud.boostHeat); break;
                case NativeFunction::BoostHotZone: *a_params.ret = read(g_hud.boostHotZone); break;
                case NativeFunction::BoostRelight: *a_params.ret = read(g_hud.boostRelight); break;
                case NativeFunction::BoostActive: *a_params.ret = read(g_hud.boostActive); break;
                case NativeFunction::BoostOverheated: *a_params.ret = read(g_hud.boostOverheated); break;
                case NativeFunction::GTotal: *a_params.ret = read(g_hud.gTotal); break;
                case NativeFunction::GVertical: *a_params.ret = read(g_hud.gVertical); break;
                case NativeFunction::GLoad: *a_params.ret = read(g_hud.gLoad); break;
                case NativeFunction::GDotX: *a_params.ret = read(g_hud.gDotX); break;
                case NativeFunction::GDotY: *a_params.ret = read(g_hud.gDotY); break;
                case NativeFunction::GStrain: *a_params.ret = read(g_hud.gStrain); break;
                case NativeFunction::GTunnel: *a_params.ret = read(g_hud.gTunnel); break;
                case NativeFunction::GFade: *a_params.ret = read(g_hud.gFade); break;
                case NativeFunction::GRed: *a_params.ret = read(g_hud.gRed); break;
                case NativeFunction::GGreyout: *a_params.ret = read(g_hud.gGreyout); break;
                case NativeFunction::GBlackout: *a_params.ret = read(g_hud.gBlackout); break;
                }
            }
        };

        class Menu final : public RE::GameMenuBase
        {
        public:
            SF_MENU_NAME("AbsoluteFlightMarker");

            static void* operator new(std::size_t size) { return ::operator new(size); }
            static void operator delete(void* memory) noexcept { ::operator delete(memory); }
            static void operator delete(void* memory, std::size_t) noexcept { ::operator delete(memory); }

            Menu()
            {
                unk128 = 0;
                unk130 = 0;
                menuName = kMenuName;
                SetFlags(kMenuFlags);
                *(reinterpret_cast<std::uint8_t*>(this) + 0x110) = kMenuPriority;
                inputEventHandlingEnabled = false;
            }

            ~Menu() override
            {
                nativeCalls->Release();
                EvidenceLog::Event("flight_marker_destroyed");
            }

            const char* GetName() const override { return kMenuName; }
            const char* GetRootPath() const override { return kRootPath; }
            std::uint64_t GetUnk05() override { return 1; }
            bool UseEventDispatcher() override { return false; }
            bool ShouldHandleEvent(const RE::InputEvent*) override { return false; }
            bool Unk09(const RE::InputEvent*) override { return false; }
            bool Unk0A() override { return uiMovie != nullptr; }
            bool Unk15(void*) override { return false; }
            std::uint64_t Unk10() override
            {
                using func_t = std::uint64_t (*)(RE::IMenu*);
                static REL::Relocation<func_t> func{ REL::ID(93620) };
                return func(this);
            }
            std::uint64_t Unk11() override
            {
                using func_t = std::uint64_t (*)(RE::IMenu*);
                static REL::Relocation<func_t> func{ REL::ID(93621) };
                return func(this);
            }
            std::uint64_t Unk18(void* a_arg1, std::uint64_t a_arg2) override
            {
                using func_t = std::uint64_t (*)(RE::IMenu*, void*, std::uint64_t);
                static REL::Relocation<func_t> func{ REL::ID(130625) };
                return func(this, a_arg1, a_arg2);
            }
            std::uint64_t Unk19(void* a_arg1, std::int32_t a_arg2, std::int32_t a_arg3) override
            {
                using func_t = std::uint64_t (*)(RE::IMenu*, void*, std::int32_t, std::int32_t);
                static REL::Relocation<func_t> func{ REL::ID(130634) };
                return func(this, a_arg1, a_arg2, a_arg3);
            }
            float Unk1A() override
            {
                using func_t = float (*)(RE::IMenu*);
                static REL::Relocation<func_t> func{ REL::ID(130630) };
                return func(this);
            }
            RE::BSEventNotifyControl ProcessEvent(const RE::UpdateSceneRectEvent& a_event,
                RE::BSTEventSource<RE::UpdateSceneRectEvent>* a_source) override
            {
                using sink_t = RE::BSTEventSink<RE::UpdateSceneRectEvent>;
                using func_t = RE::BSEventNotifyControl (*)(sink_t*, const RE::UpdateSceneRectEvent&,
                    RE::BSTEventSource<RE::UpdateSceneRectEvent>*);
                static REL::Relocation<func_t> func{ REL::ID(130642) };
                return func(static_cast<sink_t*>(this), a_event, a_source);
            }

            bool LoadMovie(bool, bool a_arg2) override
            {
                const bool loaded = RE::IMenu::LoadMovie(false, a_arg2);
                if (!loaded || !uiMovie || !uiMovie->asMovieRoot) {
                    EvidenceLog::Event("flight_marker_failed", "movie did not load");
                    return false;
                }
                uiMovie->asMovieRoot->GetVariable(&menuObj, kRootPath);
                if (!menuObj.IsObject() || !menuObj.HasMember(CODE_OBJ_NAME)) {
                    EvidenceLog::Event("flight_marker_failed", "movie root missing");
                    return false;
                }
                MapCodeObjectFunctions();
                EvidenceLog::Event("flight_marker_loaded");
                return true;
            }

            void MapCodeObjectFunctions() override
            {
                RE::Scaleform::GFx::Value codeObject;
                if (!menuObj.GetMember(CODE_OBJ_NAME, &codeObject) || !codeObject.IsObject()) return;
                const auto mapFunction = [&](const char* name, NativeFunction nativeFunction) {
                    RE::Scaleform::GFx::Value function;
                    uiMovie->asMovieRoot->CreateFunction(&function, nativeCalls,
                        reinterpret_cast<void*>(static_cast<std::uint64_t>(nativeFunction)));
                    codeObject.SetMember(name, function);
                };
                mapFunction("alpha", NativeFunction::Alpha);
                mapFunction("aspectRatio", NativeFunction::AspectRatio);
                mapFunction("markerX", NativeFunction::MarkerX);
                mapFunction("markerY", NativeFunction::MarkerY);
                mapFunction("markerRetrograde", NativeFunction::MarkerRetrograde);
                mapFunction("markerClamped", NativeFunction::MarkerClamped);
                mapFunction("speed", NativeFunction::Speed);
                mapFunction("forwardSpeed", NativeFunction::ForwardSpeed);
                mapFunction("flightMode", NativeFunction::FlightMode);
                mapFunction("coupled", NativeFunction::Coupled);
                mapFunction("brakeState", NativeFunction::BrakeState);
                mapFunction("boostHeat", NativeFunction::BoostHeat);
                mapFunction("boostHotZone", NativeFunction::BoostHotZone);
                mapFunction("boostRelight", NativeFunction::BoostRelight);
                mapFunction("boostActive", NativeFunction::BoostActive);
                mapFunction("boostOverheated", NativeFunction::BoostOverheated);
                mapFunction("gTotal", NativeFunction::GTotal);
                mapFunction("gVertical", NativeFunction::GVertical);
                mapFunction("gLoad", NativeFunction::GLoad);
                mapFunction("gDotX", NativeFunction::GDotX);
                mapFunction("gDotY", NativeFunction::GDotY);
                mapFunction("gStrain", NativeFunction::GStrain);
                mapFunction("gTunnel", NativeFunction::GTunnel);
                mapFunction("gFade", NativeFunction::GFade);
                mapFunction("gRed", NativeFunction::GRed);
                mapFunction("gGreyout", NativeFunction::GGreyout);
                mapFunction("gBlackout", NativeFunction::GBlackout);
            }

            void Call(const RE::Scaleform::GFx::FunctionHandler::Params&) override {}

        private:
            NativeCallHandler* nativeCalls{ new NativeCallHandler() };
        };

        RE::Scaleform::Ptr<RE::IMenu>* CreateMenu(RE::Scaleform::Ptr<RE::IMenu>* a_result)
        {
            auto* menu = new Menu();
            menu->AddRef();
            *reinterpret_cast<RE::IMenu**>(a_result) = menu;
            return a_result;
        }
    }

    void Register() noexcept
    {
        try {
            const auto ui = RE::UI::GetSingleton();
            if (!ui) {
                EvidenceLog::Event("flight_marker_failed", "UI singleton unavailable");
                return;
            }
            ui->RegisterMenu(kMenuName, &CreateMenu);
            const auto* entry = ui->GetMenuEntry(RE::BSFixedString{ kMenuName });
            EvidenceLog::Event(entry && entry->initFunc == &CreateMenu ? "flight_marker_registered" : "flight_marker_failed");
        } catch (...) {
            EvidenceLog::Event("flight_marker_failed", "exception during registration");
        }
    }

    void Publish(const HudTelemetry& t) noexcept
    {
        g_hud.markerX.store(t.markerX, std::memory_order_relaxed);
        g_hud.markerY.store(t.markerY, std::memory_order_relaxed);
        g_hud.markerRetrograde.store(t.markerRetrograde ? 1.0 : 0.0, std::memory_order_relaxed);
        g_hud.markerClamped.store(t.markerClamped ? 1.0 : 0.0, std::memory_order_relaxed);
        g_hud.speed.store(t.speed, std::memory_order_relaxed);
        g_hud.forwardSpeed.store(t.forwardSpeed, std::memory_order_relaxed);
        g_hud.flightMode.store(static_cast<double>(t.flightMode), std::memory_order_relaxed);
        g_hud.coupled.store(t.coupled ? 1.0 : 0.0, std::memory_order_relaxed);
        g_hud.brakeState.store(static_cast<double>(t.brakeState), std::memory_order_relaxed);
        g_hud.boostHeat.store(t.boostHeat, std::memory_order_relaxed);
        g_hud.boostHotZone.store(t.boostHotZone, std::memory_order_relaxed);
        g_hud.boostRelight.store(t.boostRelight, std::memory_order_relaxed);
        g_hud.boostActive.store(t.boostActive ? 1.0 : 0.0, std::memory_order_relaxed);
        g_hud.boostOverheated.store(t.boostOverheated ? 1.0 : 0.0, std::memory_order_relaxed);
        g_hud.gTotal.store(t.gTotal, std::memory_order_relaxed);
        g_hud.gVertical.store(t.gVertical, std::memory_order_relaxed);
        g_hud.gLoad.store(t.gLoad, std::memory_order_relaxed);
        g_hud.gDotX.store(t.gDotX, std::memory_order_relaxed);
        g_hud.gDotY.store(t.gDotY, std::memory_order_relaxed);
        g_hud.gStrain.store(t.gStrain, std::memory_order_relaxed);
        g_hud.gTunnel.store(t.gTunnel, std::memory_order_relaxed);
        g_hud.gFade.store(t.gFade, std::memory_order_relaxed);
        g_hud.gRed.store(t.gRed, std::memory_order_relaxed);
        g_hud.gGreyout.store(t.gGreyout, std::memory_order_relaxed);
        g_hud.gBlackout.store(t.gBlackout ? 1.0 : 0.0, std::memory_order_relaxed);
        g_hud.alpha.store(t.alpha, std::memory_order_release);
    }

    void Clear() noexcept
    {
        Publish(HudTelemetry{});
    }

    void EnsureOpen() noexcept
    {
        const auto* tasks = SFSE::GetTaskInterface();
        if (!tasks) return;
        tasks->AddTask([]() {
            const auto ui = RE::UI::GetSingleton();
            if (ui && ui->IsMenuOpen(RE::BSFixedString{ kMenuName })) return;
            QueueNamedMenuMessage(kMenuName, RE::UI_MESSAGE_TYPE::kShow, "flight-marker");
        });
    }

    double ViewportAspect() noexcept
    {
        return QueryViewportAspect();
    }
}
