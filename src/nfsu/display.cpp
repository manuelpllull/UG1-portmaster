// Motion Blur setting with an enhanced value and the Anti-Aliasing setting (display.h).
//
// Customize Display Settings screen (ebx or edx below): 32 entries, two per setting row (its right and left arrow
// buttons), with the row object's name hash at +0x1B0 and the value at +0x230 of each entry (the row's value in the
// even one); [screen + 0xC] is the package name. 0x416A10 changes the value of a row when its arrow is pressed,
// 0x4169B0 shows each row's value (the on_option_NN or off_option_NN string of row NN - 1).
//
// Display Settings screen (PC_graphics.fng; ebx or ecx below): the Resolution row's value at [screen + 0x7C] (an index
// 0..4 into 640x480, 800x600, 1024x768, 1280x960, 1280x1024), shown by 0x4151C0 as the string Res_01..Res_05 of that
// index with the others hidden, changed by 0x415120 (eax = the message: left 0x9120409E, right 0xB5971BF1, others
// show it again); the screen writes it to RES [0x700E70] when it is left. [screen + 0xC] is the package name.

#include "display.h"
#include "bench.h"

#include <lib/guest.h>
#include <lib/memmap.h>
#include <native.h>
#include <platform/config.h>
#include <platform/log.h>
#include <recomp.h>
#include <winapi/d3d9_native.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <string>
#include <utility>
#include <vector>

