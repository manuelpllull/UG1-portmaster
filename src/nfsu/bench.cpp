#include "bench.h"

#include "aiplan.h"
#include "cars.h"
#include "contact.h"
#include "draw.h"
#include "gjk.h"
#include "groups.h"
#include "hitch.h"
#include "lights.h"
#include "phases.h"
#include "physics.h"
#include "scenecallbacks.h"
#include "scenesnap.h"
#include "scenethread.h"
#include "viewparts.h"
#include "views.h"
#include "worldmodels.h"

#include <lib/controls.h>
#include <lib/guest.h>
#include <lib/memmap.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <strings.h>
#include <vector>

namespace nfsu {

// The translated guest bodies of the overridden functions (generated).
void sub_4322a0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_425150_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace bench {

namespace
{

// Skip-front-end race settings read by 0x004B6390 (started from main when [SkipFe] is set).
const x86::reg32 SkipFe = 0x0073465C;
const x86::reg32 SkipFeAiCars = 0x00734660;
const x86::reg32 SkipFeLaps = 0x006F1D4C;
const x86::reg32 SkipFeRaceMode = 0x006F1D7C;       // 1 circuit, sprint and drag; 3 lap knockout
const x86::reg32 SkipFePointToPoint = 0x00734680;
const x86::reg32 SkipFeDrag = 0x00734678;
const x86::reg32 SkipFeTransmission = 0x00734684;   // player 1's gears: 0 automatic, 1 manual
const x86::reg32 ConfigTrack = 0x0070095C;          // track number, -1: the first track table entry
// Race parameters: the two track map mode bytes, both 6 in a front-end drag race (0x004B55B0). The skip-front-end
// race start leaves them as they are.
const x86::reg32 TrackMapModes = 0x0078A3F6;
const x86::reg8 DragTrackMapMode = 6;
// 0x00420B40 (world step) gives player 0's car this control mode each step when nonzero; 3 is the AI controller.
const x86::reg32 OverridePlayerControl = 0x00736208;
const x86::reg32 AiControl = 3;
const x86::reg32 HumanControl = 1;
// Display setting LIGHTSTREAKS (the settings table at 0x00700F60 names it).
const x86::reg32 LightStreaks = 0x00700E9C;
// Display setting MOTIONBLUR.
const x86::reg32 MotionBlur = 0x00700E98;
// benchmark_crashes: in each period of the race the player's car drives itself for CrashUs from CrashStartUs with
// full throttle and full lock, alternating left and right.
const uint32_t CrashPeriodUs = 8000000, CrashStartUs = 5000000, CrashUs = 2500000;
const x86::reg32 RandomSeed = 0x006F227C;
// Track table: entries of 0xFC bytes, the track number a 16-bit value at 0x6C, the point-to-point byte at 0x69;
// loader of chunk 0x34201.
const x86::reg32 TrackTable = 0x00736168;
const x86::reg32 TrackCount = 0x0073616C;
const x86::reg32 TrackEntrySize = 0xFC;
const x86::reg32 TrackNumber = 0x6C;
const x86::reg32 TrackPointToPoint = 0x69;
const x86::reg32 TrackTableLoader = 0x00442040;
// Car type table (chunk 0x34600, before the track table in GLOBALB): 35 entries of 0xC90 bytes, the name at 0; a player car has a nonzero byte at 0x40
// and 0 at 0xC54 (the test of 0x004AC460).
const x86::reg32 CarTypeTable = 0x00734588;
const x86::reg32 CarTypeCount = 35;
const x86::reg32 CarTypeEntrySize = 0xC90;
const x86::reg32 CarTypeModel = 0x40;
const x86::reg32 CarTypeUsage = 0xC54;
const size_t CarTypeNameSize = 32;
// Player 1's car type in the default profiles, read by 0x004AB2B0 (start-up, after the global chunks load).
const x86::reg32 DefaultPlayerCarType = 0x006F1DA4;
// Race state: coordinator state 4 is the race in progress, race stage 3 the countdown, 4 racing.
const x86::reg32 RaceCoordinator = 0x007361F0;
const x86::reg32 CurrentRace = 0x0073619C;
const x86::reg32 PlayerCount = 0x007361C4;
const x86::reg32 Player0 = 0x007361BC;
const x86::reg32 PlayerCar = 0x04;
const x86::reg32 PlayerFinishTime = 0x58;
const x86::reg32 CarRide = 0x10;                    // ride info: the car type first
const x86::reg32 Quit = 0x00736124;

// Race parameters' driver list entry (0x005809C0 builds it, 0x004322A0 adds it): the type at +4 (1 human, 2 AI
// opponent, 3 traffic), the ride copied in at +0x10.
const x86::reg32 DriverType = 0x04;
const x86::reg32 DriverRide = 0x10;
const x86::reg32 HumanDriver = 1, AiDriverType = 2;
// Ride: the car type at 0, physics upgrade levels at +8 (9 categories, levels 1-3 used, 0 stock; 0x004BC830 and
// 0x00575960), part pointers per part slot at +0x44C (0x78 slots) and a change count per slot at +0x62C (0x0057EA50).
const x86::reg32 RideUpgrades = 0x08;
const int UpgradeCategories = 9;
const x86::reg32 MaxUpgradeLevel = 3;
const x86::reg32 RideParts = 0x44C;
const x86::reg32 RidePartChanges = 0x62C;
const int PartSlots = 0x78;
// Slots whose parts are filed under a shared name, not the car's (0x004B26F0, 0x0057D340).
const int BrakeSlot = 0x10;         // BRAKES
const int WindowTintSlot = 0x73;    // WINDOW_TINTS
const int NeonSlot = 0x74;          // NEON (the _KIT%02d_NEON slot of the kit table at 0x00706534)
// Car part database: a list of part packs headed at 0x0073AD40 (the head is the end), a pack's parts at +0xC and
// their count at +0x10; a part is 0x30 bytes: the car name hash at +4, the slot (signed) at +0x10, the level at +0x11.
const x86::reg32 CarPartPacks = 0x0073AD40;
const x86::reg32 PackParts = 0x0C, PackPartCount = 0x10;
const x86::reg32 CarPartSize = 0x30, PartCarHash = 0x04, PartSlot = 0x10, PartLevel = 0x11;
const x86::reg32 CarTypeHashName = 0x20;    // the name 0x00504630 hashes for the car's parts
const x86::reg32 UpdatePartsEnabled = 0x0057EA80;   // stdcall (ride)
const x86::reg32 RebuildPhysicsInfo = 0x0057F2B0;   // edi = ride, stdcall (bool)

const uint32_t MaxFrames = 20 * 60 * 60;

enum Mode { Circuit, Sprint, Drag, Knockout, ModeCount };
const char* const ModeNames[ModeCount] = { "circuit", "sprint", "drag", "knockout" };
// Default track and the track numbers' hundreds (10xx circuits, 11xx sprints, 12xx drags) per mode.
const int ModeTracks[ModeCount] = { 1001, 1102, 1201, 1001 };
const int ModeTrackSeries[ModeCount] = { 10, 11, 12, 10 };

enum Driver { AiDriver, ThrottleDriver, DriverCount };
const char* const PhysicsNames[2] = { "full", "simplified" };
const char* const DriverNames[DriverCount] = { "ai", "throttle" };

// Names accepted for a car type besides its table name, and the name logged for it.
struct CarAlias
{
    const char* alias;
    const char* table;
};
const CarAlias CarAliases[] = { { "peugeot206", "peugot" }, { "peugeot", "peugot" }, { "206", "peugot" } };

enum Phase { Idle, Recording, Stopping, Done };

bool s_enabled = false;
int s_mode = Circuit;
int s_driver = AiDriver;
int s_track = ModeTracks[Circuit];
int s_laps = 2;
int s_opponents = 3;
int s_seconds = 0;
bool s_exit = false;
bool s_dumpFrames = false;
bool s_tuned = false;
bool s_crashes = false;
bool s_fullPhysics = true;
int s_lightTrails = -1;         // -1: the game's setting
int s_motionBlur = -1;          // -1: the game's setting
std::atomic<x86::reg32> s_crashButtons{0};
std::string s_car;
win32::MethodPtr s_trackTableLoader = nullptr;

// Written by the render thread while Recording, read after Done.
std::atomic<int> s_phase{Idle};
std::vector<uint32_t> s_frames;
uint32_t s_frameCount = 0;
uint32_t s_lastPresent = 0;
const char* s_endReason = "";

x86::reg32 dword(x86::reg32 address)
{
    return *reinterpret_cast<const x86::reg32*>(win32::g_guestBase + address);
}

void setDword(x86::reg32 address, x86::reg32 value)
{
    *reinterpret_cast<x86::reg32*>(win32::g_guestBase + address) = value;
}

// The mixing of 0x004470D0 (random seed at start-up) applied to a fixed start value.
x86::reg32 fixedSeed()
{
    const x86::reg32 start = 0x12345678u ^ 0x1D872B41u;
    const x86::reg32 mixed = start ^ (start >> 5);
    return mixed ^ (mixed << 27) ^ start;
}

// Guest address of the track's table entry, 0 if it is not in the table.
x86::reg32 trackEntry(int track)
{
    const x86::reg32 table = dword(TrackTable);
    const x86::reg32 count = dword(TrackCount);
    for (x86::reg32 i = 0; table && i < count; ++i)
    {
        const x86::reg32 entry = table + i * TrackEntrySize;
        const x86::reg32 number = entry + TrackNumber;
        if (int(int16_t(win32::g_guestBase[number] | (win32::g_guestBase[number + 1] << 8))) == track)
            return entry;
    }
    return 0;
}

// Lowercase letters and digits of text.
std::string carKey(const char* text)
{
    std::string key;
    for (; *text; ++text)
    {
        const char c = *text;
        if (c >= 'A' && c <= 'Z')
            key += char(c - 'A' + 'a');
        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
            key += c;
    }
    return key;
}

x86::reg32 carEntry(int type)
{
    const x86::reg32 table = dword(CarTypeTable);
    return table && type >= 0 && x86::reg32(type) < CarTypeCount ? table + x86::reg32(type) * CarTypeEntrySize : 0;
}

bool playerCar(int type)
{
    const x86::reg32 entry = carEntry(type);
    return entry && win32::g_guestBase[entry + CarTypeModel] && dword(entry + CarTypeUsage) == 0;
}

// Lowercase letters and digits of the car type's table name; empty if there is no such type.
std::string tableKey(int type)
{
    const x86::reg32 entry = carEntry(type);
    char name[CarTypeNameSize + 1] = {};
    if (entry)
        memcpy(name, win32::g_guestBase + entry, CarTypeNameSize);
    return carKey(name);
}

// The car type's name as the settings take it: the alias for the table's name, else the table's name in lowercase.
std::string carName(int type)
{
    const std::string key = tableKey(type);
    if (key.empty())
        return "?";
    for (const CarAlias& alias : CarAliases)
    {
        if (key == alias.table)
            return alias.alias;
    }
    return key;
}

// Player car type of a name, alias or type number; -1 if none.
int findCar(const char* text)
{
    std::string key = carKey(text);
    for (const CarAlias& alias : CarAliases)
    {
        if (key == alias.alias)
            key = alias.table;
    }
    if (!key.empty() && key.find_first_not_of("0123456789") == std::string::npos)
    {
        const int type = atoi(key.c_str());
        return playerCar(type) ? type : -1;
    }
    for (int type = 0; type < int(CarTypeCount); ++type)
    {
        if (playerCar(type) && tableKey(type) == key)
            return type;
    }
    return -1;
}

// Sets player 1's default car type from benchmark_car.
void applyCar()
{
    if (!dword(CarTypeTable))
    {
        pf::logError("bench: the car type table is not loaded, benchmark_car not applied");
        return;
    }
    if (!s_car.empty())
    {
        const int type = findCar(s_car.c_str());
        if (type >= 0)
            setDword(DefaultPlayerCarType, x86::reg32(type));
        else
        {
            std::string names;
            for (int i = 0; i < int(CarTypeCount); ++i)
            {
                if (playerCar(i))
                    names += (names.empty() ? "" : " ") + carName(i);
            }
            pf::logError("bench: benchmark_car=%s is not a player car (%s), using %s", s_car.c_str(), names.c_str(),
                         carName(int(int32_t(dword(DefaultPlayerCarType)))).c_str());
        }
    }
    const int type = int(int32_t(dword(DefaultPlayerCarType)));
    pf::logInfo("bench: player car %s (car type %d)", carName(type).c_str(), type);
}

// Runs the loader, then once the table is in: sets the track, its point-to-point flag, the random seed, the car
// (0x004AB2B0 reads it after the global chunks), and a drag race's track map modes.
void trackTableLoaderHook(win32::WinApplication* app, x86::CPU& cpu)
{
    s_trackTableLoader(app, cpu);
    static bool s_applied = false;
    if (s_applied || !dword(TrackTable))
        return;
    s_applied = true;
    x86::reg32 entry = trackEntry(s_track);
    if (!entry || s_track / 100 != ModeTrackSeries[s_mode])
    {
        pf::logError("bench: track %d is not a %s track in the track table, using %d", s_track, ModeNames[s_mode],
                     ModeTracks[s_mode]);
        s_track = ModeTracks[s_mode];
        entry = trackEntry(s_track);
    }
    setDword(ConfigTrack, x86::reg32(s_track));
    setDword(SkipFePointToPoint, entry ? win32::g_guestBase[entry + TrackPointToPoint] : 0);
    setDword(RandomSeed, fixedSeed());
    applyCar();
    if (s_lightTrails >= 0)
        setDword(LightStreaks, x86::reg32(s_lightTrails));
    if (s_motionBlur >= 0)
        setDword(MotionBlur, x86::reg32(s_motionBlur));
    if (s_mode == Drag)
    {
        win32::g_guestBase[TrackMapModes] = DragTrackMapMode;
        win32::g_guestBase[TrackMapModes + 1] = DragTrackMapMode;
    }
}

// bStringHash (0x00567C70).
x86::reg32 stringHash(const char* text)
{
    x86::reg32 hash = ~0u;
    for (; *text; ++text)
        hash = hash * 33 + uint8_t(*text);
    return hash;
}

// Fits the ride with every physics upgrade at the top level and, in each part slot the stock set fills (0x0057D340:
// all but 6, 0xC and 0x1F-0x22), the highest level part the database has for the car (the neon included); then the
// game's own update of the enabled parts and the physics.
void tuneRide(win32::WinApplication* app, x86::CPU& cpu, x86::reg32 ride, int driverType)
{
    const int type = int(int32_t(dword(ride)));
    const x86::reg32 entry = carEntry(type);
    if (!entry)
        return;
    char name[CarTypeNameSize + 1] = {};
    memcpy(name, win32::g_guestBase + entry + CarTypeHashName, CarTypeNameSize);
    const x86::reg32 carHash = stringHash(name), brakeHash = stringHash("BRAKES"),
                     tintHash = stringHash("WINDOW_TINTS"), neonHash = stringHash("NEON");

    x86::reg32 best[PartSlots] = {};
    int bestLevel[PartSlots];
    for (int& level : bestLevel)
        level = -1;
    for (x86::reg32 pack = dword(CarPartPacks); pack && pack != CarPartPacks; pack = dword(pack))
    {
        const x86::reg32 parts = dword(pack + PackParts), count = dword(pack + PackPartCount);
        for (x86::reg32 i = 0; parts && i < count; ++i)
        {
            const x86::reg32 part = parts + i * CarPartSize;
            const int slot = int8_t(win32::g_guestBase[part + PartSlot]);
            if (slot < 0 || slot >= PartSlots || slot == 6 || slot == 0xC || (slot >= 0x1F && slot <= 0x22))
                continue;
            const x86::reg32 owner = slot == BrakeSlot ? brakeHash : slot == WindowTintSlot ? tintHash
                                   : slot == NeonSlot ? neonHash : carHash;
            if (dword(part + PartCarHash) != owner)
                continue;
            const int level = win32::g_guestBase[part + PartLevel];
            if (level > bestLevel[slot])
            {
                bestLevel[slot] = level;
                best[slot] = part;
            }
        }
    }
    int changed = 0;
    for (int slot = 0; slot < PartSlots; ++slot)
    {
        const x86::reg32 at = ride + RideParts + x86::reg32(slot) * 4;
        if (!best[slot] || best[slot] == dword(at))
            continue;
        setDword(at, best[slot]);
        ++win32::g_guestBase[ride + RidePartChanges + x86::reg32(slot)];
        ++changed;
    }
    for (int i = 0; i < UpgradeCategories; ++i)
        setDword(ride + RideUpgrades + x86::reg32(i) * 4, MaxUpgradeLevel);

    const x86::reg32 eax = cpu.eax, ebx = cpu.ebx, ecx = cpu.ecx, edx = cpu.edx, esi = cpu.esi, edi = cpu.edi,
                     ebp = cpu.ebp, esp = cpu.esp;
    cpu.esp -= 4;
    rc::st32(cpu.esp, ride);
    ::native::callGuest(app, cpu, UpdatePartsEnabled);
    if (cpu.terminate)
        return;
    cpu.esp = esp - 4;
    rc::st32(cpu.esp, 1);
    cpu.edi = ride;
    ::native::callGuest(app, cpu, RebuildPhysicsInfo);
    if (cpu.terminate)
        return;
    cpu.eax = eax, cpu.ebx = ebx, cpu.ecx = ecx, cpu.edx = edx, cpu.esi = esi, cpu.edi = edi, cpu.ebp = ebp;
    cpu.esp = esp;
    pf::logInfo("bench: %s car %s tuned: physics upgrades at level %u, %d part slots upgraded, neon level %d",
                driverType == HumanDriver ? "player" : "opponent", carName(type).c_str(), unsigned(MaxUpgradeLevel),
                changed, bestLevel[NeonSlot]);
}

// benchmark_crashes: the player's car on the human controller with throttle and full lock inside a crash window of
// each period, on the AI controller outside.
void steerCrash(uint32_t raceUs)
{
    const uint32_t period = raceUs / CrashPeriodUs, at = raceUs % CrashPeriodUs;
    const bool crashing = at >= CrashStartUs && at < CrashStartUs + CrashUs;
    const x86::reg32 steer = win32::controls::buttonMask(period & 1 ? win32::controls::DpadRight
                                                                     : win32::controls::DpadLeft);
    const x86::reg32 buttons = crashing ? win32::controls::buttonMask(win32::controls::R) | steer : 0;
    if (buttons == s_crashButtons.load(std::memory_order_relaxed))
        return;
    s_crashButtons.store(buttons, std::memory_order_relaxed);
    setDword(OverridePlayerControl, crashing ? HumanControl : AiControl);
    pf::logInfo("bench: crash %u %s at %.1f s", unsigned(period), crashing ? (period & 1 ? "right" : "left") : "over",
                double(raceUs) / 1e6);
}

x86::reg32 player0()
{
    return dword(PlayerCount) >= 1 ? dword(Player0) : 0;
}

// Render thread.
void framePresented(uint32_t presentUs)
{
    const int phase = s_phase.load(std::memory_order_acquire);
    if (phase == Recording && s_lastPresent && s_frameCount < s_frames.size())
        s_frames[s_frameCount++] = presentUs - s_lastPresent;
    s_lastPresent = presentUs;
    if (phase != Stopping)
        return;

    const uint32_t frames = s_frameCount;
    uint64_t total = 0;
    uint32_t max = 0, over33 = 0, over37 = 0, over40 = 0, over42 = 0, over50 = 0;
    for (uint32_t i = 0; i < frames; ++i)
    {
        const uint32_t t = s_frames[i];
        total += t;
        max = std::max(max, t);
        over33 += t > 33400;
        over37 += t > 37037;
        over40 += t > 40000;
        over42 += t > 41700;
        over50 += t > 50000;
    }
    uint32_t p50 = 0, p90 = 0, p99 = 0;
    if (frames)
    {
        std::vector<uint32_t> sorted(s_frames.begin(), s_frames.begin() + frames);
        std::sort(sorted.begin(), sorted.end());
        const auto pct = [&](size_t p) -> uint32_t {
            const size_t rank = std::min<size_t>(frames - 1, (size_t(frames) * p + 99) / 100 - 1);
            return sorted[rank];
        };
        p50 = pct(50);
        p90 = pct(90);
        p99 = pct(99);
    }
    const double seconds = double(total) / 1000000.0;
    const auto toFps = [](uint32_t us) { return us ? 1000000.0 / double(us) : 0.0; };
    pf::logInfo("bench: summary (%s): %u frames in %.1f s, %.2f fps | frame avg %.2f ms"
                " p50 %.2f (%.1f fps) p90 %.2f (%.1f fps) p99 %.2f (%.1f fps) max %.2f"
                " | over 33.4 ms %u (%.1f%%), over 37.0 ms %u (%.1f%%), over 40.0 ms %u (%.1f%%),"
                " over 41.7 ms (a missed vblank at 30 fps) %u (%.1f%%), over 50 ms %u (%.1f%%)",
                s_endReason, unsigned(frames), seconds, seconds > 0.0 ? double(frames) / seconds : 0.0,
                frames ? double(total) / 1000.0 / frames : 0.0,
                double(p50) / 1000.0, toFps(p50),
                double(p90) / 1000.0, toFps(p90),
                double(p99) / 1000.0, toFps(p99),
                double(max) / 1000.0,
                unsigned(over33), frames ? 100.0 * over33 / frames : 0.0,
                unsigned(over37), frames ? 100.0 * over37 / frames : 0.0,
                unsigned(over40), frames ? 100.0 * over40 / frames : 0.0,
                unsigned(over42), frames ? 100.0 * over42 / frames : 0.0,
                unsigned(over50), frames ? 100.0 * over50 / frames : 0.0);
    if (s_dumpFrames && frames)
    {
        std::string dir = ".";
        if (const char* cfg = getenv("NFSU_CONFIG"))
        {
            const char* slash = strrchr(cfg, '/');
            if (slash && slash > cfg)
                dir.assign(cfg, slash);
        }
        const std::string csvPath = dir + "/bench_frames.csv";
        if (FILE* f = fopen(csvPath.c_str(), "w"))
        {
            fprintf(f, "frame,us\n");
            for (uint32_t i = 0; i < frames; ++i)
                fprintf(f, "%u,%u\n", unsigned(i), unsigned(s_frames[i]));
            fclose(f);
            pf::logInfo("bench: wrote %u frame times to %s", unsigned(frames), csvPath.c_str());
        }
    }
    if (s_frameCount == s_frames.size())
        pf::logInfo("bench: frame buffer full, later frames not counted");
    s_phase.store(Done, std::memory_order_release);
}

}

// Called with benchmark_tuned=on for each driver the race adds (edi = the driver list entry, the race parameters
// on the stack).
void addDriver(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 driver = cpu.edi;
    const x86::reg32 type = dword(driver + DriverType);
    if (type == HumanDriver || type == AiDriverType)
        tuneRide(app, cpu, driver + DriverRide, int(type));
}

bool playerFullPhysics()
{
    return s_enabled && s_fullPhysics;
}

bool tuned()
{
    return s_enabled && s_tuned;
}

bool racing()
{
    const x86::reg32 coordinator = dword(RaceCoordinator);
    const x86::reg32 race = dword(CurrentRace);
    return coordinator && race && dword(coordinator) == 4 && dword(race) == 4;
}

void raceState(x86::reg32* coordinatorState, x86::reg32* raceStage)
{
    const x86::reg32 coordinator = dword(RaceCoordinator);
    const x86::reg32 race = dword(CurrentRace);
    *coordinatorState = coordinator ? dword(coordinator) : ~0u;
    *raceStage = race ? dword(race) : ~0u;
}

bool enabled()
{
    return s_enabled;
}

void configure(win32::WinApplication& app)
{
    s_enabled = pf::Config::getBool("benchmark", false);
    if (!s_enabled)
        return;
    s_mode = pf::Config::getChoice("benchmark_mode", ModeNames, ModeCount, Circuit);
    s_track = pf::Config::getInt("benchmark_track", ModeTracks[s_mode]);
    s_opponents = std::min(std::max(pf::Config::getInt("benchmark_opponents", 3), s_mode == Knockout ? 1 : 0), 3);
    int laps = 2;
    const bool lapsSet = pf::Config::tryGetInt("benchmark_laps", &laps);
    if (s_mode == Circuit)
        s_laps = std::min(std::max(laps, 1), 10);
    else
    {
        // A knockout race drops one car per lap; sprints and drags are one run.
        s_laps = s_mode == Knockout ? s_opponents : 1;
        if (lapsSet)
            pf::logInfo("bench: benchmark_laps is not used in a %s race", ModeNames[s_mode]);
    }
    s_driver = pf::Config::getChoice("benchmark_driver", DriverNames, DriverCount, AiDriver);
    if (s_driver == ThrottleDriver && s_mode != Drag)
    {
        pf::logError("bench: benchmark_driver=throttle needs benchmark_mode=drag, the AI drives");
        s_driver = AiDriver;
    }
    s_car = pf::Config::getString("benchmark_car", "");
    s_seconds = std::max(pf::Config::getInt("benchmark_seconds", 0), 0);
    s_exit = pf::Config::getBool("benchmark_exit", false);
    s_dumpFrames = pf::Config::getBool("bench_dump_frames", false);
    s_tuned = pf::Config::getBool("benchmark_tuned", false);
    s_crashes = pf::Config::getBool("benchmark_crashes", false);
    s_fullPhysics = pf::Config::getChoice("benchmark_player_physics", PhysicsNames, 2, 0) == 0;
    bool lightTrails = false;
    if (pf::Config::tryGetBool("benchmark_light_trails", &lightTrails))
        s_lightTrails = lightTrails ? 1 : 0;
    const char* blur = pf::Config::getString("benchmark_motion_blur", nullptr);
    bool motionBlur = false;
    if (blur && strcasecmp(blur, "enhanced") == 0)
        s_motionBlur = 2;
    else if (pf::Config::tryGetBool("benchmark_motion_blur", &motionBlur))
        s_motionBlur = motionBlur ? 1 : 0;
    pf::logInfo("bench: on, %s race, track %d, %d laps, %d opponents, %s, seed 0x%08X, measure %s, %s",
                ModeNames[s_mode], s_track, s_laps, s_opponents,
                s_driver == AiDriver ? "AI drives the player's car"
                                     : "the race's drag controls with throttle held and automatic gears",
                unsigned(fixedSeed()), s_seconds ? "up to the finish or the time limit" : "up to the finish",
                s_exit ? "quit after the summary" : "keep running after the summary");
    pf::logInfo("bench: player's car on %s physics", s_fullPhysics ? "full" : "simplified");
    if (s_seconds)
        pf::logInfo("bench: time limit %d s", s_seconds);
    if (s_crashes)
        pf::logInfo("bench: crashes: the player's car is steered into the side for %.1f s every %.0f s",
                    CrashUs / 1e6, CrashPeriodUs / 1e6);
    if (s_lightTrails >= 0)
        pf::logInfo("bench: light trails %s", s_lightTrails ? "on" : "off");
    if (s_tuned)
        pf::logInfo("bench: player and opponent cars fully tuned (top physics upgrades, top level parts, neon)");

    setDword(SkipFe, 1);
    setDword(SkipFeAiCars, x86::reg32(s_opponents));
    setDword(SkipFeLaps, x86::reg32(s_laps));
    setDword(SkipFeRaceMode, s_mode == Knockout ? 3 : 1);
    setDword(SkipFeDrag, s_mode == Drag ? 1 : 0);
    setDword(SkipFeTransmission, 0);
    s_trackTableLoader = app.replaceMethod(TrackTableLoader, trackTableLoaderHook);

    const uint32_t capacity = s_seconds ? std::min<uint32_t>(MaxFrames, uint32_t(s_seconds) * 60 + 600) : MaxFrames;
    s_frames.assign(capacity, 0);
    pf::perf::setFrameObserver(framePresented);
}

void poll()
{
    if (!s_enabled)
        return;
    static uint32_t s_startUs = 0;
    static bool s_quit = false;
    static x86::reg32 s_lastState = ~0u, s_lastStage = ~0u;
    const x86::reg32 coordinator = dword(RaceCoordinator), race = dword(CurrentRace);
    const x86::reg32 state = coordinator ? dword(coordinator) : ~0u, stage = race ? dword(race) : ~0u;
    if (state != s_lastState || stage != s_lastStage)
    {
        pf::logInfo("bench: coordinator state %d, race stage %d", int(int32_t(state)), int(int32_t(stage)));
        s_lastState = state;
        s_lastStage = stage;
    }
    const int phase = s_phase.load(std::memory_order_acquire);
    if (phase == Idle)
    {
        // Until the countdown ends (race stage 4, set by 0x00435570 when 0x00434D10 reports the start) the player's
        // car keeps the race's own controls with no input held; the AI gets it at the start.
        if (!racing())
            return;
        if (s_driver == AiDriver)
            setDword(OverridePlayerControl, AiControl);
        s_startUs = pf::perf::now();
        const x86::reg32 player = player0();
        const x86::reg32 car = player ? dword(player + PlayerCar) : 0;
        const x86::reg32 ride = car ? dword(car + CarRide) : 0;
        const int type = ride ? int(int32_t(dword(ride))) : -1;
        pf::logInfo("bench: race started (%s, track %d), player car %s (car type %d), %s, measuring",
                    ModeNames[s_mode], int(int32_t(dword(ConfigTrack))), carName(type).c_str(), type,
                    s_driver == AiDriver ? "the AI takes the player's car" : "throttle held");
        hitch::resetSummary();
        phases::resetCollisionFrames();
        s_phase.store(Recording, std::memory_order_release);
        return;
    }
    if (phase == Recording)
    {
        const x86::reg32 player = player0();
        const char* reason = nullptr;
        if (player && dword(player + PlayerFinishTime))
            reason = "player finished";
        else if (!racing())
            reason = "race left the racing state";
        else if (s_seconds && pf::perf::now() - s_startUs >= uint32_t(s_seconds) * 1000000u)
            reason = "time limit";
        if (!reason)
        {
            if (s_crashes && s_driver == AiDriver)
                steerCrash(pf::perf::now() - s_startUs);
            return;
        }
        s_crashButtons.store(0, std::memory_order_relaxed);
        if (s_crashes && s_driver == AiDriver)
            setDword(OverridePlayerControl, AiControl);
        s_endReason = reason;
        pf::logInfo("bench: measurement ended: %s", reason);
        aiplan::logShadowTotal();
        cars::logShadowTotal();
        draw::logShadowTotal();
        groups::logShadowTotal();
        views::logShadowTotal();
        viewparts::logShadowTotal();
        gjk::logShadowTotal();
        contact::logShadowTotal();
        physics::logShadowTotal();
        lights::logShadowTotal();
        worldmodels::logShadowTotal();
        callbacks::logShadowTotal();
        scenesnap::logTotal();
        scenethread::logTotal();
        phases::logCollisionFrames();
        s_phase.store(Stopping, std::memory_order_release);
        return;
    }
    static bool s_hitchSummary = false;
    if (phase == Done && !s_hitchSummary)
    {
        s_hitchSummary = true;
        hitch::logSummary("benchmark");
    }
    if (phase == Done && s_exit && !s_quit)
    {
        s_quit = true;
        pf::logInfo("bench: quitting");
        setDword(Quit, 1);
    }
}

x86::reg32 heldButtons()
{
    if (!s_enabled || !racing())
        return 0;
    if (s_crashes)
        return s_crashButtons.load(std::memory_order_relaxed);
    if (s_driver != ThrottleDriver)
        return 0;
    return win32::controls::buttonMask(win32::controls::R);
}

}}

// Race parameters: adds a driver (0x004322A0, tools/recompiler NATIVE_OVERRIDES); with benchmark_tuned=on the human
// and AI drivers' rides are fitted first.
namespace nfsu { namespace native {

void sub_4322a0(win32::WinApplication* app, x86::CPU& cpu)
{
    if (bench::tuned())
    {
        bench::addDriver(app, cpu);
        if (cpu.terminate)
            return;
    }
    sub_4322a0_guest(app, cpu);
}

// Movement mode of a racing car (0x00425150, eax = the car's driver; tools/recompiler NATIVE_OVERRIDES): full
// physics for a human driver unless [0x00736208] gives player 0's car another controller. With the benchmark's
// player physics full that value is read as 0 here.
void sub_425150(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 OverridePlayerControl = 0x00736208;
    const x86::reg32 control = rc::ld32(OverridePlayerControl);
    if (!control || !bench::playerFullPhysics())
    {
        sub_425150_guest(app, cpu);
        return;
    }
    rc::st32(OverridePlayerControl, 0);
    sub_425150_guest(app, cpu);
    rc::st32(OverridePlayerControl, control);
}

}}
