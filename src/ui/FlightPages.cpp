#include "ui/FlightPages.h"

#include "AbsoluteControlPanelAPI.h"
#include "LiveComponentsExperimentalAPI.h"
#include "EvidenceLog.h"
#include "ShipActionCatalog.h"
#include "runtime/AxisCapture.h"
#include "runtime/BackendRuntime.h"
#include "runtime/ButtonCapture.h"
#include "runtime/ControlSettings.h"
#include "runtime/DecoupledFlight.h"
#include "runtime/DecoupledFlightModel.h"
#include "runtime/FlightAxes.h"
#include "runtime/FlightTelemetry.h"
#include "runtime/ShipBindings.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace AbsoluteControlPanelResearch::Ui::FlightPages
{
    namespace
    {
        namespace Api = AbsoluteControlPanelApi;
        namespace Live = AbsoluteControlPanelExperimental;
        namespace Rt = AbsoluteControl::Runtime;
        namespace Telemetry = AbsoluteControl::Runtime::FlightTelemetry;

        constexpr std::string_view kModuleId = "absolute.control";

        enum class Kind
        {
            Header,
            Axis,    // A binding recorded by moving an axis.
            Button,  // A binding recorded by pressing a button or hat.
            Toggle,
            Percent, // A percentage, in the file and on the page.
            Action,  // Sets another row from where the lever is right now.
            Text,    // A line to read, kept in the row's target.
            Choice,  // One of the row's choices, saved by its name.
            Reset    // Puts every flight setting back to a new install's.
        };

        struct Row
        {
            Kind kind{};
            std::string id, label, description;
            std::string section, key;
            double fallback{};
            int minimum{}, maximum{}, step{ 1 };
            std::string target; // For an action: the row it sets.
            // For a choice: the name saved in the file, then what the page shows. The first
            // is used when nothing is saved.
            std::vector<std::pair<std::string, std::string>> choices;
            // A number saved negative and shown positive, such as how far left the head can turn.
            bool negate{};
        };

        struct Page
        {
            std::string pageId, name, description, group;
            std::vector<Row> rows;
            std::vector<Api::ControlDescriptorV1> controls;
            std::mutex mutex;
            std::map<std::string, std::string> draft; // Row id to the text that Apply will save.
            Rt::AxisCapture axisCapture;
            Rt::ButtonCapture buttonCapture;
        };

        // Every page, so one of them can clear what the others have pending.
        std::vector<Page*> g_pages;

        template <std::size_t N>
        void Copy(char (&destination)[N], std::string_view source) noexcept
        {
            const auto count = (std::min)(source.size(), N - 1);
            std::memcpy(destination, source.data(), count);
            destination[count] = '\0';
        }

        std::string_view Trim(std::string_view text) noexcept
        {
            const auto first = text.find_first_not_of(" \t");
            if (first == std::string_view::npos) return {};
            return text.substr(first, text.find_last_not_of(" \t") - first + 1);
        }

        bool IsTrue(std::string_view text) noexcept
        {
            std::string value(Trim(text));
            for (char& c : value) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
            return value == "true" || value == "1" || value == "yes" || value == "on";
        }

        double Number(std::string_view text, double fallback) noexcept
        {
            text = Trim(text);
            double value{};
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
            return error == std::errc{} && end != text.data() && std::isfinite(value) ? value : fallback;
        }

        // The saved text for a row: what the page has pending, else what the files say.
        std::optional<std::string> Stored(const Page& page, const Row& row)
        {
            if (const auto found = page.draft.find(row.id); found != page.draft.end()) return found->second;
            return Rt::ControlSettings::Instance().Get(row.section, row.key);
        }

        // "VKBsim T-Rudder · Axis 4", and a warning when the device or the control isn't there.
        std::string BindingLabel(std::string_view token, bool axis)
        {
            token = Trim(token);
            if (token.empty() || token == "-1") return "Unbound";
            const auto binding = axis ? Rt::ParseAxisBinding("", token) : Rt::ParseShipBinding("", token);
            if (binding.status != Rt::BindingStatus::Bound) return std::format("{} (can't be read)", token);

            std::string what;
            unsigned number{};
            const auto control = axis ? Rt::AxisTokenControl(binding.channel) : std::nullopt;
            if (control && !control->starts_with("0x")) {
                what = *control; // A head tracker's axis: OpenTrack · Yaw.
            } else if (axis && ::sscanf_s(binding.channel.c_str(), "axis/%u", &number) == 1) {
                what = std::format("Axis {}", number + 1);
            } else if (const auto button = Rt::BindingNumberForChannel(binding.channel); button >= 129) {
                constexpr std::array<std::string_view, 4> kDirections{ "up", "right", "down", "left" };
                what = std::format("Hat {} {}", (button - 129) / 4 + 1, kDirections[(button - 129) % 4]);
            } else {
                what = std::format("Button {}", button);
            }

            const auto snapshot = Rt::NativeBackend().Devices().Snapshot();
            for (const auto& description : snapshot.devices) {
                const auto name = Trim(description.device.displayName);
                const bool same = binding.devicePhysicalId ? binding.device == description.device.physical :
                    std::ranges::equal(name, std::string_view(binding.device), [](char a, char b) {
                        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
                    });
                if (!same) continue;
                const bool present = std::ranges::any_of(description.channels, [&](const auto& channel) {
                    return binding.channel == channel.identity.channel;
                });
                return present ? std::format("{} · {}", name, what) : std::format("{} · {} (not on this device)", name, what);
            }
            return std::format("{} · {} (not connected)", binding.device, what);
        }

        // Which of a row's choices the saved text names.
        std::size_t ChoiceIndex(const Row& row, std::string_view stored)
        {
            stored = Trim(stored);
            for (std::size_t index = 0; index < row.choices.size(); ++index) {
                if (std::ranges::equal(std::string_view(row.choices[index].first), stored, [](char a, char b) {
                        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
                    })) return index;
            }
            return 0;
        }

        const Row* Find(const Page& page, std::string_view id)
        {
            const auto found = std::ranges::find_if(page.rows, [&](const Row& row) { return row.id == id; });
            return found == page.rows.end() ? nullptr : &*found;
        }

        // A row's value as the page shows it: a percentage, or 0 and 1 for a switch.
        double Shown(const Page& page, std::string_view id)
        {
            const auto* row = Find(page, id);
            if (!row) return 0;
            const auto stored = Stored(page, *row);
            switch (row->kind) {
            case Kind::Toggle: return (stored ? IsTrue(*stored) : row->fallback != 0) ? 1 : 0;
            case Kind::Percent: return std::clamp(Number(stored.value_or(""), row->fallback), 0.0, 200.0);
            default: return 0;
            }
        }

        // What the live graphs draw. The graphs are read from the menu's thread without
        // locks, so the page's pending values are copied here whenever they change.
        struct ThrottleView
        {
            std::atomic<float> idle{ 5 }, saturation{ 100 }, reverseAt{}, reverseWidth{}, boostAt{ 95 }, boostWidth{}, cruiseAt{ 50 }, cruiseWidth{ 1 };
            std::atomic<bool> invert{}, reverse{}, boost{};
        };
        struct StickView
        {
            const char* page;
            const char* prefix;
            const char* title;
            std::size_t telemetry;
            std::atomic<float> deadzone{}, saturation{ 100 };
            std::atomic<bool> invert{};
            std::atomic<std::uint64_t> sequence{};
        };
        ThrottleView g_throttle;
        std::atomic<std::uint64_t> g_throttleSequence{};
        std::array<StickView, 7> g_sticks{ {
            { "flight-axes", "pitch", "Pitch", Telemetry::Pitch }, { "flight-axes", "yaw", "Yaw", Telemetry::Yaw },
            { "flight-axes", "roll", "Roll", Telemetry::Roll },
            { "flight-axes", "strafe-side", "Strafe sideways", Telemetry::StrafeLateral },
            { "flight-axes", "strafe-up", "Strafe up and down", Telemetry::StrafeVertical },
            { "reticle", "aim-yaw", "Reticle left and right", Telemetry::AimYaw },
            { "reticle", "aim-pitch", "Reticle up and down", Telemetry::AimPitch },
        } };

        // A look axis's bar: where the view is turned, -180 to 180 degrees across the bar, with
        // its limits. Yaw and lean are drawn with right to the right, which the game counts as negative.
        struct LookView
        {
            const char* prefix;
            const char* title;
            std::size_t axis;
            float mirror;
            std::atomic<float> low{}, high{};
            std::atomic<std::uint64_t> sequence{};
        };
        std::array<LookView, 3> g_looks{ {
            { "look-yaw", "Looking left and right", 0, -1.0F, { -85.0F }, { 85.0F } },
            { "look-pitch", "Looking up and down", 1, 1.0F, { -60.0F }, { 60.0F } },
            { "look-roll", "Leaning", 2, -1.0F, { -45.0F }, { 45.0F } },
        } };
        constexpr double kLookBarDegrees = 1.8; // 180 degrees is the end of the bar.

        void SyncViews(const Page& page)
        {
            if (page.pageId == "look") {
                for (auto& look : g_looks) {
                    const std::string prefix{ look.prefix };
                    const auto number = [&](std::string_view id, double fallback) {
                        const auto* row = Find(page, id);
                        return row ? Number(Stored(page, *row).value_or(""), fallback) : fallback;
                    };
                    look.low = static_cast<float>(std::clamp(number(prefix + "-low", look.low), -180.0, 0.0));
                    look.high = static_cast<float>(std::clamp(number(prefix + "-high", look.high), 0.0, 180.0));
                }
            } else if (page.pageId == "throttle") {
                g_throttle.idle = static_cast<float>(Shown(page, "throttle-idle"));
                g_throttle.saturation = static_cast<float>(Shown(page, "throttle-saturation"));
                g_throttle.invert = Shown(page, "throttle-invert") != 0;
                g_throttle.reverse = Shown(page, "zone-reverse") != 0;
                g_throttle.reverseAt = static_cast<float>(Shown(page, "zone-reverse-at"));
                g_throttle.reverseWidth = static_cast<float>(Shown(page, "zone-reverse-width"));
                g_throttle.boost = Shown(page, "zone-boost") != 0;
                g_throttle.boostAt = static_cast<float>(Shown(page, "zone-boost-at"));
                g_throttle.boostWidth = static_cast<float>(Shown(page, "zone-boost-width"));
                g_throttle.cruiseAt = static_cast<float>(Shown(page, "zone-cruise-at"));
                g_throttle.cruiseWidth = static_cast<float>(Shown(page, "zone-cruise-width"));
            } else {
                for (auto& stick : g_sticks) {
                    if (page.pageId != stick.page) continue;
                    const std::string prefix{ stick.prefix };
                    stick.deadzone = static_cast<float>(Shown(page, prefix + "-deadzone"));
                    stick.saturation = static_cast<float>(Shown(page, prefix + "-saturation"));
                    stick.invert = Shown(page, prefix + "-invert") != 0;
                }
            }
        }

        // Where the lever is, as travel from the bottom, with the page's pending invert.
        std::optional<float> LeverTravel()
        {
            const auto position = Telemetry::Position(Telemetry::Throttle);
            if (!position) return {};
            const float travel = std::clamp((*position + 1.0F) * 50.0F, 0.0F, 100.0F);
            return g_throttle.invert.load(std::memory_order_relaxed) ? 100.0F - travel : travel;
        }

        struct Range
        {
            std::uint32_t bandCount{}, markerCount{};
            Live::RangeBandV1 bands[Live::kMaximumRangeBands]{};
            Live::RangeMarkerV1 markers[Live::kMaximumRangeMarkers]{};

            void Band(Live::RangeBandSemantic semantic, Live::VisualRole role, double from, double to, const char* label) noexcept
            {
                if (bandCount >= Live::kMaximumRangeBands || to <= from) return;
                auto& band = bands[bandCount++];
                band.semantic = semantic;
                band.visualRole = role;
                band.minimumValue = from;
                band.maximumValue = to;
                Copy(band.label, label);
            }
            // A marker with a control can be dragged, and the drag writes that control.
            void Marker(Live::RangeMarkerSemantic semantic, double value, const char* id, const char* label, const char* control = "") noexcept
            {
                if (markerCount >= Live::kMaximumRangeMarkers) return;
                auto& marker = markers[markerCount++];
                marker.semantic = semantic;
                marker.value = value;
                Copy(marker.markerId, id);
                Copy(marker.label, label);
                Copy(marker.controlId, control);
            }
        };

        // The lever's travel, bottom to top, as the throttle maths divides it up.
        Range ThrottleRange() noexcept
        {
            using Band = Live::RangeBandSemantic;
            using Role = Live::VisualRole;
            Range range;
            const bool reverse = g_throttle.reverse.load(std::memory_order_relaxed);
            const bool boost = g_throttle.boost.load(std::memory_order_relaxed);
            const double idle = std::clamp<double>(g_throttle.idle.load(std::memory_order_relaxed), 0, 95);
            const double reverseAt = g_throttle.reverseAt.load(std::memory_order_relaxed);
            const double reverseWidth = g_throttle.reverseWidth.load(std::memory_order_relaxed);
            const double boostAt = g_throttle.boostAt.load(std::memory_order_relaxed);
            const double boostWidth = g_throttle.boostWidth.load(std::memory_order_relaxed);
            const double boostFrom = std::clamp(boostAt + boostWidth, 0.0, 100.0);

            double thrustFrom = idle;
            if (reverse) {
                const double low = std::clamp(reverseAt - reverseWidth, 0.0, 100.0);
                thrustFrom = std::clamp(reverseAt + reverseWidth, low, 100.0);
                range.Band(Band::Reverse, Role::Warning, 0, low, "Reverse");
                range.Band(Band::Dead, Role::Neutral, low, thrustFrom, "Zero thrust");
            } else {
                range.Band(Band::Dead, Role::Neutral, 0, idle, "Idle");
            }
            // With the reverse zone on, thrust climbs to half at the cruise zone, holds across
            // it, then climbs again.
            const auto thrust = [&](double from, double to) {
                if (!reverse) {
                    range.Band(Band::Active, Role::Accent, from, to, "Thrust");
                    return;
                }
                const double centre = g_throttle.cruiseAt.load(std::memory_order_relaxed);
                const double width = g_throttle.cruiseWidth.load(std::memory_order_relaxed);
                const double low = std::clamp(centre - width, from, to);
                const double high = std::clamp(centre + width, low, to);
                range.Band(Band::Active, Role::Accent, from, low, "Thrust");
                range.Band(Band::Cruise, Role::Positive, low, high, "Cruise");
                range.Band(Band::Active, Role::Accent, high, to, "");
            };
            if (reverse && boost) {
                // With both zones the ramp is fitted between them: half thrust at the detent,
                // full thrust at the boost zone's lower edge.
                const double fullAt = std::clamp(boostAt - boostWidth, thrustFrom, 100.0);
                thrust(thrustFrom, fullAt);
                range.Band(Band::Cruise, Role::Positive, fullAt, std::max(fullAt, boostFrom), "Full thrust");
                range.Band(Band::Boost, Role::Critical, std::max(fullAt, boostFrom), 100, "Boost");
            } else if (boost) {
                thrust(thrustFrom, std::max(thrustFrom, boostFrom));
                range.Band(Band::Boost, Role::Critical, std::max(thrustFrom, boostFrom), 100, "Boost");
            } else {
                thrust(thrustFrom, 100);
            }

            if (reverse) {
                range.Marker(Live::RangeMarkerSemantic::Custom, std::clamp(reverseAt, 0.0, 100.0), "reverse-zone", "Reverse zone", "zone-reverse-at");
                range.Marker(Live::RangeMarkerSemantic::Detent, std::clamp<double>(g_throttle.cruiseAt.load(std::memory_order_relaxed), 0, 100),
                    "cruise-zone", "Cruise zone", "zone-cruise-at");
            } else {
                const double saturation = std::clamp<double>(g_throttle.saturation.load(std::memory_order_relaxed), 5, 100);
                range.Marker(Live::RangeMarkerSemantic::Saturation, std::clamp(idle + saturation * (100.0 - idle) / 100.0, 0.0, 100.0),
                    "full-thrust", "Full thrust");
            }
            if (boost) range.Marker(Live::RangeMarkerSemantic::Custom, std::clamp(boostAt, 0.0, 100.0), "boost-zone", "Boost zone", "zone-boost-at");
            return range;
        }

        // A stick's travel either side of centre.
        Range StickRange(const StickView& stick) noexcept
        {
            using Band = Live::RangeBandSemantic;
            using Role = Live::VisualRole;
            Range range;
            const double dead = std::clamp<double>(stick.deadzone.load(std::memory_order_relaxed), 0, 95);
            const double full = std::clamp<double>(stick.saturation.load(std::memory_order_relaxed), std::max(dead, 5.0), 100);
            range.Band(Band::Cruise, Role::Positive, -100, -full, "Full");
            range.Band(Band::Active, Role::Accent, -full, -dead, "");
            range.Band(Band::Dead, Role::Neutral, -dead, dead, "Deadzone");
            range.Band(Band::Active, Role::Accent, dead, full, "");
            range.Band(Band::Cruise, Role::Positive, full, 100, "Full");
            // Built without allocating: this runs on the menu's thread for every frame.
            char deadzoneControl[Live::kIdentifierCapacity]{}, saturationControl[Live::kIdentifierCapacity]{};
            std::snprintf(deadzoneControl, sizeof(deadzoneControl), "%s-deadzone", stick.prefix);
            std::snprintf(saturationControl, sizeof(saturationControl), "%s-saturation", stick.prefix);
            range.Marker(Live::RangeMarkerSemantic::Center, 0, "centre", "");
            range.Marker(Live::RangeMarkerSemantic::Custom, dead, "deadzone", "Deadzone", deadzoneControl);
            range.Marker(Live::RangeMarkerSemantic::Saturation, full, "full-output", "Full output", saturationControl);
            return range;
        }

        void FillFrame(Live::LiveFrameV1& frame, std::optional<float> value, const Range& range, std::uint64_t sequence) noexcept
        {
            frame.kind = Live::ComponentKind::RangeMeter;
            frame.sequence = sequence;
            frame.monotonicTimestampUs = Rt::BackendRuntime::Now() / 1000;
            frame.flags = value ? Live::kFrameNone : Live::kFrameUnavailable;
            frame.rangeMeter.available = value ? 1 : 0;
            frame.rangeMeter.liveValue = value ? *value : 0;
            if (frame.structSize >= Live::kLiveFrameV1DynamicRangeSize) {
                // The zones follow the page's pending values, so a change shows before Apply.
                frame.dynamicRange.present = 1;
                frame.dynamicRange.bandCount = range.bandCount;
                frame.dynamicRange.markerCount = range.markerCount;
                std::memcpy(frame.dynamicRange.bands, range.bands, sizeof(range.bands));
                std::memcpy(frame.dynamicRange.markers, range.markers, sizeof(range.markers));
            }
        }

        Live::Result __cdecl ReadThrottleFrame(void*, Live::LiveFrameV1* frame) noexcept
        {
            if (!frame || frame->structSize < Live::kLiveFrameV1BaseSize) return Live::Result::InvalidArgument;
            FillFrame(*frame, LeverTravel(), ThrottleRange(), g_throttleSequence.fetch_add(1, std::memory_order_relaxed) + 1);
            return Live::Result::Ok;
        }

        Live::Result __cdecl ReadStickFrame(void* context, Live::LiveFrameV1* frame) noexcept
        {
            if (!context || !frame || frame->structSize < Live::kLiveFrameV1BaseSize) return Live::Result::InvalidArgument;
            auto& stick = *static_cast<StickView*>(context);
            auto position = Telemetry::Position(stick.telemetry);
            if (position) {
                *position = std::clamp(*position * 100.0F, -100.0F, 100.0F);
                if (stick.invert.load(std::memory_order_relaxed)) *position = -*position;
            }
            FillFrame(*frame, position, StickRange(stick), stick.sequence.fetch_add(1, std::memory_order_relaxed) + 1);
            return Live::Result::Ok;
        }
        Range LookRange(const LookView& look) noexcept
        {
            using Band = Live::RangeBandSemantic;
            using Role = Live::VisualRole;
            Range range;
            double from = look.low.load(std::memory_order_relaxed) / kLookBarDegrees;
            double to = look.high.load(std::memory_order_relaxed) / kLookBarDegrees;
            if (look.mirror < 0) {
                const double flipped = -to;
                to = -from;
                from = flipped;
            }
            range.Band(Band::Dead, Role::Neutral, -100, from, "Past the limit");
            range.Band(Band::Active, Role::Accent, from, to, "");
            range.Band(Band::Dead, Role::Neutral, to, 100, "Past the limit");
            range.Marker(Live::RangeMarkerSemantic::Center, 0, "centre", "");
            return range;
        }

        Live::Result __cdecl ReadLookFrame(void* context, Live::LiveFrameV1* frame) noexcept
        {
            if (!context || !frame || frame->structSize < Live::kLiveFrameV1BaseSize) return Live::Result::InvalidArgument;
            auto& look = *static_cast<LookView*>(context);
            const auto& state = Telemetry::Look();
            std::optional<float> value;
            if (state.reporting.load(std::memory_order_relaxed)) {
                value = static_cast<float>(std::clamp(state.output[look.axis].load(std::memory_order_relaxed) * look.mirror / kLookBarDegrees, -100.0, 100.0));
            }
            FillFrame(*frame, value, LookRange(look), look.sequence.fetch_add(1, std::memory_order_relaxed) + 1);
            return Live::Result::Ok;
        }

        Api::Result __cdecl ReadValue(void* context, const char* rawId, Api::ValueV1* output) noexcept
        {
            if (!context || !rawId || !output || output->structSize < sizeof(Api::ValueV1)) return Api::Result::InvalidArgument;
            try {
                auto& page = *static_cast<Page*>(context);
                const std::scoped_lock lock{ page.mutex };
                const auto* row = Find(page, rawId);
                if (!row) return Api::Result::NotFound;
                const auto stored = Stored(page, *row);
                switch (row->kind) {
                case Kind::Toggle:
                    output->kind = Api::ValueKind::Boolean;
                    output->booleanValue = (stored ? IsTrue(*stored) : row->fallback != 0) ? 1 : 0;
                    break;
                case Kind::Percent: {
                    output->kind = Api::ValueKind::Integer;
                    const double number = Number(stored.value_or(""), row->fallback);
                    output->integerValue = std::clamp<std::int64_t>(std::llround(row->negate ? -number : number),
                        row->minimum, row->maximum);
                    break;
                }
                case Kind::Axis:
                case Kind::Button:
                    output->kind = Api::ValueKind::String;
                    // A look axis is bound to the head tracker until set otherwise; its target
                    // holds that default.
                    Copy(output->stringValue, BindingLabel(stored.value_or(row->target), row->kind == Kind::Axis));
                    break;
                case Kind::Text:
                    output->kind = Api::ValueKind::String;
                    if (row->id == "decoupled-ship-status") {
                        const auto ship = Rt::DecoupledFlight::CurrentShipContext();
                        const auto savedShips = Rt::ParseEnabledShips(
                            Rt::ControlSettings::Instance().Get("DecoupledFlight", "EnabledShips").value_or(""));
                        if (!ship.hasShip) {
                            Copy(output->stringValue, std::format("No active ship  |  Saved ships: {}", savedShips.size()));
                        } else {
                            const bool inList = std::ranges::find(savedShips, ship.shipKey) != savedShips.end();
                            const auto tel = Rt::DecoupledFlight::CurrentTelemetry();
                            Copy(output->stringValue, std::format("{} ({})  |  Arrow:{}  Bay:{}  Listed:{}  Active:{}",
                                ship.shipName, ship.shipKey, ship.isArrow ? "Yes" : "No",
                                ship.bayLinkPresent ? "Online" : "Off", inList ? "Yes" : "No",
                                tel.active ? "Yes" : "No"));
                        }
                    } else {
                        Copy(output->stringValue, row->target);
                    }
                    break;
                case Kind::Choice:
                    output->kind = Api::ValueKind::Integer;
                    output->integerValue = static_cast<std::int64_t>(ChoiceIndex(*row, stored.value_or("")));
                    break;
                default:
                    return Api::Result::NotFound;
                }
                return Api::Result::Ok;
            } catch (...) {
                return Api::Result::Rejected;
            }
        }

        Api::Result __cdecl WriteDraft(void* context, const char* rawId, const Api::ValueV1* value) noexcept
        {
            if (!context || !rawId || !value || value->structSize < sizeof(Api::ValueV1)) return Api::Result::InvalidArgument;
            try {
                auto& page = *static_cast<Page*>(context);
                const std::scoped_lock lock{ page.mutex };
                const auto* row = Find(page, rawId);
                if (!row) return Api::Result::NotFound;
                const auto integer = value->integerValue;
                if (row->kind == Kind::Toggle && value->kind == Api::ValueKind::Boolean) {
                    page.draft[row->id] = value->booleanValue ? "true" : "false";
                } else if (row->kind == Kind::Percent && value->kind == Api::ValueKind::Integer &&
                    integer >= row->minimum && integer <= row->maximum) {
                    page.draft[row->id] = std::format("{}", row->negate ? -integer : integer);
                } else if (row->kind == Kind::Choice && value->kind == Api::ValueKind::Integer &&
                    integer >= 0 && static_cast<std::size_t>(integer) < row->choices.size()) {
                    page.draft[row->id] = row->choices[static_cast<std::size_t>(integer)].first;
                } else if ((row->kind == Kind::Axis || row->kind == Kind::Button) && value->kind == Api::ValueKind::String) {
                    // Empty clears the binding. Anything else has to be a binding that can be read.
                    const std::string token{ Trim(value->stringValue) };
                    const auto status = token.empty() ? Rt::BindingStatus::Bound :
                        (row->kind == Kind::Axis ? Rt::ParseAxisBinding("", token) : Rt::ParseShipBinding("", token)).status;
                    if (status != Rt::BindingStatus::Bound) return Api::Result::InvalidArgument;
                    page.draft[row->id] = token;
                } else {
                    return Api::Result::InvalidArgument;
                }
                SyncViews(page);
                return Api::Result::Ok;
            } catch (...) {
                return Api::Result::Rejected;
            }
        }

        Api::Result __cdecl ReadChoices(void* context, const char* rawId, Api::ChoiceOptionV1* options,
            std::uint32_t capacity, std::uint32_t* count) noexcept
        {
            if (!context || !rawId || !options || !count) return Api::Result::InvalidArgument;
            try {
                auto& page = *static_cast<Page*>(context);
                const std::scoped_lock lock{ page.mutex };
                const auto* row = Find(page, rawId);
                if (!row || row->kind != Kind::Choice) return Api::Result::NotFound;
                if (row->choices.size() > capacity) return Api::Result::CapacityExceeded;
                for (std::size_t index = 0; index < row->choices.size(); ++index) {
                    options[index].value = static_cast<std::int64_t>(index);
                    Copy(options[index].label, row->choices[index].second);
                }
                *count = static_cast<std::uint32_t>(row->choices.size());
                return Api::Result::Ok;
            } catch (...) {
                return Api::Result::Rejected;
            }
        }

        // "Set from lever": puts a zone where the lever is right now.
        Api::Result __cdecl InvokeAction(void* context, const char* rawId) noexcept
        {
            if (!context || !rawId) return Api::Result::InvalidArgument;
            try {
                auto& page = *static_cast<Page*>(context);
                const std::scoped_lock lock{ page.mutex };
                const auto* row = Find(page, rawId);
                if (row && row->id == "decoupled-toggle-ship") {
                    const auto ship = Rt::DecoupledFlight::CurrentShipContext();
                    if (!ship.hasShip || ship.shipKey.empty()) return Api::Result::Rejected;
                    auto& settings = Rt::ControlSettings::Instance();
                    auto cfg = Rt::LoadDecoupledFlightConfig(settings.Merged());
                    const bool nowListed = Rt::ToggleEnabledShip(cfg, ship.shipKey);
                    settings.Set("DecoupledFlight", "EnabledShips", Rt::FormatEnabledShips(cfg.enabledShips));
                    const bool saved = settings.Save();
                    settings.Publish();
                    EvidenceLog::Event("decoupled_ship_toggled", std::format("ship={} listed={} saved={}",
                        ship.shipKey, nowListed ? 1 : 0, saved ? 1 : 0));
                    return saved ? Api::Result::Ok : Api::Result::WriteFailure;
                }
                if (row && row->id == "decoupled-clear-ships") {
                    auto& settings = Rt::ControlSettings::Instance();
                    settings.Set("DecoupledFlight", "EnabledShips", "");
                    const bool saved = settings.Save();
                    settings.Publish();
                    EvidenceLog::Event("decoupled_ships_cleared", std::format("saved={}", saved ? 1 : 0));
                    return saved ? Api::Result::Ok : Api::Result::WriteFailure;
                }
                if (row && row->kind == Kind::Reset) {
                    // The menu has already asked the player to confirm.
                    auto& settings = Rt::ControlSettings::Instance();
                    const bool saved = settings.Reset();
                    settings.Publish();
                    for (auto* other : g_pages) {
                        if (other == &page) continue;
                        const std::scoped_lock otherLock{ other->mutex };
                        other->draft.clear();
                        SyncViews(*other);
                    }
                    EvidenceLog::Event("flight_settings_reset", std::format("saved={}", saved ? 1 : 0));
                    return saved ? Api::Result::Ok : Api::Result::WriteFailure;
                }
                const auto* target = row && row->kind == Kind::Action ? Find(page, row->target) : nullptr;
                if (!target) return Api::Result::NotFound;
                const auto travel = LeverTravel();
                if (!travel) return Api::Result::Rejected; // No lever bound, or it isn't connected.
                const auto percent = std::clamp<double>(std::round(*travel), target->minimum, target->maximum);
                page.draft[target->id] = std::format("{}", std::llround(percent));
                SyncViews(page);
                EvidenceLog::Event("flight_set_from_lever", std::format("control={} travel={:.0f}", target->id, percent));
                return Api::Result::Ok;
            } catch (...) {
                return Api::Result::Rejected;
            }
        }

        Api::Result __cdecl BeginCapture(void* context, const char* rawId) noexcept
        {
            if (!context || !rawId) return Api::Result::InvalidArgument;
            try {
                auto& page = *static_cast<Page*>(context);
                const std::scoped_lock lock{ page.mutex };
                const auto* row = Find(page, rawId);
                if (!row || (row->kind != Kind::Axis && row->kind != Kind::Button)) return Api::Result::NotFound;
                const auto now = Rt::BackendRuntime::Now();
                if (row->kind == Kind::Axis) page.axisCapture.Begin(now);
                else page.buttonCapture.Begin(now);
                EvidenceLog::Event("flight_binding_capture", std::format("started control={}", row->id));
                return Api::Result::Ok;
            } catch (...) {
                return Api::Result::Rejected;
            }
        }

        Api::Result __cdecl PollCapture(void* context, const char* rawId, Api::BindingCaptureV1* output) noexcept
        {
            if (!context || !rawId || !output || output->structSize < sizeof(Api::BindingCaptureV1)) return Api::Result::InvalidArgument;
            try {
                auto& page = *static_cast<Page*>(context);
                const std::scoped_lock lock{ page.mutex };
                const auto* row = Find(page, rawId);
                if (!row || (row->kind != Kind::Axis && row->kind != Kind::Button)) return Api::Result::NotFound;
                const bool axis = row->kind == Kind::Axis;
                const auto& devices = Rt::NativeBackend().Devices();
                const auto now = Rt::BackendRuntime::Now();
                // Both recorders share the same four states.
                const int state = axis ? static_cast<int>(page.axisCapture.Poll(devices, now)) :
                    static_cast<int>(page.buttonCapture.Poll(devices, now));
                const auto& token = axis ? page.axisCapture.Token() : page.buttonCapture.Token();
                const auto finish = [&] { axis ? page.axisCapture.Cancel() : page.buttonCapture.Cancel(); };
                switch (state) {
                case 1:
                    output->state = Api::BindingCaptureState::Capturing;
                    Copy(output->detail, axis ? "Move the axis you want to use." : "Press the button or hat you want to use.");
                    break;
                case 2:
                    output->state = Api::BindingCaptureState::Captured;
                    Copy(output->binding, token);
                    Copy(output->detail, "Recorded. Apply to keep it.");
                    EvidenceLog::Event("flight_binding_capture", std::format("captured control={} token={}", row->id, token));
                    finish();
                    break;
                case 3:
                    output->state = Api::BindingCaptureState::TimedOut;
                    Copy(output->detail, axis ? "No axis moved." : "Nothing was pressed.");
                    EvidenceLog::Event("flight_binding_capture", std::format("timed_out control={}", row->id));
                    finish();
                    break;
                default:
                    output->state = Api::BindingCaptureState::Idle;
                    break;
                }
                return Api::Result::Ok;
            } catch (...) {
                return Api::Result::Rejected;
            }
        }

        Api::Result __cdecl CancelCapture(void* context, const char* rawId) noexcept
        {
            if (!context || !rawId) return Api::Result::InvalidArgument;
            try {
                auto& page = *static_cast<Page*>(context);
                const std::scoped_lock lock{ page.mutex };
                page.axisCapture.Cancel();
                page.buttonCapture.Cancel();
                return Api::Result::Ok;
            } catch (...) {
                return Api::Result::Rejected;
            }
        }

        Api::Result __cdecl Apply(void* context) noexcept
        {
            if (!context) return Api::Result::InvalidArgument;
            try {
                auto& page = *static_cast<Page*>(context);
                const std::scoped_lock lock{ page.mutex };
                if (page.draft.empty()) return Api::Result::Ok;
                auto& settings = Rt::ControlSettings::Instance();
                for (const auto& [id, text] : page.draft) {
                    if (const auto* row = Find(page, id)) settings.Set(row->section, row->key, text);
                }
                const auto count = page.draft.size();
                page.draft.clear();
                SyncViews(page);
                const bool saved = settings.Save();
                // The loop picks the change up even if the file couldn't be written.
                settings.Publish();
                EvidenceLog::Event("flight_settings_applied", std::format("page={} changed={} saved={}", page.pageId, count, saved ? 1 : 0));
                return saved ? Api::Result::Ok : Api::Result::WriteFailure;
            } catch (...) {
                return Api::Result::WriteFailure;
            }
        }

        void __cdecl Cancel(void* context) noexcept
        {
            if (!context) return;
            try {
                auto& page = *static_cast<Page*>(context);
                const std::scoped_lock lock{ page.mutex };
                page.draft.clear();
                SyncViews(page);
            } catch (...) {
            }
        }

        Row Header(std::string id, std::string label, std::string description)
        {
            return { Kind::Header, std::move(id), std::move(label), std::move(description) };
        }

        // The rows every stick axis has: its binding and its shaping. The section is the
        // one the axis has in the settings file.
        void AddAxis(std::vector<Row>& rows, std::string_view id, std::string_view title, std::string_view about,
            std::string_view section, double deadzoneDefault, int sensitivityMaximum = 200)
        {
            const std::string name(id), where(section);
            rows.push_back(Header(name + "-group", std::string(title), std::string(about)));
            rows.push_back({ Kind::Axis, name + "-axis", "Axis", "Move the axis you want to use, or click its bar above. Delete clears it.", where, "Axis" });
            rows.push_back({ Kind::Toggle, name + "-invert", "Invert", "Swap the axis's direction.", where, "Invert" });
            rows.push_back({ Kind::Percent, name + "-sensitivity", "Sensitivity (%)", "Scales the output. 100 is one to one.",
                where, "Sensitivity", 100, 10, sensitivityMaximum, 5 });
            rows.push_back({ Kind::Percent, name + "-deadzone", "Deadzone (%)", "Travel around the centre that does nothing.",
                where, "Deadzone", deadzoneDefault, 0, 50, 1 });
            rows.push_back({ Kind::Percent, name + "-saturation", "Full output at (%)", "Travel at which the output reaches full. Lower it for a shorter throw.",
                where, "FullOutputAt", 100, 5, 100, 5 });
        }

        Row SetFromLever(std::string id, std::string label, std::string description, std::string target)
        {
            Row row{ Kind::Action, std::move(id), std::move(label), std::move(description) };
            row.target = std::move(target);
            return row;
        }

        std::vector<Row> ThrottleRows()
        {
            std::vector<Row> rows;
            rows.push_back(Header("throttle-group", "Lever", "A lever that sets thrust by its position. The graph above shows where it is and how its travel is divided."));
            rows.push_back({ Kind::Axis, "throttle-axis", "Axis", "Move the lever you want to use. Delete clears it and gives the throttle back to the keys.",
                "Throttle", "Axis" });
            rows.push_back({ Kind::Toggle, "throttle-invert", "Invert", "Swap which end of the lever is full thrust.", "Throttle", "Invert" });
            rows.push_back({ Kind::Percent, "throttle-idle", "Idle band (%)", "Travel at the bottom of the lever that stays at zero thrust. Not used with the reverse zone on.",
                "Throttle", "IdleBand", 5, 0, 50, 1 });
            rows.push_back(SetFromLever("throttle-idle-set", "Set idle band from lever", "Rest the lever where thrust should begin, then choose this.", "throttle-idle"));
            rows.push_back({ Kind::Percent, "throttle-saturation", "Full thrust at (%)", "How much of the travel above the idle band it takes to reach full thrust.",
                "Throttle", "FullThrustAt", 100, 5, 100, 5 });
            rows.push_back({ Kind::Percent, "throttle-sensitivity", "Sensitivity (%)", "Scales the thrust the lever asks for. 100 is one to one.",
                "Throttle", "Sensitivity", 100, 10, 200, 5 });
            rows.push_back({ Kind::Toggle, "throttle-centred", "Centred lever", "For a lever that springs to the middle: thrust starts at the centre and the lower half does nothing. The graph above doesn't show this layout.",
                "Throttle", "Centred" });

            rows.push_back(Header("reverse-group", "Reverse zone", "The bottom of the lever reverses the ship once it has slowed. With it on, the lever's middle is half thrust."));
            rows.push_back({ Kind::Toggle, "zone-reverse", "Reverse zone", "Pulling the lever below this zone reverses the ship.", "Throttle", "ReverseZone" });
            rows.push_back(SetFromLever("zone-reverse-set", "Set zone from lever", "Hold the lever where the zone should sit, then choose this. You can also drag its marker on the graph.", "zone-reverse-at"));
            rows.push_back({ Kind::Percent, "zone-reverse-at", "Zone centre (%)", "Where the zone sits, as travel from the bottom of the lever.",
                "Throttle", "ReverseZoneCentre", Rt::kDefaultReverseZoneCentre, 0, 50, 1 });
            rows.push_back({ Kind::Percent, "zone-reverse-width", "Zone half-width (%)", "Reverse starts this far below the centre, and thrust this far above it.",
                "Throttle", "ReverseZoneWidth", Rt::kDefaultReverseZoneWidth, 0, 25, 1 });

            rows.push_back(Header("cruise-group", "Cruise zone", "Used with the reverse zone on. The lever holds half thrust across this zone, so there is a place to rest it for cruising."));
            rows.push_back(SetFromLever("zone-cruise-set", "Set zone from lever", "Hold the lever where half thrust should sit, then choose this. You can also drag its marker on the graph.", "zone-cruise-at"));
            rows.push_back({ Kind::Percent, "zone-cruise-at", "Zone centre (%)", "Where the zone sits, as travel from the bottom of the lever.",
                "Throttle", "CentreDetent", 50, 10, 90, 1 });
            rows.push_back({ Kind::Percent, "zone-cruise-width", "Zone half-width (%)", "Half thrust is held this far either side of the centre.",
                "Throttle", "CentreDetentWidth", 1, 0, 25, 1 });

            rows.push_back(Header("boost-group", "Boost zone", "The top of the lever presses your booster key."));
            rows.push_back({ Kind::Toggle, "zone-boost", "Boost zone", "Pushing the lever past this zone fires the boosters.", "Throttle", "BoostZone" });
            rows.push_back(SetFromLever("zone-boost-set", "Set zone from lever", "Hold the lever where boost should begin to feel right, then choose this. You can also drag its marker on the graph.", "zone-boost-at"));
            rows.push_back({ Kind::Percent, "zone-boost-at", "Zone centre (%)", "Where the zone sits, as travel from the bottom of the lever.",
                "Throttle", "BoostZoneCentre", Rt::kDefaultBoostZoneCentre, 50, 100, 1 });
            rows.push_back({ Kind::Percent, "zone-boost-width", "Zone half-width (%)", "Boosters fire this far above the centre. With the reverse zone on, full thrust is reached this far below it.",
                "Throttle", "BoostZoneWidth", Rt::kDefaultBoostZoneWidth, 0, 25, 1 });
            rows.push_back({ Kind::Toggle, "throttle-hold-boost", "Boosters take the throttle", "While the boosters fire, the game keeps its own thrust and the lever takes over again afterwards.",
                "Throttle", "HoldForBoost", 1.0 });

            rows.push_back(Header("reverse-axis-group", "Reverse axis", "A separate axis, such as a toe brake, that reverses the ship while it is pressed. It works with or without the reverse zone."));
            rows.push_back({ Kind::Axis, "reverse-axis", "Axis", "Press the axis you want to use. Delete clears it.", "Throttle", "ReverseAxis" });
            rows.push_back({ Kind::Toggle, "reverse-axis-invert", "Invert", "Swap which end of the axis counts as pressed.", "Throttle", "ReverseAxisInvert" });
            rows.push_back({ Kind::Percent, "reverse-axis-pressed", "Pressed at (%)", "How far the axis has to travel before it counts as pressed.",
                "Throttle", "ReverseAxisPressedAt", 5, 1, 90, 1 });
            rows.push_back({ Kind::Percent, "reverse-below-speed", "Reverse below speed", "Reverse, from the zone or the axis, only engages once the ship is slower than this.",
                "Throttle", "ReverseBelowSpeed", 5, 0, 100, 1 });
            return rows;
        }

        std::vector<Row> AxisRows()
        {
            std::vector<Row> rows;
            rows.push_back(Header("flight-about", "Flight control", "Absolute Control flies the ship from the axes bound on these pages."));
            rows.push_back({ Kind::Toggle, "flight-enabled", "Enabled", "Turn off to fly with the game's own controls without losing your bindings. Ship buttons have their own switch.",
                "General", "Enabled", 1.0 });
            AddAxis(rows, "pitch", "Pitch", "Nose up and down.", "Pitch", 0);
            AddAxis(rows, "yaw", "Yaw", "Nose left and right.", "Yaw", 0);
            AddAxis(rows, "roll", "Roll", "Works together with sideways strafe.", "Roll", 0);
            rows.push_back({ Kind::Toggle, "roll-enabled", "Roll enabled", "Turn roll off without losing its binding.", "Roll", "Enabled", 1.0 });
            AddAxis(rows, "strafe-side", "Strafe sideways", "Slide left and right. Your flight mode key is held for you while you strafe.", "StrafeSideways", 5);
            AddAxis(rows, "strafe-up", "Strafe up and down", "Slide up and down.", "StrafeVertical", 5);
            return rows;
        }

        std::vector<Row> ReticleRows()
        {
            std::vector<Row> rows;
            rows.push_back(Header("reticle-about", "Reticle", "What places the aiming reticle. Anything but the mouse also stops a bumped mouse shifting it."));
            Row mode{ Kind::Choice, "reticle-mode", "Reticle follows",
                "The mouse: left to the game. Flight stick: pitch and yaw move the reticle and the ship follows it, like a gamepad stick. "
                "Its own axes: a mini stick moves it while the flight stick steers. Held centred: it stays in the middle. "
                "With AbsoluteZero installed the mouse keeps it.",
                "Reticle", "Mode" };
            mode.choices = { { "Mouse", "The mouse" }, { "FlightStick", "Flight stick" }, { "OwnAxes", "Its own axes" }, { "Centred", "Held centred" } };
            mode.maximum = static_cast<int>(mode.choices.size()) - 1;
            rows.push_back(std::move(mode));
            rows.push_back({ Kind::Percent, "reticle-stick-sensitivity", "Flight stick reach (%)",
                "Used with Flight stick. Above 100 the reticle reaches its edge before the stick reaches its stop.",
                "Reticle", "StickSensitivity", 100, 10, 400, 5 });
            AddAxis(rows, "aim-yaw", "Reticle left and right", "Used with Its own axes.", "AimYaw", 4, 400);
            AddAxis(rows, "aim-pitch", "Reticle up and down", "Used with Its own axes.", "AimPitch", 4, 400);
            return rows;
        }

        std::vector<Row> ButtonRows()
        {
            std::vector<Row> rows;
            rows.push_back(Header("buttons-about", "Ship buttons",
                "Each button presses the key the game has for that action. Every action also has a (2nd) slot so you can "
                "double-bind throttle grip and dual-stick hats."));
            rows.push_back({ Kind::Toggle, "buttons-enabled", "Enabled", "Turn every ship button off without losing the bindings.",
                "ShipButtons", "Enabled", 1.0 });
            rows.push_back({ Kind::Toggle, "buttons-follow", "Follow game key rebinds", "On: a button presses whatever key the game currently has for its action. Off: it always presses the game's default key.",
                "ShipButtons", "FollowGameRebinds", 1.0 });

            struct Group
            {
                ShipActionGroup group;
                std::string_view id, title, about;
            };
            constexpr std::array<Group, 5> kGroups{ {
                { ShipActionGroup::WeaponsCombat, "weapons", "Weapons", "Fire each weapon group." },
                { ShipActionGroup::FlightSystems, "flight", "Flight systems", "Boosters, flight mode, targeting, scanner and repair." },
                { ShipActionGroup::NavigationContext, "systems", "Power and targets", "Move power between systems and pick targets." },
                { ShipActionGroup::Camera, "camera", "Camera", "Point of view and zoom." },
                { ShipActionGroup::CockpitDocking, "cockpit", "Cockpit and docking", "Take off, get up and leave the ship." },
            } };
            for (const auto& group : kGroups) {
                rows.push_back(Header(std::string(group.id) + "-group", std::string(group.title), std::string(group.about)));
                // The game's own order within each group.
                for (const auto actionId : kNativeShipButtonActions) {
                    const auto* action = FindShipAction(actionId);
                    if (!action || action->group != group.group) continue;
                    const auto index = static_cast<std::size_t>(action - kShipActionCatalog.data());
                    const bool targetButton = actionId == "PreviousTargetSystem" || actionId == "NextTargetSystem";
                    if (actionId == "PreviousTargetSystem") {
                        Row choice{ Kind::Choice, "target-cycle", "Cycle target system with",
                            "How you pick a target's system in Targeting Mode. Power buttons: Previous and Next System do both there. "
                            "An axis: push it for one step, then let it centre. Own buttons: the two rows below.",
                            "ShipButtons", "CycleTargetSystemWith" };
                        choice.choices = { { "PowerButtons", "Power buttons" }, { "Roll", "Roll axis" }, { "Yaw", "Yaw axis" },
                            { "StrafeSideways", "Strafe sideways axis" }, { "OwnButtons", "Own buttons" } };
                        // The menu treats a choice as a range of whole numbers, one per option.
                        choice.maximum = static_cast<int>(choice.choices.size()) - 1;
                        rows.push_back(std::move(choice));
                    }
                    rows.push_back({ Kind::Button, "button-" + std::string(action->actionId), std::string(action->displayLabel),
                        targetButton ? "Only used when Cycle target system with is set to Own buttons. Press the button or hat you want to use. Delete clears it." :
                            "Press the button or hat you want to use. Delete clears it.",
                        "ShipButtons", std::string(Rt::ShipSettingKey(index)) });
                    rows.push_back({ Kind::Button, "button-" + std::string(action->actionId) + "-alt",
                        std::string(action->displayLabel) + " (2nd)",
                        "Optional second button or hat for the same action (e.g. left stick alongside throttle grip). Delete clears it.",
                        "ShipButtonsSecondary", std::string(Rt::ShipSettingKey(index)) });
                }
            }
            return rows;
        }
        // Looking around the cockpit: a head tracker, a stick, or both on each axis.
        std::vector<Row> LookRows()
        {
            std::vector<Row> rows;
            rows.push_back(Header("look-about", "Look",
                "Turn the cockpit camera with a head tracker, a mini stick, or both. Each axis takes two inputs and adds them. "
                "A tracker axis turns the view by the angle you turn your head; a stick's full travel reaches the limit. "
                "Run OpenTrack with its freetrack 2.0 Enhanced output and it works without binding anything. "
                "Remove the old Absolute Head Tracking mod: with it installed, this page does nothing."));
            rows.push_back({ Kind::Toggle, "look-enabled", "Enabled", "Turn looking around off without losing its bindings.", "Look", "Enabled", 1.0 });
            struct Axis
            {
                std::string_view id, title, about, section, tracker, lowLabel, highLabel;
                double low, high;
            };
            constexpr std::array<Axis, 3> kAxes{ {
                { "look-yaw", "Look left and right", "Turning your head, or a stick's left and right.", "LookYaw", "OpenTrack@Yaw",
                  "Limit right (degrees)", "Limit left (degrees)", -85, 85 },
                { "look-pitch", "Look up and down", "Tilting your head, or a stick's forward and back.", "LookPitch", "OpenTrack@Pitch",
                  "Limit down (degrees)", "Limit up (degrees)", -60, 60 },
                { "look-roll", "Lean", "Tilting your head to the side.", "LookRoll", "OpenTrack@Roll",
                  "Limit right (degrees)", "Limit left (degrees)", -45, 45 },
            } };
            for (const auto& axis : kAxes) {
                const std::string name(axis.id), where(axis.section);
                rows.push_back(Header(name + "-group", std::string(axis.title), std::string(axis.about)));
                rows.push_back({ Kind::Toggle, name + "-enabled", "Enabled", "Turn this axis off without losing its bindings.", where, "Enabled", 1.0 });
                Row first{ Kind::Axis, name + "-axis", "Axis", "Turn your head or move the axis you want to use. Delete clears it.", where, "Axis" };
                first.target = std::string(axis.tracker);
                rows.push_back(std::move(first));
                rows.push_back({ Kind::Toggle, name + "-invert", "Invert", "Swap the axis's direction.", where, "Invert" });
                rows.push_back({ Kind::Percent, name + "-sensitivity", "Sensitivity (%)",
                    "Scales the axis. For a tracker, 100 turns the view as far as you turn your head; 200 turns it twice as far.",
                    where, "Sensitivity", 100, 10, 400, 5 });
                rows.push_back({ Kind::Axis, name + "-second", "Second axis", "Another axis added to the first, such as a mini stick. Delete clears it.",
                    where, "SecondAxis" });
                rows.push_back({ Kind::Toggle, name + "-second-invert", "Second axis invert", "Swap the second axis's direction.", where, "SecondAxisInvert" });
                rows.push_back({ Kind::Percent, name + "-second-deadzone", "Second axis deadzone (%)", "A stick's travel around the centre that does nothing.",
                    where, "SecondAxisDeadzone", 10, 0, 50, 1 });
                Row low{ Kind::Percent, name + "-low", std::string(axis.lowLabel), "How far the view can turn this way.",
                    where, "Minimum", axis.low, 0, 180, 5 };
                low.negate = true;
                rows.push_back(std::move(low));
                rows.push_back({ Kind::Percent, name + "-high", std::string(axis.highLabel), "How far the view can turn this way.",
                    where, "Maximum", axis.high, 0, 180, 5 });
            }
            rows.push_back(Header("look-shared", "Tracking", "Shared by every axis."));
            rows.push_back({ Kind::Percent, "look-tracker-deadzone", "Tracker deadzone (degrees)", "Head movement around the centre that does nothing.",
                "Look", "TrackerDeadzone", 0, 0, 30, 1 });
            rows.push_back({ Kind::Percent, "look-smoothing", "Smoothing (%)", "Eases the view after your head. More is smoother but lags.",
                "Look", "Smoothing", 15, 0, 95, 5 });
            rows.push_back({ Kind::Button, "look-recentre", "Recentre button",
                "Where your head is now becomes straight ahead. Ctrl+Alt+C does the same unless changed in the file.", "Look", "RecentreButton" });
            rows.push_back({ Kind::Button, "look-toggle", "On and off button",
                "Switches looking around off and on. Ctrl+Alt+T does the same unless changed in the file.", "Look", "ToggleButton" });
            rows.push_back(Header("look-fire", "Field of fire", "With the view turned, your guns fire where you look, but only within a cone around the ship's nose."));
            rows.push_back({ Kind::Percent, "look-cone", "Firing cone (degrees)",
                "How far either side of the nose the guns can follow your view. Past it, they fire at the cone's edge, shown by the lead circle. 0 lifts the limit.",
                "Look", "FiringCone", 30, 0, 90, 5 });
            return rows;
        }

        void AddFreeCamAxis(std::vector<Row>& rows, std::string_view id, std::string_view title,
            std::string_view about, std::string_view section, bool includeEnabledToggle = false)
        {
            const std::string name(id), where(section);
            rows.push_back(Header(name + "-group", std::string(title), std::string(about)));
            if (includeEnabledToggle) {
                rows.push_back({ Kind::Toggle, name + "-enabled", "Enabled",
                    "Allow roll input in the free camera.", "FreeCamera", "RollEnabled", 1.0 });
            }
            rows.push_back({ Kind::Axis, name + "-axis", "Axis",
                "Move the stick or slider axis you want to use. Delete clears it.", where, "Axis" });
            rows.push_back({ Kind::Toggle, name + "-invert", "Invert",
                "Swap the axis's direction.", where, "Invert", 0.0 });
            rows.push_back({ Kind::Percent, name + "-deadzone", "Deadzone (%)",
                "Travel around the centre that does nothing.", where, "Deadzone", 6, 0, 50, 1 });
            rows.push_back({ Kind::Percent, name + "-sensitivity", "Sensitivity (%)",
                "Scales this axis's output relative to base speed.", where, "Sensitivity", 100, 10, 200, 5 });
        }

        std::vector<Row> FreeCameraRows()
        {
            std::vector<Row> rows;
            rows.push_back(Header("freecam-about", "Free Camera",
                "Control Starfield's free camera (tfc) with its own dedicated HOTAS bindings. "
                "Ship flight output is automatically paused while driving the free camera."));
            rows.push_back({ Kind::Toggle, "freecam-enabled", "Enabled",
                "Allow HOTAS free-camera control when toggled on.", "FreeCamera", "Enabled", 1.0 });
            rows.push_back({ Kind::Button, "freecam-toggle", "On and off button",
                "Toggles HOTAS free-camera control on and off while in tfc. Ctrl+Alt+F does the same unless changed in the file.",
                "FreeCamera", "ToggleButton" });
            rows.push_back({ Kind::Button, "freecam-lock", "Lock rotation button",
                "Hold to freeze pan, tilt and roll while translating.",
                "FreeCamera", "LockRotationButton" });
            rows.push_back({ Kind::Button, "freecam-reset-roll", "Reset roll button",
                "Levels the camera horizon back to zero roll.",
                "FreeCamera", "ResetRollButton" });
            rows.push_back({ Kind::Percent, "freecam-move-speed", "Move speed (%)",
                "Translation speed scale. 100% is 3 m/s at full throw.",
                "FreeCamera", "MoveSpeed", 100, 10, 500, 10 });
            rows.push_back({ Kind::Percent, "freecam-turn-speed", "Turn speed (%)",
                "Pan, tilt and roll rate scale. 100% is 45 deg/s at full throw.",
                "FreeCamera", "TurnSpeed", 100, 10, 300, 10 });
            rows.push_back({ Kind::Percent, "freecam-smoothing", "Smoothing (%)",
                "Velocity inertia for silky ease-in and ease-out starts and stops.",
                "FreeCamera", "Smoothing", 75, 0, 95, 5 });
            rows.push_back({ Kind::Percent, "freecam-curve", "Stick curve (%)",
                "Exponential response curve. 100% is linear, 200% quadratic, 300% cubic precision near centre.",
                "FreeCamera", "Curve", 200, 100, 300, 10 });

            rows.push_back(Header("freecam-speed-group", "Speed limit",
                "Optional lever or rotary axis that continuously scales camera movement speed from slow creep up to full Move speed."));
            rows.push_back({ Kind::Axis, "freecam-speed-axis", "Speed limit axis",
                "Bind a throttle lever, slider or rotary to scale movement speed. Delete clears it for constant full Move speed.",
                "FreeCamera", "SpeedLimitAxis" });
            rows.push_back({ Kind::Toggle, "freecam-speed-invert", "Invert speed axis",
                "Swap which end of the lever gives maximum camera speed.",
                "FreeCamera", "SpeedLimitInvert", 0.0 });
            rows.push_back({ Kind::Percent, "freecam-speed-min", "Minimum speed (%)",
                "Lowest speed multiplier when the speed limit axis is at minimum travel.",
                "FreeCamera", "SpeedLimitMin", 5, 0, 50, 5 });
            rows.push_back({ Kind::Toggle, "freecam-speed-turn", "Also scale turn speed",
                "Have the speed limit axis scale pan, tilt and roll rate as well as movement.",
                "FreeCamera", "SpeedLimitAffectsTurn", 0.0 });

            AddFreeCamAxis(rows, "freecam-fwd", "Move forward / back",
                "Centred axis for dollying along the camera's view direction.", "FreeCameraForward");
            AddFreeCamAxis(rows, "freecam-lat", "Move left / right",
                "Centred axis for trucking sideways relative to the camera.", "FreeCameraSideways");
            AddFreeCamAxis(rows, "freecam-vert", "Move up / down",
                "Centred axis for raising and lowering camera altitude.", "FreeCameraVertical");
            AddFreeCamAxis(rows, "freecam-yaw", "Pan left / right (Yaw)",
                "Centred axis for turning the camera left and right.", "FreeCameraYaw");
            AddFreeCamAxis(rows, "freecam-pitch", "Tilt up / down (Pitch)",
                "Centred axis for pitching the camera up and down.", "FreeCameraPitch");
            AddFreeCamAxis(rows, "freecam-roll", "Roll",
                "Centred axis for banking the camera horizon left and right.", "FreeCameraRoll", true);
            return rows;
        }

        Row Line(std::string id, std::string label, std::string description, std::string text)
        {
            Row row{ Kind::Text, std::move(id), std::move(label), std::move(description) };
            row.maximum = 255;
            row.target = std::move(text);
            return row;
        }

        void AddDecoupledAxis(std::vector<Row>& rows, std::string_view id, std::string_view title,
            std::string_view about, std::string_view section, std::string_view axisDescription)
        {
            const std::string name(id), where(section);
            rows.push_back(Header(name + "-group", std::string(title), std::string(about)));
            rows.push_back({ Kind::Axis, name + "-axis", "Axis",
                std::string(axisDescription), where, "Axis" });
            rows.push_back({ Kind::Toggle, name + "-invert", "Invert", "Swap the axis's direction.", where, "Invert", 0.0 });
            rows.push_back({ Kind::Percent, name + "-deadzone", "Deadzone (%)",
                "Travel around centre that commands zero output.", where, "Deadzone", 5, 0, 50, 1 });
            rows.push_back({ Kind::Percent, name + "-saturation", "Full output at (%)",
                "Deflection that reaches full output.", where, "FullOutputAt", 100, 5, 100, 5 });
            rows.push_back({ Kind::Percent, name + "-sensitivity", "Sensitivity (%)",
                "Scales this axis's output.", where, "Sensitivity", 100, 10, 200, 5 });
        }

        std::vector<Row> DecoupledRows()
        {
            std::vector<Row> rows;
            rows.push_back(Header("decoupled-about", "Decoupled 6DoF Flight (Experimental)",
                "Bespoke 6DoF Newtonian fighter flight model with dual-stick zero-center coasting, "
                "custom overheat boost, parking brake, and G-force blackout/redout simulation."));
            rows.push_back({ Kind::Toggle, "decoupled-enabled", "Enabled",
                "Enable experimental Decoupled and Full Newtonian flight.", "DecoupledFlight", "Enabled", 1.0 });
            rows.push_back(Line("decoupled-ship-status", "Active ship",
                "Live ship identity, Avro Arrow / Parasite Bay link status, and per-ship list status.", ""));
            rows.push_back({ Kind::Action, "decoupled-toggle-ship", "Toggle 6DoF for current ship",
                "Add or remove the ship you are currently piloting from the per-ship 6DoF list." });
            rows.push_back({ Kind::Reset, "decoupled-clear-ships", "Clear per-ship list",
                "Remove all saved ships from the per-ship 6DoF list. This cannot be undone." });

            Row scope{ Kind::Choice, "decoupled-scope", "Apply to ships",
                "Which ships use 6DoF flight: Avro Arrows + listed ships, only listed ships, all ships, or off.",
                "DecoupledFlight", "Scope" };
            scope.choices = {
                { "ArrowAndTagged", "Arrows + listed ships" },
                { "PerShip", "Listed ships only" },
                { "AllShips", "All ships" },
                { "Off", "Off" },
            };
            scope.maximum = static_cast<int>(scope.choices.size()) - 1;
            rows.push_back(std::move(scope));

            Row activation{ Kind::Choice, "decoupled-activation", "Activation",
                "Auto-engage enters 6DoF automatically on qualifying ships. Manual waits for your Toggle button or key.",
                "DecoupledFlight", "Activation" };
            activation.choices = { { "AutoEngage", "Auto-engage" }, { "ManualToggle", "Manual toggle" } };
            activation.maximum = static_cast<int>(activation.choices.size()) - 1;
            rows.push_back(std::move(activation));

            Row defMode{ Kind::Choice, "decoupled-default-mode", "Default mode",
                "Decoupled keeps rotation rate-stabilized. Full Newtonian preserves angular momentum too.",
                "DecoupledFlight", "DefaultMode" };
            defMode.choices = { { "Decoupled", "Decoupled (rate rotation)" }, { "FullNewtonian", "Full Newtonian (free rotation)" } };
            defMode.maximum = static_cast<int>(defMode.choices.size()) - 1;
            rows.push_back(std::move(defMode));

            rows.push_back({ Kind::Toggle, "decoupled-coupled", "Coupled flight assist",
                "Optional speed-matching assist along the nose that damps sideways drift when strafe sticks are released.",
                "DecoupledFlight", "CoupledAssist", 0.0 });
            rows.push_back({ Kind::Toggle, "decoupled-bay-tuning", "Use Arrow bay console tuning",
                "Allow the Robotique Lachance console in the Parasite Bay to set the Arrow's mode and tuning.",
                "DecoupledFlight", "UseBayTuning", 1.0 });
            rows.push_back({ Kind::Toggle, "decoupled-hud", "Show 6DoF HUD (TVI, G-meter, boost)",
                "Display the green/red TVI, G-force meter, boost heat gauge, space brake banner, and G vignette.",
                "DecoupledFlight", "ShowHudMarker", 1.0 });

            rows.push_back(Header("decoupled-controls", "Dual-stick & cockpit controls",
                "Assumes dual-stick input where centered longitudinal stick gives zero acceleration and preserves momentum."));
            Row inputMode{ Kind::Choice, "decoupled-input-mode", "Forward / retro input",
                "Centered dual stick: center is coast, push forward/back for analog thrust. Unipolar lever: uses Throttle page zones.",
                "DecoupledFlight", "LongitudinalInput" };
            inputMode.choices = { { "CenteredDualStick", "Centered dual stick" }, { "UnipolarThrottle", "Unipolar throttle lever" } };
            inputMode.maximum = static_cast<int>(inputMode.choices.size()) - 1;
            rows.push_back(std::move(inputMode));

            Row brakeMode{ Kind::Choice, "decoupled-brake-mode", "Space brake mode",
                "Hold to brake acts as an active space brake with fine creep override. Latched toggles on until pressed again.",
                "DecoupledFlight", "BrakeMode" };
            brakeMode.choices = { { "HoldYielding", "Hold to brake (space brake)" }, { "Latched", "Latched toggle (parking)" } };
            brakeMode.maximum = static_cast<int>(brakeMode.choices.size()) - 1;
            rows.push_back(std::move(brakeMode));

            rows.push_back({ Kind::Button, "decoupled-toggle-btn", "Toggle 6DoF button",
                "Switch between 6DoF and Stock flight. Keyboard default: F7.", "DecoupledFlight", "ToggleButton" });
            rows.push_back({ Kind::Button, "decoupled-rot-btn", "Free rotation toggle button",
                "Switch between rate-stabilized rotation and full Newtonian torque. Keyboard default: F8.",
                "DecoupledFlight", "FreeRotationButton" });
            rows.push_back({ Kind::Button, "decoupled-brake-btn", "Space brake button",
                "Fires retro and RCS thrusters to arrest velocity (combine with Boost for max braking). Keyboard default: X.",
                "DecoupledFlight", "BrakeButton" });
            rows.push_back({ Kind::Button, "decoupled-boost-btn", "Bespoke boost button",
                "Dedicated button for 6DoF overheat boost (Fire Boosters, Fire Boosters (2nd), and Left Shift also work automatically).",
                "DecoupledFlight", "BoostButton" });
            rows.push_back({ Kind::Button, "decoupled-coupled-btn", "Coupled assist toggle button",
                "Toggles optional coupled speed-hold flight assist in flight.", "DecoupledFlight", "CoupledToggleButton" });

            rows.push_back(Header("decoupled-tuning", "Fighter flight model tuning",
                "Asymmetrical fighter thrust profile scaled to Starfield's 150 cruise / top boost envelope."));
            rows.push_back({ Kind::Percent, "dec-accel-scale", "Acceleration scale (%)",
                "Overall thrust authority multiplier.", "DecoupledFlight", "AccelerationScale", 100, 25, 300, 5 });
            rows.push_back({ Kind::Percent, "dec-fwd-ratio", "Forward ratio (%)",
                "Main engine share of base authority.", "DecoupledFlight", "ForwardRatio", 100, 25, 200, 5 });
            rows.push_back({ Kind::Percent, "dec-retro-ratio", "Retro ratio (%)",
                "Strong reverse braking thrust share.", "DecoupledFlight", "RetroRatio", 85, 10, 150, 5 });
            rows.push_back({ Kind::Percent, "dec-lat-ratio", "Lateral ratio (%)",
                "Lateral RCS strafe share.", "DecoupledFlight", "LateralRatio", 65, 10, 150, 5 });
            rows.push_back({ Kind::Percent, "dec-up-ratio", "Up ratio (%)",
                "High-power upward launch and pitch-pull thrust share.", "DecoupledFlight", "UpRatio", 80, 10, 150, 5 });
            rows.push_back({ Kind::Percent, "dec-down-ratio", "Down ratio (%)",
                "Reduced ventral downward thrust share.", "DecoupledFlight", "DownRatio", 45, 10, 150, 5 });
            rows.push_back({ Kind::Percent, "dec-rcs-scale", "RCS scale (%)",
                "Combined multiplier on retro, lateral, up, and down thrusters.", "DecoupledFlight", "RcsScale", 100, 25, 300, 5 });
            rows.push_back({ Kind::Percent, "dec-fade", "Accel fade exponent (x100)",
                "Slows acceleration smoothly as you climb toward top boost speed. 185 = 1.85, 0 = off.",
                "DecoupledFlight", "AccelFadeExponent", 185, 0, 500, 5 });
            rows.push_back({ Kind::Percent, "dec-momentum", "Momentum parity (%)",
                "Matches braking and turning cost to what building that speed took (100% = full Fighter feel).",
                "DecoupledFlight", "MomentumParity", 100, 0, 100, 5 });
            rows.push_back({ Kind::Percent, "dec-bleed", "Overspeed bleed (tenths of sec)",
                "Time constant pulling overspeed gently back to the cap. 20 = 2.0 s, 0 = off.",
                "DecoupledFlight", "OverspeedBleedTenths", 20, 0, 100, 5 });
            rows.push_back({ Kind::Percent, "dec-jerk", "Jerk limit (m/s^3)",
                "Smooths sudden thrust onset. 0 = instant.", "DecoupledFlight", "JerkLimit", 120, 0, 500, 10 });
            rows.push_back({ Kind::Percent, "dec-turn", "Turn rate scale (%)",
                "Scales pitch, roll, and yaw rotation rates.", "DecoupledFlight", "TurnRate", 100, 25, 250, 5 });
            rows.push_back({ Kind::Toggle, "dec-autobank", "Auto-bank on yaw",
                "Off gives pure yaw without unwanted roll.", "DecoupledFlight", "AutoBankOnYaw", 0.0 });
            rows.push_back({ Kind::Percent, "dec-curve", "Stick response curve (%)",
                "Expo curve on dual-stick thrust (100 = linear, 135 = responsive center).",
                "DecoupledFlight", "StickCurve", 135, 100, 300, 10 });
            rows.push_back({ Kind::Percent, "dec-max-speed", "Max speed (m/s, 0 = boost cap)",
                "0 uses each ship's full top boost speed. Set above 0 to override.",
                "DecoupledFlight", "MaxSpeed", 0, 0, 2000, 25 });

            rows.push_back(Header("decoupled-boost", "Custom overheat boost",
                "Multiplies 6-axis acceleration without raising the speed cap, warming through a hot zone before overheat."));
            rows.push_back({ Kind::Toggle, "dec-boost-on", "Custom boost enabled",
                "Use the mod's heat-budget boost in 6DoF flight.", "DecoupledFlight", "BoostEnabled", 1.0 });
            rows.push_back({ Kind::Percent, "dec-boost-mul", "Boost acceleration (%)",
                "Acceleration multiplier at full hot-zone strength (220 = 2.2x).",
                "DecoupledFlight", "BoostMultiplier", 220, 100, 400, 10 });
            rows.push_back({ Kind::Percent, "dec-boost-heat", "Heat time (tenths of sec)",
                "Continuous boost seconds from cold to overheat (60 = 6.0 s).",
                "DecoupledFlight", "BoostHeatTenths", 60, 10, 150, 5 });
            rows.push_back({ Kind::Percent, "dec-boost-cool", "Cool time (tenths of sec)",
                "Seconds to cool from full heat to cold (70 = 7.0 s).",
                "DecoupledFlight", "BoostCoolTenths", 70, 10, 200, 5 });
            rows.push_back({ Kind::Percent, "dec-boost-relight", "Relight threshold (%)",
                "Heat must cool below this level before boost unlocks after overheat.",
                "DecoupledFlight", "BoostRelight", 30, 0, 90, 5 });
            rows.push_back({ Kind::Percent, "dec-boost-cold", "Cold boost strength (%)",
                "Share of boost delivered when cold before reaching the hot zone.",
                "DecoupledFlight", "BoostColdStrength", 50, 0, 100, 5 });
            rows.push_back({ Kind::Percent, "dec-boost-hot", "Hot zone start (%)",
                "Heat percentage where boost reaches full strength.",
                "DecoupledFlight", "BoostHotZone", 70, 20, 95, 5 });

            rows.push_back(Header("decoupled-g", "G-force simulation",
                "Positive-G blackout and negative-G crimson redout vignette driven by real 6DoF acceleration."));
            rows.push_back({ Kind::Toggle, "dec-g-on", "G-force effects enabled",
                "Simulate blackout/redout strain above tolerance.", "DecoupledFlight", "GEffectsEnabled", 1.0 });
            rows.push_back({ Kind::Toggle, "dec-g-ctrl", "Blackout takes control",
                "Pilot inputs drop out during G-LOC/redout until strain recovers.",
                "DecoupledFlight", "GBlackoutControls", 1.0 });
            rows.push_back({ Kind::Percent, "dec-g-scale", "G unit scale (%)",
                "Scales simulated G-load relative to ship acceleration.",
                "DecoupledFlight", "GUnitScale", 100, 20, 500, 10 });
            rows.push_back({ Kind::Percent, "dec-g-up", "Tolerance +G up (tenths g)",
                "Positive canopy-up G before blackout strain builds (60 = 6.0 g).",
                "DecoupledFlight", "GToleranceUp", 60, 10, 400, 5 });
            rows.push_back({ Kind::Percent, "dec-g-down", "Tolerance -G down / redout (tenths g)",
                "Negative-G tolerance before crimson redout builds (30 = 3.0 g).",
                "DecoupledFlight", "GToleranceDown", 30, 10, 400, 5 });
            rows.push_back({ Kind::Percent, "dec-g-lat", "Tolerance sideways (tenths g)",
                "Lateral G tolerance (50 = 5.0 g).", "DecoupledFlight", "GToleranceLateral", 50, 10, 400, 5 });
            rows.push_back({ Kind::Percent, "dec-g-fwd", "Tolerance forward/back (tenths g)",
                "Longitudinal G tolerance (90 = 9.0 g).", "DecoupledFlight", "GToleranceForward", 90, 10, 600, 5 });
            rows.push_back({ Kind::Percent, "dec-g-onset", "Strain onset (tenths of sec)",
                "Seconds at 2x tolerance from clear vision to blackout (35 = 3.5 s).",
                "DecoupledFlight", "GOnsetTenths", 35, 5, 200, 5 });
            rows.push_back({ Kind::Percent, "dec-g-rec", "Strain recovery (tenths of sec)",
                "Seconds to recover once back under tolerance (40 = 4.0 s).",
                "DecoupledFlight", "GRecoveryTenths", 40, 5, 200, 5 });

            rows.push_back(Header("decoupled-brake-cfg", "Space brake",
                "Arrests velocity with real thruster authority (combine with Boost for afterburner braking)."));
            rows.push_back({ Kind::Percent, "dec-brake-str", "Brake strength (%)",
                "Share of thruster authority used for braking.", "DecoupledFlight", "BrakeStrength", 100, 10, 100, 5 });
            rows.push_back({ Kind::Percent, "dec-brake-ov", "Held brake override (%)",
                "Thrust share that pushes through a held brake for fine docking creep.",
                "DecoupledFlight", "BrakeOverride", 10, 0, 50, 2 });
            rows.push_back({ Kind::Percent, "dec-brake-settle", "Settle time (tenths of sec)",
                "Exponential flare settle time near zero speed (4 = 0.4 s).",
                "DecoupledFlight", "BrakeSettleTenths", 4, 1, 30, 1 });
            return rows;
        }

        std::vector<Row> DecoupledInputsRows()
        {
            constexpr std::string_view kSixDofAxisDesc =
                "Dedicated 6DoF axis (used only while 6DoF flight is active; stock flight stays on Throttle and Flight Axes).";
            constexpr std::string_view kArrowAxisDesc =
                "Optional Arrow-only override when Arrow bespoke inputs are enabled (falls back to 6DoF, then native).";

            std::vector<Row> rows;
            rows.push_back(Header("decoupled-inputs-about", "6DoF Inputs (HOSAS)",
                "Optional dedicated dual-stick axes for 6DoF flight. Leave unbound to reuse your Throttle and Flight Axes."));
            AddDecoupledAxis(rows, "decoupled-fwd", "6DoF Forward / Retro thrust",
                "Centered dual-stick axis for forward and reverse acceleration.", "DecoupledForward", kSixDofAxisDesc);
            AddDecoupledAxis(rows, "decoupled-lat", "6DoF Lateral thrust",
                "Centered dual-stick axis for port and starboard acceleration.", "DecoupledLateral", kSixDofAxisDesc);
            AddDecoupledAxis(rows, "decoupled-vert", "6DoF Vertical thrust",
                "Centered dual-stick axis for dorsal and ventral acceleration.", "DecoupledVertical", kSixDofAxisDesc);
            AddDecoupledAxis(rows, "decoupled-pitch", "6DoF Pitch rotation",
                "Optional dedicated pitch stick axis while 6DoF is active.", "DecoupledPitch", kSixDofAxisDesc);
            AddDecoupledAxis(rows, "decoupled-yaw", "6DoF Yaw rotation",
                "Optional dedicated yaw stick/rudder axis while 6DoF is active.", "DecoupledYaw", kSixDofAxisDesc);
            AddDecoupledAxis(rows, "decoupled-roll", "6DoF Roll rotation",
                "Optional dedicated roll stick axis while 6DoF is active.", "DecoupledRoll", kSixDofAxisDesc);

            rows.push_back(Header("arrow-inputs-about", "Avro Arrow Bespoke Inputs",
                "Optional craft-specific dual-stick override for the Arrow when flying 6DoF."));
            rows.push_back({ Kind::Toggle, "arrow-bespoke-inputs", "Enable bespoke Arrow inputs",
                "When on, bound Arrow axes and buttons override global 6DoF inputs while piloting the Arrow.",
                "DecoupledFlight", "ArrowBespokeInputs", 0.0 });

            Row arrowMode{ Kind::Choice, "arrow-input-mode", "Arrow forward / retro input",
                "Fallback longitudinal mode on the Arrow if Arrow Forward / Retro axis is unbound.",
                "DecoupledFlight", "ArrowLongitudinalInput" };
            arrowMode.choices = {
                { "Inherit", "Use 6DoF setting" },
                { "CenteredDualStick", "Centered dual stick" },
                { "UnipolarThrottle", "Unipolar throttle lever" },
            };
            arrowMode.maximum = static_cast<int>(arrowMode.choices.size()) - 1;
            rows.push_back(std::move(arrowMode));

            rows.push_back({ Kind::Button, "arrow-boost-btn", "Arrow bespoke boost button",
                "Arrow-only bespoke boost button (always active on the Arrow, even when bespoke axes are off).",
                "DecoupledFlight", "ArrowBoostButton" });
            rows.push_back({ Kind::Button, "arrow-brake-btn", "Arrow space brake button",
                "Arrow-only space brake button (always active on the Arrow alongside your global space brake button).",
                "DecoupledFlight", "ArrowBrakeButton" });

            AddDecoupledAxis(rows, "arrow-fwd", "Arrow Forward / Retro thrust",
                "Arrow-only centered longitudinal thrust axis.", "ArrowForward", kArrowAxisDesc);
            AddDecoupledAxis(rows, "arrow-lat", "Arrow Lateral thrust",
                "Arrow-only lateral thrust axis.", "ArrowLateral", kArrowAxisDesc);
            AddDecoupledAxis(rows, "arrow-vert", "Arrow Vertical thrust",
                "Arrow-only vertical thrust axis.", "ArrowVertical", kArrowAxisDesc);
            AddDecoupledAxis(rows, "arrow-pitch", "Arrow Pitch rotation",
                "Arrow-only pitch rotation axis.", "ArrowPitch", kArrowAxisDesc);
            AddDecoupledAxis(rows, "arrow-yaw", "Arrow Yaw rotation",
                "Arrow-only yaw rotation axis.", "ArrowYaw", kArrowAxisDesc);
            AddDecoupledAxis(rows, "arrow-roll", "Arrow Roll rotation",
                "Arrow-only roll rotation axis.", "ArrowRoll", kArrowAxisDesc);
            return rows;
        }

        // Where the settings came from, what an import couldn't bring, and the way out.
        std::vector<Row> SettingsRows()
        {
            std::vector<Row> rows;
            const auto report = Rt::ControlSettings::Instance().Report();
            rows.push_back(Header("settings-about", "Settings file", "One file, AbsoluteControl.ini, beside the plugin."));
            if (report.imported) {
                rows.push_back(Line("import-from", "Imported from", "Your AbsoluteHOTAS settings were copied in once. Those files are not read again, so editing them changes nothing.",
                    report.date.empty() ? report.from : std::format("{} on {}", report.from, report.date)));
                rows.push_back(Line("import-result", "Result", "Bindings and tuning for features Absolute Control has were carried over.",
                    report.dropped.empty() ? "Everything was carried over" :
                    std::format("{} not carried over", report.dropped.size())));
                // The menu shows the first of them; all of them are in the file's [Import] section.
                constexpr std::size_t kShown = 12;
                for (std::size_t index = 0; index < report.dropped.size() && index < kShown; ++index) {
                    // The box is narrow, so it shows the setting's name. The whole line is
                    // the description, read with the row selected.
                    const auto& line = report.dropped[index];
                    const auto colon = line.find(": ");
                    rows.push_back(Line(std::format("import-line-{}", index + 1), std::format("Not carried {}", index + 1),
                        line + ".", colon == std::string::npos ? line : line.substr(0, colon)));
                }
            } else {
                rows.push_back(Line("import-from", "Set up", "Nothing was imported from AbsoluteHOTAS.", "In this menu"));
            }
            rows.push_back(Header("fresh-group", "Start fresh", "More reliable than repairing old settings."));
            rows.push_back({ Kind::Reset, "settings-reset", "Reset flight settings", "Clears every binding and setting except Walk Speed, back to a new install. This can't be undone." });
            return rows;
        }

        Api::ControlDescriptorV1 Describe(const Row& row)
        {
            Api::ControlDescriptorV1 control;
            switch (row.kind) {
            case Kind::Header: control.kind = Api::ControlKind::GroupHeader; break;
            case Kind::Axis:
            case Kind::Button:
                control.kind = Api::ControlKind::InputBinding;
                control.flags = Api::kBindingController | Api::kBindingClearable;
                break;
            case Kind::Toggle: control.kind = Api::ControlKind::Toggle; break;
            case Kind::Percent: control.kind = Api::ControlKind::IntegerSlider; break;
            case Kind::Choice: control.kind = Api::ControlKind::Choice; break;
            case Kind::Action:
                control.kind = Api::ControlKind::Action;
                control.flags = Api::kControlMutatesDraft;
                break;
            case Kind::Text:
                control.kind = Api::ControlKind::TextInput;
                control.flags = Api::kControlReadOnly;
                break;
            case Kind::Reset:
                control.kind = Api::ControlKind::Action;
                control.flags = Api::kControlRequiresConfirmation;
                break;
            }
            Copy(control.controlId, row.id);
            Copy(control.label, row.label);
            Copy(control.description, row.description);
            control.minimumValue = row.minimum;
            control.maximumValue = row.maximum;
            control.stepValue = row.step;
            return control;
        }

        template <class MenuApi>
        void RegisterPage(const MenuApi& api, Page& page)
        {
            page.controls.clear();
            for (const auto& row : page.rows) page.controls.push_back(Describe(row));
            Api::PageDescriptorV1 descriptor;
            Copy(descriptor.moduleId, kModuleId);
            Copy(descriptor.pageId, page.pageId);
            Copy(descriptor.group, page.group);
            Copy(descriptor.displayName, page.name);
            Copy(descriptor.description, page.description);
            descriptor.context = &page;
            descriptor.readValue = &ReadValue;
            descriptor.writeDraft = &WriteDraft;
            descriptor.invokeAction = &InvokeAction;
            descriptor.readChoiceOptions = &ReadChoices;
            descriptor.beginBindingCapture = &BeginCapture;
            descriptor.pollBindingCapture = &PollCapture;
            descriptor.cancelBindingCapture = &CancelCapture;
            descriptor.apply = &Apply;
            descriptor.cancel = &Cancel;
            descriptor.controls = page.controls.data();
            descriptor.controlCount = static_cast<std::uint32_t>(page.controls.size());
            const auto result = api.registerPage(&descriptor);
            EvidenceLog::Event(result == Api::Result::Ok ? "flight_page_registered" : "flight_page_failed",
                std::format("page={} controls={} result={}", page.pageId, page.controls.size(), static_cast<std::uint32_t>(result)));
        }
    }

    void Register() noexcept
    {
        try {
            const auto* api = AbsoluteControlPanel_QueryApi(Api::kAbiVersion);
            if (!api || !api->registerPage) {
                EvidenceLog::Event("flight_page_failed", "menu API unavailable");
                return;
            }
            // The menu keeps pointers into these for as long as the game runs.
            static Page throttle{ "throttle", "Throttle", "Bind the lever and set its zones by feel.", "Flight", ThrottleRows() };
            static Page axes{ "flight-axes", "Flight Axes", "Bind and shape pitch, yaw, roll and strafe.", "Flight", AxisRows() };
            static Page decoupled{ "decoupled-6dof", "Decoupled 6DoF", "Experimental 6DoF flight, overheat boost and G-sim.", "Flight", DecoupledRows() };
            static Page decoupledInputs{ "decoupled-inputs", "6DoF & Arrow Inputs", "Dedicated dual-stick axes for 6DoF and optional Avro Arrow overrides.", "Flight", DecoupledInputsRows() };
            static Page reticle{ "reticle", "Reticle", "Choose what moves the aiming reticle.", "Flight", ReticleRows() };
            static Page buttons{ "ship-buttons", "Ship Buttons", "Bind buttons and hats to ship actions.", "Flight", ButtonRows() };
            static Page settings{ "settings-file", "Settings File", "Where your settings came from, and how to start fresh.", "Setup", SettingsRows() };
            static Page look{ "look", "Look", "Head tracking and looking around the cockpit.", "Look and Aim", LookRows() };
            static Page freeCamera{ "free-camera", "Free Camera", "Fly Starfield's free camera (tfc) with your HOTAS.", "Look and Aim", FreeCameraRows() };
            g_pages = { &throttle, &axes, &decoupled, &decoupledInputs, &reticle, &buttons, &look, &freeCamera, &settings };
            RegisterPage(*api, throttle);
            RegisterPage(*api, axes);
            RegisterPage(*api, decoupled);
            RegisterPage(*api, decoupledInputs);
            RegisterPage(*api, reticle);
            RegisterPage(*api, buttons);
            RegisterPage(*api, look);
            RegisterPage(*api, freeCamera);
            RegisterPage(*api, settings);
            {
                const std::scoped_lock lock{ throttle.mutex, axes.mutex, reticle.mutex, look.mutex };
                SyncViews(throttle);
                SyncViews(axes);
                SyncViews(reticle);
                SyncViews(look);
            }

            // Live graphs: the lever with its zones, pinned above the Throttle page, and a
            // bar for each stick axis on Flight Axes.
            const auto* live = AbsoluteControlPanel_QueryLiveComponentsExperimental(Live::kAbiVersion);
            if (!live || !live->registerLiveChannel) {
                EvidenceLog::Event("flight_graph_failed", "live component API unavailable");
                return;
            }
            const auto addGraph = [&](std::string_view pageId, std::string_view channelId, std::string_view title,
                double minimum, const Range& range, Live::ReadLiveFrameCallback read, void* context, std::uint32_t flags) {
                Live::LiveChannelDescriptorV1 channel;
                Copy(channel.moduleId, kModuleId);
                Copy(channel.pageId, pageId);
                Copy(channel.channelId, channelId);
                Copy(channel.title, title);
                channel.kind = Live::ComponentKind::RangeMeter;
                channel.rangeMeter.minimumValue = minimum;
                channel.rangeMeter.maximumValue = 100;
                channel.rangeMeter.bandCount = range.bandCount;
                channel.rangeMeter.markerCount = range.markerCount;
                std::memcpy(channel.rangeMeter.bands, range.bands, sizeof(range.bands));
                std::memcpy(channel.rangeMeter.markers, range.markers, sizeof(range.markers));
                channel.context = context;
                channel.readLiveFrame = read;
                channel.flags = flags;
                const auto result = live->registerLiveChannel(&channel);
                EvidenceLog::Event(result == Live::Result::Ok ? "flight_graph_registered" : "flight_graph_failed",
                    std::format("page={} graph={} result={}", pageId, channelId, static_cast<std::uint32_t>(result)));
            };
            addGraph("throttle", "lever", "Lever travel", 0, ThrottleRange(), &ReadThrottleFrame, nullptr, Live::kLivePresentationPinned);
            for (auto& stick : g_sticks) {
                addGraph(stick.page, std::string(stick.prefix) + "-bar", stick.title, -100, StickRange(stick), &ReadStickFrame, &stick,
                    Live::kLivePresentationNone);
            }
            for (auto& view : g_looks) {
                addGraph("look", std::string(view.prefix) + "-bar", view.title, -100, LookRange(view), &ReadLookFrame, &view,
                    Live::kLivePresentationNone);
            }
        } catch (...) {
            EvidenceLog::Event("flight_page_failed", "exception during registration");
        }
    }
}