namespace nfsu
{

void sub_4169b0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_410a00_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_415120_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_4151c0_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace display
{

namespace
{

using x86::reg32;

const reg32 MotionBlur = 0x00700E98;
const reg32 LightStreaks = 0x00700E9C;
// The first motion blur render target and the light streak render target, 0 while they are not made. 0x40CB80
// makes the motion blur ones while Motion Blur is on and the light streak one while Light Streaks is on; 0x40CCE0
// releases them all.
const reg32 MotionBlurTargets = 0x0071AB9C, LightStreakTarget = 0x0071ABA4;
const reg32 MakeScreenTargets = 0x0040CB80, ReleaseScreenTargets = 0x0040CCE0;
const reg32 Enhanced = 2;
const reg32 MotionBlurRow = 0xAE5C3F41;     // name hash of motion_blur_option
const reg32 Entries = 0x20, EntryRow = 0x1b0, EntryValue = 0x230, PackageName = 0xc;
// Anti-Aliasing: 2 is 2x, 4 is 4x, any other value off. It is the BPP setting, saved in the profile with the other
// display settings and read by no game code.
const reg32 AntiAliasing = 0x00700E6C;
const reg32 ResolutionIndex = 0x7c;
const reg32 LeftMessage = 0x9120409E, RightMessage = 0xB5971BF1;
// The game's language: English 0, French 1, German 2, Italian 3, Spanish 4, Dutch 5, Swedish 6, Korean 7, Chinese 8.
const reg32 Language = 0x0070430C;
// The language table: entries (label hash, string) sorted by hash at [0x734434], their count at [0x73442C].
const reg32 StringTable = 0x00734434, StringCount = 0x0073442C;
const reg32 OnLabel = 0x0000063C;            // ON: "On"
const reg32 OffLabel = 0x0000CCFA;           // OFF: "Off"
// ecx = package name, eax = object name hash, cdecl text: sets the text of a string object of the package.
const reg32 SetStringText = 0x004F6720;
// edx = level 0..3: the Details preset (every display setting, PERFORMANCE [0x736334] = the level), then the limits.
const reg32 DetailsPreset = 0x00410ED0;

// Texts in the languages 0..6 (Latin-1, as the language tables); English for the others.
const int LanguageCount = 7;
const char* const EnhancedTexts[LanguageCount] = {
    "Enhanced", "Am\xe9lior\xe9", "Verbessert", "Migliorato", "Mejorado", "Verbeterd", "F\xf6rb\xe4ttrad",
};
#ifdef __vita__
const char* const AntiAliasingTexts[LanguageCount] = {
    "Anti-Aliasing (GPU)", "Anticr\xe9nelage (GPU)", "Kantengl\xe4ttung (GPU)", "Antialiasing (GPU)",
    "Antialiasing (GPU)", "Anti-aliasing (GPU)", "Kantutj\xe4mning (GPU)",
};
#endif

// Frame Rate cap: stored in the SOUNDENABLE slot (0x00700EB8, read by no game code; saved in the profile with the other
// display settings). Any value not in {30, 60, 90, 120} falls back to cfg frame_rate.
const reg32 FrameRateSlot = 0x00700EB8;
const reg32 FrameRateValues[4] = { 30, 60, 90, 120 };
const char* const FrameRateValueTexts[4] = { "30 FPS", "60 FPS", "90 FPS", "120 FPS" };
const char* const FrameRateTexts[LanguageCount] = {
    "Frame Rate", "Images/s", "Bildrate", "Frequenza", "Frecuencia", "Framerate", "Bildfrekvens",
};

// Draw Distance: kept in the FOG setting's slot (read by no game code; its limit raised to the levels), shown and
// changed in the Animated Texture row (the game's Fog row is hidden by its package), whose own setting
// (ANIMATEDTEXTURE [0x700EA4]) the row then leaves as the Details preset made it.
const reg32 Fog = 0x00700E94, FogLimit = 0x00701060;
const reg32 DrawDistanceRow = 0xD9869C6C;   // name hash of anim_texture_option
const reg32 DrawDistanceLabel = 0xB2EA1084; // PC_ANIMATED_TEXTURE: "Animated Texture"
const int DrawDistanceLevels = 6;
const int DrawDistancePercent[DrawDistanceLevels + 1] = { 100, 100, 85, 70, 60, 50, 40 };
const char* const DrawDistanceTexts[LanguageCount] = {
    "Draw Distance", "Distance d'affichage", "Sichtweite", "Distanza visiva", "Distancia de visi\xf3n",
    "Zichtafstand", "Siktavst\xe5nd",
};

// What each row of Customize Display Settings costs most on the handhelds, after its title: draws are CPU time on the
// render thread (the limit there), pixels and vertices GPU time. Labels PC_* of the language tables.
struct RowTag
{
    reg32 label;
    const char* tag;
};
const RowTag RowTags[] = {
    { 0x0437D138, " (CPU)" },       // Car Reflection Update Rate: the car's cube faces drawn per frame
    { 0x09D0F46A, " (CPU)" },       // Car Reflection Detail: the world drawn into them
    { 0x86B2BBAC, " (CPU+GPU)" },   // Car Shadow
    { 0x02001350, " (GPU)" },       // Car Headlight: the headlight projected on the world, per pixel
    { 0xBA412484, " (GPU)" },       // Car Geometry Detail: the cars' polygons
    { 0x6B324A43, " (CPU)" },       // Crowds
    { 0xBFDA47B6, " (CPU+GPU)" },   // World Detail: the scenery's models
    { 0xFD884A24, " (CPU)" },       // Road Reflection Detail: the road reflection's draws
    { 0x4226AC17, " (GPU)" },       // Light Trails
    { 0x419E8B61, " (GPU)" },       // Light Glow
    { 0xEC91DCE9, " (CPU+GPU)" },   // Particle System
    { 0x42C1869B, " (GPU)" },       // Motion Blur: full screen passes
    { DrawDistanceLabel, " (CPU+GPU)" },    // Draw Distance (in the Animated Texture row): fewer objects to draw
};

win32::MemMap* s_textMemory = nullptr;
reg32 s_textEnd = 0;
std::vector<std::pair<const char*, reg32>> s_texts;     // host text -> its copy in guest memory
bool s_enhancedShown = false;               // the on string of the Motion Blur row reads Enhanced

// FE object name hash (0x4FD230): h = h * 33 + c from 0xFFFFFFFF, letters upper case.
reg32 nameHash(const char* name)
{
    reg32 h = 0xffffffff;
    for (const unsigned char* c = reinterpret_cast<const unsigned char*>(name); *c; ++c)
        h = h * 33 + (*c >= 'a' && *c <= 'z' ? *c - 0x20 : *c);
    return h;
}

// The entry of a row (its first), or Entries.
reg32 findEntry(reg32 screen, reg32 row)
{
    reg32 i = 0;
    while (i < Entries && rc::ld32(screen + EntryRow + 4 * i) != row)
        ++i;
    return i;
}

// A copy of a text in guest memory (made once per text).
reg32 guestText(const char* text)
{
    for (const auto& t : s_texts)
    {
        if (t.first == text)
            return t.second;
    }
    if (!s_textMemory)
    {
        s_textMemory = new win32::MemMap(4096, win32::MemMap::High);
        s_textEnd = s_textMemory->getBlockStart();
    }
    const size_t length = strlen(text) + 1;
    memcpy(win32::g_guestBase + s_textEnd, text, length);
    s_texts.emplace_back(text, s_textEnd);
    s_textEnd += reg32(length);
    return s_texts.back().second;
}

// Guest memory for the row titles with their tags (made again when the language table is loaded again).
win32::MemMap* s_labelMemory = nullptr;
reg32 s_labelStart = 0, s_labelEnd = 0, s_labelLimit = 0;

// The language table's entry of a label (its string pointer's address), or 0.
reg32 languageEntry(reg32 label);

// Each tagged row title's string in the language table: its text and tag (Draw Distance for the Fog row), once per
// table loaded.
void applyRowTags()
{
    if (!s_labelMemory)
    {
        s_labelMemory = new win32::MemMap(16384, win32::MemMap::High);
        s_labelStart = s_labelEnd = s_labelMemory->getBlockStart();
        s_labelLimit = s_labelStart + 16384;
    }
    const reg32 language = rc::ld32(Language);
    for (const RowTag& t : RowTags)
    {
        const reg32 entry = languageEntry(t.label);
        if (!entry)
            continue;
        const reg32 text = rc::ld32(entry);
        if (text >= s_labelStart && text < s_labelLimit)
            continue;
        if (!win32::MemMap::isGuestRange(text, 1))
            continue;
        std::string title = t.label == DrawDistanceLabel
                          ? std::string(DrawDistanceTexts[language < reg32(LanguageCount) ? language : 0])
                          : std::string(reinterpret_cast<const char*>(win32::g_guestBase + text));
        title += t.tag;
        if (s_labelEnd + title.size() + 1 > s_labelLimit)
            return;
        memcpy(win32::g_guestBase + s_labelEnd, title.c_str(), title.size() + 1);
        rc::st32(entry, s_labelEnd);
        s_labelEnd += reg32(title.size() + 1);
    }
}

// The text of the game's language.
reg32 languageText(const char* const* texts)
{
    const reg32 language = rc::ld32(Language);
    return guestText(texts[language < reg32(LanguageCount) ? language : 0]);
}

reg32 languageEntry(reg32 label)
{
    const reg32 table = rc::ld32(StringTable), count = rc::ld32(StringCount);
    if (!table || !count || count > 100000 || !win32::MemMap::isGuestRange(table, count * 8))
        return 0;
    reg32 lo = 0, hi = count;
    while (lo < hi)
    {
        const reg32 mid = (lo + hi) / 2;
        if (rc::ld32(table + mid * 8) < label)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < count && rc::ld32(table + lo * 8) == label ? table + lo * 8 + 4 : 0;
}

// The string of a label in the loaded language table, or 0.
reg32 languageString(reg32 label)
{
    const reg32 table = rc::ld32(StringTable), count = rc::ld32(StringCount);
    if (!table || !count || count > 100000 || !win32::MemMap::isGuestRange(table, count * 8))
        return 0;
    reg32 lo = 0, hi = count;
    while (lo < hi)
    {
        const reg32 mid = (lo + hi) / 2;
        if (rc::ld32(table + mid * 8) < label)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < count && rc::ld32(table + lo * 8) == label ? rc::ld32(table + lo * 8 + 4) : 0;
}

// Sets the text of a string object of the screen's package; the registers are kept.
bool setText(win32::WinApplication* app, x86::CPU& cpu, reg32 screen, const char* name, reg32 text)
{
    const reg32 eax = cpu.eax, ebx = cpu.ebx, ecx = cpu.ecx, edx = cpu.edx, esi = cpu.esi, edi = cpu.edi,
                ebp = cpu.ebp, esp = cpu.esp;
    cpu.esp -= 4;
    rc::st32(cpu.esp, text);
    cpu.ecx = rc::ld32(screen + PackageName);
    cpu.eax = nameHash(name);
    ::native::callGuest(app, cpu, SetStringText);
    if (cpu.terminate)
        return false;
    cpu.eax = eax, cpu.ebx = ebx, cpu.ecx = ecx, cpu.edx = edx, cpu.esi = esi, cpu.edi = edi, cpu.ebp = ebp;
    cpu.esp = esp;
    return true;
}

// The on string of the Motion Blur row reads Enhanced while the row's value is 2; at another value after that, the
// language's On again.
void showMotionBlur(win32::WinApplication* app, x86::CPU& cpu, reg32 screen)
{
    const reg32 entry = findEntry(screen, MotionBlurRow);
    if (entry >= Entries)
        return;
    const bool enhanced = rc::ld32(screen + EntryValue + 4 * entry) == Enhanced;
    if (!enhanced && !s_enhancedShown)
        return;
    const reg32 text = enhanced ? languageText(EnhancedTexts) : languageString(OnLabel);
    if (!text)
        return;
    char name[24];
    snprintf(name, sizeof(name), "on_option_%02u", unsigned(entry / 2 + 1));
    if (setText(app, cpu, screen, name, text))
        s_enhancedShown = enhanced;
}

// The Draw Distance level of a FOG value: 1..6 (0 and anything above 6 read as the levels at the ends).
int drawDistanceLevel(reg32 value)
{
    const x86::sreg32 v = x86::sreg32(value);
    return v < 1 ? 1 : v > DrawDistanceLevels ? DrawDistanceLevels : int(v);
}

// The Draw Distance row: its on and off strings (the game shows one, by the row's value) read the level's percentage.
void showDrawDistance(win32::WinApplication* app, x86::CPU& cpu, reg32 screen)
{
    const reg32 entry = findEntry(screen, DrawDistanceRow);
    if (entry >= Entries)
        return;
    static char texts[DrawDistanceLevels + 1][8];
    const int level = drawDistanceLevel(rc::ld32(Fog));
    snprintf(texts[level], sizeof(texts[level]), "%d%%", DrawDistancePercent[level]);
    const reg32 text = guestText(texts[level]);
    char name[24];
    snprintf(name, sizeof(name), "on_option_%02u", unsigned(entry / 2 + 1));
    if (!setText(app, cpu, screen, name, text))
        return;
    snprintf(name, sizeof(name), "off_option_%02u", unsigned(entry / 2 + 1));
    setText(app, cpu, screen, name, text);
}

// Samples of an Anti-Aliasing value: 1 (off), 2 or 4.
reg32 samplesOf(reg32 value)
{
    return value == 4 ? 4 : value == 2 ? 2 : 1;
}

// The cfg key msaa (off, 2x, 4x), when the file has it: its sample count, which the renderer takes in place of the
// Anti-Aliasing setting; 0 without the key.
reg32 msaaOverride()
{
    static const char* const Names[] = { "off", "2x", "4x" };
    static const reg32 Samples[] = { 1, 2, 4 };
    const char* text = pf::Config::getString("msaa", nullptr);
    if (!text)
        return 0;
    for (int i = 0; i < 3; ++i)
    {
        if (strcasecmp(text, Names[i]) == 0)
        {
            pf::logInfo("display: msaa=%s (cfg) is used in place of the Anti-Aliasing setting", Names[i]);
            return Samples[i];
        }
    }
    pf::logError("config msaa=%s is not one of off/2x/4x, the Anti-Aliasing setting is used", text);
    return 0;
}

// Display Settings: with widescreen=on the back buffer size does not follow RES (native.cpp sub_4086b0), and the
// Resolution row is the Anti-Aliasing row.
bool antiAliasingRow()
{
    static const bool on = pf::Config::getBool("widescreen", true);
    return on;
}

#ifdef __vita__
// The Anti-Aliasing row: the Resolution title reads Anti-Aliasing, Res_01 the setting's Off, 2x or 4x.
void showAntiAliasing(win32::WinApplication* app, x86::CPU& cpu, reg32 screen)
{
    const reg32 samples = samplesOf(rc::ld32(AntiAliasing));
    reg32 value;
    if (samples == 1)
    {
        value = languageString(OffLabel);
        if (!value)
            value = guestText("Off");
    }
    else
    {
        value = guestText(samples == 4 ? "4x" : "2x");
    }
    if (setText(app, cpu, screen, "ResolutionOption_text", languageText(AntiAliasingTexts)))
        setText(app, cpu, screen, "Res_01", value);
}
#endif

uint32_t normalizeFrameRate(int fps)
{
    return fps <= 45 ? 30u : fps <= 75 ? 60u : fps <= 105 ? 90u : 120u;
}

bool isValidFrameRate(reg32 value)
{
    return value == 30 || value == 60 || value == 90 || value == 120;
}

uint32_t cfgFrameRate()
{
    static const uint32_t s_cfg = normalizeFrameRate(pf::Config::getInt("frame_rate", 30));
    return s_cfg;
}

uint32_t effectiveFrameRate()
{
    if (nfsu::bench::enabled())
        return cfgFrameRate();
    const reg32 slot = rc::ld32(FrameRateSlot);
    return isValidFrameRate(slot) ? uint32_t(slot) : cfgFrameRate();
}

int frameRateIndex(uint32_t fps)
{
    for (int i = 0; i < 4; ++i)
    {
        if (FrameRateValues[i] == fps)
            return i;
    }
    return 0;
}

void showFrameRate(win32::WinApplication* app, x86::CPU& cpu, reg32 screen)
{
    const int idx = frameRateIndex(effectiveFrameRate());
    if (setText(app, cpu, screen, "ResolutionOption_text", languageText(FrameRateTexts)))
        setText(app, cpu, screen, "Res_01", guestText(FrameRateValueTexts[idx]));
}

}

uint32_t currentFrameRate()
{
    return effectiveFrameRate();
}

double drawDistanceScale()
{
    // cfg draw_distance=NN (percent, 10..100) in place of the setting (benchmarks run without a profile).
    static const int s_cfg = pf::Config::getInt("draw_distance", 0);
    if (s_cfg >= 10 && s_cfg <= 100)
        return s_cfg / 100.0;
    return DrawDistancePercent[drawDistanceLevel(rc::ld32(Fog))] / 100.0;
}

void init()
{
    rc::st32(FogLimit, DrawDistanceLevels);
}

void frame(win32::WinApplication* app, x86::CPU& cpu)
{
    // The row titles' tags, checked twice a second (the language table can be loaded again).
    static uint32_t s_tagFrames = 0;
    if (s_tagFrames++ % 30 == 0)
        applyRowTags();
    if (rc::ld32(FogLimit) != reg32(DrawDistanceLevels))
        rc::st32(FogLimit, DrawDistanceLevels);
    const bool motionBlur = rc::ld32(MotionBlur) != 0 && rc::ld32(MotionBlurTargets) == 0;
    const bool lightStreaks = rc::ld32(LightStreaks) != 0 && rc::ld32(LightStreakTarget) == 0;
    if (motionBlur || lightStreaks)
    {
        const reg32 eax = cpu.eax, ebx = cpu.ebx, ecx = cpu.ecx, edx = cpu.edx, esi = cpu.esi, edi = cpu.edi,
                    ebp = cpu.ebp, esp = cpu.esp;
        ::native::callGuest(app, cpu, ReleaseScreenTargets);
        if (cpu.terminate)
            return;
        cpu.esp = esp;
        ::native::callGuest(app, cpu, MakeScreenTargets);
        if (cpu.terminate)
            return;
        cpu.eax = eax, cpu.ebx = ebx, cpu.ecx = ecx, cpu.edx = edx, cpu.esi = esi, cpu.edi = edi, cpu.ebp = ebp;
        cpu.esp = esp;
        pf::logInfo("display: render targets made again for%s%s", motionBlur ? " motion blur" : "",
                    lightStreaks ? " light streaks" : "");
    }
    static const reg32 cfgSamples = msaaOverride();
    win32::d3d9::bridge::setMotionBlurEnhanced(rc::ld32(MotionBlur) == Enhanced);
    win32::d3d9::bridge::setMsaaSamples(cfgSamples ? cfgSamples : samplesOf(rc::ld32(AntiAliasing)));
    const uint32_t fps = effectiveFrameRate();
    static uint32_t s_appliedFps = 0;
    if (fps != s_appliedFps)
    {
        s_appliedFps = fps;
        win32::d3d9::bridge::setFrameRate(fps);
        nfsu::setEnvmapScheduleForFps(fps);
    }
}

}

namespace native
{

using x86::reg32;

// Value change of a row (screen in edx, the row's name hash in esi, a stack argument 1 for the left arrow, 0 for the
// right, popped by the return): the guest flips the row's first entry between 0 and 1 (eax = the entry, or 0x20; ecx = its +0x1B0 slot). The
// Motion Blur row steps through 0, 1, 2 instead, backwards for the left arrow.
void sub_416a10(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 screen = cpu.edx, row = cpu.esi;
    const bool left = rc::ld32(cpu.esp + 4) != 0;
    const reg32 entry = display::findEntry(screen, row);
    cpu.eax = entry;
    cpu.ecx = screen + display::EntryRow + 4 * entry;
    if (entry < display::Entries)
    {
        const reg32 at = screen + display::EntryValue + 4 * entry;
        reg32 value = rc::ld32(at);
        if (row == display::MotionBlurRow)
        {
            value = value > display::Enhanced ? 1 : value;
            value = left ? (value + 2) % 3 : (value + 1) % 3;
        }
        else if (row == display::DrawDistanceRow)
        {
            // Draw Distance: the right arrow farther (a lower level), the left one nearer; no wrap. The setting changes
            // at once (the row's own value, the Animated Texture setting, stays).
            const int level = display::drawDistanceLevel(rc::ld32(display::Fog));
            rc::st32(display::Fog, reg32(left ? std::min(level + 1, display::DrawDistanceLevels) : std::max(level - 1, 1)));
        }
        else
        {
            value ^= 1;
        }
        rc::st32(at, value);
    }
    cpu.esp += 8;
}

// Default display settings (at device start-up and from Restore Defaults): the guest's settings for the graphics
// card, then Motion Blur and Anti-Aliasing off. A new profile takes the settings in effect; a profile's saved
// MOTIONBLUR and BPP replace them when it is loaded.
void sub_410a00(win32::WinApplication* app, x86::CPU& cpu)
{
    sub_410a00_guest(app, cpu);
    if (cpu.terminate)
        return;
    // cfg graphics_preset=low|medium|high|max: the game's Details preset (guest 0x410ED0, edx = level 0..3; the
    // Details slider shows level + 1 bars, so low is 0, medium 1, high 2; max is the level the game picks for a fast
    // PC, shown as high, with motion blur and light streaks) in place of the one the game picked from the CPU speed.
    static const int s_preset = [] {
        const char* text = pf::Config::getString("graphics_preset", nullptr);
        if (!text)
            return -1;
        static const char* const Names[] = { "low", "medium", "high", "max" };
        for (int i = 0; i < 4; ++i)
            if (strcasecmp(text, Names[i]) == 0)
            {
                pf::logInfo("display: graphics_preset=%s (Details level %d) in place of the game's default", Names[i], i);
                return i;
            }
        pf::logError("config graphics_preset=%s is not one of low/medium/high/max, the game's default is used", text);
        return -1;
    }();
    if (s_preset >= 0)
    {
        const reg32 eax = cpu.eax, ebx = cpu.ebx, ecx = cpu.ecx, edx = cpu.edx, esi = cpu.esi, edi = cpu.edi,
                    ebp = cpu.ebp, esp = cpu.esp;
        cpu.edx = reg32(s_preset);
        ::native::callGuest(app, cpu, display::DetailsPreset);
        if (cpu.terminate)
            return;
        cpu.eax = eax, cpu.ebx = ebx, cpu.ecx = ecx, cpu.edx = edx, cpu.esi = esi, cpu.edi = edi, cpu.ebp = ebp;
        cpu.esp = esp;
    }
    rc::st32(display::MotionBlur, 0);
    rc::st32(display::AntiAliasing, 0);
    rc::st32(display::FrameRateSlot, 0);
}


// Shows each row's value (screen in ebx), then the Motion Blur row's Enhanced (showMotionBlur).
void sub_4169b0(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 screen = cpu.ebx;
    sub_4169b0_guest(app, cpu);
    if (cpu.terminate)
        return;
    display::showMotionBlur(app, cpu, screen);
    if (cpu.terminate)
        return;
    display::showDrawDistance(app, cpu, screen);
}

// Shows the Resolution row's value (screen in ebx). As the Anti-Aliasing row the guest shows Res_01 (the index reads
// 0 for the call and is kept), then showAntiAliasing sets the texts.
void sub_4151c0(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!display::antiAliasingRow())
    {
        sub_4151c0_guest(app, cpu);
        return;
    }
    const reg32 screen = cpu.ebx;
    const reg32 index = rc::ld32(screen + display::ResolutionIndex);
    rc::st32(screen + display::ResolutionIndex, 0);
    sub_4151c0_guest(app, cpu);
    rc::st32(screen + display::ResolutionIndex, index);
    if (cpu.terminate)
        return;
#ifdef __vita__
    display::showAntiAliasing(app, cpu, screen);
#else
    display::showFrameRate(app, cpu, screen);
#endif
}

// Value change of the Resolution row (message in eax, screen in ecx; ebx and esi kept). On Vita this steps
// Anti-Aliasing (Off, 2x, 4x); on GLES builds this steps Frame Rate (30, 60, 90, 120 FPS).
void sub_415120(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!display::antiAliasingRow())
    {
        sub_415120_guest(app, cpu);
        return;
    }
    const reg32 message = cpu.eax, screen = cpu.ecx, ebx = cpu.ebx;
    if (message == display::LeftMessage || message == display::RightMessage)
    {
#ifdef __vita__
        static const reg32 Values[] = { 0, 2, 4 };
        const reg32 samples = display::samplesOf(rc::ld32(display::AntiAliasing));
        const reg32 index = samples == 4 ? 2 : samples == 2 ? 1 : 0;
        rc::st32(display::AntiAliasing, Values[message == display::LeftMessage ? (index + 2) % 3 : (index + 1) % 3]);
#else
        const int idx = display::frameRateIndex(display::effectiveFrameRate());
        const int next = message == display::LeftMessage ? (idx + 3) % 4 : (idx + 1) % 4;
        rc::st32(display::FrameRateSlot, display::FrameRateValues[next]);
#endif
    }
    cpu.ebx = screen;
    cpu.esp -= 4;
    sub_4151c0(app, cpu);
    if (cpu.terminate)
        return;
    cpu.ebx = ebx;
    cpu.esp += 4;
}

}

}
