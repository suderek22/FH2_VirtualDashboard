// VirtualDashboard - live telemetry dashboard served over the local network.
// Reads the car the HUD is showing, on the game's own thread (an instruction
// hook inside the HUD update), and hosts a phone-friendly page
// (gauges + raw values) on http://<pc-ip>:<port>/ . Standalone mod.
#include "fh2mod.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

#include "dashboard_html.h"
#include "favicon_png.h"
#include "native_radio.h"
#include "engine_telemetry.h"
#include "telemetry_json.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace {

constexpr char kVersion[] = VIRTUAL_DASHBOARD_VERSION;
constexpr char kNitroKey[] = "NitroGauge";
constexpr char kTurboKey[] = "TurboGauge";
constexpr char kLayoutKey[] = "DashboardLayout";
constexpr char kHoldKey[] = "HoldTelemetryInMenus";
constexpr char kSettingKey[] = "DashEnabled";

// Inside the HUD speedometer update: rax = car-state object, rdi = HUD
// element, [rdi+0xE8] = the car it shows. Runs on the game thread.
constexpr std::uintptr_t kHudHookRva = 0x783E67;
// The local profile stores the values shown in Difficulty under Main.
constexpr std::uintptr_t kProfileManager = 0x34B3E18;
constexpr std::uintptr_t kProfileManagerVtable = 0x2C62A40;
constexpr std::uintptr_t kLocalProfileVtable = 0x2C62BF0;
constexpr std::uintptr_t kProfilePropertyValueVtable = 0x2E7ABC0;
constexpr std::uintptr_t kControllerUpdateCall = 0x226893;
constexpr std::uintptr_t kLocalPlayer = 0x21E0C0;
constexpr std::uintptr_t kGetPlayerCar = 0x2DA060;
constexpr std::uintptr_t kCarVtable = 0x2C5CB80;
constexpr std::uintptr_t kEffectiveHazardSite = 0xF5CA66;
constexpr std::uintptr_t kHudCarOffset = 0xE8;
constexpr std::uintptr_t kSignalOffset = 0x51BB; // car -> 3 bytes: hazards, left, right signal on
constexpr std::uintptr_t kNameOffset = 0x350;    // car -> media name string
constexpr std::uintptr_t kLightsOffset = 0x51A2; // car -> headlights on (byte)

// Offsets inside the car-state object (found by probing).
constexpr std::uintptr_t kRpm = 0x148;       // engine speed, rad/s
constexpr std::uintptr_t kRedline = 0x1C8;   // where the red zone starts, rad/s
constexpr std::uintptr_t kLimiter = 0x1CC;   // hard rev limiter, rad/s
constexpr std::uintptr_t kClutch = 0xA8C;    // 0..1 (was mislabelled as brake)
constexpr std::uintptr_t kBrake = 0xDFC;     // 0..1
constexpr std::uintptr_t kHandbrake = 0xE08; // 0..1
constexpr std::uintptr_t kPowerRaw = 0x16C;  // smooth power-like value, ~42.5 per kW (fitted to the in-game page)
constexpr std::uintptr_t kBoost = 0x170;     // turbo boost
constexpr std::uintptr_t kIgnitionFlag = 0x51D6; // native per-car engine presentation flag
constexpr std::uintptr_t kAfterCockpitPowerStore = 0xF7EAC2;
constexpr std::uintptr_t kCockpitPowerField = 0x51BA;
constexpr std::uintptr_t kPhysicsVtable = 0x2EB5E18;
constexpr std::uintptr_t kFuelGetter = 0x12C25B0;
constexpr std::uintptr_t kStateOffset = 0x4C08; // car -> car-state object
constexpr std::uintptr_t kWorldRoot = 0x34ABA60; // exe global -> world -> clock/weather
constexpr std::uintptr_t kDbgOffsets[] = {0x150, 0x158, 0x160, 0x168, 0x170, 0x178, 0x180, 0x188, 0x16C, 0x18C, 0x194, 0x198, 0x19C, 0x5C0, 0xA80, 0xA88, 0xAA4, 0xC4C, 0xF48, 0xF4C, 0xFA0, 0xDD8, 0xDDC};
constexpr std::uintptr_t kGear = 0xBA4;      // int
constexpr std::uintptr_t kThrottle = 0xDB4;  // 0..1
constexpr std::uintptr_t kSteer = 0xE00;     // -1..1
constexpr std::uintptr_t kSpeed = 0xE28;     // m/s
constexpr std::uintptr_t kPos = 0xEF0;       // x, y(height), z

// Same virtual getters the HUD uses for its assist icons (IsABSOn / IsTCROn / IsSTMOn).
constexpr std::uintptr_t kVtAbs = 0x708, kVtTcs = 0x710, kVtStm = 0x718;

struct Telemetry {
    bool valid = false;
    bool via_controller = false;
    char car[64] = {};
    float rpm = 0, redline = 0, limiter = 0, brake = 0, throttle = 0, steer = 0, speed = 0;
    float pos[3] = {};
    int gear = 0;
    int lights = 0;
    int ind = 0;
    bool engine_control_sample = false;
    engine_telemetry::Snapshot engine_control;
    int native_ignition = -1, cockpit_power = -1;
    int abs = 0, tcs = 0, stm = 0;
    int braking_option = -1, traction_option = -1, stability_option = -1;
    float clutch = 0, handbrake = 0, torque = 0;
    float fuel_level = -1;
    int nitro = -1;
    float boost = 0, time = -1, weather[3] = {};
    float dbg[sizeof(kDbgOffsets) / sizeof(kDbgOffsets[0])] = {};
};

const FH2ModApi* g_api = nullptr;
FH2Mod* g_mod = nullptr;
std::uint8_t* g_exe = nullptr;
std::filesystem::path g_ini_path;
std::atomic<bool> g_enabled{true};
std::atomic<bool> g_hold_telemetry{true};
std::atomic<int> g_port{8080};
std::atomic<bool> g_show_nitro{true};
std::atomic<bool> g_show_turbo{true};
std::atomic<int> g_layout{0};

