#pragma once

#include "runtime/FreeCameraAxes.h"

// Hooks Starfield's FreeCamera states (FreeWalk, FreeAdvanced, FreeFly, FreeTethered) so
// the 8 ms control loop can glide, pan, tilt, and roll the free camera with smoothed HOTAS rates.
namespace AbsoluteControl::Runtime::FreeCamera
{
    struct InstallResult
    {
        bool freeWalk{};
        bool freeAdvanced{};
        bool freeFly{};
        bool freeTethered{};
        bool freeWalkRotation{};
        bool freeAdvancedRotation{};
    };

    // Once per process. Verifies Starfield 1.16.244 vtable slots before replacing them.
    InstallResult Install();
    [[nodiscard]] bool Ready() noexcept;

    // Publishes smoothed camera rates for this frame. Stops automatically if Publish pauses
    // for 250 ms or on Clear.
    void Publish(const FreeCameraRates& rates);
    void ResetRoll();
    void Clear();
}
