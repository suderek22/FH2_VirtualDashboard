#pragma once

#include <cstdint>

// FH2ANNAEngineControl_ReadTelemetryV1(const void* car, Snapshot*, uint32_t size).
// Call from the game thread. The car is used only to match the latest HUD sample.
// Negative values mean unavailable. Speeds are m/s and parking gaps are meters.
namespace engine_telemetry {
struct Snapshot {
    std::int32_t ignition{-1}; // 0 off, 1 on, 2 cranking
    std::int32_t wipers{-1}; // 0 auto, 1 off, 2 low, 3 high
    std::int32_t cruiseAvailable{};
    std::int32_t cruiseActive{-1};
    std::int32_t adaptiveCruise{-1};
    std::int32_t cruiseOverride{-1};
    float cruiseTarget{-1};
    std::int32_t parkingMode{-1}; // 0 off, 1 rear, 2 front and rear
    std::int32_t parkingFrontActive{};
    std::int32_t parkingRearActive{};
    float parkingFrontGap{-1};
    float parkingRearGap{-1};
    std::int32_t transmission{-1}; // 1 automatic, 2 manual, 3 manual with clutch
    std::int32_t driveMode{-1}; // 0 eco, 1 normal, 2 sport, 3 auto
    std::int32_t selector{-1}; // 0 reverse, 1 drive, 9 neutral
    std::int32_t launchArmed{-1};
    std::int32_t emergencyBraking{-1};
    std::int32_t emergencyHazards{-1};
};
}
