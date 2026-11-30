#pragma once

namespace AbsoluteControlPanelResearch::Ui::FlightMarkerMenu
{
    struct HudTelemetry
    {
        double alpha{};
        double markerX{};
        double markerY{};
        bool markerRetrograde{};
        bool markerClamped{};
        double speed{};
        double forwardSpeed{};
        int flightMode{ 1 }; // 1 = Decoupled, 2 = FullNewtonian
        bool coupled{};
        int brakeState{};    // 0 = off, 1 = held, 2 = latched
        double boostHeat{};
        double boostHotZone{ 0.70 };
        double boostRelight{ 0.30 };
        bool boostActive{};
        bool boostOverheated{};
        double gTotal{};
        double gVertical{};
        double gLoad{};
        double gDotX{};
        double gDotY{};
        double gStrain{};
        double gTunnel{};
        double gFade{};
        double gRed{};
        double gGreyout{};
        bool gBlackout{};
    };

    void Register() noexcept;
    void Publish(const HudTelemetry& telemetry) noexcept;
    void Clear() noexcept;
    void EnsureOpen() noexcept;
    [[nodiscard]] double ViewportAspect() noexcept;
}
