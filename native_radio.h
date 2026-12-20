#pragma once

#include <array>
#include <cstdint>

struct FH2ModApi;
struct FH2Mod;

struct RadioSample {
    std::array<char, 256> stationId{};
    std::array<char, 256> station{};
    std::array<char, 256> title{};
    std::array<char, 256> artist{};
    std::array<char, 256> trackId{};
    float durationSeconds{};
    int elapsedMs{-1};
    int playing{-1};
    bool enabled{};
};

bool install_radio_observer(const FH2ModApi* api, FH2Mod* mod, const std::uint8_t* game);
RadioSample read_radio();
void reset_radio_metadata();
