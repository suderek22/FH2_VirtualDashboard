#include "native_radio.h"

#include "fh2mod.h"
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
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
    std::uint64_t observed{};
};

std::mutex metadata_mutex;
HudMetadata metadata;
std::array<char, 256> previous_station;

struct CatalogTrack {
    std::string artist;
    std::string id;
    float duration{};
    bool ambiguous{};
};
std::map<std::pair<std::string, std::string>, CatalogTrack> catalog;

// The game data uses XML-like attributes and also allows literal ampersands.
std::string attribute(std::string_view line, std::string_view name) {
    const auto token = std::string(" ") + std::string(name) + '=' + '"';
    const auto pos = line.find(token);
    if (pos == std::string_view::npos) return {};
    const auto begin = pos + token.size();
    const auto end = line.find('"', begin);
    if (end == std::string_view::npos) return {};
    std::string value(line.substr(begin, end - begin));
    constexpr std::pair<const char*, char> entities[] = {
        {"&quot;", '"'}, {"&apos;", 39}, {"&lt;", '<'}, {"&gt;", '>'}, {"&amp;", '&'}
    };
    for (const auto& pair : entities) {
        std::size_t index = 0;
        while ((index = value.find(pair.first, index)) != std::string::npos) {
            value.replace(index, std::strlen(pair.first), 1, pair.second);
            ++index;
        }
    }
    return value;
}

void load_catalog(const wchar_t* game_dir) {
    if (!game_dir || !*game_dir) return;
    std::ifstream input(std::filesystem::path(game_dir) / L"media/audio/RadioInfo_EN.xml");
    std::string line, station;
    while (std::getline(input, line)) {
        if (line.find("<RadioStation ") != std::string::npos) station = attribute(line, "Name");
        if (line.find("</RadioStation>") != std::string::npos) station.clear();
        if (station.empty() || line.find("<Entry ") == std::string::npos) continue;
        auto title = attribute(line, "DisplayName");
        auto artist = attribute(line, "Artist");
        auto id = attribute(line, "SoundName");
        if (title.empty() || artist.empty() || id.empty()) continue;
        int ms = 0;
        const auto length = attribute(line, "SampleLength");
        std::from_chars(length.data(), length.data() + length.size(), ms);
        auto [it, inserted] = catalog.try_emplace({station, title}, CatalogTrack{
            artist, id, static_cast<float>(ms) / 1000.0f});
        if (!inserted && (artist != it->second.artist || id != it->second.id))
            it->second.ambiguous = true;
    }
}

template<std::size_t Size>
void copy_catalog_text(std::array<char, Size>& output, const std::string& value) {
    if (value.size() < Size &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                            static_cast<int>(value.size()), nullptr, 0))
        std::memcpy(output.data(), value.c_str(), value.size() + 1);
}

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

// The stock RadioPlayer has four streams. Slot zero is the music stream;
// its native update caches the FMOD timeline position in milliseconds.
constexpr std::uintptr_t kRadioSystemGlobal = 0x365D410;
constexpr std::uintptr_t kRadioSystemVtable = 0x2E76818;
constexpr std::uintptr_t kRadioPlayerVtable = 0x2E765B0;
constexpr std::uintptr_t kRadioStationVtable = 0x2E76780;
constexpr std::uintptr_t kMusicStreamVtable = 0x2E76220;
constexpr std::uintptr_t kMusicSampleVtable = 0x2E74EF8;
constexpr std::uintptr_t kGetPaused = 0x1A98560;
constexpr std::uintptr_t kGetPlaybackState = 0x1A98630;
bool playback_queries_available = false;

using Bytes = const std::uint8_t*;

bool has_vtable(Bytes object, std::uintptr_t vtable) {
    return object && read<Bytes>(object, 0) == game_base + vtable;
}

bool copy_game_string(Bytes object, std::array<char, 256>& out) {
    const auto length = read<std::size_t>(object, 0x10);
    const auto capacity = read<std::size_t>(object, 0x18);
    if (!length || length >= out.size() || length > capacity) return false;
    const auto* str = capacity >= 16 ? read<const char*>(object, 0) :
                                      reinterpret_cast<const char*>(object);
    if (!str || str[length] || std::memchr(str, 0, length) ||
        !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, str, static_cast<int>(length), nullptr, 0))
        return false;
    std::memcpy(out.data(), str, length);
    return true;
}

