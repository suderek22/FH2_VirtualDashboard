#include "native_radio.h"

#include "fh2mod.h"
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <mutex>

// Native paths identified by FH2-RadioWheel (same Azimuth build).
namespace {
constexpr std::uintptr_t kRadioOwner = 0x34C0F40;
constexpr std::uintptr_t kGetRadio = 0x766C70;
constexpr std::uintptr_t kArtistChanged = 0x78CD66;
constexpr std::uintptr_t kStationChanged = 0x78CDEF;
constexpr std::uintptr_t kTrackChanged = 0x78CE78;
const std::uint8_t* game_base = nullptr;

struct RadioReference {
    const std::uint8_t* module{};
    std::uint8_t* control{};
};

struct HudMetadata {
    std::array<char, 256> station{};
    std::array<char, 256> title{};
    std::array<char, 256> artist{};
};

std::mutex metadata_mutex;
HudMetadata metadata;
std::array<char, 256> previous_station;

template<typename T>
T read(const void* base, std::uintptr_t offset) {
    return *reinterpret_cast<const T*>(static_cast<const std::uint8_t*>(base) + offset);
}

void release(RadioReference ref) {
    if (!ref.control) return;
    auto* counts = reinterpret_cast<volatile LONG*>(ref.control + 8);
    if (InterlockedDecrement(counts) != 0) return;
    using Release = void (*)(void*);
    auto* methods = read<Release*>(ref.control, 0);
    methods[0](ref.control);
    if (InterlockedDecrement(counts + 1) == 0) methods[1](ref.control);
}

void read_selection(RadioSample& sample) {
    RadioReference ref{};
    __try {
        const auto owner = read<const void*>(game_base, kRadioOwner);
        if (!owner || !read<const void*>(owner, 8)) return;
        using GetRadio = void (*)(const void*, RadioReference*);
        reinterpret_cast<GetRadio>(game_base + kGetRadio)(owner, &ref);
        if (!ref.module || !read<const void*>(ref.module, 0x60)) return;
        const auto length = read<std::size_t>(ref.module, 0x88);
        const auto capacity = read<std::size_t>(ref.module, 0x90);
        if (!length || length >= sample.stationId.size() || length > capacity) return;
        const char* text = capacity >= 16 ? read<const char*>(ref.module, 0x78) :
            reinterpret_cast<const char*>(ref.module + 0x78);
        if (!text || text[length] || std::memchr(text, 0, length)) return;
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text,
                                 static_cast<int>(length), nullptr, 0)) return;
        std::memcpy(sample.stationId.data(), text, length);
        sample.enabled = std::strcmp(sample.stationId.data(), "StationOff") != 0;
    } __finally {
        release(ref);
    }
}

void guarded_selection(RadioSample& sample) {
    __try {
        read_selection(sample);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        sample = {};
    }
}

void read_hud_text(const void* control, std::uintptr_t offset, std::array<char, 256>& output) {
    __try {
        const auto field = read<const void*>(control, offset);
        if (!field) return;
        const auto* text = read<const wchar_t*>(field, 0x28);
        int length = read<int>(field, 0x30);
        if (!text || length <= 0) return;
        length = std::min(length, 85);
        if (text[length - 1] >= 0xD800 && text[length - 1] <= 0xDBFF) --length;
        if (length <= 0) return;
        const int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, length,
                                              output.data(), static_cast<int>(output.size()) - 1,
                                              nullptr, nullptr);
        output[count] = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        output = {};
    }
}

template<std::uintptr_t Site>
struct ObserveProperty {
    using Callback = void (*)(void*, void*);
    static inline Callback original{};

    static void changed(void* control, void* property) {
        original(control, property);
        HudMetadata fresh;
        read_hud_text(control, 0x120, fresh.station);
        read_hud_text(control, 0x128, fresh.artist);
        read_hud_text(control, 0x130, fresh.title);
        std::lock_guard lock(metadata_mutex);
        if constexpr (Site == kStationChanged) {
            if (fresh.station != metadata.station) {
                fresh.title = {};
                fresh.artist = {};
            }
        } else if (fresh.station != metadata.station) {
            // Each property can change before the corresponding track/artist pair arrives.
            if constexpr (Site == kTrackChanged) fresh.artist = {};
            else fresh.title = {};
        }
        metadata = fresh;
    }

    static void install(const FH2ModApi* api, FH2Mod* mod) {
        // The platform validates the call and supports chaining other platform hooks.
        auto* hook = api->hook_call(mod, "VirtualDashboard: radio HUD metadata",
            const_cast<std::uint8_t*>(game_base + Site), reinterpret_cast<void*>(changed),
            reinterpret_cast<void**>(&original));
        if (hook) api->enable_hooks(mod, hook);
    }
};

bool verify_radio_getter(const std::uint8_t* game) {
    constexpr unsigned char expected[]{0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0x49, 0x08};
    __try {
        return std::memcmp(game + kGetRadio, expected, sizeof expected) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
} // namespace

bool install_radio_observer(const FH2ModApi* api, FH2Mod* mod, const std::uint8_t* game) {
    if (!verify_radio_getter(game)) return false;
    game_base = game;
    if (api->hook_call) {
        ObserveProperty<kArtistChanged>::install(api, mod);
        ObserveProperty<kStationChanged>::install(api, mod);
        ObserveProperty<kTrackChanged>::install(api, mod);
    }
    return true;
}

RadioSample read_radio() {
    RadioSample sample;
    if (!game_base) return sample;
    guarded_selection(sample);
    std::lock_guard lock(metadata_mutex);
    if (sample.enabled) {
        sample.station = sample.stationId;
        if (sample.stationId == metadata.station) {
            sample.title = metadata.title;
            sample.artist = metadata.artist;
        }
    }
    // A previous visit's HUD metadata must never reappear after tuning away.
    if (sample.stationId != previous_station) {
        if (sample.stationId != metadata.station || !sample.enabled) metadata = {};
        previous_station = sample.stationId;
    }
    return sample;
}

void reset_radio_metadata() {
    std::lock_guard lock(metadata_mutex);
    previous_station = {};
    metadata = {};
}