std::mutex g_sample_mutex;
std::string g_json, g_hardware_json, g_radio_json;
std::uint64_t g_session_start = 0;
std::string g_session_id;
std::uint64_t g_sequence = 0, g_radio_sequence = 0;
std::uint64_t g_last_sample = 0, g_last_radio = 0, g_last_hud = 0;
using ControllerUpdate = void (*)(void*, float);
ControllerUpdate g_original_controller_update = nullptr;
std::uint64_t g_cockpit_observed = 0;
int g_cockpit_power = -1;
int g_telemetry_interval = 30, g_radio_interval = 500;
constexpr std::uint64_t kExpiryMs = 250;
bool g_hardware_enabled = true;
bool g_vehicle_valid = false, g_radio_valid = false;
bool g_vehicle_held = false, g_radio_held = false;
Telemetry g_last_vehicle;
RadioSample g_last_radio_sample;
const void* g_car = nullptr;
const void* g_car_state = nullptr;
char g_logged_name[64] = {};

void logf(const char* fmt, ...) {
    char buf[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    g_api->log(g_mod, buf);
}

// The media name is a string object at car+0x350: short names (under 16
// characters) are stored inline, longer ones through a heap pointer.
// Never fails: an unreadable name just comes out empty.
void read_name(const std::uint8_t* c, char* out) {
    out[0] = 0;
    __try {
        const std::uint64_t cap =
            *reinterpret_cast<const std::uint64_t*>(c + kNameOffset + 0x18);
        const char* name = cap >= 16
            ? *reinterpret_cast<const char* const*>(c + kNameOffset)
            : reinterpret_cast<const char*>(c + kNameOffset);
        int n = 0;
        while (n < 63 && name[n] >= 0x20 && name[n] < 0x7f) {
            out[n] = name[n];
            ++n;
        }
        out[n] = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = 0;
    }
}

// Game thread only (called from the HUD hook): the assist flags come from the
// state object's virtual getters, exactly as the HUD reads them.
void read_assists(const void* state, Telemetry& sample) {
    __try {
        if (!state) return;
        const auto* vt = *reinterpret_cast<void* const* const*>(state);
        using Getter = std::uint8_t (*)(const void*);
        sample.abs = reinterpret_cast<Getter>(vt[kVtAbs / 8])(state) ? 1 : 0;
        sample.tcs = reinterpret_cast<Getter>(vt[kVtTcs / 8])(state) ? 1 : 0;
        sample.stm = reinterpret_cast<Getter>(vt[kVtStm / 8])(state) ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Match the native property's unsigned hash ordering and check the actual name.
const std::uint8_t* profile_property(const void* map, std::uint32_t hash, const char* name) {
    if (!map) return nullptr;
    const auto* header = *reinterpret_cast<const std::uint8_t* const*>(
        static_cast<const std::uint8_t*>(map) + 8);
    if (!header) return nullptr;
    auto* node = *reinterpret_cast<const std::uint8_t* const*>(header + 8);
    for (int depth = 0; node && node != header && depth < 32; ++depth) {
        if (node[0x19]) break;
        const auto key = *reinterpret_cast<const std::uint32_t*>(node + 0x28);
        if (key == hash) {
            const auto* value = node + 0x78;
            if (std::memcmp(node + 0x2C, name, std::strlen(name) + 1) != 0 ||
                *reinterpret_cast<const void* const*>(value) != g_exe + kProfilePropertyValueVtable)
                return nullptr;
            return value;
        }
        node = *reinterpret_cast<const std::uint8_t* const*>(node + (key < hash ? 0x10 : 0));
    }
    return nullptr;
}

int difficulty_enum(const void* map, std::uint32_t hash, const char* name, unsigned maximum) {
    const auto* value = profile_property(map, hash, name);
    if (!value || *reinterpret_cast<const std::uint32_t*>(value + 0x10) != 1) return -1;
    const auto selection = *reinterpret_cast<const std::uint32_t*>(value + 8);
    return selection <= maximum ? static_cast<int>(selection) : -1;
}

void read_difficulty_options(Telemetry& sample) {
    using Bytes = const std::uint8_t*;
    __try {
        const auto manager = *reinterpret_cast<const Bytes*>(g_exe + kProfileManager);
        if (!manager || *reinterpret_cast<const Bytes*>(manager) != g_exe + kProfileManagerVtable ||
            !*reinterpret_cast<const std::size_t*>(manager + 0x40)) return;

        // Follow the same first-local-profile path as the game's profile getter.
        const auto records = *reinterpret_cast<const Bytes*>(manager + 0x38);
        if (!records) return;
        const auto record = *reinterpret_cast<const Bytes*>(records);
        if (!record) return;
        const auto profile = *reinterpret_cast<const Bytes*>(record + 0x10);
        if (!profile || *reinterpret_cast<const Bytes*>(profile) != g_exe + kLocalProfileVtable) return;

        const auto tree = *reinterpret_cast<const Bytes*>(profile + 0x328);
        if (!tree || !tree[0x38]) return;
        const auto root = *reinterpret_cast<const Bytes*>(tree + 0x20);
        const auto main = profile_property(root, 0x23C588F9, "Main");
        if (!main || *reinterpret_cast<const std::uint32_t*>(main + 0x10) != 15) return;
        const auto settings = *reinterpret_cast<const Bytes*>(main + 8);
        sample.braking_option = difficulty_enum(settings, 0x42018771, "Braking", 2);
        sample.traction_option = difficulty_enum(settings, 0x515DC534, "TractionControl", 1);
        sample.stability_option = difficulty_enum(settings, 0xDE8DC575, "StabilityControl", 1);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

float read_fuel_level(const void* state) {
    __try {
        const auto* vtable = *reinterpret_cast<const std::uint8_t* const*>(state);
        if (vtable != g_exe + kPhysicsVtable) return -1;
        using Getter = float (*)(const void*);
        const auto getter = *reinterpret_cast<const Getter*>(vtable + 0x368);
        if (reinterpret_cast<const void*>(getter) != g_exe + kFuelGetter) return -1;
        const float fraction = getter(state);
        return std::isfinite(fraction) && fraction >= 0.0f && fraction <= 1.0f
            ? fraction * 100.0f : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

bool read_sample(const void* car, const void* state, Telemetry* t) {
    __try {
        const auto* c = static_cast<const std::uint8_t*>(car);
        const auto* s = static_cast<const std::uint8_t*>(state);
        if (!c || !s || *reinterpret_cast<const void* const*>(c + kStateOffset) != s) return false;
        t->rpm = *reinterpret_cast<const float*>(s + kRpm);
        t->redline = *reinterpret_cast<const float*>(s + kRedline);
        t->limiter = *reinterpret_cast<const float*>(s + kLimiter);
        t->brake = *reinterpret_cast<const float*>(s + kBrake);
        t->clutch = *reinterpret_cast<const float*>(s + kClutch);
        t->handbrake = *reinterpret_cast<const float*>(s + kHandbrake);
        {
            const float om = *reinterpret_cast<const float*>(s + kRpm);
            float kw = *reinterpret_cast<const float*>(s + kPowerRaw) / 42.5f;
            if (!(kw > 0) || kw > 2000 || !(om > 50)) kw = 0;
            t->torque = kw * 1000.0f / om;
        }
        t->boost = *reinterpret_cast<const float*>(s + kBoost);
        for (std::size_t i = 0; i < sizeof(kDbgOffsets) / sizeof(kDbgOffsets[0]); ++i)
            t->dbg[i] = *reinterpret_cast<const float*>(s + kDbgOffsets[i]);
        t->throttle = *reinterpret_cast<const float*>(s + kThrottle);
        t->steer = *reinterpret_cast<const float*>(s + kSteer);
        t->speed = *reinterpret_cast<const float*>(s + kSpeed);
        t->gear = *reinterpret_cast<const int*>(s + kGear);
        for (int i = 0; i < 3; ++i)
            t->pos[i] = *reinterpret_cast<const float*>(s + kPos + 4 * i);
        t->lights = c[kLightsOffset] ? 1 : 0;
        const auto ignition = c[kIgnitionFlag];
        if (ignition <= 1) t->native_ignition = ignition;
        {
            const bool haz = c[kSignalOffset] != 0, left = c[kSignalOffset + 1] != 0,
                       right = c[kSignalOffset + 2] != 0;
            t->ind = (haz || (left && right)) ? 3 : left ? 1 : right ? 2 : 0;
        }
        read_name(c, t->car);
        t->valid = true;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// FnFNitro exports FnFNitro_GetNitroPercent(): tank 0-100. -1 = not installed.
int read_nitro() {
    using Fn = int (*)();
    static Fn fn = nullptr;
    if (!fn) {
        if (HMODULE m = GetModuleHandleW(L"FnFNitro.dll"))
            fn = reinterpret_cast<Fn>(GetProcAddress(m, "FnFNitro_GetNitroPercent"));
    }
    if (!fn) return -1;
    __try {
        const int v = fn();
        return v < 0 ? 0 : (v > 100 ? 100 : v);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

float clean(float v) {
    return (v == v && v > -1e9f && v < 1e9f) ? v : 0.0f;
}

void add_envelope(JsonObject& json, bool valid, std::uint64_t sequence, std::uint64_t now) {
    json.boolean("valid", valid);
    json.number("schemaVersion", 1);
    json.text("sessionId", g_session_id);
    json.number("sequence", sequence);
    json.number("timestampMs", now - g_session_start);
    json.text("dataSource", "live");
}

bool read_engine_control(const void* car, engine_telemetry::Snapshot& snapshot) {
    using Read = int (*)(const void*, engine_telemetry::Snapshot*, std::uint32_t);
    const auto module = GetModuleHandleW(L"FH2ANNAEngineControl.dll");
    if (!module) return false;
    const auto read = reinterpret_cast<Read>(
        GetProcAddress(module, "FH2ANNAEngineControl_ReadTelemetryV1"));
    if (!read) return false;
    __try {
        return read(car, &snapshot, sizeof snapshot) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void add_engine_control(JsonObject& json, const engine_telemetry::Snapshot& sample) {
    json.boolean("engineControlTelemetry", true);
    const auto optional_bool = [&](const char* key, int value) {
        if (value >= 0) json.boolean(key, value != 0);
        else json.null(key);
    };
    const auto optional_number = [&](const char* key, float value) {
        if (value >= 0.0f) json.number(key, value);
        else json.null(key);
    };
    const auto option = [&](const char* key, int value, const auto& names) {
        if (value >= 0 && static_cast<std::size_t>(value) < std::size(names))
            json.text(key, names[value]);
        else json.null(key);
    };

    constexpr const char* wipers[]{"auto", "off", "low", "high"};
    constexpr const char* parking[]{"off", "rear", "all"};
    constexpr const char* transmission[]{"unknown", "automatic", "manual", "manual_with_clutch"};
    constexpr const char* drive_mode[]{"eco", "normal", "sport", "auto"};
    option("wiperMode", sample.wipers, wipers);
    option("parkingSensorMode", sample.parkingMode, parking);
    option("transmissionMode", sample.transmission, transmission);
    option("driveMode", sample.driveMode, drive_mode);
    switch (sample.selector) {
        case 0: json.text("gearSelectorPosition", "R"); break;
        case 1: json.text("gearSelectorPosition", "D"); break;
        case 9: json.text("gearSelectorPosition", "N"); break;
        default: json.null("gearSelectorPosition"); break;
    }
    optional_bool("cruiseControlAvailable", sample.cruiseAvailable);
    optional_bool("cruiseControlActive", sample.cruiseActive);
    optional_bool("adaptiveCruiseEnabled", sample.adaptiveCruise);
    optional_bool("cruiseControlDriverOverride", sample.cruiseOverride);
    optional_number("cruiseControlSetSpeed", sample.cruiseTarget);
    optional_bool("parkingSensorFrontActive", sample.parkingMode < 0 ? -1 : sample.parkingFrontActive);
    optional_bool("parkingSensorRearActive", sample.parkingMode < 0 ? -1 : sample.parkingRearActive);
    optional_number("parkingSensorFrontGap", sample.parkingFrontGap);
    optional_number("parkingSensorRearGap", sample.parkingRearGap);
    optional_bool("launchControlArmed", sample.launchArmed);
    optional_bool("emergencyBrakingSignal", sample.emergencyBraking);
}

// Both vehicle endpoints share one sequence and observation time.
void publish(const Telemetry& t, std::uint64_t now, bool held = false) {
    JsonObject json;
    add_envelope(json, t.valid, ++g_sequence, now);
    json.text("gameState", "unknown");
    json.boolean("stale", held);
    const int engine_phase = t.engine_control_sample ? t.engine_control.ignition : -1;
    const int ignition = t.cockpit_power >= 0 ? t.cockpit_power :
                         engine_phase >= 0 ? (engine_phase == 1) : t.native_ignition;
    json.text("ignitionState", ignition < 0 ? "unknown" : ignition ? "on" : "off");
    if (t.cockpit_power >= 0) {
        json.text("ignitionSource", "cockpit_power");
        json.boolean("cockpitPowered", t.cockpit_power != 0);
    } else {
        if (engine_phase >= 0) json.text("ignitionSource", "engine_control");
        else if (t.native_ignition >= 0) json.text("ignitionSource", "native_presentation_flag");
        else json.null("ignitionSource");
        json.null("cockpitPowered");
    }
    // The drivetrain RPM may persist after presentation switches off. Publish
    // running only as an RPM-based observation independent of the ignition flag.
    const bool engine_off = engine_phase == 0 || ignition == 0;
    const float rpm = engine_off ? 0.0f : clean(t.rpm) * 9.5492966f;
    if (t.valid && (engine_off || engine_phase == 2)) {
        json.boolean("engineRunning", false);
    } else if (t.valid && std::isfinite(t.rpm) && t.rpm >= 0.0f) {
        json.boolean("engineRunning", t.rpm >= 300.0f / 9.5492966f);
    } else {
        json.null("engineRunning");
    }
    if (engine_phase >= 0) json.boolean("engineStarting", engine_phase == 2);
    else json.null("engineStarting");
    if (t.engine_control_sample) add_engine_control(json, t.engine_control);
    else json.boolean("engineControlTelemetry", false);
    const int decoded_gear = t.gear == 9 ? 0 : t.gear == 0 ? -1 : t.gear;
    if (t.valid) json.text("gearDisplay", decoded_gear < 0 ? "R" :
                            decoded_gear == 0 ? "N" : std::to_string(decoded_gear));
    else json.null("gearDisplay");
    if (t.valid) {
        json.text("car", t.car);
        json.number("speed", clean(t.speed));
        json.text("sampleSource", t.via_controller ? "controller" : "hud");
        json.number("rpm", rpm);
        json.number("redline", clean(t.redline) * 9.5492966f);
        json.number("limiter", clean(t.limiter) * 9.5492966f);
        json.number("gear", decoded_gear);
        json.number("gearRaw", t.gear);
        if (t.fuel_level >= 0) json.number("fuelLevel", t.fuel_level);
        else json.null("fuelLevel");
        json.number("throttle", clean(t.throttle));
        json.number("brake", clean(t.brake));
        json.number("clutch", clean(t.clutch));
        json.number("handbrake", clean(t.handbrake));
        json.number("steer", clean(t.steer));
        json.number("lights", t.lights);
        json.number("ind", t.ind);
        json.boolean("hazardLights", t.ind == 3);
        json.number("abs", t.abs);
        json.number("tcs", t.tcs);
        json.number("stm", t.stm);
        if (t.braking_option < 0) {
            json.null("brakingMode");
            json.null("absEnabled");
        } else {
            constexpr const char* braking_modes[]{"assisted", "abs_on", "abs_off"};
            json.text("brakingMode", braking_modes[t.braking_option]);
            json.boolean("absEnabled", t.braking_option != 2);
        }
        if (t.traction_option < 0) json.null("tcsEnabled");
        else json.boolean("tcsEnabled", t.traction_option == 0);
        if (t.stability_option < 0) json.null("stmEnabled");
        else json.boolean("stmEnabled", t.stability_option == 0);
        json.number("nitro", t.nitro);
        json.number("boost", clean(t.boost));
    }
    if (g_hardware_enabled) g_hardware_json = json.finish();

    if (t.valid) {
        json.number("torque", clean(t.torque));
        json.number("power", engine_off ? 0.0f : clean(t.torque) * clean(t.rpm) / 1000.0f);
        json.number("x", clean(t.pos[0]));
        json.number("y", clean(t.pos[1]));
        json.number("z", clean(t.pos[2]));
        json.number("shownitro", g_show_nitro.load() ? 1 : 0);
        json.number("showturbo", g_show_turbo.load() ? 1 : 0);
        json.number("layout", g_layout.load());
        json.number("time", clean(t.time));
        json.number("w0", clean(t.weather[0]));
        json.number("w1", clean(t.weather[1]));
        json.number("w2", clean(t.weather[2]));
        JsonObject debug;
        for (std::size_t i = 0; i < std::size(kDbgOffsets); ++i) {
            char key[24];
            std::snprintf(key, sizeof key, "%zX", static_cast<std::size_t>(kDbgOffsets[i]));
            debug.number(key, clean(t.dbg[i]));
        }
        json.object("dbg", debug);
    }
    g_json = json.finish();
    g_vehicle_valid = t.valid;
    g_vehicle_held = held;
}

void publish_radio(const RadioSample& sample, std::uint64_t now, bool held = false) {
    g_radio_valid = sample.stationId[0] != 0;
    JsonObject json;
    add_envelope(json, g_radio_valid, ++g_radio_sequence, now);
    json.boolean("stale", held);
    g_radio_held = held;
    JsonObject radio;
    if (g_radio_valid) radio.boolean("enabled", sample.enabled);
    else radio.null("enabled");
    radio.optional_text("stationId", sample.stationId.data());
    radio.optional_text("station", sample.station.data());
    radio.optional_text("title", sample.title.data());
    radio.optional_text("artist", sample.artist.data());
    radio.optional_text("trackId", sample.trackId.data());
    radio.null("album");
    if (sample.durationSeconds > 0) radio.number("durationSeconds", sample.durationSeconds);
    else radio.null("durationSeconds");
    if (sample.elapsedMs >= 0) radio.number("elapsedSeconds", sample.elapsedMs / 1000.0);
    else radio.null("elapsedSeconds");
    if (g_radio_valid && !sample.enabled) radio.boolean("playing", false);
    else if (sample.playing >= 0) radio.boolean("playing", sample.playing != 0);
    else radio.null("playing");
    json.object("radio", radio);
    g_radio_json = json.finish();
}

// Game clock and weather, read from memory only (same chain the WeatherMenu tool uses).
void fill_world(Telemetry& t) {
    t.time = -1;
    __try {
        const auto rd = [](std::uintptr_t p) { return *reinterpret_cast<const std::uintptr_t*>(p); };
        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(g_exe);
        std::uintptr_t ctx = rd(base + kWorldRoot);
        ctx = rd(rd(ctx + 0x48) + 0x98);
        const std::uintptr_t clock = rd(ctx + 0x480), weather = rd(ctx + 0x488);
        if (clock) {
            const float v = *reinterpret_cast<const float*>(clock + 0x10);
            if (v >= 0 && v <= 86401) t.time = v;
        }
        if (weather) {
            t.weather[0] = *reinterpret_cast<const float*>(weather + 0x8);
            t.weather[1] = *reinterpret_cast<const float*>(weather + 0x5C);
            t.weather[2] = *reinterpret_cast<const float*>(weather + 0x18);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// The game consumes the signal bytes during the car update, so they are only set for a
// moment each frame. A fast poller latches them: a signal counts as on while it was seen
// within the last kSignalHoldMs.
std::array<std::uint64_t, 3> g_sig_seen{};
constexpr std::uint64_t kSignalHoldMs = 250;

void observe_signals(std::uint64_t now) {
    if (!g_car) return;
    __try {
        const auto* car = static_cast<const std::uint8_t*>(g_car);
        if (*reinterpret_cast<const void* const*>(car + kStateOffset) != g_car_state) return;
        for (std::size_t i = 0; i < g_sig_seen.size(); ++i)
            if (car[kSignalOffset + i]) g_sig_seen[i] = now;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void signal_poller() {
    for (;;) {
        {
            std::unique_lock lock(g_sample_mutex, std::try_to_lock);
            if (lock) {
                const auto now = GetTickCount64();
                if (now - g_last_sample <= kExpiryMs) observe_signals(now);
            }
        }
        Sleep(1);
    }
}

int latched_signals(std::uint64_t now) {
    const auto seen = [&](int i) {
        return g_sig_seen[i] && now - g_sig_seen[i] < kSignalHoldMs;
    };
    return (seen(0) || (seen(1) && seen(2))) ? 3 : seen(1) ? 1 : seen(2) ? 2 : 0;
}

const void* hud_car(const void* hud) {
    __try {
        return *reinterpret_cast<void* const*>(static_cast<const std::uint8_t*>(hud) + kHudCarOffset);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

void invalidate(std::uint64_t now) {
    g_car = nullptr;
    g_car_state = nullptr;
    g_cockpit_observed = 0;
    g_sig_seen = {};
    if (g_vehicle_valid) publish({}, now);
    if (g_radio_valid) publish_radio({}, now);
    if (g_last_radio) reset_radio_metadata();
    g_last_radio = 0;
}

void collect_vehicle(const void* car, const void* state, std::uint64_t now, bool via_controller) {
    if (!car || !state) return;
    const bool changed = car != g_car || state != g_car_state;
    if (!changed && now - g_last_sample < static_cast<unsigned>(g_telemetry_interval)) return;
    Telemetry t;
    if (!read_sample(car, state, &t)) {
        if (!g_hold_telemetry.load()) invalidate(now);
        return;
    }
    if (!via_controller) g_last_hud = now;
    t.via_controller = via_controller;
    if (changed) {
        g_sig_seen = {};
        g_cockpit_observed = 0;
        g_car = car;
        g_car_state = state;
    }
    g_last_sample = now;
    if (g_cockpit_observed && now - g_cockpit_observed <= kExpiryMs)
        t.cockpit_power = g_cockpit_power;
    read_assists(state, t);
    read_difficulty_options(t);
    t.fuel_level = read_fuel_level(state);
    observe_signals(now);
    t.ind = latched_signals(now);
    fill_world(t);
    t.nitro = read_nitro();
    t.engine_control_sample = read_engine_control(car, t.engine_control);
    if (t.engine_control_sample && t.engine_control.emergencyHazards > 0) t.ind = 3;
    g_last_vehicle = t;
    publish(t, now);
    if (g_radio_held || !g_last_radio || now - g_last_radio >= static_cast<unsigned>(g_radio_interval)) {
        g_last_radio = now;
        g_last_radio_sample = read_radio();
        publish_radio(g_last_radio_sample, now);
    }
    if (std::strcmp(g_logged_name, t.car) != 0) {
        std::memcpy(g_logged_name, t.car, sizeof(g_logged_name));
        logf("Reading telemetry from %s (red zone %.0f rpm, limiter %.0f rpm).", t.car,
             clean(t.redline) * 9.5492966f, clean(t.limiter) * 9.5492966f);
    }
}

void hud_hook(FH2Context* ctx, void*) {
    if (!g_enabled.load()) return;
    std::lock_guard lock(g_sample_mutex);
    const auto now = GetTickCount64();
    const auto* state = reinterpret_cast<const void*>(ctx->rax);
    const auto* car = hud_car(reinterpret_cast<const void*>(ctx->rdi));
    collect_vehicle(car, state, now, false);
}

// Match the local player's live car each time, holding its game reference through collection.
void collect_local_vehicle(std::uint64_t now) {
    using LocalPlayer = void* (*)(void*, int);
    using GetCar = void* (*)(void*, const std::uint8_t**);
    using Release = void (*)(const void*);
    const std::uint8_t* car = nullptr;
    Release release = nullptr;
    __try {
        const auto manager = *reinterpret_cast<void* const*>(g_exe + kWorldRoot);
        if (!manager) return;
        const auto player = reinterpret_cast<LocalPlayer>(g_exe + kLocalPlayer)(manager, 0);
        if (!player) return;
        reinterpret_cast<GetCar>(g_exe + kGetPlayerCar)(player, &car);
        if (!car) return;
        const auto* vtable = *reinterpret_cast<const std::uint8_t* const*>(car);
        if (!vtable) return;
        release = *reinterpret_cast<const Release*>(vtable + 0x18);
        if (vtable == g_exe + kCarVtable) {
            const auto* state = *reinterpret_cast<void* const*>(car + kStateOffset);
            collect_vehicle(car, state, now, true);
        }
    } __finally {
        if (release) release(car);
    }
}

void sample_from_controller(std::uint64_t now) {
    __try {
        collect_local_vehicle(now);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // A transition can invalidate the native player lookup between ticks.
    }
}

void controller_update(void* manager, float frame_seconds) {
    g_original_controller_update(manager, frame_seconds);
    if (!g_enabled.load() || !std::isfinite(frame_seconds) || frame_seconds <= 0.0f) return;
    std::lock_guard lock(g_sample_mutex);
    const auto now = GetTickCount64();
    if (g_last_hud && now - g_last_hud < 100) return;
    if (now - g_last_sample < static_cast<unsigned>(g_telemetry_interval)) return;
    sample_from_controller(now);
}

void effective_hazard_observer(FH2Context* ctx, void*) {
    if (!(ctx->rax & 0xFF)) return;
    std::unique_lock lock(g_sample_mutex, std::try_to_lock);
    if (lock && g_car && reinterpret_cast<const void*>(ctx->rdi) == g_car)
        g_sig_seen[0] = GetTickCount64();
}

bool native_bytes_match(std::uintptr_t rva, const void* expected, std::size_t count) {
    __try {
        return std::memcmp(g_exe + rva, expected, count) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool install_controller_hook() {
    constexpr std::uint8_t after_call[]{0x48, 0x8B, 0x0D, 0xA9, 0xFA, 0x2A, 0x03};
    constexpr std::uint8_t player[]{0x48, 0x8B, 0x49, 0x48, 0x48, 0x85, 0xC9, 0x0F,
                                    0x85, 0x53, 0x34, 0x0C, 0, 0x33, 0xC0, 0xC3};
    constexpr std::uint8_t car[]{0x48, 0x89, 0x5C, 0x24, 8, 0x48, 0x89, 0x6C,
                                 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57};
    if (!g_api->hook_call ||
        !native_bytes_match(kControllerUpdateCall + 5, after_call, sizeof after_call) ||
        !native_bytes_match(kLocalPlayer, player, sizeof player) ||
        !native_bytes_match(kGetPlayerCar, car, sizeof car)) return false;
    auto* hook = g_api->hook_call(g_mod, "VirtualDashboard: controller telemetry fallback",
                                 g_exe + kControllerUpdateCall, reinterpret_cast<void*>(controller_update),
                                 reinterpret_cast<void**>(&g_original_controller_update));
    return hook && g_api->enable_hooks(g_mod, hook);
}

void watchdog() {
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        std::lock_guard lock(g_sample_mutex);
        const auto now = GetTickCount64();
        if (!g_enabled.load() || !g_hold_telemetry.load()) {
            if (!g_enabled.load() || now - g_last_sample > kExpiryMs) invalidate(now);
        } else if (now - g_last_sample > kExpiryMs) {
            g_car = nullptr;
            g_car_state = nullptr;
            g_cockpit_observed = 0;
            g_sig_seen = {};
            if (g_vehicle_valid && !g_vehicle_held) publish(g_last_vehicle, g_last_sample, true);
            if (g_radio_valid && !g_radio_held) publish_radio(g_last_radio_sample, g_last_radio, true);
        }
    }
}

int read_cockpit_power(const std::uint8_t* car) {
    __try {
        const auto value = car[kCockpitPowerField];
        return value <= 1 ? value : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void cockpit_power_observer(FH2Context* ctx, void*) {
    // Observe the game output downstream of the input, including changes by other mods.
    std::unique_lock lock(g_sample_mutex, std::try_to_lock);
    const auto* car = reinterpret_cast<const std::uint8_t*>(ctx->rbx);
    if (!lock || !car || car != g_car) return;
    g_cockpit_power = read_cockpit_power(car);
    g_cockpit_observed = GetTickCount64();
}

bool cockpit_observer_site_matches(const std::uint8_t* site) {
    // Verify the instruction after the write, so an existing hook at the write is allowed.
    constexpr std::uint8_t next[] = {0x48, 0x8B, 0x83, 0xD8, 0x4C, 0, 0};
    __try {
        return std::memcmp(site, next, sizeof next) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void install_hook() {
    // A slow launch can take over a minute, so wait up to 120 s.
    void* base = nullptr;
    base = g_api->wait_for_code(120000);
    if (!base) {
        logf("Timed out waiting for game code.");
        return;
    }
    g_exe = static_cast<std::uint8_t*>(base);
    if (g_api->api_version < 7 || !g_api->hook_instruction) {
        logf("This platform has no instruction hooks; update the platform.");
        return;
    }
    if (!install_radio_observer(g_api, g_mod, g_exe)) {
        logf("Native radio getter could not be verified.");
    }
    FH2Hook* h = g_api->hook_instruction(g_mod, "VirtualDashboard: HUD speedometer update",
                                         g_exe + kHudHookRva, hud_hook, nullptr);
    const bool hud_available = h && g_api->enable_hooks(g_mod, h);
    const bool controller_available = install_controller_hook();
    logf("Vehicle telemetry hooks: HUD %s, controller %s.",
         hud_available ? "active" : "unavailable", controller_available ? "active" : "unavailable");
    if (!hud_available && !controller_available) return;

    constexpr std::uint8_t hazard_code[]{0xC5, 0xFA, 0x11, 0x44, 0x24, 0x50};
    if (native_bytes_match(kEffectiveHazardSite, hazard_code, sizeof hazard_code)) {
        auto* hook = g_api->hook_instruction(g_mod, "VirtualDashboard: effective hazards",
            g_exe + kEffectiveHazardSite, effective_hazard_observer, nullptr);
        if (hook) g_api->enable_hooks(g_mod, hook);
    }
    auto* observer_site = g_exe + kAfterCockpitPowerStore;
    if (cockpit_observer_site_matches(observer_site)) {
        auto* hook = g_api->hook_instruction(g_mod, "VirtualDashboard: observe cockpit power",
                                              observer_site, cockpit_power_observer, nullptr);
        if (hook && g_api->enable_hooks(g_mod, hook)) {
            logf("Cockpit power observation active.");
        }
    }
    logf("Telemetry hook active.");
    std::thread(signal_poller).detach();
}

void send_all(SOCKET s, const char* data, int len) {
    while (len > 0) {
        const int n = send(s, data, len, 0);
        if (n <= 0) return;
        data += n;
        len -= n;
    }
}

void reply(SOCKET s, const char* status, const char* type,
           const std::string& body) {
    char head[256];
    const int n = std::snprintf(
        head, sizeof(head),
        "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Cache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\n"
        "Connection: close\r\n\r\n",
        status, type, body.size());
    send_all(s, head, n);
    send_all(s, body.data(), static_cast<int>(body.size()));
}

struct HardwareKey {
    const char* name;
    int virtual_key;
    bool down{};
    std::uint64_t presses{};
};

std::mutex g_keyboard_mutex;
bool g_keyboard_focused = false;
std::uint64_t g_keyboard_sequence = 0;
std::uint64_t g_keyboard_time = 0;
HardwareKey g_hardware_keys[]{
    {"x", 'X'}, {"c", 'C'}, {",", VK_OEM_COMMA}, {".", VK_OEM_PERIOD},
    {"/", VK_OEM_2}, {";", VK_OEM_1}, {"'", VK_OEM_7}, {"\\", VK_OEM_5},
};

void poll_hardware_keyboard() {
    const auto process = GetCurrentProcessId();
    for (;;) {
        DWORD foreground_process = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &foreground_process);
        const bool focused = g_enabled.load() && foreground_process == process;
        {
            std::lock_guard lock(g_keyboard_mutex);
            bool changed = focused != g_keyboard_focused;
            for (auto& key : g_hardware_keys) {
                const bool down = focused && (GetAsyncKeyState(key.virtual_key) & 0x8000);
                if (down && !key.down && g_keyboard_focused) ++key.presses;
                changed |= down != key.down;
                key.down = down;
            }
            if (changed) {
                ++g_keyboard_sequence;
                g_keyboard_time = GetTickCount64() - g_session_start;
            }
            g_keyboard_focused = focused;
        }
        Sleep(5);
    }
}

void append_hardware_keyboard(std::string& body) {
    JsonObject keyboard, keys;
    {
        std::lock_guard lock(g_keyboard_mutex);
        keyboard.boolean("focused", g_keyboard_focused);
        keyboard.number("sequence", g_keyboard_sequence);
        keyboard.number("timestampMs", g_keyboard_time);
        for (const auto& key : g_hardware_keys) {
            JsonObject state;
            state.boolean("down", key.down);
            state.number("presses", key.presses);
            keys.object(key.name, state);
        }
    }
    keyboard.object("keys", keys);
    body.pop_back(); // Append to the cached vehicle JSON object.
    body += ",\"keyboard\":";
    body += keyboard.finish();
    body += '}';
}

void handle_client(SOCKET s) {
    DWORD timeout = 3000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&timeout),
               sizeof(timeout));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<char*>(&timeout), sizeof(timeout));
    std::string request;
    char chunk[512];
    while (request.size() < 2048 && request.find("\r\n\r\n") == std::string::npos) {
        const int received = recv(s, chunk, sizeof chunk, 0);
        if (received <= 0) break;
        request.append(chunk, received);
    }
    if (!request.empty()) {
        std::string_view path;
        const auto line_end = request.find("\r\n");
        const auto path_end = request.find(' ', 4);
        if (request.compare(0, 4, "GET ") == 0 && path_end < line_end &&
            request.find("\r\n\r\n") != std::string::npos) {
            path = std::string_view(request).substr(4, path_end - 4);
            path = path.substr(0, path.find('?'));
        }
        if (!g_enabled.load()) {
            reply(s, "503 Service Unavailable", "text/plain",
                  "VirtualDashboard is turned off in the Mods menu.");
        } else if (path == "/favicon.ico" || path == "/favicon.png") {
            reply(s, "200 OK", "image/png",
                  std::string(reinterpret_cast<const char*>(kFaviconPng),
                              kFaviconPngSize));
        } else if (path == "/api" || path == "/api/radio" ||
                   (path == "/api/hardware" && g_hardware_enabled)) {
            std::string body;
            {
                std::lock_guard lock(g_sample_mutex);
                if (path == "/api/radio") body = g_radio_json;
                else if (path == "/api/hardware") body = g_hardware_json;
                else body = g_json;
            }
            if (path == "/api/hardware") append_hardware_keyboard(body);
            reply(s, "200 OK", "application/json", body);
        } else if (path == "/api/info") {
            JsonObject info;
            info.number("schemaVersion", 1);
            info.text("version", kVersion);
            info.boolean("hardwareAPI", g_hardware_enabled);
            info.boolean("hardwareKeyboard", g_hardware_enabled);
            info.number("telemetryIntervalMs", g_telemetry_interval);
            info.number("radioIntervalMs", g_radio_interval);
            info.number("vehicleExpiryMs", kExpiryMs);
            info.boolean("holdTelemetryInMenus", g_hold_telemetry.load());
            info.text("ignitionSource", "cockpit_power_or_native_presentation_flag");
            info.text("engineRunningSource", "rpm_at_least_300");
            info.text("radioSource", "native_station_and_hud");
            reply(s, "200 OK", "application/json", info.finish());
        } else if (path == "/" || path == "/index" || path == "/index.html") {
            reply(s, "200 OK", "text/html; charset=utf-8", kDashboardHtml);
        } else {
            reply(s, "404 Not Found", "text/plain", "Not found");
        }
    }
    shutdown(s, SD_BOTH);
    closesocket(s);
}

void server() {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        logf("WSAStartup failed.");
        return;
    }
    const int port = g_port.load();
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<u_short>(port));
    BOOL reuse = TRUE;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<char*>(&reuse),
               sizeof(reuse));
    if (ls == INVALID_SOCKET ||
        bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(ls, 16) != 0) {
        logf("Could not listen on port %d (error %d). Change Port in "
             "VirtualDashboard.ini.",
             port, WSAGetLastError());
        return;
    }
    char host[256] = {};
    gethostname(host, sizeof(host));
    logf("Dashboard on port %d. Open http://<this PC's IP>:%d/ on your phone "
         "(PC name: %s).",
         port, port, host);
    for (;;) {
        SOCKET c = accept(ls, nullptr, nullptr);
        if (c == INVALID_SOCKET) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }
        std::thread(handle_client, c).detach();
    }
}

void on_enabled_changed(void*, const char* key, int value) {
    if (!key || std::strcmp(key, kSettingKey) != 0) return;
    g_enabled.store(value != 0);
    WritePrivateProfileStringW(L"VirtualDashboard", L"Enabled",
                               value ? L"1" : L"0", g_ini_path.c_str());
}

void on_hold_changed(void*, const char*, int value) {
    g_hold_telemetry.store(value != 0);
    WritePrivateProfileStringW(L"VirtualDashboard", L"HoldTelemetryInMenus",
                               value ? L"1" : L"0", g_ini_path.c_str());
}

void on_gauge_changed(void*, const char* key, int value) {
    if (!key) return;
    const bool nitro = std::strcmp(key, kNitroKey) == 0;
    if (!nitro && std::strcmp(key, kTurboKey) != 0) return;
    (nitro ? g_show_nitro : g_show_turbo).store(value != 0);
    WritePrivateProfileStringW(L"VirtualDashboard", nitro ? L"NitroGauge" : L"TurboGauge",
                               value ? L"1" : L"0", g_ini_path.c_str());
}

void on_layout_changed(void*, const char* key, int value) {
    if (!key || std::strcmp(key, kLayoutKey) != 0) return;
    if (value < 0 || value > 2) value = 0;
    g_layout.store(value);
    WritePrivateProfileStringW(L"VirtualDashboard", L"Layout", std::to_wstring(value).c_str(),
                               g_ini_path.c_str());
}

}  // namespace

FH2MOD_EXPORT int fh2mod_init(const FH2ModApi* api) {
    if (!api || api->api_version < 3 || !api->register_mod || !api->log) {
        return 1;
    }
    FH2ModInfo info{};
    info.size = sizeof(info);
    info.name = "VirtualDashboard";
    info.version = kVersion;
    info.platform_version = "2.8.0";
    info.github_repo = "suderek22/FH2_VirtualDashboard";
    info.check_updates = 1;
    info.description = "Live telemetry dashboard for your phone over Wi-Fi.";
    g_api = api;
    g_mod = api->register_mod(&info);
    if (!g_mod) {
        return 1;
    }

    std::wstring path(32768, L'\0');
    const DWORD len = GetModuleFileNameW(
        reinterpret_cast<HMODULE>(&__ImageBase), path.data(),
        static_cast<DWORD>(path.size()));
    path.resize(len);
    g_ini_path = std::filesystem::path(path).parent_path() / L"VirtualDashboard.ini";
    const bool enabled =
        GetPrivateProfileIntW(L"VirtualDashboard", L"Enabled", 1, g_ini_path.c_str()) != 0;
    int port = static_cast<int>(
        GetPrivateProfileIntW(L"VirtualDashboard", L"Port", 8080, g_ini_path.c_str()));
    if (port < 1024 || port > 65535) port = 8080;
    g_enabled.store(enabled);
    g_port.store(port);
    const auto read_setting = [](const wchar_t* key, int fallback) {
        return GetPrivateProfileIntW(L"VirtualDashboard", key, fallback, g_ini_path.c_str());
    };
    g_telemetry_interval = std::clamp(read_setting(L"TelemetryIntervalMs", 30), 20u, 100u);
    g_radio_interval = std::clamp(read_setting(L"RadioIntervalMs", 500), 100u, 5000u);
    g_hardware_enabled = read_setting(L"HardwareAPI", 1) != 0;
    g_hold_telemetry.store(read_setting(L"HoldTelemetryInMenus", 1) != 0);
    g_session_start = GetTickCount64();
    FILETIME wall_time{};
    GetSystemTimeAsFileTime(&wall_time);
    const auto session_time = (static_cast<std::uint64_t>(wall_time.dwHighDateTime) << 32)
                              | wall_time.dwLowDateTime;
    g_session_id = std::to_string(session_time) + "-" + std::to_string(GetCurrentProcessId());
    publish({}, g_session_start);
    publish_radio({}, g_session_start);
    WritePrivateProfileStringW(L"VirtualDashboard", L"Enabled", enabled ? L"1" : L"0",
                               g_ini_path.c_str());
    WritePrivateProfileStringW(L"VirtualDashboard", L"Port",
                               std::to_wstring(port).c_str(), g_ini_path.c_str());

    if (api->api_version >= 4 && api->add_setting) {
        FH2Setting setting{};
        setting.size = sizeof(setting);
        setting.key = kSettingKey;
        setting.label = "Phone dashboard";
        setting.description =
            "Serve live gauges on your local network (port set in VirtualDashboard.ini).";
        setting.value = enabled ? 1 : 0;
        setting.needs_restart = 0;
        setting.on_change = on_enabled_changed;
        if (!api->add_setting(g_mod, &setting)) {
            logf("Could not add the option to the Mods menu.");
        }
        FH2Setting hold{};
        hold.size = sizeof(hold);
        hold.key = kHoldKey;
        hold.label = "Hold telemetry in menus";
        hold.description = "Keep the last readings during menus and loading, marked stale in JSON.";
        hold.value = g_hold_telemetry.load() ? 1 : 0;
        hold.on_change = on_hold_changed;
        api->add_setting(g_mod, &hold);
    }

    const bool show_nitro =
        GetPrivateProfileIntW(L"VirtualDashboard", L"NitroGauge", 1, g_ini_path.c_str()) != 0;
    const bool show_turbo =
        GetPrivateProfileIntW(L"VirtualDashboard", L"TurboGauge", 1, g_ini_path.c_str()) != 0;
    g_show_nitro.store(show_nitro);
    g_show_turbo.store(show_turbo);
    WritePrivateProfileStringW(L"VirtualDashboard", L"NitroGauge", show_nitro ? L"1" : L"0",
                               g_ini_path.c_str());
    WritePrivateProfileStringW(L"VirtualDashboard", L"TurboGauge", show_turbo ? L"1" : L"0",
                               g_ini_path.c_str());
    if (api->api_version >= 4 && api->add_setting) {
        FH2Setting nitro{};
        nitro.size = sizeof(nitro);
        nitro.key = kNitroKey;
        nitro.label = "Dashboard nitro gauge";
        nitro.description =
            "Show the FnFNitro tank next to the speedometer. Needs FnFNitro 1.4.0; "
            "the value is always sent in the telemetry.";
        nitro.value = show_nitro ? 1 : 0;
        nitro.on_change = on_gauge_changed;
        if (!api->add_setting(g_mod, &nitro)) logf("Could not add the nitro option.");
        FH2Setting turbo{};
        turbo.size = sizeof(turbo);
        turbo.key = kTurboKey;
        turbo.label = "Dashboard turbo gauge";
        turbo.description =
            "Show a small boost gauge on the rev counter for cars that have a turbo.";
        turbo.value = show_turbo ? 1 : 0;
        turbo.on_change = on_gauge_changed;
        if (!api->add_setting(g_mod, &turbo)) logf("Could not add the turbo option.");
    }

    int layout = static_cast<int>(
        GetPrivateProfileIntW(L"VirtualDashboard", L"Layout", 0, g_ini_path.c_str()));
    if (layout < 0 || layout > 2) layout = 0;
    g_layout.store(layout);
    WritePrivateProfileStringW(L"VirtualDashboard", L"Layout", std::to_wstring(layout).c_str(),
                               g_ini_path.c_str());
    if (api->api_version >= 9 && api->add_setting) {
        static const char* const names[] = {"Default", "Alternative", "Revuelto"};
        FH2Setting sel{};
        sel.size = sizeof(sel);
        sel.key = kLayoutKey;
        sel.label = "Dashboard layout";
        sel.description =
            "Default: two dials. Alternative: red needles, nitro and boost as strips. "
            "Revuelto: one central rev counter.";
        sel.kind = FH2_SETTING_CHOICE;
        sel.value = layout;
        sel.choices = names;
        sel.choice_count = 3;
        sel.on_change = on_layout_changed;
        if (!api->add_setting(g_mod, &sel)) logf("Could not add the layout selector.");
    } else {
        logf("Platform older than 2.8.0: layout selector unavailable (Layout in the ini still works).");
    }

    std::thread(install_hook).detach();
    std::thread(watchdog).detach();
    if (g_hardware_enabled) std::thread(poll_hardware_keyboard).detach();
    std::thread(server).detach();
    logf("%s registered", kVersion);
    return 0;
}