bool read_native_music(const RadioSample& selected, RadioSample& music) {
    __try {
        const auto system = read<Bytes>(game_base, kRadioSystemGlobal);
        if (!has_vtable(system, kRadioSystemVtable)) return false;
        const auto player = read<Bytes>(system, 0x48);
        if (!has_vtable(player, kRadioPlayerVtable)) return false;
        const auto station = read<Bytes>(player, 0x48);
        if (!has_vtable(station, kRadioStationVtable)) return false;
        if (!copy_game_string(station + 0xE0, music.station) ||
            music.station != selected.stationId) return false;

        const auto stream = read<Bytes>(player, 8);
        if (!has_vtable(stream, kMusicStreamVtable)) return false;
        const auto event = read<void*>(stream, 0x10);
        const auto sample = read<Bytes>(stream, 0x30);
        const auto state = read<int>(stream, 0x20);
        if (!event || !has_vtable(sample, kMusicSampleVtable) || state != 3) return false;
        const auto data = read<Bytes>(sample, 8);
        if (!data) return false;
        std::array<char, 256> event_name{};
        if (!copy_game_string(data + 0x20, event_name) ||
            std::strcmp(event_name.data(), "/Master/Radio/Track") != 0 ||
            !copy_game_string(data, music.trackId) ||
            !copy_game_string(data + 0x40, music.title)) return false;
        copy_game_string(data + 0x60, music.artist);

        const int position = read<int>(stream, 0x2C);
        const int duration = read<int>(data, 0x8C);
        if (duration > 0) music.durationSeconds = duration / 1000.0f;
        if (position >= 0 && duration > 0 && position <= duration) music.elapsedMs = position;

        if (playback_queries_available) {
            unsigned char paused = 0;
            int playback = -1;
            using GetPaused = int (*)(void*, unsigned char*);
            using GetPlayback = int (*)(void*, int*);
            if (reinterpret_cast<GetPaused>(game_base + kGetPaused)(event, &paused) == 0 &&
                reinterpret_cast<GetPlayback>(game_base + kGetPlaybackState)(event, &playback) == 0 &&
                playback >= 0 && playback <= 4) {
                music.playing = playback == 0 && !paused;
            }
        }
        // The mixer can move to another track while the HUD thread samples it.
        return read<Bytes>(system, 0x48) == player && read<Bytes>(player, 0x48) == station &&
               read<Bytes>(player, 8) == stream && read<void*>(stream, 0x10) == event &&
               read<Bytes>(stream, 0x30) == sample && read<int>(stream, 0x20) == state;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool verify_playback_queries(const std::uint8_t* game) {
    constexpr std::uint8_t prologue[]{0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x74,
                                       0x24, 0x20, 0x57, 0x48, 0x81, 0xEC, 0x40, 0x01, 0, 0};
    __try {
        return std::memcmp(game + kGetPaused, prologue, sizeof prologue) == 0 &&
               std::memcmp(game + kGetPlaybackState, prologue, sizeof prologue) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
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
        // The game has already assigned the fields at each call site.
        HudMetadata fresh;
        read_hud_text(control, 0x120, fresh.station);
        read_hud_text(control, 0x128, fresh.artist);
        read_hud_text(control, 0x130, fresh.title);
        {
            std::lock_guard lock(metadata_mutex);
            if (fresh.station != metadata.station) {
                metadata = {};
                metadata.station = fresh.station;
            }
            if (fresh.title[0] && (fresh.title != metadata.title || Site == kTrackChanged))
                metadata.observed = GetTickCount64();
            if constexpr (Site == kArtistChanged) {
                metadata.artist = fresh.artist;
                if (fresh.title[0]) metadata.title = fresh.title;
            } else if constexpr (Site == kTrackChanged) {
                metadata.title = fresh.title;
                if (fresh.artist[0]) metadata.artist = fresh.artist;
                if (!fresh.title[0]) metadata.artist = {};
            } else {
                if (fresh.title[0]) metadata.title = fresh.title;
                if (fresh.artist[0]) metadata.artist = fresh.artist;
            }
        }
        original(control, property);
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
    load_catalog(api->game_dir);
    playback_queries_available = verify_playback_queries(game);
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
    RadioSample music;
    const bool native_track = sample.enabled && read_native_music(sample, music);
    std::lock_guard lock(metadata_mutex);
    if (sample.stationId != previous_station) {
        if (sample.stationId != metadata.station || !sample.enabled) metadata = {};
        previous_station = sample.stationId;
    }
    if (native_track) {
        music.stationId = sample.stationId;
        music.enabled = true;
        return music;
    }
    if (sample.enabled) {
        sample.station = sample.stationId;
        if (sample.stationId == metadata.station) {
            sample.title = metadata.title;
            sample.artist = metadata.artist;
            const auto entry = catalog.find({sample.stationId.data(), sample.title.data()});
            if (entry != catalog.end() && !entry->second.ambiguous) {
                const auto& track = entry->second;
                if (track.duration > 0 && metadata.observed &&
                    GetTickCount64() - metadata.observed > (track.duration + 5.0f) * 1000.0f) {
                    sample.title = {};
                    sample.artist = {};
                } else {
                    if (!sample.artist[0]) copy_catalog_text(sample.artist, track.artist);
                    copy_catalog_text(sample.trackId, track.id);
                    sample.durationSeconds = track.duration;
                }
            }
        }
    }
    return sample;
}

void reset_radio_metadata() {
    std::lock_guard lock(metadata_mutex);
    previous_station = {};
    metadata = {};
}
